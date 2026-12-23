//
// Created by Alexander on 20.11.2026.
//

#ifndef TEST_TELNET_SSH_SOLUTION_SSHWORKERPOOL_H
#define TEST_TELNET_SSH_SOLUTION_SSHWORKERPOOL_H

#pragma once
#include "DeviceWorkerTypes.h"
#include "ConfigLoader.h"

#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/experimental/channel.hpp>
#include <libssh2.h>
#include <memory>

namespace net_discovery {

    using asio::ip::tcp;
    using namespace asio::experimental::awaitable_operators;

    //Пул воркеров опроса узлов по SSH
    class SshWorkerPool : public IDeviceWorkerPool {
    private:
        // Ссылка на планировщик асинхронных событий (io_context), в потоке которого работают сокеты и таймеры сканера
        asio::any_io_executor executor_;
        TimeoutsConfig timeouts_;
        LimitsConfig limits_;

        std::string ssh_kex_methods_;
        std::string ssh_hostkey_methods_;

        // Асинхронный мост между libssh2 и Boost.Asio: приостанавливает текущую корутину до готовности TCP-сокета,
        // не блокируя поток выполнения (io_context) для остальных воркеров
        asio::awaitable<void> wait_socket(tcp::socket& socket, LIBSSH2_SESSION* session) {
            // Запрашиваем у libssh2 битовую маску направления, на котором затормозилась операция (чтение или запись)
            int dir = libssh2_session_block_directions(session);
            // Проверяем побитовым «И» (&), установлен ли флаг ожидания исходящего буфера (LIBSSH2_SESSION_BLOCK_OUTBOUND)
            if (dir & LIBSSH2_SESSION_BLOCK_OUTBOUND) {
                // Если буфер отправки заполнен — усыпляем корутину до момента, когда ОС разрешит запись в сокет
                co_await socket.async_wait(tcp::socket::wait_write, asio::use_awaitable);
            } else {
                // Иначе (ожидается входящий пакет от свитча) — усыпляем корутину до прихода байтов в сокет
                co_await socket.async_wait(tcp::socket::wait_read, asio::use_awaitable);
            }
        }



        // Вспомогательная корутина неблокирующего чтения всего вывода одного exec-канала
        asio::awaitable<std::pair<bool, std::string>> run_exec_channel(
                tcp::socket& socket,
                LIBSSH2_SESSION* session,
                const std::string& command,
                const std::optional<std::string>& warmup_cmd,
                std::chrono::milliseconds warmup_delay,
                std::string& out_error,
                const std::vector<std::string>& error_markers,
                std::shared_ptr<std::string> stage,
                std::string& pager_off_command,
                std::string& pager_prompt,
                const std::vector<std::string>& cli_prompts)
        {
            // Неблокирующее открытие логического канала внутри SSH-сессии для выполнения команды.
            // Если ответ от коммутатора ещё не пришёл (EAGAIN), корутина засыпает до появления данных в сокете, не блокируя поток
            //Указатель на какнал
            LIBSSH2_CHANNEL* channel = nullptr;

            // Открываем в неблокирующем режиме логический сессионный канал поверх установленного SSH-соединения
            while ((channel = libssh2_channel_open_session(session)) == nullptr) {
                // Если свитч ещё не прислал подтверждение открытия канала (EAGAIN), ждём готовности сокета; иначе — фатальная ошибка
                if (libssh2_session_last_errno(session) == LIBSSH2_ERROR_EAGAIN) {
                    co_await wait_socket(socket, session);
                } else {
                    out_error = "Failed to open SSH exec channel";
                    co_return std::make_pair(false, std::string{});
                }
            }

            // Гарантированное закрытие канала при выходе
            // Автоматический «охранник» ресурса (RAII): при любом выходе из корутины (успех, ошибка или отмена по таймауту)
            // гарантированно вызовет переданную функцию-очиститель и освободит память C-структуры канала libssh2
            std::unique_ptr<LIBSSH2_CHANNEL, decltype(&libssh2_channel_free)> channel_guard(channel, libssh2_channel_free);


            // 1. Запрашиваем PTY
            // 1. Запрашиваем выделение виртуального терминала (PTY) типа "vt100" для корректной работы CLI свитча
            int rc = 0;
            while ((rc = libssh2_channel_request_pty(channel, "vt100")) == LIBSSH2_ERROR_EAGAIN) {
                co_await wait_socket(socket, session);
            }
            if (rc != 0) {
                out_error = "Failed to request PTY";
                co_return std::make_pair(false, std::string{});
            }

            // 2. Запускаем интерактивную командную оболочку (shell) внутри канала и привязываем её к выделенному PTY
            while ((rc = libssh2_channel_shell(channel)) == LIBSSH2_ERROR_EAGAIN) {
                co_await wait_socket(socket, session);
            }
            if (rc != 0) {
                out_error = "Failed to start shell";
                co_return std::make_pair(false, std::string{});
            }

            // Вспомогательная лямбда: отправка одной строки в канал
            // Вспомогательная лямбда: гарантированная неблокирующая отправка строки с переводом каретки в SSH-канал
            auto send_line = [&](const std::string& line) -> asio::awaitable<bool> {
                std::string payload = line + "\r\n";
                // Счётчик уже переданных байтов (за один вызов libssh2 может отправить только часть буфера)
                size_t sent = 0;
                while (sent < payload.size()) {
                    // Пытаемся записать оставшийся фрагмент строки (начиная со смещения sent);
                    // w > 0 — число реально отправленных байтов, < 0 — код статуса/ошибки
                    ssize_t w = libssh2_channel_write(channel, payload.data() + sent, payload.size() - sent);
                    if (w > 0) {
                        sent += static_cast<size_t>(w);
                    } else if (w == LIBSSH2_ERROR_EAGAIN) {
                        // Буфер отправки временно заполнен — уступаем поток до готовности сокета на запись
                        co_await wait_socket(socket, session);
                    } else {
                        // Фатальная ошибка записи в канал (разрыв соединения)
                        co_return false;
                    }
                }
                co_return true;
            };

            // Вспомогательная лямбда: чтение вывода до появления приглашения CLI ('#' или '>')
            // Вспомогательная лямбда: неблокирующее чтение вывода одной команды (чанка) до появления приглашения CLI
            /*auto read_until_prompt = [&]() -> asio::awaitable<std::pair<bool, std::string>> {
                // Накопитель вывода текущей команды
                std::string chunk_out;
                // Временный буфер на 4 КБ для очередной порции расшифрованных данных из канала
                char buf[4096];
                for (;;) {
                    // Читаем очередную порцию данных из SSH-канала
                    ssize_t bytes = libssh2_channel_read(channel, buf, sizeof(buf));
                    if (bytes > 0) {
                        // Дописываем прочитанные байты в накопитель текущей команды
                        chunk_out.append(buf, static_cast<size_t>(bytes));

                        if (pager_off_command.empty() && !pager_prompt.empty()) {
                            size_t more_pos = chunk_out.find(pager_prompt);
                            if (more_pos != std::string::npos) {
                                chunk_out.erase(more_pos, pager_prompt.size());
                                co_await send_line(" ");
                                continue;
                            }
                        }

                        // Проверяем последние 32 байта (хвост) на наличие символа приглашения '#' или '>'
                        size_t tail_start = (chunk_out.size() > 32) ? (chunk_out.size() - 32) : 0;//TODO убрать. Вынести во внешний конфиг. Надо подумать, может как-то изящнее сделать
                        if (chunk_out.find('#', tail_start) != std::string::npos ||//TODO убрать. Вынести во внешний конфиг. Надо подумать, может как-то изящнее сделать
                            chunk_out.find('>', tail_start) != std::string::npos) {//TODO убрать. Вынести во внешний конфиг. Надо подумать, может как-то изящнее сделать
                            co_return std::make_pair(true, std::move(chunk_out));
                        }
                    } else if (bytes == LIBSSH2_ERROR_EAGAIN) {
                        // Новых данных в канале пока нет — засыпаем до появления байтов в TCP-сокете
                        co_await wait_socket(socket, session);
                    } else if (bytes == 0) {
                        // Удалённый узел закрыл SSH-канал (EOF) — возвращаем всё, что успели прочитать
                        co_return std::make_pair(true, std::move(chunk_out));
                    } else {
                        // Ошибка чтения из канала (разрыв связи или сбой дешифрования)
                        co_return std::make_pair(false, std::move(chunk_out));
                    }
                }
            };*/

// Вспомогательная лямбда: дренирует невычитанные байты из канала перед новой командой
            auto flush_rx = [&]() {
                char sink[1024];
                while (libssh2_channel_read(channel, sink, sizeof(sink)) > 0) {}
            };

// Чтение ответа конкретной команды (expected_cmd — сама отправленная команда для защиты от старого промпта)
            auto read_reply = [&](const std::string& cmd_echo) -> asio::awaitable<std::pair<bool, std::string>> {
                std::string acc;
                char rx[4096];
                for (;;) {
                    ssize_t r = libssh2_channel_read(channel, rx, sizeof(rx));
                    if (r > 0) {
                        acc.append(rx, static_cast<size_t>(r));
                        if (pager_off_command.empty() && !pager_prompt.empty()) {
                            size_t mp = acc.find(pager_prompt);
                            if (mp != std::string::npos) {
                                acc.erase(mp, pager_prompt.size());
                                co_await send_line(" ");
                                continue;
                            }
                        }
                        size_t nl_pos = cmd_echo.empty() ? 0 : acc.find('\n');
                        if (nl_pos != std::string::npos) {
                            size_t from = std::max(nl_pos, acc.size() > 24 ? acc.size() - 24 : 0);
                            bool found_prompt = false;
                            if (!cli_prompts.empty()) {
                                for (const auto& pr : cli_prompts) {
                                    if (!pr.empty() && acc.find(pr, from) != std::string::npos) {
                                        found_prompt = true; break;
                                    }
                                }
                            } else {
                                found_prompt = (acc.find('#', from) != std::string::npos || acc.find('>', from) != std::string::npos);
                            }
                            if (found_prompt) co_return std::make_pair(true, std::move(acc));
                        }
                    } else if (r == LIBSSH2_ERROR_EAGAIN) {
                        co_await wait_socket(socket, session);
                    } else {
                        co_return std::make_pair(r == 0, std::move(acc));
                    }
                }
            };

            // 3. Вычитываем стартовый баннер и первое приглашение свитча
            // 3. Вычитываем приветственный баннер коммутатора до появления первого приглашения CLI ('#' или '>')
            //Это обязательно нужно сделать до отправки первой команды, иначе текст баннера (модель, версия прошивки, предупреждения о доступе) смешается с выводом полезной команды
            *stage = "read_banner";//TODO убрать. Вынести во внешний конфиг
            auto [banner_ok, banner] = co_await read_reply("");
            if (!banner_ok) {
                out_error = "Failed reading initial CLI prompt";
                co_return std::make_pair(false, std::string{});
            }

            // 4. Опциональный прогрев ARP: отправляем ping на свободный IP-маяк, ждём завершения и выдерживаем паузу синхронизации FDB
            if (warmup_cmd.has_value() && !warmup_cmd->empty() && warmup_delay.count() > 0) {
                *stage = "warmup: " + *warmup_cmd;//TODO убрать. Вынести во внешний конфиг

                //Отправляем прогрев и читаем
                flush_rx();
                co_await send_line(*warmup_cmd);
                co_await read_reply(*warmup_cmd);

                //Ожидаем выполнения прогрева
                asio::steady_timer w_timer(executor_);
                w_timer.expires_after(warmup_delay);
                boost::system::error_code w_ec;
                co_await w_timer.async_wait(asio::redirect_error(asio::use_awaitable, w_ec));

                asio::steady_timer settle_cmd(executor_);
                settle_cmd.expires_after(std::chrono::milliseconds(80));
                boost::system::error_code sc_ec;
                co_await settle_cmd.async_wait(asio::redirect_error(asio::use_awaitable, sc_ec));
                flush_rx();
                co_await send_line("");
                co_await read_reply("");
            }

            // 5. Разбиваем command по ';' и выполняем каждую команду по очереди
            //Полный вывод
            std::string full_output;
            size_t start = 0;

            //Пока команды не все прочитаны
            bool ok_any = false;
            std::string last_err;
            for (size_t p = 0; p <= command.size(); ) {
                size_t q = command.find(';', p);
                std::string item = (q == std::string::npos) ? command.substr(p) : command.substr(p, q - p);
                auto a = item.find_first_not_of(" \t\r\n");
                if (a != std::string::npos) {
                    item = item.substr(a, item.find_last_not_of(" \t\r\n") - a + 1);
                    *stage = "cmd: " + item;//TODO убрать. Вынести во внешний конфиг
                    asio::steady_timer settle_cmd(executor_);
                    settle_cmd.expires_after(std::chrono::milliseconds(80));
                    boost::system::error_code sc_ec;
                    co_await settle_cmd.async_wait(asio::redirect_error(asio::use_awaitable, sc_ec));
                    flush_rx();
                    if (!co_await send_line(item)) { out_error = "Send fail: " + item; co_return std::make_pair(false, full_output); }
                    auto [ok, out] = co_await read_reply(item);
                    bool bad = !ok;
                    for (const auto& m : error_markers)
                        if (!m.empty() && out.find(m) != std::string::npos) { bad = true; last_err = "Rejected: " + item; }
                    if (!bad) { ok_any = true; full_output += out + "\n"; }
                }
                if (q == std::string::npos) break;
                p = q + 1;
            }
            if (!ok_any) { out_error = last_err; co_return std::make_pair(false, full_output); }
            co_return std::make_pair(true, std::move(full_output));
        }

        // Основная логика одной SSH-транзакции (без внешнего таймера)
        // Полный сценарий работы с одним коммутатором в рамках одной SSH-сессии:
        // TCP-подключение -> крипто-handshake -> авторизация -> [опционально: ping прогрева + пауза] -> выполнение целевой команды.
        // Внешний таймаут накладывается уровнем выше в execute_single_ssh
        asio::awaitable<DeviceResult> execute_ssh_core(DeviceTask task, std::shared_ptr<tcp::socket> socket_ptr, std::shared_ptr<std::string> stage) {

            //Подготовить промежуточный результат
            DeviceResult result;
            result.ip = task.ip;
            result.port = task.port;

            //Получить ссылку на сокет
            tcp::socket& socket = *socket_ptr;
            //Указатель на объект SSH-сессии
            LIBSSH2_SESSION* session = nullptr;

            try {






                    // 0. Установка TCP-соединения и инициализация неблокирующей SSH-сессии (с RAII-очисткой)
                    // Неблокирующее для потока ОС разрешение адреса и установка TCP-соединения с коммутатором:
                    // текущая корутина приостанавливается на co_await до завершения рукопожатия TCP, уступая CPU другим воркерам
                    *stage = "tcp_connect";//TODO убрать. Вынести во внешний конфиг

                    // Формируем целевую точку (IP + порт) и асинхронно устанавливаем TCP-соединение
                    //Текущая корутина приостанавливается на co_await до завершения рукопожатия TCP, уступая CPU другим воркерам
                    tcp::endpoint ep(asio::ip::make_address(task.ip), task.port);
                    boost::system::error_code conn_ec;
                    for (int try_idx = 0; try_idx < 2; ++try_idx)
                    {
                        co_await socket.async_connect(ep, asio::redirect_error(asio::use_awaitable, conn_ec));
                        if (!conn_ec) break;
                        socket.close(conn_ec);
                        if (try_idx == 0)
                        {
                            asio::steady_timer retry_t(executor_);
                            retry_t.expires_after(std::chrono::milliseconds(timeouts_.ssh_connect_retry_ms));
                            boost::system::error_code tec;
                            co_await retry_t.async_wait(asio::redirect_error(asio::use_awaitable, tec));
                        }
                    }
                    if (conn_ec)
                    {
                        result.error_message = "SSH connect failed: " + conn_ec.message();
                        co_return result;
                    }

                    // Создаём объект SSH-сессии и переводим её в неблокирующий режим (0):
                    // вместо заморозки потока при ожидании сети функции будут возвращать EAGAIN для передачи управления корутине
                    // Создаём C-структуру сессии libssh2 и переводим её в неблокирующий режим (0) для работы с корутинами
                    session = libssh2_session_init();

                    // Защита от сбоя выделения памяти (OOM) или ошибки инициализации крипто-бэкенда libssh2
                    if (!session)
                    {
                        result.error_message = "Failed to init libssh2 session";
                        co_return result;
                    }

                    // Переводим SSH-сессию в неблокирующий режим (0), чтобы функции libssh2 не замораживали поток, а возвращали EAGAIN
                    libssh2_session_set_blocking(session, 0);

                    // Автоматическая очистка крипто-сессии при любом выходе (включая отмену по таймауту)
                    // RAII-охранник: при любом выходе из функции отправит пакет DISCONNECT и освободит память сессии
                    // RAII-охранник: хранит указатель LIBSSH2_SESSION* и при любом выходе из корутины вызывает кастомный удалитель
                    auto session_guard = std::unique_ptr<LIBSSH2_SESSION, void (*)(LIBSSH2_SESSION *)>(
                            session, [](LIBSSH2_SESSION *s)
                            {
                                if (s)
                                {
                                    // Посылаем удалённому коммутатору протокольный пакет SSH_MSG_DISCONNECT с кодом штатного завершения
                                    libssh2_session_disconnect(s, "Normal Shutdown");
                                    // Освобождаем оперативную память и крипто-буферы C-структуры сессии libssh2
                                    libssh2_session_free(s);
                                }
                            });


                    // 1. Криптографический Handshake
                    int rc = 0;
                    *stage = "handshake";//TODO убрать. Вынести во внешний конфиг

                    //Поддержка legacy-алгоритмов
                    libssh2_session_method_pref(session, LIBSSH2_METHOD_KEX, ssh_kex_methods_.c_str());
                    libssh2_session_method_pref(session, LIBSSH2_METHOD_HOSTKEY, ssh_hostkey_methods_.c_str());

                    // Обмен криптографическими ключами и согласование шифров; при EAGAIN уступаем поток до готовности сокета
                    // Пошаговый крипто-handshake (конечный автомат libssh2): при EAGAIN уступаем поток до готовности сокета,
                    // цикл крутится до полного согласования шифров (rc == 0) или фатальной ошибки (rc < 0)
                    while ((rc = libssh2_session_handshake(session, socket.native_handle())) == LIBSSH2_ERROR_EAGAIN)
                    {
                        co_await wait_socket(socket, session);
                    }
                    if (rc != 0)
                    {
                        char *err_text = nullptr;
                        int err_len = 0;
                        libssh2_session_last_error(session, &err_text, &err_len, 0);
                        result.error_message = "SSH handshake failed (rc=" + std::to_string(rc) +
                                               (err_text ? std::string(", ") + std::string(err_text, err_len) : "") +
                                               ")";
                        co_return result;
                    }



                // 2. Авторизация по логину и паролю
                *stage = "auth";//TODO убрать. Вынести во внешний конфиг
                // Проходим аутентификацию по логину и паролю; при EAGAIN ждём сетевого события
                // Неблокирующая авторизация по логину и паролю (аналогичный конечный автомат libssh2):
                // при EAGAIN ждём ответа от свитча; цикл завершится при успешном входе (rc == 0) или отказе/ошибке (rc < 0)
                while ((rc = libssh2_userauth_password(session, task.username.c_str(), task.password.c_str())) == LIBSSH2_ERROR_EAGAIN) {
                    co_await wait_socket(socket, session);
                }
                if (rc != 0) {
                    char* err_text = nullptr;
                    int err_len = 0;
                    libssh2_session_last_error(session, &err_text, &err_len, 0);
                    result.error_message = "SSH authentication failed (rc=" + std::to_string(rc) +
                                           (err_text ? std::string(", ") + std::string(err_text, err_len) : "") + ")";
                    co_return result;
                }

                // 3. Выполнение прогрева и основной команды в одном канале
                *stage = "open_channel";//TODO убрать. Вынести во внешний конфиг
                std::string err_msg;
                // Открываем интерактивный shell-канал внутри SSH-сессии, выполняем прогрев (если задан) и основную команду
                auto [exec_ok, output] = co_await run_exec_channel(
                        socket, session, task.command, task.warmup_command, task.warmup_delay, err_msg, task.error_markers, stage,
                task.pager_off_command, task.pager_prompt, task.prompts);
                if (!exec_ok) {
                    result.error_message = err_msg;
                    co_return result;
                }

                result.success = true;
                result.raw_output = std::move(output);
            }
            catch (const std::exception& e) {
                result.error_message = std::string("SSH exception: ") + e.what();
            }

            co_return result;
        }

        // Обёртка с жёстким общим таймаутом на всю сессию (гонка ||)
        // Обёртка-предохранитель с жёстким общим таймаутом на всю SSH-сессию (гонка execute_ssh_core || timer).
        // Если свитч завис на любом этапе, таймер принудительно закрывает сокет извне, сворачивает корутину и освобождает воркер
        asio::awaitable<DeviceResult> execute_single_ssh(DeviceTask task, std::chrono::milliseconds timeout_ms) {

            // Храним текущую стадию и сокет в shared_ptr, чтобы безопасно закрыть сокет и прочитать этап при срабатывании таймаута
            auto stage = std::make_shared<std::string>("init");//TODO убрать. Вынести во внешний конфиг
            auto socket_ptr = std::make_shared<tcp::socket>(executor_);

            // Запускаем общий таймер-предохранитель на всю SSH-сессию
            asio::steady_timer timeout_timer(executor_);
            timeout_timer.expires_after(timeout_ms);

            // Гонка: ждём, что завершится раньше — полезная работа SSH (индекс 0) или истечение общего лимита времени (индекс 1)
            auto race = co_await (
                    execute_ssh_core(task, socket_ptr, stage) ||
                    timeout_timer.async_wait(asio::use_awaitable)
            );

            // Таймер сработал первым: принудительно закрываем сокет для пробуждения зависшей корутины и возвращаем этап сбоя
            if (race.index() == 1) {
                // Таймер сработал первым — принудительно закрываем сокет, чтобы разбудить и свернуть корутину
                boost::system::error_code ec;
                //Закрыть сокет
                socket_ptr->set_option(asio::socket_base::linger(true, 0), ec);
                socket_ptr->close(ec);

                //Прописать результат сбоя
                DeviceResult timeout_res;
                timeout_res.ip = task.ip;
                timeout_res.port = task.port;
                timeout_res.success = false;
                timeout_res.error_message = "SSH timed out at stage: " + *stage;

                co_return timeout_res;
            }

            // Работа уложилась в срок: штатно закрываем TCP-соединение и извлекаем готовый результат из variant (индекс 0)
            boost::system::error_code ec;
            socket_ptr->set_option(asio::socket_base::linger(true, 0), ec);
            //socket_ptr->shutdown(tcp::socket::shutdown_both, ec);
            socket_ptr->close(ec);

            co_return std::get<0>(std::move(race));
        }

    public:

        //Инициализирует библиотеку libssh
        SshWorkerPool(asio::any_io_executor exec, TimeoutsConfig timeouts, LimitsConfig limits, std::string ssh_kex_methods, std::string ssh_hostkey_methods)
                : executor_(exec), timeouts_(timeouts), limits_(limits), ssh_kex_methods_{std::move(ssh_kex_methods)}, ssh_hostkey_methods_{std::move(ssh_hostkey_methods)} {
            libssh2_init(0);
        }

        ~SshWorkerPool() override {
            libssh2_exit();
        }

        // Диспетчер параллельного опроса: помещает все задачи в закрытый канал Asio, запускает пул из
        // max_concurrent_workers корутин-воркеров для одновременного опроса устройств и ждёт завершения всей группы
        asio::awaitable<std::vector<DeviceResult>> execute_parallel_commands(
                const std::vector<DeviceTask>& tasks,
                std::chrono::milliseconds timeout_ms) override
        {
            //Контейнер унифицированных результатов опроса устройств
            std::vector<DeviceResult> total_results;

            //Если задачи отсутствуют - завершить функцию
            if (tasks.empty()) {
                co_return total_results;
            }

            //Зарезервировать размер контейнера
            total_results.reserve(tasks.size());
            //Вычислить количество воркеров
            //size_t effective_workers = std::min(max_concurrent_workers, tasks.size());

            size_t effective_workers = std::min<size_t>(limits_.ssh_max_workers, tasks.size());

            // Потокобезопасная асинхронная очередь (канал Asio) с буфером на tasks.size() элементов для распределения задач между корутинами-воркерами
            asio::experimental::channel<void(boost::system::error_code, DeviceTask)> task_channel(executor_, tasks.size());

            //Для каждой задачи
            for (const auto& task : tasks) {
                // Мгновенно (неблокирующе) помещаем задачу в буфер канала; место гарантировано, так как ёмкость канала равна tasks.size()
                task_channel.try_send(boost::system::error_code{}, task);
            }

            // Сигнализируем воркерам, что новых задач больше не поступит; после вычитки всех задач из буфера async_receive вернёт channel_closed
            task_channel.close();

            // Корутинная лямбда, описывающая цикл работы одного воркера: извлекает задачу из канала, опрашивает устройство по SSH и сохраняет результат
            auto worker = [&](std::vector<DeviceResult>& shared_results) -> asio::awaitable<void> {
                try {
                    for (;;) {
                        boost::system::error_code ec;
                        // Асинхронно извлекаем следующую задачу из канала; если канал опустел и закрыт, ошибка запишется в ec без выброса исключения
                        DeviceTask task = co_await task_channel.async_receive(asio::redirect_error(asio::use_awaitable, ec));

                        // Штатный выход из цикла: все задачи из буфера разобраны, а сам канал закрыт
                        if (ec == asio::experimental::channel_errc::channel_closed) {
                            break;
                        }

                        // Запускаем корутину опроса одного устройства по SSH (перемещаем задачу без копирования) и ждём её завершения
                        DeviceResult res = co_await execute_single_ssh(std::move(task), timeout_ms);
                        //Добавить результат в контейнер результатов
                        shared_results.push_back(std::move(res));
                    }
                } catch (...) {}
                co_return;
            };

            // Счётчик активных воркеров; shared_ptr продлевает его жизнь до завершения последнего воркера, даже если родительская корутина отменится раньше
            auto remaining_workers = std::make_shared<size_t>(effective_workers);
            // Таймер-барьер ожидания; shared_ptr защищает от обращения к уничтоженному таймеру (use-after-free) при внешней отмене корутины
            auto wait_timer = std::make_shared<asio::steady_timer>(executor_);
            //Инициализируем таймер бесконечностью
            wait_timer->expires_at(std::chrono::steady_clock::time_point::max());

            //Пока все воркеры не запущены
            for (size_t i = 0; i < effective_workers; ++i) {
                // Запускаем detached-корутину для одного воркера в планировщике executor_
                asio::co_spawn(executor_, [this, &worker, &total_results, remaining_workers, wait_timer]() -> asio::awaitable<void> {
                    co_await worker(total_results);
                    // Уменьшаем счётчик активных воркеров; если это был последний воркер, отменяем бесконечный таймер, чтобы разбудить execute_parallel_commands
                    if (--(*remaining_workers) == 0) {
                        //Отменить таймер
                        wait_timer->cancel();
                    }
                    co_return;
                }, asio::detached);
            }

            if (*remaining_workers > 0) {
                boost::system::error_code ec;
                //Заснуть, пока последний воркер не отменил таймер
                co_await wait_timer->async_wait(asio::redirect_error(asio::use_awaitable, ec));
            }

            co_return total_results;
        }
    };

} // namespace net_discovery

#endif //TEST_TELNET_SSH_SOLUTION_SSHWORKERPOOL_H
