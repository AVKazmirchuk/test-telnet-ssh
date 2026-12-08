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

    // Настройки таймаутов и параметров пулов разведки
    struct DiscoveryConfig {
        std::chrono::milliseconds scan_timeout{800};
        std::chrono::milliseconds phase1_timeout{12000};
        std::chrono::milliseconds phase2_timeout{40000}; // Увеличенный запас 25 сек на ping + паузу + выгрузку FDB
        std::chrono::milliseconds fdb_warmup_delay{2500};
        size_t scanner_concurrency = 64; //128;
        size_t worker_concurrency = 16; //32;
        size_t max_tfortis_reboots = 12; // 1 -> 3 -> 5 -> 10 -> 100 (0 = выключено)
    };

    // Результат разбора конфигурации одного устройства (выход парсера в Фазе 1)
    struct ParsedDeviceConfig {
        std::string ip;
        uint64_t base_mac = 0;
        std::string vendor_profile;          //// "cisco_ios", "huawei_vrp", "eltex", ...
        bool use_ssh = true;                 // Каким протоколом устройство ответило в Фазе 1
        uint16_t access_port = 22;           // Порт управления (22, 23, 2222...)
        bool is_l3_router = false;           // Маркер L3-границы (2+ подсети / routing / routed-порты)
        std::vector<SubnetTarget> connected_subnets;// Новые локальные подсети (Connected / SVI)
        std::vector<std::string> next_hop_ips;// Шлюзы из таблицы маршрутизации (для перехода за L3)
        CredentialProfile matched_profile;
    };

    // Запись FDB (выход парсера в Фазе 2)
    struct ParsedFdbEntry {
        uint16_t vlan_tag = 0;
        std::string port_name;
        uint64_t mac = 0;
    };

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
                const std::vector<uint16_t>& target_ports,
                std::chrono::milliseconds timeout_ms,
                size_t max_concurrent_workers) = 0;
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
        std::vector<CredentialProfile> cred_profiles_;
        //Настройки таймаутов и параметров пулов разведки
        DiscoveryConfig config_;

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

        // Подбор подходящего профиля учётных данных и стартовой команды для конкретного IP
        CredentialProfile resolve_credentials(const std::string& ip) const {
            // 1. Ищем точное совпадение по IP (для важных устройств: UserGate, маршрутизаторы ядра)
            for (const auto& prof : cred_profiles_) {
                if (prof.target_ip.has_value() && *prof.target_ip == ip) {
                    return prof;
                }
            }
            // 2. Иначе берём общий профиль по умолчанию (без привязки к IP)
            for (const auto& prof : cred_profiles_) {
                if (!prof.target_ip.has_value()) {
                    return prof;
                }
            }
            return cred_profiles_.empty() ? CredentialProfile{"admin", ""} : cred_profiles_.front();
        }

        // Разделение найденных хостов на задачи для SSH (приоритет) и Telnet
        // Распределяет найденные живые хосты между пулами SSH (приоритет) и Telnet,
        // отсекая уже опрошенные IP (visited_ips_) и подставляя учётные данные для подключения
        void dispatch_tasks_by_protocol(
                const std::vector<DiscoveredHost>& hosts,
                std::vector<DeviceTask>& out_ssh_tasks,
                std::vector<DeviceTask>& out_telnet_tasks)
        {
            for (const auto& host : hosts) {
                if (visited_ips_.contains(host.ip)) {
                    continue;
                }
                visited_ips_.insert(host.ip);

                bool has_telnet = false;
                bool has_ssh = false;
                uint16_t ssh_port = 22;
                uint16_t telnet_port = 23;

                for (uint16_t p : host.open_ports) {
                    if (p == 23) { has_telnet = true; telnet_port = p; }
                    else { has_ssh = true; ssh_port = p; }
                }

                CredentialProfile cred = resolve_credentials(host.ip);

                DeviceTask task;
                task.ip = host.ip;
                task.username = cred.username;
                task.password = cred.password;
                task.command = cred.initial_command;

                // Если устройство отвечает только по Telnet (например, TFortis),
                // а команда осталась дефолтной Cisco/Eltex, подставляем команду TFortis "show all"
                if (!has_ssh && task.command == "show running-config") {
                    //task.command = "show all";
                }

                if (has_ssh) {
                    task.port = ssh_port;
                    out_ssh_tasks.push_back(std::move(task));
                } else if (!host.open_ports.empty()) {
                    task.port = telnet_port;
                    out_telnet_tasks.push_back(std::move(task));
                }
            }
        }

    public:
        Orchestrator(
                asio::any_io_executor exec,
                std::shared_ptr<ISubnetScanner> scanner,
                std::shared_ptr<IDeviceWorkerPool> ssh_pool,
                std::shared_ptr<IDeviceWorkerPool> telnet_pool,
                std::shared_ptr<IDeviceOutputParser> parser,
                std::vector<CredentialProfile> cred_profiles,
                std::vector<uint16_t> scan_ports,
                DiscoveryConfig config = DiscoveryConfig{})
                : executor_(exec)
                , scanner_(std::move(scanner))
                , ssh_pool_(std::move(ssh_pool))
                , telnet_pool_(std::move(telnet_pool))
                , parser_(std::move(parser))
                , cred_profiles_(std::move(cred_profiles))
                , scan_ports_(scan_ports)
                , config_(config)
        {}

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

            //Пока очередь (FIFO) subnet_queue подсетей, ожидающих сканирования в рамках алгоритма поиска в ширину (BFS) не пустая
            while (!subnet_queue.empty()) {

                //Берём очередную сеть из очереди subnet_queue подсетей, ожидающих сканирования
                SubnetTarget current_subnet = subnet_queue.front();
                //Удаляем взятую подсеть из очереди
                subnet_queue.pop_front();

                // Этап 1.2: Сканирование очередной подсети на открытые порты управления (22, 23, 2200) и поиск свободного IP-маяка

                //Результат сканирования подсети (исходная подсеть, список живых хостов с открытыми портами и свободный IP-маяк)
                SubnetScanResult scan_res = co_await scanner_->scan_subnet(
                        current_subnet, scan_ports_, config_.scan_timeout, config_.scanner_concurrency);

                //SubnetScanResult scan_res; scan_res.alive_hosts = {{"10.178.18.214", {{22}}}};
                std::cout << "[TcpScanner] Подсеть " << asio::ip::address_v4(current_subnet.net_ip).to_string()
                          << ": живых хостов = " << scan_res.alive_hosts.size()
                          << ", маяк = " << scan_res.free_beacon_ip.value_or("нет") << "\n";

                // Этап 1.3: Технологическая пауза (4 сек), чтобы устройства с 1 слотом CLI (TFortis) освободили сокет после сканера

                // Выдерживаем паузу 4 сек после сканирования портов, чтобы коммутаторы с 1 слотом CLI (например, TFortis)
                // успели освободить сокет после сброса сканера и не сработала защита от частых подключений
                asio::steady_timer settle_timer(executor_);
                settle_timer.expires_after(std::chrono::milliseconds(10000));
                boost::system::error_code settle_ec;
                co_await settle_timer.async_wait(asio::redirect_error(asio::use_awaitable, settle_ec));

                //Если доступных узлов нет - переходим к следующей сети
                if (scan_res.alive_hosts.empty()) {
                    continue;
                }

                // Гарантируем порядок приоритета: сначала точечные профили с привязкой к IP (overrides), затем общие (profiles)
                std::vector<CredentialProfile> ordered_profiles;
                for (const auto& p : cred_profiles_)
                    if (p.target_ip.has_value())
                        ordered_profiles.push_back(p);
                for (const auto& p : cred_profiles_)
                    if (!p.target_ip.has_value())
                        ordered_profiles.push_back(p);

                // Временный накопитель данных для текущего L2-сегмента (подсеть + свободный IP-маяк + список ответивших свитчей);
                // если в сегменте нашлись управляемые коммутаторы, в конце итерации переносится в общий список ready_domains
                L2DomainBatch domain_batch;
                domain_batch.subnet = current_subnet;
                domain_batch.beacon_ip = scan_res.free_beacon_ip;

                // Этап 1.4: Многораундовый опрос хостов по профилям доступа (сначала overrides, затем общие), парсинг конфигов и расширение очереди BFS за L3-границами

                // Проходим по всем профилям доступа раундами: в каждом раунде опрашиваем только ещё не опознанные хосты
                for (const auto& prof : ordered_profiles) {

                    // Формируем параллельные задачи для SSH и Telnet пулов
                    std::vector<DeviceTask> ssh_tasks;
                    std::vector<DeviceTask> telnet_tasks;

                    //для каждого хоста
                    for (const auto& host : scan_res.alive_hosts) {
                        //Если хост с открытым портом или этот хост уже опрошен в предыдущих профилях - переходим к следующему профилю
                        // Пропускаем хосты без открытых портов и устройства, уже успешно опознанные в прошлых раундах
                        if (host.open_ports.empty() || discovered_devices_.count(host.ip)) continue;
                        //Если профиль имеет адрес и адрес не равен текущему - переходим к следующему профилю
                        // Если профиль привязан к конкретному IP (override), применяем его только к целевому узлу
                        if (prof.target_ip.has_value() && *prof.target_ip != host.ip) continue;

                        //Для каждого открытого порта
                        for (uint16_t p : host.open_ports) {

                            //Унифицированная задача
                            DeviceTask t;

                            // Фильтруем порты по требуемому протоколу профиля (23 — Telnet, остальные — SSH)
                            // Отсекаем порты, не совпадающие с протоколом профиля:
                            // порт 23 — только для Telnet, все остальные порты (22, 2200) — только для SSH
                            if (p == 23 && prof.protocol == "ssh") continue;
                            if (p != 23 && prof.protocol == "telnet") continue;

                            // ... заполнение DeviceTask и распределение по ssh_tasks / telnet_tasks ...
                            t.ip = host.ip;
                            t.port = p;
                            t.username = prof.username;
                            t.password = prof.password;
                            t.command = prof.initial_command;
                            t.error_markers = prof.error_markers;
                            t.warmup_command = std::nullopt;
                            t.warmup_delay = std::chrono::milliseconds(0);

                            //Заполняем задачи
                            if (p == 23) telnet_tasks.push_back(std::move(t));
                            else ssh_tasks.push_back(std::move(t));
                        }
                    }

                    //Если все задачи пусты - переходим к следующему профилю
                    if (ssh_tasks.empty() && telnet_tasks.empty()) continue;

                    std::cout << "  [Фаза 1] Раунд [" << prof.profile_name << "]: SSH=" << ssh_tasks.size() << ", Telnet=" << telnet_tasks.size() << "\n";

                    //Унифицированный результат опроса устройства
                    std::vector<DeviceResult> round_results;

                    //Если задача не пуста (для этого протокола есть коммутаторы)
                    if (!ssh_tasks.empty()) {
                        //Опрашиваем коммутаторы по протоколу SSH параллельно
                        auto s_res = co_await ssh_pool_->execute_parallel_commands(ssh_tasks, config_.phase1_timeout, config_.worker_concurrency);
                        //Добавляем в результат опроса устройства
                        round_results.insert(round_results.end(), std::make_move_iterator(s_res.begin()), std::make_move_iterator(s_res.end()));
                    }
                    //Если задача не пуста (для этого протокола есть коммутаторы)
                    if (!telnet_tasks.empty()) {
                        //Опрашиваем коммутаторы по протоколу Telnet параллельно
                        auto t_res = co_await telnet_pool_->execute_parallel_commands(telnet_tasks, config_.phase1_timeout, config_.worker_concurrency);
                        //Добавляем в результат опроса устройства
                        round_results.insert(round_results.end(), std::make_move_iterator(t_res.begin()), std::make_move_iterator(t_res.end()));
                    }

                    //Для каждого ответившего устройства
                    for (const auto& res : round_results) {

                        if (!res.success) {
                            std::cout << "    [DEBUG " << prof.profile_name << "] " << res.ip << ":" << res.port << " -> " << res.error_message << "\n";
                        }
                        //Если результат не успешный или вывод пустой - переходим к следующему устройству
                        if (!res.success || res.raw_output.empty()) continue;
                        //Если это устройство уже было опрошено - переходим к следующему устройству
                        if (discovered_devices_.contains(res.ip)) continue;

                        //Если разбор конфигурации прошёл успешно
                        if (auto parsed_opt = parser_->parse_config_output(res.ip, res.raw_output)) {
                            //Ссылка на конфиг
                            ParsedDeviceConfig& cfg = *parsed_opt;
                            //Назначаем полям значения
                            cfg.use_ssh = (res.port != 23);
                            cfg.access_port = res.port;
                            cfg.matched_profile = prof;

                            //Если основной мас-адрес есть - добавляем в белый список
                            if (cfg.base_mac != 0) concentrator_white_macs_.insert(cfg.base_mac);

                            //Добавляем адрес во временный накопитель L2-домена
                            domain_batch.switch_ips.push_back(cfg.ip);
                            //Добавляем устройство в кэш разведанных
                            discovered_devices_[cfg.ip] = cfg;

                            std::cout << "  [Фаза 1] " << res.ip << ":" << res.port << " -> OK [" << prof.profile_name << "] (" << cfg.vendor_profile << ", BaseMAC: 0x" << std::hex << cfg.base_mac << std::dec << ")\n";

                            //Если устройство - маршрутизатор
                            if (cfg.is_l3_router) {
                                //Для каждой сети
                                for (const auto& next_sub : cfg.connected_subnets) {
                                    //Если в контейнере посещённых сетей нет новой подсети текущего маршрутизатора
                                    if (visited_subnets_.insert(make_subnet_key(next_sub)).second && !single_subnet_only_) {
                                        //Добавляем его новую локальные подсеть в очередь BFS
                                        subnet_queue.push_back(next_sub);
                                    }
                                }
                            }
                        }
                    }
                }

                /*// 2. Формируем параллельные задачи для SSH и Telnet пулов
                std::vector<DeviceTask> ssh_tasks;
                std::vector<DeviceTask> telnet_tasks;

                // Универсальная стартовая команда разведки (или определяется по баннеру)
                dispatch_tasks_by_protocol(scan_res.alive_hosts, ssh_tasks, telnet_tasks);

                //Унифицированный результат опроса устройства
                std::vector<DeviceResult> all_results;

                // 3. Параллельно опрашиваем SSH и Telnet устройства в текущем сегменте

                //Если задача не пуста (для этого протокола есть коммутаторы)
                if (!ssh_tasks.empty()) {
                    //Опрашиваем коммутаторы по протоколу SSH параллельно
                    auto ssh_res = co_await ssh_pool_->execute_parallel_commands(
                            ssh_tasks, config_.phase1_timeout, config_.worker_concurrency);
                    //Добавляем в результат опроса устройства
                    all_results.insert(all_results.end(),
                                       std::make_move_iterator(ssh_res.begin()), std::make_move_iterator(ssh_res.end()));
                }
                //Если задача не пуста (для этого протокола есть коммутаторы)
                if (!telnet_tasks.empty()) {
                    //Опрашиваем коммутаторы по протоколу Telnet параллельно
                    auto tel_res = co_await telnet_pool_->execute_parallel_commands(
                            telnet_tasks, config_.phase1_timeout, config_.worker_concurrency);
                    //Добавляем в результат опроса устройства
                    all_results.insert(all_results.end(),
                                       std::make_move_iterator(tel_res.begin()), std::make_move_iterator(tel_res.end()));
                }

                // 4. Разбираем ответы, пополняем белый список MAC и расширяем очередь подсетей
                // Временный накопитель данных для текущего L2-сегмента (подсеть + свободный IP-маяк + список ответивших свитчей);
                // если в сегменте нашлись управляемые коммутаторы, в конце итерации переносится в общий список ready_domains
                L2DomainBatch domain_batch;
                domain_batch.subnet = current_subnet;
                domain_batch.beacon_ip = scan_res.free_beacon_ip;

                //Для каждого ответившего устройства
                for (const auto& res : all_results) {
                    std::cout << "  [Фаза 1] " << res.ip << ":" << res.port
                              << " -> " << (res.success ? "OK (" + std::to_string(res.raw_output.size()) + " байт)"
                                                          : "ОШИБКА: " + res.error_message) << "\n";
                    // Не ответившие или чужие хосты пропускаем
                    if (!res.success) {

                        continue;
                    }

                    //Разбор конфигурации и интерфейсов (Фаза 1)
                    auto parsed_opt = parser_->parse_config_output(res.ip, res.raw_output);

                    //Если результата нет — переходим к следующему устройству
                    if (!parsed_opt.has_value()) {
                        continue;
                    }

                    //Результат разбора конфигурации одного устройства (выход парсера в Фазе 1)
                    ParsedDeviceConfig& cfg = *parsed_opt;
                    //Отмечаем признак использования SSH
                    cfg.use_ssh = (res.port == 22 || res.port == 2222);
                    cfg.access_port = res.port;

                    //Если base_mac есть — добавляем в белый список собственных MAC-адресов всех найденных концентраторов
                    if (cfg.base_mac != 0) {
                        concentrator_white_macs_.insert(cfg.base_mac);
                    }

                    std::cout << "    -> Вендор: " << cfg.vendor_profile
                              << ", BaseMAC: 0x" << std::hex << cfg.base_mac << std::dec
                              << ", L3-роутер: " << (cfg.is_l3_router ? "ДА" : "НЕТ")
                              << ", подсетей: " << cfg.connected_subnets.size() << "\n";

                    //Добавляем коммутатор во временный накопитель данных для текущего L2-сегмента
                    domain_batch.switch_ips.push_back(cfg.ip);
                    //Добавляем в кэш разведанных устройств по IP
                    discovered_devices_[cfg.ip] = cfg;

                    // Если устройство является L3-границей (маршрутизатором),
                    // добавляем его новые локальные подсети в очередь BFS
                    // Если парсер определил устройство как L3-маршрутизатор (извлек из его конфига 2+ подсети или маршруты),
                    // перебираем все найденные на его интерфейсах локальные подсети (cfg.connected_subnets) и ставим ещё не посещённые в очередь BFS
                    if (cfg.is_l3_router) {
                        //Для каждой новой подсети текущего маршрутизатора
                        for (const auto& next_sub : cfg.connected_subnets) {
                            //Если в контейнере посещённых сетей нет новой подсети текущего маршрутизатора
                            if (visited_subnets_.insert(make_subnet_key(next_sub)).second) {
                                std::cout << "      + Новая подсеть в очередь BFS: "
                                          << asio::ip::address_v4(next_sub.net_ip).to_string()
                                          << " / " << asio::ip::address_v4(next_sub.mask).to_string() << "\n";
                                //Добавляем его новую локальные подсеть в очередь BFS
                                if (!single_subnet_only_)
                                {
                                    subnet_queue.push_back(next_sub);
                                }
                            }
                        }
                    }
                }
*/
                // Этап 1.5: Поиск зависших TFortis (порт 23 открыт, порт 22 закрыт), перезагрузка через Web (HTTP Digest)
                // и повторный опрос по Telnet (см. полную логику обработки stuck_ips, таймера на 45 сек и парсинга в исходных файлах интеграции)
                //Восстановление зависших коммутаторов TFortis через перезагрузку по web-интерфейсу и повторный опрос по Telnet
                if (config_.max_tfortis_reboots > 0) {

                    // Ищем профиль учётных данных TFortis для авторизации в web-интерфейсе и последующего опроса по Telnet
                    const CredentialProfile* tf_prof = nullptr;
                    for (const auto& p : ordered_profiles) {
                        if (p.profile_name == "tfortis") { tf_prof = &p; break; }
                    }

                    // Отбираем неопознанные хосты с открытым только портом 23 (Telnet) и закрытым 22 (признак зависшего TFortis), не превышая лимит перезагрузок
                    std::vector<std::string> stuck_ips;
                    for (const auto& host : scan_res.alive_hosts) {
                        if (discovered_devices_.count(host.ip)) continue;
                        bool has_23 = std::find(host.open_ports.begin(), host.open_ports.end(), 23) != host.open_ports.end();
                        bool has_22 = std::find(host.open_ports.begin(), host.open_ports.end(), 22) != host.open_ports.end();
                        if (has_23 && !has_22 && stuck_ips.size() < config_.max_tfortis_reboots) {
                            stuck_ips.push_back(host.ip);
                        }
                    }
                    if (tf_prof && !stuck_ips.empty()) {
                        std::vector<std::string> rebooted;
                        for (const auto& ip : stuck_ips) {

                            // Отправляем HTTP Digest-запрос на перезагрузку каждого зависшего устройства и запоминаем успешно перезагруженные
                            bool ok = co_await TFortisWebClient::reboot_single(executor_, ip, tf_prof->username, tf_prof->password);
                            std::cout << " [WebReboot] " << ip << " -> " << (ok ? "OK" : "FAIL") << "\n";
                            if (ok) rebooted.push_back(ip);
                        }
                        if (!rebooted.empty())
                        {
                            std::cout << " [WebReboot] Ждём 45 сек загрузки (" << rebooted.size() << " шт.)...\n";

                            // Выдерживаем паузу 65 сек на аппаратную перезагрузку и инициализацию Telnet-демона коммутаторов
                            asio::steady_timer boot_timer(executor_);
                            boot_timer.expires_after(std::chrono::seconds(65));
                            boost::system::error_code boot_ec;
                            co_await boot_timer.async_wait(asio::redirect_error(asio::use_awaitable, boot_ec));

                            std::vector<DeviceTask> retry_tasks;
                            for (const auto &ip: rebooted)
                            {
                                DeviceTask t;
                                t.ip = ip;
                                t.port = 23;
                                t.username = tf_prof->username;
                                t.password = tf_prof->password;
                                t.command = tf_prof->initial_command;
                                t.error_markers = tf_prof->error_markers;
                                retry_tasks.push_back(std::move(t));
                            }

                            // Формируем задачи повторного опроса по Telnet для перезагруженных устройств и запускаем параллельный пул
                            auto retry_res = co_await telnet_pool_->execute_parallel_commands(
                                    retry_tasks, config_.phase1_timeout, config_.worker_concurrency);

                            // Сохраняем восстановленный коммутатор в белый список MAC, L2-домен и общий кэш разведанных устройств
                            for (const auto &res: retry_res)
                            {
                                // 1. Проверяем, что Telnet-сессия после перезагрузки прошла успешно и вернула непустой вывод
                                if (!res.success || res.raw_output.empty())
                                {
                                    std::cout << "  [DEBUG Reboot] " << res.ip << " -> " << res.error_message << "\n";
                                    continue;
                                }

                                if (discovered_devices_.contains(res.ip)) continue;

                                // 2. Пытаемся разобрать конфигурацию; ParseFail выводим только если парсер действительно не распознал вывод
                                if (auto parsed_opt = parser_->parse_config_output(res.ip, res.raw_output))
                                {
                                    ParsedDeviceConfig &cfg = *parsed_opt;
                                    cfg.use_ssh = false;
                                    cfg.access_port = 23;
                                    cfg.matched_profile = *tf_prof;
                                    if (cfg.base_mac != 0) concentrator_white_macs_.insert(cfg.base_mac);
                                    domain_batch.switch_ips.push_back(cfg.ip);
                                    discovered_devices_[cfg.ip] = cfg;
                                    std::cout << "  [Фаза 1 после Reboot] " << res.ip << ":23 -> OK (BaseMAC: 0x"
                                              << std::hex << cfg.base_mac << std::dec << ")\n";
                                } else
                                {
                                    std::cout << "  [DEBUG Reboot ParseFail] " << res.ip << " raw= [" << res.raw_output << "]" <<  "raw_len=" << res.raw_output.size() << "\n";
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
            settle_timer.expires_after(std::chrono::milliseconds(6000));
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
                    //Сгенерировать команду на получение таблицы FDB
                    task.command = parser_->build_fdb_command(dev.vendor_profile);

                    // Если в домене есть свободный IP-маяк — включаем шаг прогрева FDB
                    // Если в подсети нашёлся свободный IP-маяк — включаем двухшаговый прогрев FDB (ping + пауза 2.5 сек).
                    // Если свободных адресов нет (например, стык /30 или забитая сеть) — шаг пинга пропускается, сразу читаем текущую FDB
                    if (domain.beacon_ip.has_value()) {

                        //Сгенерировать команду на пинг
                        task.warmup_command = parser_->build_ping_command(dev.vendor_profile, *domain.beacon_ip);
                        //Записать в задачу выждать время
                        task.warmup_delay = config_.fdb_warmup_delay;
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
                            fdb_ssh_tasks, config_.phase2_timeout, config_.worker_concurrency);
                    //Добавляем в результат опроса устройства
                    fdb_results.insert(fdb_results.end(),
                                       std::make_move_iterator(ssh_fdb.begin()), std::make_move_iterator(ssh_fdb.end()));
                }
                //Если задача не пуста (для этого протокола есть коммутаторы)
                if (!fdb_telnet_tasks.empty()) {
                    //Опрашиваем коммутаторы по протоколу Telnet параллельно
                    auto tel_fdb = co_await telnet_pool_->execute_parallel_commands(
                            fdb_telnet_tasks, config_.phase2_timeout, config_.worker_concurrency);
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
                    for (int attempt = 1; attempt <= 2; ++attempt)
                    {
                        if (failed_ips.empty()) break;

                        std::cout << "  [Фаза 2] Повторный опрос " << failed_ips.size()
                                  << " неответивших узлов...\n";

                        // Выдерживаем паузу 6 сек между Фазой 1 и Фазой 2, чтобы коммутаторы с ограниченным числом сессий
                        // (например, TFortis с 1 слотом) успели освободить VTY-линии после выгрузки конфигов
                        asio::steady_timer retry_pause(executor_);
                        retry_pause.expires_after(std::chrono::seconds(6));
                        boost::system::error_code pause_ec;
                        co_await retry_pause.async_wait(asio::redirect_error(asio::use_awaitable, pause_ec));

                        if (attempt == 2) {
                            bool any_rebooted = false;
                            for (const auto& f_ip : failed_ips) {
                                auto it = discovered_devices_.find(f_ip);
                                if (it != discovered_devices_.end() && it->second.matched_profile.profile_name == "tfortis") {
                                    bool ok = co_await TFortisWebClient::reboot_single(
                                            executor_, f_ip, it->second.matched_profile.username, it->second.matched_profile.password);
                                    std::cout << "  [Фаза 2 WebReboot] " << f_ip << " -> " << (ok ? "OK" : "FAIL") << "\n";
                                    if (ok) any_rebooted = true;
                                }
                            }
                            if (any_rebooted) {
                                std::cout << "  [Фаза 2 WebReboot] Ждём 45 сек загрузки...\n";
                                asio::steady_timer rb_timer(executor_);
                                rb_timer.expires_after(std::chrono::seconds(65));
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
                                                                                       config_.phase2_timeout,
                                                                                       config_.worker_concurrency);
                            //Добавляем в результат опроса устройства
                            retry_results.insert(retry_results.end(), std::make_move_iterator(r_ssh.begin()),
                                                 std::make_move_iterator(r_ssh.end()));
                        }
                        //Если задача не пуста (для этого протокола есть коммутаторы)
                        if (!retry_telnet.empty())
                        {
                            //Опрашиваем коммутаторы по протоколу Telnet параллельно
                            auto r_tel = co_await telnet_pool_->execute_parallel_commands(retry_telnet,
                                                                                          config_.phase2_timeout,
                                                                                          config_.worker_concurrency);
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
                    continue;
                }

                // Фильтруем полученные FDB-таблицы строго по белому списку concentrator_white_macs_
                // и записываем в накопительную таблицу ConcentratorsFdbTable (с текущим timestamp)

                //Проверенные мас-адреса
                size_t valid_fdb_links = 0;

                //Для каждого результата опроса таблицы
                for (const auto& r : fdb_results) {
                    //Получить ссылку на устройство
                    const auto& dev = discovered_devices_.at(r.ip);
                    //Прочитать MAC-таблицу
                    auto entries = parser_->parse_fdb_output(dev.vendor_profile, r.raw_output);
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
