//
// Created by Alexander on 20.11.2026.
//

#ifndef TEST_TELNET_SSH_SOLUTION_ORCHESTRATOR_H
#define TEST_TELNET_SSH_SOLUTION_ORCHESTRATOR_H

#include "DeviceWorkerTypes.h"
#include "ConfigLoader.h"
#include "TFortisWebClient.h"

#include <boost/asio.hpp>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <algorithm>

namespace net_discovery {

    namespace asio = boost::asio;

// ============================================================================
// 1. Вспомогательные структуры данных для конвейера разведки
// ============================================================================

    // Целевая IPv4-подсеть для сканирования и обхода в очереди BFS (адрес сети, маска и источник обнаружения)
    struct SubnetTarget {
        uint32_t net_ip = 0;       // Адрес сети в host byte order (например, 0x0A0A0A00 для 10.10.10.0)
        uint32_t mask = 0;         // Маска сети в host byte order (например, 0xFFFFFF00 для /24)
        std::string source_info;   // Откуда узнали о подсети ("LocalAdapter", "Gateway: 10.10.1.1")
    };

    // Живой сетевой узел (кандидат в коммутаторы/маршрутизаторы), найденный сканером в подсети
    struct DiscoveredHost {
        std::string ip;
        std::vector<uint16_t> open_ports;// Например: {22}, {23} или {22, 23}
    };

    // Результат сканирования подсети (исходная подсеть, список живых хостов с открытыми портами и свободный IP-маяк)
    struct SubnetScanResult {
        SubnetTarget subnet;
        std::vector<DiscoveredHost> alive_hosts;
        std::optional<std::string> free_beacon_ip; // Первый свободный IP-адрес в подсети (маяк для провокации ARP); std::nullopt, если все адреса заняты
    };



    // Результат разбора конфигурации одного устройства (выход парсера в Фазе 1)
    struct ParsedDeviceConfig {
        std::string ip;
        uint64_t base_mac{};
        std::string vendor_profile;          //// "cisco_ios", "huawei_vrp", "eltex", ...
        bool use_ssh = true;                 // Каким протоколом устройство ответило в Фазе 1
        uint16_t access_port{};           // Порт управления (22, 23, 2222...)
        bool is_l3_router = false;           // Маркер L3-границы (2+ подсети / routing / routed-порты)
        std::vector<SubnetTarget> connected_subnets;// Новые локальные подсети (Connected / SVI)
        std::vector<std::string> next_hop_ips;// Шлюзы из таблицы маршрутизации (для перехода за L3) //TODO next_hop_ips не используется
        CredentialProfile matched_profile;
    };

    // Запись FDB (выход парсера в Фазе 2)
    struct ParsedFdbEntry {
        uint16_t vlan_tag = 0;
        std::string port_name;
        uint64_t mac = 0;
    };

    //TODO пока значения структуры не используются
    // Итоговая валидная запись для накопительной таблицы ConcentratorsFdbTable (с меткой времени)
    struct CollectedFdbRecord {
        uint32_t domain_net_ip = 0;
        uint32_t domain_mask = 0;
        std::string local_switch_ip;
        uint64_t local_base_mac = 0;
        std::string port_name;
        uint16_t vlan_tag = 0;
        uint64_t neighbor_mac = 0;
        int64_t last_seen_unix = 0;
    };

// ============================================================================
// 2. Интерфейсы внешних зависимостей (Сканер и Парсер вендоров)
// ============================================================================

    // Абстрактный интерфейс сканера подсетей: изолирует Orchestrator от конкретной сетевой реализации
    // (позволяет подменять реальный TcpScanner на тестовые заглушки или гибридные сканеры)
    class ISubnetScanner {
    public:
        virtual ~ISubnetScanner() = default;
        virtual asio::awaitable<SubnetScanResult> scan_subnet(
                const SubnetTarget& subnet,
                const std::vector<uint16_t>& target_ports) = 0;
    };

    // Абстрактный интерфейс парсера ответов CLI и генератора вендор-зависимых команд:
    // изолирует Orchestrator от синтаксиса конкретных производителей (Eltex, TFortis, SNR, UserGate)
    class IDeviceOutputParser {
    public:
        virtual ~IDeviceOutputParser() = default;

        // Разбор конфигурации и интерфейсов (Фаза 1)
        virtual std::optional<ParsedDeviceConfig> parse_config_output(
                const std::string& ip,
                const std::string& raw_output) = 0;

        // Генерация вендор-зависимых команд для Фазы 2 (пинг маяка + чтение FDB)
        //Сгенерировать команду на пинг
        virtual std::string build_ping_command(const std::string& vendor, const std::string& target_ip) const = 0;
        //Сгенерировать команду на получение таблицы FDB
        virtual std::string build_fdb_command(const std::string& vendor) const = 0;

        // Разбор MAC-таблицы (Фаза 2)
        virtual std::vector<ParsedFdbEntry> parse_fdb_output(
                const std::string& vendor,
                const std::string& raw_output) = 0;
    };

// ============================================================================
// 3. Главный класс Оркестратора  (Асинхронный конвейер BFS-разведки)
// ============================================================================

    class Orchestrator {
    private:
        //Экзекутор
        asio::any_io_executor executor_;
        //Сканер сети
        std::shared_ptr<ISubnetScanner> scanner_;
        //Пул воркеров опроса по SSH
        std::shared_ptr<IDeviceWorkerPool> ssh_pool_;
        //Пул воркеров опроса по Telnet
        std::shared_ptr<IDeviceWorkerPool> telnet_pool_;
        //Парсер  ответов CLI и генератора вендор-зависимых команд
        std::shared_ptr<IDeviceOutputParser> parser_;
        //Профиль учётных данных
        //std::vector<CredentialProfile> cred_profiles_;

        static constexpr std::string_view kProtoSsh = "ssh";
        static constexpr std::string_view kProtoTelnet = "telnet";

        ExternalAppConfig app_cfg_;

        std::vector<uint16_t> scan_ports_;

        bool single_subnet_only_ = true;

        // Защита от повторного сканирования и зацикливания (ключ = (uint64_t(net_ip) << 32) | mask)
        //Посещённые сети
        std::unordered_set<uint64_t> visited_subnets_;
        //Обработанные адреса
        std::unordered_set<std::string> visited_ips_;

        // Кэш разведанных устройств по IP
        std::unordered_map<std::string, ParsedDeviceConfig> discovered_devices_;
        // Белый список собственных MAC-адресов всех найденных концентраторов
        std::unordered_set<uint64_t> concentrator_white_macs_;
        // Итоговая валидная запись для накопительной таблицы ConcentratorsFdbTable (с меткой времени)
        std::vector<CollectedFdbRecord> collected_fdb_records_;

        // Упаковывает 32-битный адрес сети и 32-битную маску в единый 64-битный ключ (старшие 32 бита — сеть, младшие — маска)
        // для мгновенного поиска уже посещённых подсетей в std::unordered_set
        static uint64_t make_subnet_key(const SubnetTarget& s) noexcept {
            return (static_cast<uint64_t>(s.net_ip) << 32) | static_cast<uint64_t>(s.mask);
        }



        // Разделение найденных хостов на задачи для SSH (приоритет) и Telnet
        // Распределяет найденные живые хосты между пулами SSH (приоритет) и Telnet,
        // отсекая уже опрошенные IP (visited_ips_) и подставляя учётные данные для подключения

        asio::awaitable<std::pair<std::vector<std::string>, uint32_t>> recover_fragile_devices(
                const std::vector<DiscoveredHost>& alive_hosts, std::unordered_map<std::string, std::string>& hinted_vendors, const std::unordered_set<std::string>& responded_login_ips)
        {
            std::vector<std::string> rebooted;
            uint32_t max_wait = 0;
            for (const auto& h : alive_hosts) {

                if (responded_login_ips.contains(h.ip)) continue;

                if (discovered_devices_.count(h.ip) || rebooted.size() >= app_cfg_.limits.max_fragile_reboots) continue;



                for (const auto& v : app_cfg_.vendors) {
                    if (!v.fragile_cli || v.reboot_profile_id.empty()) continue;
                    for (const auto& rp : app_cfg_.reboot_profiles) {
                        if (rp.id != v.reboot_profile_id) continue;

                        // В Orchestrator.h: запоминаем модель при пробе и используем при повторном опросе

                        if (co_await TFortisWebClient::probe_device(executor_, h.ip, rp, std::chrono::milliseconds(app_cfg_.timeouts.web_reboot_http_ms))) {
                            hinted_vendors[h.ip] = v.id;
                            // далее вызов reboot_single(..., rp, c.username, c.password, ...)
                        }

                        for (const auto& c : app_cfg_.credentials) {
                            bool ok = false;
                            for (int try_n = 0; try_n < 2 && !ok; ++try_n) {

                                    ok = co_await TFortisWebClient::reboot_single(
                                            executor_, h.ip, rp, c.username, c.password,
                                            std::chrono::milliseconds(app_cfg_.timeouts.web_reboot_http_ms));

                                if (!ok && try_n == 0) {
                                    asio::steady_timer t(executor_);
                                    t.expires_after(std::chrono::milliseconds(app_cfg_.timeouts.web_reboot_retry_ms));
                                    boost::system::error_code ec;
                                    co_await t.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                                }
                            }
                            if (ok) {
                                rebooted.push_back(h.ip);
                                max_wait = std::max(max_wait, rp.boot_wait_sec);
                                break;
                            }
                        }
                        if (!rebooted.empty() && rebooted.back() == h.ip) break;
                    }
                    if (!rebooted.empty() && rebooted.back() == h.ip) break;
                }
            }
            co_return std::make_pair(std::move(rebooted), max_wait);
        }




    public:
        Orchestrator(
                asio::any_io_executor exec,
                std::shared_ptr<ISubnetScanner> scanner,
                std::shared_ptr<IDeviceWorkerPool> ssh_pool,
                std::shared_ptr<IDeviceWorkerPool> telnet_pool,
                std::shared_ptr<IDeviceOutputParser> parser,
                ExternalAppConfig app_cfg
                )
                : executor_(exec)
                , scanner_(std::move(scanner))
                , ssh_pool_(std::move(ssh_pool))
                , telnet_pool_(std::move(telnet_pool))
                , parser_(std::move(parser))
                , app_cfg_(std::move(app_cfg))
                , scan_ports_(app_cfg_.get_all_ports()){}


        //Получить итоговую валидную запись для накопительной таблицы ConcentratorsFdbTable (с меткой времени)
        const std::vector<CollectedFdbRecord>& get_collected_fdb() const noexcept {
            return collected_fdb_records_;
        }

        //Получить кэш разведанных устройств по IP
        const std::unordered_map<std::string, ParsedDeviceConfig>& get_discovered_devices() const noexcept {
            return discovered_devices_;
        }

        //Запуск полного цикла разведки сети (Фаза 1: BFS по L2-доменам -> Фаза 2: Сбор FDB)
        asio::awaitable<void> run_discovery(const std::vector<SubnetTarget>& initial_subnets) {

            // ====================================================================
            // ФАЗА 1: Поиск в ширину (BFS) по подсетям и определение L3-границ
            // ====================================================================

            // Этап 1.1: Инициализация очереди обхода подсетей (BFS) и списка замкнутых L2-доменов

            // Очередь (FIFO) подсетей, ожидающих сканирования в рамках алгоритма поиска в ширину (BFS);
            // пополняется по мере обнаружения новых локальных подсетей на L3-маршрутизаторах
            std::deque<SubnetTarget> subnet_queue;

            //Если в контейнере посещённых сетей нет сети из первоначального списка - добавляем её в очередь подсетей
            for (const auto& s : initial_subnets) {
                if (visited_subnets_.insert(make_subnet_key(s)).second) {
                    subnet_queue.push_back(s);
                }
            }

            // Список замкнутых L2-доменов для последующего прогрева и снятия FDB
            // Сформированный L2-домен с зафиксированными границами: содержит саму подсеть, свободный IP-маяк
            // для провокации ARP и полный список всех обнаруженных в этом сегменте коммутаторов для Фазы 2
            struct L2DomainBatch {
                SubnetTarget subnet;
                std::optional<std::string> beacon_ip;
                std::vector<std::string> switch_ips;
            };
            // Список замкнутых L2-доменов для последующего прогрева и снятия FDB
            std::vector<L2DomainBatch> ready_domains;

            auto fill_vendor_prompts = [&](const std::string& vendor_id, DeviceTask& t) {
                for (const auto& vp : app_cfg_.vendors) {
                    if (vp.id == vendor_id) {
                        t.pager_off_command = vp.pager_off_command;
                        t.pager_prompt = vp.pager_prompt;
                        t.prompt_user = vp.prompt_user_for_telnet;
                        t.prompt_password = vp.prompt_password_for_telnet;
                        t.error_auth = vp.error_auth_for_telnet;
                        t.prompts = vp.prompts;
                        t.exit_command = vp.exit_command;
                        break;
                    }
                }
            };

            auto try_reboot_host = [&](const std::string& ip, const std::string& rb_id,
                                       const std::string& user, const std::string& pass) -> asio::awaitable<uint32_t> {
                for (const auto& rp : app_cfg_.reboot_profiles) {
                    if (rp.id != rb_id) continue;

                        bool ok = co_await TFortisWebClient::reboot_single(
                                executor_, ip, rp, user, pass,
                                std::chrono::milliseconds(app_cfg_.timeouts.web_reboot_http_ms));
                        if (ok) co_return rp.boot_wait_sec;

                }
                co_return 0u;
            };

            //Пока очередь (FIFO) subnet_queue подсетей, ожидающих сканирования в рамках алгоритма поиска в ширину (BFS) не пустая
            while (!subnet_queue.empty()) {

                //Берём очередную сеть из очереди subnet_queue подсетей, ожидающих сканирования
                SubnetTarget current_subnet = subnet_queue.front();
                //Удаляем взятую подсеть из очереди
                subnet_queue.pop_front();

                // Этап 1.2: Сканирование очередной подсети на открытые порты управления (22, 23, 2200) и поиск свободного IP-маяка

                //Результат сканирования подсети (исходная подсеть, список живых хостов с открытыми портами и свободный IP-маяк)
                SubnetScanResult scan_res = co_await scanner_->scan_subnet(
                        current_subnet, scan_ports_);

                //SubnetScanResult scan_res; scan_res.alive_hosts = {{"10.178.18.214", {{22}}}};
                std::cout << "[TcpScanner] Подсеть " << asio::ip::address_v4(current_subnet.net_ip).to_string()
                          << ": живых хостов = " << scan_res.alive_hosts.size()
                          << ", маяк = " << scan_res.free_beacon_ip.value_or("нет") << "\n";

                // Этап 1.3: Технологическая пауза (4 сек), чтобы устройства с 1 слотом CLI (TFortis) освободили сокет после сканера

                // Выдерживаем паузу 4 сек после сканирования портов, чтобы коммутаторы с 1 слотом CLI (например, TFortis)
                // успели освободить сокет после сброса сканера и не сработала защита от частых подключений
                asio::steady_timer settle_timer(executor_);
                settle_timer.expires_after(std::chrono::milliseconds(app_cfg_.timeouts.post_scan_settle_ms));
                boost::system::error_code settle_ec;
                co_await settle_timer.async_wait(asio::redirect_error(asio::use_awaitable, settle_ec));

                //Если доступных узлов нет - переходим к следующей сети
                if (scan_res.alive_hosts.empty()) {
                    continue;
                }

                // Временный накопитель данных для текущего L2-сегмента (подсеть + свободный IP-маяк + список ответивших свитчей);
                // если в сегменте нашлись управляемые коммутаторы, в конце итерации переносится в общий список ready_domains
                L2DomainBatch domain_batch;
                domain_batch.subnet = current_subnet;
                domain_batch.beacon_ip = scan_res.free_beacon_ip;

                auto build_p1_cmd = [](const VendorProfile& v) {
                    std::string cmd;
                    for (const auto& part : {v.pager_off_command, v.general_info_command, v.config_command}) {
                        if (!part.empty()) {
                            if (!cmd.empty()) cmd += "; ";
                            cmd += part;
                        }
                    }
                    return cmd;
                };



                std::unordered_set<std::string> bad_auths;
                std::unordered_map<std::string, std::string> hinted_vendors;
                std::unordered_set<std::string> dead_telnet_ips;
                std::unordered_set<std::string> dead_ssh_ips;
                std::unordered_set<std::string> responded_login_ips;

                auto run_round = [&](const VendorProfile& v, const ProtocolConfig& pr,
                                     const AuthCredential& c, const std::unordered_set<std::string>& allowed_ips) -> asio::awaitable<void>
                {
                    std::vector<DeviceTask> ssh_tasks, telnet_tasks;
                    std::string full_cmd = build_p1_cmd(v);

                    //для каждого хоста
                    for (const auto &host: scan_res.alive_hosts)
                    {
                        if (host.open_ports.empty() || discovered_devices_.count(host.ip)) continue;
                        if (!allowed_ips.empty() && !allowed_ips.contains(host.ip)) continue;
                        if (bad_auths.contains(host.ip + "|" + pr.name + "|" + c.id)) continue;
                        for (uint16_t p: host.open_ports)
                        {
                            if (std::find(pr.ports.begin(), pr.ports.end(), p) == pr.ports.end()) continue;
                            DeviceTask t{host.ip, p, c.username, c.password, full_cmd, std::nullopt,
                                         std::chrono::milliseconds(0), v.error_markers};
                            t.pager_off_command = v.pager_off_command;
                            t.pager_prompt = v.pager_prompt;
                            t.prompt_user = v.prompt_user_for_telnet;
                            t.prompt_password = v.prompt_password_for_telnet;
                            t.error_auth = v.error_auth_for_telnet;
                            t.prompts = v.prompts;
                            t.exit_command = v.exit_command;
                            t.fragile_cli = v.fragile_cli;

                            if (auto hint = hinted_vendors.find(host.ip);
                                    hint != hinted_vendors.end() && hint->second != v.id) {
                                continue;
                            }

                            if (pr.name == kProtoTelnet) {
                                if (dead_telnet_ips.contains(host.ip)) continue;
                                if (!v.prompt_user_for_telnet.empty()) telnet_tasks.push_back(std::move(t));
                            } else {
                                if (dead_ssh_ips.contains(host.ip)) continue;
                                ssh_tasks.push_back(std::move(t));
                            }
                        }
                    }

                    //Если все задачи пусты - переходим к следующему профилю
                    if (ssh_tasks.empty() && telnet_tasks.empty()) co_return;

                    std::cout << "  [Фаза 1] Раунд [" << v.id << "]: SSH=" << ssh_tasks.size()
                              << ", Telnet=" << telnet_tasks.size() << "\n";

                    //Унифицированный результат опроса устройства
                    std::vector<DeviceResult> round_results;

                    //Если задача не пуста (для этого протокола есть коммутаторы)
                    if (!ssh_tasks.empty())
                    {
                        //Опрашиваем коммутаторы по протоколу SSH параллельно
                        auto s_res = co_await ssh_pool_->execute_parallel_commands(ssh_tasks,
                                                                                   std::chrono::milliseconds(app_cfg_.timeouts.phase1_session_ms));
                        //Добавляем в результат опроса устройства
                        round_results.insert(round_results.end(), std::make_move_iterator(s_res.begin()),
                                             std::make_move_iterator(s_res.end()));
                    }
                    //Если задача не пуста (для этого протокола есть коммутаторы)
                    if (!telnet_tasks.empty())
                    {

                        asio::steady_timer tel_gap(executor_);
                        tel_gap.expires_after(std::chrono::milliseconds(app_cfg_.timeouts.telnet_round_gap_ms));
                        boost::system::error_code gap_ec;
                        co_await tel_gap.async_wait(asio::redirect_error(asio::use_awaitable, gap_ec));

                        //Опрашиваем коммутаторы по протоколу Telnet параллельно
                        auto t_res = co_await telnet_pool_->execute_parallel_commands(telnet_tasks,
                                                                                      std::chrono::milliseconds(app_cfg_.timeouts.phase1_session_ms));
                        //Добавляем в результат опроса устройства
                        round_results.insert(round_results.end(), std::make_move_iterator(t_res.begin()),
                                             std::make_move_iterator(t_res.end()));
                    }

                    //Для каждого ответившего устройства
                    for (const auto &res: round_results)
                    {

                        if (!res.success)
                        {
                            std::cout << "    [DEBUG " << v.id << "] " << res.ip << ":" << res.port
                                      << " -> " << res.error_message << "\n";

                            if (res.error_message.find("Auth/CLI failed") != std::string::npos) {
                                responded_login_ips.insert(res.ip);
                            }

                            if (res.auth_failed) {
                                bad_auths.insert(res.ip + "|" + pr.name + "|" + c.id);
                            } else if (pr.name == kProtoTelnet && !v.fragile_cli) {
                                dead_telnet_ips.insert(res.ip);
                            }else if (pr.name == kProtoSsh &&
                                      (res.error_message.find("SSH connect failed") != std::string::npos ||
                                       res.error_message.find("SSH handshake failed") != std::string::npos ||
                                       res.error_message.find("stage: tcp_connect") != std::string::npos ||
                                       res.error_message.find("stage: handshake") != std::string::npos)) {
                                dead_ssh_ips.insert(res.ip);
                            }
                        }
                        //Если результат не успешный или вывод пустой - переходим к следующему устройству
                        if (!res.success || res.raw_output.empty()) continue;
                        //Если это устройство уже было опрошено - переходим к следующему устройству
                        if (discovered_devices_.contains(res.ip)) continue;

                        //Если разбор конфигурации прошёл успешно
                        if (auto parsed_opt = parser_->parse_config_output(res.ip, res.raw_output))
                        {
                            //Ссылка на конфиг
                            ParsedDeviceConfig &cfg = *parsed_opt;
                            //Назначаем полям значения
                            cfg.use_ssh = (pr.name == kProtoSsh);
                            cfg.access_port = res.port;

                            CredentialProfile mp;
                            mp.id = c.id;
                            mp.username = c.username;
                            mp.password = c.password;
                            //mp.initial_command = full_cmd;
                            if (allowed_ips.size() == 1) mp.target_ip = *allowed_ips.begin();
                            //mp.profile_name = v.id;
                            mp.protocol = pr.name;
                            //mp.error_markers = v.error_markers;
                            cfg.matched_profile = std::move(mp);

                            //Если основной мас-адрес есть - добавляем в белый список
                            if (cfg.base_mac != 0) concentrator_white_macs_.insert(cfg.base_mac);

                            //Добавляем адрес во временный накопитель L2-домена
                            domain_batch.switch_ips.push_back(cfg.ip);
                            //Добавляем устройство в кэш разведанных
                            discovered_devices_[cfg.ip] = cfg;

                            std::cout << "  [Фаза 1] " << res.ip << ":" << res.port << " -> OK ["
                                      << v.id << "] (" << cfg.vendor_profile << ", BaseMAC: 0x"
                                      << std::hex << cfg.base_mac << std::dec << ")\n";

                            //Если устройство - маршрутизатор
                            if (cfg.is_l3_router)
                            {
                                //Для каждой сети
                                for (const auto &next_sub: cfg.connected_subnets)
                                {
                                    //Если в контейнере посещённых сетей нет новой подсети текущего маршрутизатора
                                    if (visited_subnets_.insert(make_subnet_key(next_sub)).second &&
                                        !single_subnet_only_)
                                    {
                                        //Добавляем его новую локальные подсеть в очередь BFS
                                        subnet_queue.push_back(next_sub);
                                    }
                                }
                            }
                        } else
                        {
                            std::cout << " [DEBUG ParseFail] " << res.ip << ":" << res.port
                                      << " len=" << res.raw_output.size()
                                      << " head=["
                                      << res.raw_output.substr(0, std::min<size_t>(120, res.raw_output.size()))
                                      << "]\n";
                        }
                    }

                };


                // Группируем overrides по (vendor_id, credential_id, protocol), чтобы опрашивать все известные узлы параллельно
                for (const auto& pr : app_cfg_.protocols) {
                    for (const auto& v : app_cfg_.vendors) {
                        for (const auto& c : app_cfg_.credentials) {
                            std::unordered_set<std::string> batch_ips;
                            for (const auto& ov : app_cfg_.overrides) {
                                if (ov.vendor_id == v.id && ov.credential_id == c.id &&
                                    (ov.protocol.empty() || ov.protocol == pr.name)) {
                                    batch_ips.insert(ov.ip);
                                }
                            }
                            if (!batch_ips.empty()) {
                                co_await run_round(v, pr, c, batch_ips);
                            }
                        }
                    }
                }

                for (const auto& pr : app_cfg_.protocols) {
                    for (const auto& v : app_cfg_.vendors) {
                        dead_telnet_ips.clear();
                        bool first_cred = true;
                        for (const auto& c : app_cfg_.credentials) {
                            if (!first_cred && app_cfg_.timeouts.auth_retry_delay_ms > 0) {
                                asio::steady_timer delay(executor_);
                                delay.expires_after(std::chrono::milliseconds(app_cfg_.timeouts.auth_retry_delay_ms));
                                boost::system::error_code ec;
                                co_await delay.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                            }
                            first_cred = false;
                            std::unordered_set<std::string> empty_ip_set;
                            co_await run_round(v, pr, c, empty_ip_set);
                        }
                    }
                }

                if (app_cfg_.limits.max_fragile_reboots > 0) {
                    auto rb_res = co_await recover_fragile_devices(scan_res.alive_hosts, hinted_vendors, responded_login_ips);
                    auto& rebooted = rb_res.first;
                    uint32_t max_wait = rb_res.second;
                    if (!rebooted.empty()) {
                        // Добавляем 30 секунд запаса к boot_wait_sec, чтобы на медленных ревизиях
                        // успел стартовать не только TCP/HTTP-стек, но и Telnet-демон
                        const uint32_t total_boot_wait = max_wait + 30;
                        std::cout << "  [WebReboot] Ждём загрузки (" << rebooted.size()
                                  << " шт., " << total_boot_wait << " сек.)...\n";
                        asio::steady_timer bt(executor_);
                        bt.expires_after(std::chrono::seconds(total_boot_wait));
                        boost::system::error_code ec;
                        co_await bt.async_wait(asio::redirect_error(asio::use_awaitable, ec));

                        bad_auths.clear();
                        dead_telnet_ips.clear();
                        std::unordered_set<std::string> rb_set(rebooted.begin(), rebooted.end());

                        for (const auto& pr : app_cfg_.protocols) {
                            for (const auto& v : app_cfg_.vendors) {
                                if (!v.fragile_cli) continue;
                                bool first_rb_cred = true;
                                for (const auto& c : app_cfg_.credentials) {
                                    // Пауза 10 сек между попытками по разным паролям,
                                    // чтобы однослотовый CLI успел закрыть предыдущий VTY-сокет
                                    if (!first_rb_cred) {
                                        asio::steady_timer gap(executor_);
                                        gap.expires_after(std::chrono::seconds(10));
                                        boost::system::error_code ec_gap;
                                        co_await gap.async_wait(asio::redirect_error(asio::use_awaitable, ec_gap));
                                    }
                                    first_rb_cred = false;
                                    co_await run_round(v, pr, c, rb_set);
                                }
                            }
                        }
                    }
                }

                // Диагностика всех живых хостов, которые НЕ удалось опросить в Фазе 1
                std::vector<std::string> missed_ips;
                for (const auto& host : scan_res.alive_hosts) {
                    if (!discovered_devices_.contains(host.ip)) {
                        missed_ips.push_back(host.ip);
                        std::cout << " [MISSED] " << host.ip << " ports=[";
                        for (size_t i = 0; i < host.open_ports.size(); ++i) {
                            std::cout << host.open_ports[i] << (i + 1 < host.open_ports.size() ? "," : "");
                        }
                        std::cout << "]\n";
                    }
                }
                std::cout << "[Фаза 1 ИТОГ] Опознано: " << discovered_devices_.size()
                          << " из " << scan_res.alive_hosts.size()
                          << " (не опознано: " << missed_ips.size() << ")\n";


                //Если адрес свитча определён - добавляем в список замкнутых L2-доменов
                if (!domain_batch.switch_ips.empty()) {
                    ready_domains.push_back(std::move(domain_batch));
                }
            }



// ====================================================================
// ФАЗА 2: Атомарный прогрев (ARP-маяк) и снятие FDB по L2-доменам
// ====================================================================

            // Этап 2.1: Пауза стабилизации (6 сек) между Фазами 1 и 2 для закрытия всех VTY-сессий после чтения конфигов

            // Выдерживаем паузу 6 сек между Фазой 1 и Фазой 2, чтобы коммутаторы с ограниченным числом сессий
            // (например, TFortis с 1 слотом) успели освободить VTY-линии после выгрузки конфигов
            asio::steady_timer settle_timer(executor_);
            settle_timer.expires_after(std::chrono::milliseconds(app_cfg_.timeouts.phase1_to_phase2_settle_ms));
            boost::system::error_code settle_ec;
            co_await settle_timer.async_wait(asio::redirect_error(asio::use_awaitable, settle_ec));

            //Получаем текущую отметку времени
            const int64_t now_ts = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();

            // Этап 2.2: Формирование задач для всех свитчей L2-домена (прогрев ARP через ping маяка + чтение MAC-таблицы) и параллельный запуск пулов

            //Для каждого замкнутого домена
            for (const auto& domain : ready_domains) {

                //Формируем параллельные задачи для SSH и Telnet пулов
                std::vector<DeviceTask> fdb_ssh_tasks;
                std::vector<DeviceTask> fdb_telnet_tasks;

                //Для каждого адреса этого домена
                for (const auto& sw_ip : domain.switch_ips) {
                    //Получаем узел из кэша разведанных устройств
                    const auto& dev = discovered_devices_.at(sw_ip);

                    //Получаем профиль учётных данных и команды по адресу
                    const CredentialProfile& cred = dev.matched_profile;

                    //Создаём задачу
                    DeviceTask task;
                    //Заполняем задачу данными (адрес, порт, логин, пароль)
                    task.ip = dev.ip;
                    task.port = dev.access_port;
                    task.username = cred.username;
                    task.password = cred.password;
                    fill_vendor_prompts(dev.vendor_profile, task);
                    //Сгенерировать команду на получение таблицы FDB
                    std::string fdb_cmd = parser_->build_fdb_command(dev.vendor_profile);
                    if (fdb_cmd.empty()) continue;
                    if (!task.pager_off_command.empty()) {
                        task.command = task.pager_off_command + "; " + fdb_cmd;
                    } else {
                        task.command = fdb_cmd;
                    }

                    // Если в домене есть свободный IP-маяк — включаем шаг прогрева FDB
                    // Если в подсети нашёлся свободный IP-маяк — включаем двухшаговый прогрев FDB (ping + пауза 2.5 сек).
                    // Если свободных адресов нет (например, стык /30 или забитая сеть) — шаг пинга пропускается, сразу читаем текущую FDB
                    if (domain.beacon_ip.has_value()) {

                        //Сгенерировать команду на пинг
                        task.warmup_command = parser_->build_ping_command(dev.vendor_profile, *domain.beacon_ip);
                        //Записать в задачу выждать время
                        task.warmup_delay = std::chrono::milliseconds(app_cfg_.timeouts.fdb_warmup_delay_ms);
                    }

                    // Распределяем по тому же протоколу, по которому устройство ответило в Фазе 1
                    if (dev.use_ssh) {
                        fdb_ssh_tasks.push_back(std::move(task));
                    } else {
                        fdb_telnet_tasks.push_back(std::move(task));
                    }
                }

                // Запускаем массовый параллельный прогрев + чтение FDB в рамках L2-домена

                // Общий таймаут сессии увеличен до 12 сек: учитывает время самого ping (~2-3 сек) +
                // паузу синхронизации warmup_delay (2.5 сек) + крипто-handshake и выгрузку больших FDB-таблиц

                //Результат опроса устройств
                std::vector<DeviceResult> fdb_results;

                //Если задача не пуста (для этого протокола есть коммутаторы)
                if (!fdb_ssh_tasks.empty()) {
                    //Опрашиваем коммутаторы по протоколу SSH параллельно
                    auto ssh_fdb = co_await ssh_pool_->execute_parallel_commands(
                            fdb_ssh_tasks, std::chrono::milliseconds(app_cfg_.timeouts.phase2_session_ms));
                    //Добавляем в результат опроса устройства
                    fdb_results.insert(fdb_results.end(),
                                       std::make_move_iterator(ssh_fdb.begin()), std::make_move_iterator(ssh_fdb.end()));
                }
                //Если задача не пуста (для этого протокола есть коммутаторы)
                if (!fdb_telnet_tasks.empty()) {
                    //Опрашиваем коммутаторы по протоколу Telnet параллельно
                    auto tel_fdb = co_await telnet_pool_->execute_parallel_commands(
                            fdb_telnet_tasks, std::chrono::milliseconds(app_cfg_.timeouts.phase2_session_ms));
                    //Добавляем в результат опроса устройства
                    fdb_results.insert(fdb_results.end(),
                                       std::make_move_iterator(tel_fdb.begin()), std::make_move_iterator(tel_fdb.end()));
                }

                // Этап 2.3: До 2 повторных попыток опроса (через паузу 6 сек) для узлов, не ответивших с первого раза

                //Повторный опрос, если fdb не собрана. Логика: отслеживает IP с ошибками, ждет 2 секунды, повторно опрашивает их через SSH/Telnet и обновляет fdb_results
                std::unordered_set<std::string> failed_ips;
                for (const auto& r : fdb_results) {
                    if (!r.success) failed_ips.insert(r.ip);
                }

                if (!failed_ips.empty())
                {
                    for (int attempt = 1; attempt <= app_cfg_.limits.phase2_max_retries; ++attempt)
                    {
                        if (failed_ips.empty()) break;

                        std::cout << "  [Фаза 2] Повторный опрос " << failed_ips.size()
                                  << " неответивших узлов...\n";

                        // Выдерживаем паузу 6 сек между Фазой 1 и Фазой 2, чтобы коммутаторы с ограниченным числом сессий
                        // (например, TFortis с 1 слотом) успели освободить VTY-линии после выгрузки конфигов
                        asio::steady_timer retry_pause(executor_);
                        retry_pause.expires_after(std::chrono::milliseconds(app_cfg_.timeouts.phase2_retry_pause_ms));
                        boost::system::error_code pause_ec;
                        co_await retry_pause.async_wait(asio::redirect_error(asio::use_awaitable, pause_ec));

                        if (attempt == app_cfg_.limits.phase2_reboot_on_attempt) {
                            uint32_t p2_wait = 0;
                            for (const auto& f_ip : failed_ips) {
                                auto it = discovered_devices_.find(f_ip);
                                if (it == discovered_devices_.end()) continue;
                                for (const auto& vp : app_cfg_.vendors) {
                                    if (vp.id == it->second.vendor_profile && !vp.reboot_profile_id.empty()) {
                                        uint32_t w = co_await try_reboot_host(
                                                f_ip, vp.reboot_profile_id,
                                                it->second.matched_profile.username,
                                                it->second.matched_profile.password);
                                        std::cout << " [Фаза 2 WebReboot] " << f_ip << " -> " << (w > 0 ? "OK" : "FAIL") << "\n";
                                        p2_wait = std::max(p2_wait, w);
                                        break;
                                    }
                                }
                            }
                            if (p2_wait > 0) {
                                std::cout << " [Фаза 2 WebReboot] Ждём загрузки (" << p2_wait << " сек.)...\n";
                                asio::steady_timer rb_timer(executor_);
                                rb_timer.expires_after(std::chrono::seconds(p2_wait));
                                boost::system::error_code rb_ec;
                                co_await rb_timer.async_wait(asio::redirect_error(asio::use_awaitable, rb_ec));
                            }
                        }


                        // Формируем параллельные задачи для SSH и Telnet пулов
                        std::vector<DeviceTask> retry_ssh, retry_telnet;

                        //Добавляем из ранее прошедших (по ошибке) в новый контейнер по протоколам
                        for (const auto &t: fdb_ssh_tasks)
                        {
                            if (failed_ips.contains(t.ip)) retry_ssh.push_back(t);
                        }
                        for (const auto &t: fdb_telnet_tasks)
                        {
                            if (failed_ips.contains(t.ip)) retry_telnet.push_back(t);
                        }

                        //Результат опроса устройств
                        std::vector<DeviceResult> retry_results;

                        //Если задача не пуста (для этого протокола есть коммутаторы)
                        if (!retry_ssh.empty())
                        {
                            //Опрашиваем коммутаторы по протоколу SSH параллельно
                            auto r_ssh = co_await ssh_pool_->execute_parallel_commands(retry_ssh,
                                                                                       std::chrono::milliseconds(app_cfg_.timeouts.phase2_session_ms));
                            //Добавляем в результат опроса устройства
                            retry_results.insert(retry_results.end(), std::make_move_iterator(r_ssh.begin()),
                                                 std::make_move_iterator(r_ssh.end()));
                        }
                        //Если задача не пуста (для этого протокола есть коммутаторы)
                        if (!retry_telnet.empty())
                        {
                            //Опрашиваем коммутаторы по протоколу Telnet параллельно
                            auto r_tel = co_await telnet_pool_->execute_parallel_commands(retry_telnet,
                                                                                          std::chrono::milliseconds(app_cfg_.timeouts.phase2_session_ms));
                            //Добавляем в результат опроса устройства
                            retry_results.insert(retry_results.end(), std::make_move_iterator(r_tel.begin()),
                                                 std::make_move_iterator(r_tel.end()));
                        }

                        //Для каждого результата
                        for (auto &rr: retry_results)
                        {
                            //если всё-таки устройство опрошено успешно
                            if (rr.success)
                            {
                                // Удаляем успешно ответивший IP
                                failed_ips.erase(rr.ip); // Удаляем успешно ответивший IP
                                // Обновление результатов в fdb_results
                                //Для каждого устройства из основного контейнера результатов
                                for (auto &old_r: fdb_results)
                                {
                                    //Если адреса устройств соврадают
                                    if (old_r.ip == rr.ip)
                                    {
                                        //Записать результат в основной контейнер
                                        old_r = std::move(rr);
                                        break;
                                    }
                                }
                            }
                        }

                    }
                }

                // Этап 2.4: Контроль целостности снимка домена (100% ответивших узлов) и фильтрация FDB по белому списку MAC-адресов концентраторов

                // Контроль целостности (Сценарий 2: проверка, что все ожидаемые узлы ответили)
                size_t success_count = 0;

                //Для каждого результата
                for (const auto& r : fdb_results) {
                    //Если таблица получена
                    if (r.success) {
                        ++success_count;
                    } else {
                        std::cout << "  [!] Обрыв при снятии FDB на узле " << r.ip << ": " << r.error_message << "\n";
                    }
                }

                // 1. Логируем итог опроса домена (до проверки на неполноту)
                std::cout << "[Фаза 2] L2-домен " << asio::ip::address_v4(domain.subnet.net_ip).to_string()
                          << ": ответило " << success_count << "/" << domain.switch_ips.size() << " устройств.\n";

                //Если произошёл обрыв части узлов при снятии FDB
                if (success_count < domain.switch_ips.size()) {

                    // Зафиксирован обрыв части узлов во время снятия FDB:
                    // помечаем снимок неполным / отправляем на повторную проверку, чтобы не исказить линки
                    std::cout << "  [!] Снимок домена неполный — пересчёт линков для этого сегмента отложен.\n";
                    //continue;
                }

                // Фильтруем полученные FDB-таблицы строго по белому списку concentrator_white_macs_
                // и записываем в накопительную таблицу ConcentratorsFdbTable (с текущим timestamp)

                //Проверенные мас-адреса
                size_t valid_fdb_links = 0;

                std::unordered_map<std::string, size_t> empty_logged;

                //Для каждого результата опроса таблицы
                for (const auto& r : fdb_results) {
                    //Получить ссылку на устройство
                    const auto& dev = discovered_devices_.at(r.ip);
                    //Прочитать MAC-таблицу
                    std::vector<ParsedFdbEntry> entries = parser_->parse_fdb_output(dev.vendor_profile, r.raw_output);

                    if (entries.empty() && empty_logged[dev.vendor_profile] < 5) {
                        ++empty_logged[dev.vendor_profile];
                        std::string preview = r.raw_output.substr(0, std::min<size_t>(250, r.raw_output.size()));
                        for (char& ch : preview) {
                            if (ch == '\r' || ch == '\n') ch = '|';
                        }
                        std::cout << " [EMPTY_FDB] " << r.ip << " (" << dev.vendor_profile
                                  << ") len=" << r.raw_output.size() << " raw=[" << preview << "]\n";
                    }

                    //Для каждой записи в таблице
                    for (const auto& entry : entries) {
                        //Если мас-адрес есть в белом списке собственных MAC-адресов всех найденных концентраторов и не является его собственным
                        if (concentrator_white_macs_.contains(entry.mac) && entry.mac != dev.base_mac) {
                            // Валидная связь: dev.ip (entry.port_name, entry.vlan_tag) -> entry.mac
                            ++valid_fdb_links;
                            //Добавить в итоговую валидную таблицу ConcentratorsFdbTable
                            collected_fdb_records_.push_back(CollectedFdbRecord{
                                    domain.subnet.net_ip,
                                    domain.subnet.mask,
                                    dev.ip,
                                    dev.base_mac,
                                    entry.port_name,
                                    entry.vlan_tag,
                                    entry.mac,
                                    now_ts
                            });
                        }
                    }
                }

                // 2. Логируем количество отфильтрованных связей между коммутаторами
                std::cout << "  -> Найдено валидных FDB-записей между коммутаторами: " << valid_fdb_links << "\n";
            }
            co_return;
        }
    };
} // namespace net_discovery

#endif //TEST_TELNET_SSH_SOLUTION_ORCHESTRATOR_H
