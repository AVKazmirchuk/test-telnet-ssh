//
// Created by AKazmirchuk on 07.12.2026.
//

#ifndef TEST_TELNET_SSH_SOLUTION_TFORTISWEBCLIENT_H
#define TEST_TELNET_SSH_SOLUTION_TFORTISWEBCLIENT_H

#pragma once
#include "SimpleMd5.h"
#include "ConfigLoader.h"

#include <boost/asio.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <chrono>
#include <random>
#include <string>
#include <vector>

namespace net_discovery {
    namespace asio = boost::asio;
    using asio::ip::tcp;
    using namespace asio::experimental::awaitable_operators;

    // Лёгкий асинхронный HTTP-клиент на Boost.Asio для принудительной перезагрузки коммутаторов TFortis через web-интерфейс
    // при зависании Telnet-демона (поддерживает HTTP Digest Authentication по RFC 2617)
    class TFortisWebClient {
    private:

        // Извлекает значение параметра (realm, nonce, qop, opaque) из заголовка WWW-Authenticate (поддерживает значения в кавычках и без)
        static std::string parse_param(const std::string& hdr, const std::string& key) {
            std::string token = key + "=";
            size_t pos = hdr.find(token);
            if (pos == std::string::npos) return "";
            pos += token.size();
            if (pos < hdr.size() && hdr[pos] == '"') {
                size_t end = hdr.find('"', pos + 1);
                return (end != std::string::npos) ? hdr.substr(pos + 1, end - pos - 1) : "";
            }
            size_t end = hdr.find_first_of(", \r\n", pos);
            return hdr.substr(pos, (end == std::string::npos) ? std::string::npos : (end - pos));
        }

        // Формирует заголовок Authorization: Digest на основе серверного nonce из ответа 401 Unauthorized (RFC 2617):
        // вычисляет HA1 = MD5(user:realm:pass), HA2 = MD5(method:uri) и итоговый response с учётом qop=auth
        static std::string build_digest_header(
                const std::string& user, const std::string& pass,
                const std::string& method, const std::string& uri,
                const std::string& www_auth,
                const std::string& default_realm)
        {
            std::string realm = parse_param(www_auth, "realm");
            std::string nonce = parse_param(www_auth, "nonce");
            std::string opaque = parse_param(www_auth, "opaque");
            std::string qop = parse_param(www_auth, "qop");
            if (realm.empty()) realm = "default_realm";

            std::string nc = "00000001";
            std::string cnonce = "228e9e36c9785c51";
            std::string ha1 = md5_hex(user + ":" + realm + ":" + pass);
            std::string ha2 = md5_hex(method + ":" + uri);
            std::string resp = (qop.find("auth") != std::string::npos)
                               ? md5_hex(ha1 + ":" + nonce + ":" + nc + ":" + cnonce + ":auth:" + ha2)
                               : md5_hex(ha1 + ":" + nonce + ":" + ha2);

            std::string h = "Digest username=\"" + user + "\", realm=\"" + realm +
                            "\", nonce=\"" + nonce + "\", uri=\"" + uri +
                            "\", algorithm=MD5, response=\"" + resp + "\"";
            if (!opaque.empty()) h += ", opaque=\"" + opaque + "\"";
            if (qop.find("auth") != std::string::npos) {
                h += ", qop=auth, nc=" + nc + ", cnonce=\"" + cnonce + "\"";
            }
            return h;
        }

        // Отправляет сырой HTTP-запрос по TCP на порт 80 и вычитывает весь ответ до закрытия соединения сервером;
        // защищён общим таймером timeout_ms (гонка ||) и жёстко закрывает сокет с linger(true, 0)
        static asio::awaitable<std::string> send_raw_http(
                asio::any_io_executor exec,
                const std::string& ip,
                uint16_t port,
                const std::string& raw_req,
                std::chrono::milliseconds timeout_ms)
        {
            tcp::socket sock(exec);
            asio::steady_timer timer(exec);
            timer.expires_after(timeout_ms);

            auto run = [&]() -> asio::awaitable<std::string> {
                tcp::endpoint ep(asio::ip::make_address(ip), port);//TODO убрать. Вынести во внешний конфиг
                co_await sock.async_connect(ep, asio::use_awaitable);
                co_await asio::async_write(sock, asio::buffer(raw_req), asio::use_awaitable);

                std::string resp;
                char buf[2048];
                boost::system::error_code ec;
                for (;;) {
                    size_t n = co_await sock.async_read_some(
                            asio::buffer(buf), asio::redirect_error(asio::use_awaitable, ec));
                    if (n > 0) resp.append(buf, n);
                    if (ec) break;
                }
                co_return resp;
            };

            auto race = co_await (run() || timer.async_wait(asio::use_awaitable));
            boost::system::error_code close_ec;
            sock.set_option(asio::socket_base::linger(true, 0), close_ec);
            sock.close(close_ec);

            if (race.index() == 1) co_return "";
            co_return std::get<0>(std::move(race));
        }

    public:

        // Выполняет двухэтапную перезагрузку одного коммутатора TFortis через страницу /mngt/reboot.shtml:
        // Шаг 1: анонимный GET-запрос для получения параметров Digest-вызова (nonce, realm) из ответа 401
        // Шаг 2: подписанный POST-запрос с телом "reboot=Reboot" и проверкой статуса 200 OK / 302
        static asio::awaitable<bool> reboot_single(
                asio::any_io_executor exec, const std::string& host,
                const RebootProfile& rp, const std::string& user,
                const std::string& pass, std::chrono::milliseconds timeout)
        {
            const std::string uri = "/mngt/reboot.shtml";//TODO убрать. Вынести во внешний конфиг
            const std::string body = "reboot=Reboot";//TODO убрать. Вынести во внешний конфиг

            // 1. Первый запрос для получения WWW-Authenticate (401)//TODO убрать. Вынести во внешний конфиг
            std::string req1 = "GET " + uri + " HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n\r\n";
            std::string resp1 = co_await send_raw_http(exec, host, rp.port, req1, timeout);
            size_t pos = resp1.find("WWW-Authenticate:");
            if (pos == std::string::npos) pos = resp1.find("www-authenticate:");
            if (pos == std::string::npos) co_return false;

            // Внутри TFortisWebClient::reboot_single:
            std::string auth_hdr;
            if (rp.method == "http_digest") {
                std::string probe_req = "GET " + rp.reboot_uri + " HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n\r\n";
                std::string reply = co_await send_raw_http(exec, host, rp.port, probe_req, timeout);
                size_t idx = reply.find("WWW-Authenticate:");
                if (idx == std::string::npos) idx = reply.find("www-authenticate:");
                if (idx == std::string::npos) co_return false;
                size_t eol = reply.find("\r\n", idx);
                std::string hdr = reply.substr(idx, eol == std::string::npos ? std::string::npos : eol - idx);
                auth_hdr = build_digest_header(user, pass, rp.reboot_method, rp.reboot_uri, hdr, rp.default_realm);
            } else if (!rp.method.empty()) {
                co_return false;
            }
// 2. Отправляем итоговый запрос с auth_line и проверяем коды из rp.success_statuses

            size_t line_end = resp1.find("\r\n", pos);
            std::string www_auth = resp1.substr(pos, (line_end == std::string::npos) ? std::string::npos : (line_end - pos));


            // 2. Второй запрос POST с Digest-авторизацией и телом reboot=Reboot//TODO убрать. Вынести во внешний конфиг
            std::string req2 =
                    "POST " + uri + " HTTP/1.1\r\n"
                                    "Host: " + host + "\r\n"
                                                    "Authorization: " + auth_hdr + "\r\n"
                                                                                   "Content-Type: application/x-www-form-urlencoded\r\n"
                                                                                   "Content-Length: " + std::to_string(body.size()) + "\r\n"
                                                                                                                                      "Connection: close\r\n\r\n" + body;

            std::string resp2 = co_await send_raw_http(exec, host, rp.port, req2, timeout);
            // Проверяем HTTP-статус в стартовой строке ответа (200 OK или 302 Found/Redirect), исключая ложные совпадения в теле страницы//TODO убрать. Вынести во внешний конфиг
            co_return (resp2.find("HTTP/1.1 200") != std::string::npos ||
                       resp2.find("HTTP/1.1 302") != std::string::npos ||
                       resp2.find("HTTP/1.0 200") != std::string::npos ||
                       resp2.find("HTTP/1.0 302") != std::string::npos);
        }

        static asio::awaitable<bool> probe_device(
                asio::any_io_executor exec, const std::string& host,
                const RebootProfile& rp, std::chrono::milliseconds timeout) {
            if (rp.probe_uri.empty() || rp.probe_signature.empty()) co_return false;
            std::string req = "GET " + rp.probe_uri + " HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n\r\n";
            auto resp = co_await send_raw_http(exec, host, rp.port, req, timeout);
            co_return resp.find(rp.probe_signature) != std::string::npos;
        }
    };

} // namespace net_discovery


#endif //TEST_TELNET_SSH_SOLUTION_TFORTISWEBCLIENT_H
