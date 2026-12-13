//
// Created by Alexander on 20.11.2026.
//

#ifndef TEST_TELNET_SSH_SOLUTION_VENDORPARSER_H
#define TEST_TELNET_SSH_SOLUTION_VENDORPARSER_H

#pragma once
#include "Orchestrator.h"
#include <algorithm>
#include <boost/asio/ip/address_v4.hpp>
#include <cctype>
#include <cstdint>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace net_discovery {

// Профиль CLI-команд для конкретного производителя (легко сериализуется в JSON для Qt GUI)
    //struct VendorProfile {
    //    std::string id;                 // "eltex_mes", "eltex_esr", "snr", "tfortis"
    //    std::string display_name;
    //    std::string config_command;     // Команда чтения конфига и собственного MAC (Фаза 1)
    //    std::string ping_template;      // Шаблон пинга с плейсхолдером {IP} (Фаза 2)
    //    std::string fdb_command;        // Команда чтения MAC-таблицы (Фаза 2)
    //};

    // Универсальный парсер вывода CLI и менеджер профилей вендоров (Eltex, TFortis, SNR, UserGate).
    // Автоматически распознаёт производителя по тексту ответа, формирует вендор-зависимые команды
    // и преобразует сырые конфигурации и таблицы FDB/ARP в единые структуры данных Orchestrator
    class UniversalDeviceParser : public IDeviceOutputParser {
    private:

        // Словарь профилей оборудования: ключ — строковый ID вендора ("eltex_mes", "tfortis", "usergate" и т.д.),
        // значение — структура VendorProfile с набором CLI-команд для этого производителя
        // Хеш-таблица профилей вендоров (ключ — идентификатор вендора, например "eltex", "tfortis"):
        // обеспечивает мгновенный поиск O(1) без лишних сравнений строк
        std::vector<VendorProfile> ordered_profiles_;
        std::unordered_map<std::string, VendorProfile> profiles_;
        std::string default_vendor_;

        //Перевести все буквы в нижний регистр
        static std::string to_lower(std::string s) {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        // Парсинг MAC-адреса из любого формата (aa:bb:cc:dd:ee:ff, aa-bb-cc-dd-ee-ff, aabb.ccdd.eeff)
        // Парсит строковый MAC-адрес любого формата (':', '-', '.') в нормализованное 48-битное число внутри uint64_t (0 при ошибке)
        static std::optional<uint64_t> parse_mac_to_u64(const std::string& raw_mac) {
            //Резервируем строку для адреса
            std::string hex_only;
            hex_only.reserve(12);

            // Перебираем строку посимвольно, игнорируя разделители (':', '-', '.')
            for (char c : raw_mac) {
                //Если текущий символ является шестнадцатеричная цифра
                if (std::isxdigit(static_cast<unsigned char>(c))) {
                    //Добовляем к строке
                    hex_only.push_back(c);
                }
            }
            //Если размер строки не равен нужному
            if (hex_only.size() != 12) {
                //Завершаем с возвратом пустоты
                return std::nullopt;
            }
            try {
                //Преобразуем в число в 16-ой системы (беззнаковое 64-битное целое число по основанию 16)
                return std::stoull(hex_only, nullptr, 16);
            } catch (...) {
                return std::nullopt;
            }
        }

        // Преобразование длины префикса (например, 24) в 32-битную маску (0xFFFFFF00)
        // Преобразует длину префикса CIDR (например, 24) в 32-битную маску сети (0xFFFFFF00)
        static uint32_t prefix_to_mask(uint32_t prefix) noexcept {
            // Защита от сдвига на 32 бита (Undefined Behavior в C++): префикс /0 даёт нулевую маску
            if (prefix == 0) return 0;
            // Префикс /32 (или некорректное значение > 32) даёт полную маску из всех единиц (255.255.255.255)
            if (prefix >= 32) return 0xFFFFFFFFu;
            // Сдвигаем 32 единицы влево на количество хостовых бит (32 - prefix), заполняя младшие биты нулями
            return 0xFFFFFFFFu << (32 - prefix);
        }

        // Определение вендора по характерным маркерам в ответе CLI
        //TODO пересмотреть логику определения. Сейчас считается количество встретившихся ключевых слов
        std::string detect_vendor(const std::string& raw_output) const {
            std::string lower = to_lower(raw_output);
            std::string best_id = default_vendor_;
            size_t best_score = 0;

            for (const auto& prof : ordered_profiles_) {
                size_t score = 0;
                for (const auto& kw : prof.detect_keywords) {
                    if (!kw.empty() && lower.find(to_lower(kw)) != std::string::npos) {
                        ++score;
                    }
                }
                if (score > best_score) {
                    best_score = score;
                    best_id = prof.id;
                }
            }
            return best_id;
        }

    public:
        UniversalDeviceParser(std::vector<VendorProfile> profiles, std::string default_vendor = "mes")//TODO убрать. Вынести во внешний конфиг
                : ordered_profiles_(std::move(profiles)), default_vendor_(std::move(default_vendor)) {
            for (const auto& p : ordered_profiles_) {
                profiles_[p.id] = p;
            }
        }

        // Позволяет добавлять или переопределять профили вендоров из JSON / Qt GUI
        void register_profile(VendorProfile profile) {
            profiles_[profile.id] = std::move(profile);
        }

        /**
         * @brief Фаза 1: Разбор конфигурации и системной информации устройства
         */
        std::optional<ParsedDeviceConfig> parse_config_output(
                const std::string& ip,
                const std::string& raw_output) override
        {
            //Если вывод пустой - завершаем
            if (raw_output.empty()) {
                return std::nullopt;
            }

            //Результат разбора конфигурации одного устройства (выход парсера в Фазе 1)
            ParsedDeviceConfig cfg;
            //Назначаем адрес
            cfg.ip = ip;
            //Определяем производителя
            cfg.vendor_profile = detect_vendor(raw_output);

            // 1. Поиск собственного Base MAC (поддержка форматов xx:xx:xx:xx:xx:xx, xx-xx-..., xxxx.xxxx.xxxx)
            // Ищем строку рядом со словами "System MAC", "Base MAC", "MAC Address" или первый валидный MAC в шапке
            // TODO (оптимизация и точность): заменить слепой поиск по всему выводу на построчный поиск по ключевым словам вендора
            // ("System MAC", "Base ethernet MAC" и т.д.), чтобы не захватить случайный MAC из ACL или статического ARP раньше системного.
            // Регулярное выражение для поиска MAC в форматах xx:xx:xx:xx:xx:xx, xx-xx-xx-xx-xx-xx или xxxx.xxxx.xxxx
            std::regex mac_regex(R"(([0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}|([0-9a-fA-F]{4}\.){2}[0-9a-fA-F]{4})");
            // Структура для хранения найденного совпадения в строке
            std::smatch mac_match;
            // Ищем первое вхождение MAC-адреса во всём тексте вывода
            if (std::regex_search(raw_output, mac_match, mac_regex)) {
                // Преобразуем найденную строку MAC-адреса (mac_match.str(0)) в нормализованное 64-битное число
                if (auto parsed_mac = parse_mac_to_u64(mac_match.str(0))) {
                    // Сохраняем собственный базовый MAC-адрес устройства
                    cfg.base_mac = *parsed_mac;
                }
            }



            // 2. Поиск настроенных IP-адресов и масок (форматы: "ip address 10.10.10.1 255.255.255.0" и "10.10.10.1/24")
            std::unordered_set<uint64_t> unique_subnets;

            // Вариант А: IP + классическая маска ("ip address 10.10.10.1 255.255.255.0")
            // Регулярное выражение для классического формата Cisco/Eltex/SNR (IP и маска через пробел)
            std::regex ip_mask_regex(R"(ip\s+address\s+(\d+\.\d+\.\d+\.\d+)\s+(\d+\.\d+\.\d+\.\d+))", std::regex::icase);
            // Перебираем все найденные в конфиге пары IP + маска
            for (std::sregex_iterator it(raw_output.begin(), raw_output.end(), ip_mask_regex), end; it != end; ++it) {
                //Коды ошибок
                boost::system::error_code ec1, ec2;
                // Парсим строковые IP и маску в объекты IPv4 без выброса исключений
                auto addr = asio::ip::make_address_v4((*it)[1].str(), ec1);
                auto mask = asio::ip::make_address_v4((*it)[2].str(), ec2);
                //Если не было ошибок и маска ненулевая
                if (!ec1 && !ec2 && mask.to_uint() != 0) {
                    // Вычисляем адрес сети (IP & Mask) и упаковываем пару (сеть, маска) в 64-битный ключ дедупликации
                    uint32_t net_u32 = addr.to_uint() & mask.to_uint();
                    uint64_t key = (static_cast<uint64_t>(net_u32) << 32) | mask.to_uint();
                    // Добавляем подсеть в список, только если такая пара (сеть + маска) ещё не встречалась
                    // Вставляем 64-битный ключ подсети в множество: .second вернёт true, только если такой подсети ещё не было (защита от дубликатов)
                    if (unique_subnets.insert(key).second) {
                        // Добавляем подсеть в список
                        cfg.connected_subnets.push_back(SubnetTarget{ net_u32, mask.to_uint(), "Device: " + ip });
                    }
                }
            }

            // Вариант Б: IP + CIDR префикс ("ip address 10.10.10.1/24" — характерно для Eltex ESR и TFortis)
            // Поддерживает и "ip address 10.10.10.1/24", и "ip: 10.10.10.1/24", и "ipv4: 10.10.10.1/24"
            // Регулярное выражение для формата с длиной префикса через слэш (Eltex ESR, UserGate, Linux)
            std::regex ip_cidr_regex(R"((?:ip\s+address|ipv4|ip)\s*:?\s*(\d+\.\d+\.\d+\.\d+)/(\d{1,2}))", std::regex::icase);
            // Перебираем все найденные в конфиге пары IP + маска
            for (std::sregex_iterator it(raw_output.begin(), raw_output.end(), ip_cidr_regex), end; it != end; ++it) {
                //Код ошибки
                boost::system::error_code ec;
                // Парсим строковые IP и маску в объект IPv4 без выброса исключений
                auto addr = asio::ip::make_address_v4((*it)[1].str(), ec);
                uint32_t pref = static_cast<uint32_t>(std::stoul((*it)[2].str()));
                ////Если не было ошибок и префикс лежит в диапазоне от (0; 32]
                if (!ec && pref > 0 && pref <= 32) {
                    // Переводим длину префикса (например, 24) в 32-битную маску сети
                    uint32_t mask_u32 = prefix_to_mask(pref);
                    // Вычисляем адрес сети (IP & Mask) и упаковываем пару (сеть, маска) в 64-битный ключ дедупликации
                    uint32_t net_u32 = addr.to_uint() & mask_u32;
                    uint64_t key = (static_cast<uint64_t>(net_u32) << 32) | mask_u32;
                    // Добавляем подсеть в список, только если такая пара (сеть + маска) ещё не встречалась
                    // Вставляем 64-битный ключ подсети в множество: .second вернёт true, только если такой подсети ещё не было (защита от дубликатов)
                    if (unique_subnets.insert(key).second) {
                        // Добавляем подсеть в список
                        cfg.connected_subnets.push_back(SubnetTarget{ net_u32, mask_u32, "Device: " + ip });
                    }
                }
            }

            //поиск IP и маски TFortis
            // Отдельный поиск строк с IP-адресом и маской в табличном выводе команды "show switch" у TFortis
            std::regex tf_ip_re(R"(IP\s+Address\s*:\s*(\d+\.\d+\.\d+\.\d+))", std::regex::icase);
            std::regex tf_mask_re(R"(Subnet\s+Mask\s*:\s*(\d+\.\d+\.\d+\.\d+))", std::regex::icase);
            // Структура для хранения найденного совпадения в строке
            std::smatch m_ip, m_mask;
            // Если в выводе найдены и IP-адрес, и маска подсети, вычисляем адрес сети и добавляем в общий список
            // В отличие от L3-устройств, у TFortis в "show switch" только один управляющий интерфейс (IP и маска на разных строках), поэтому достаточно одиночного поиска без цикла
            if (std::regex_search(raw_output, m_ip, tf_ip_re) && std::regex_search(raw_output, m_mask, tf_mask_re)) {
                //Код ошибки
                boost::system::error_code e1, e2;
                // Парсим строковые IP и маску в объекты IPv4 без выброса исключений
                auto a = asio::ip::make_address_v4(m_ip[1].str(), e1);
                auto m = asio::ip::make_address_v4(m_mask[1].str(), e2);
                //Если не было ошибок и маска ненулевая
                if (!e1 && !e2 && m.to_uint() != 0) {
                    // Вычисляем адрес сети (IP & Mask) и упаковываем пару (сеть, маска) в 64-битный ключ дедупликации
                    uint32_t net = a.to_uint() & m.to_uint();
                    uint64_t k = (static_cast<uint64_t>(net) << 32) | m.to_uint();
                    // Добавляем подсеть в список, только если такая пара (сеть + маска) ещё не встречалась
                    // Вставляем 64-битный ключ подсети в множество: .second вернёт true, только если такой подсети ещё не было (защита от дубликатов)
                    if (unique_subnets.insert(k).second) {
                        // Добавляем подсеть в список
                        cfg.connected_subnets.push_back(SubnetTarget{ net, m.to_uint(), "Device: " + ip });
                    }
                }
            }

            // 3. Универсальные маркеры L3-маршрутизатора:
            // Более 1 локальной подсети ИЛИ наличие маршрутов (кроме дефолтного 0.0.0.0) / включённый ip routing
            // Поиск признаков реальной L3-маршрутизации: статические маршруты в конкретные подсети (исключая обычный
            // шлюз по умолчанию "ip route 0.0.0.0 0.0.0.0", который есть почти на каждом L2-свитче) или протоколы OSPF/BGP
            // Проверяем наличие в конфиге признаков динамической маршрутизации (OSPF/BGP) или статических маршрутов
            // (исключая дефолтный шлюз 0.0.0.0, который есть на любом обычном L2-коммутаторе)
            // Ищем хотя бы один статический маршрут в конкретную подсеть (исключая шлюзы по умолчанию 0.0.0.0)
            //Имеется статический маршрут
            bool has_static_routes = false;
            //Инициализируем поток
            std::istringstream cfg_stream(raw_output);
            //Инициализируем строку
            std::string cfg_line;
            //Пока строка читается
            while (std::getline(cfg_stream, cfg_line)) {
                // Находим первый непробельный символ (на случай отступов в конфиге)
                size_t pos = cfg_line.find_first_not_of(" \t\r");
                //Если непробельный символ найден и найдена строка "ip route "
                if (pos != std::string::npos && cfg_line.compare(pos, 9, "ip route ") == 0) {//TODO убрать. Вынести во внешний конфиг
                    // Если это не дефолтный шлюз 0.0.0.0 — значит устройство реально маршрутизирует трафик
                    if (cfg_line.find("0.0.0.0") == std::string::npos) {
                        //Устройство реально маршрутизирует трафик
                        has_static_routes = true;
                        break;
                    }
                }
            }

            // Проверяем наличие динамических протоколов маршрутизации (OSPF/BGP/RIP)
            bool has_dynamic_routing = (raw_output.find("router ospf") != std::string::npos) ||//TODO убрать. Вынести во внешний конфиг
                                       (raw_output.find("router bgp") != std::string::npos) ||//TODO убрать. Вынести во внешний конфиг
                                       (raw_output.find("router rip") != std::string::npos);//TODO убрать. Вынести во внешний конфиг

            // Устройство считается L3-маршрутизатором, если у него 2+ локальные подсети, статические маршруты или OSPF/BGP/RIP
            cfg.is_l3_router = (cfg.connected_subnets.size() >= 2) || has_static_routes || has_dynamic_routing;

            // Если собственный базовый MAC-адрес не найден — устройство не может участвовать в построении L2-топологии, отбрасываем его
            if (cfg.base_mac == 0) { return std::nullopt; }

            return cfg;
        }

        // Формирует готовую команду ping для провокации ARP: берёт шаблон из профиля вендора
        // (или стандартный "ping {IP} count 1", если вендор не найден) и подставляет целевой IP-адрес вместо "{IP}"
        // Собирает команду ping для провокации ARP: подставляет IP маяка вместо шаблона {IP} из профиля производителя
        std::string build_ping_command(const std::string& vendor, const std::string& target_ip) const override {
            //Искать профиль произодителя
            auto it = profiles_.find(vendor);
            //Если профиль найден - берём его шаблон. В противном случае - запасной вариант
            // Ищем шаблон пинга по идентификатору вендора; если профиль не зарегистрирован — берём запасной шаблон
            std::string tpl = (it != profiles_.end()) ? it->second.ping_template : "ping {IP} count 1";//TODO убрать. Вынести во внешний конфиг
            // Находим маркер "{IP}" (4 символа) и заменяем его на реальный адрес свободного маяка
            //Определить маркер-заполнитель
            size_t pos = tpl.find("{IP}");//TODO убрать. Вынести во внешний конфиг
            //Если маркер найден
            if (pos != std::string::npos) {
                //Заменить его на адрес маяка
                tpl.replace(pos, 4, target_ip);
            }
            //Возвращаем результат
            return tpl;
        }

        // Возвращает вендор-зависимую команду чтения таблицы MAC-адресов (FDB) или ARP из профиля производителя
        // (если профиль не найден, возвращает стандартную команду "show mac address-table")
        std::string build_fdb_command(const std::string& vendor) const override {
            //Искать профиль произодителя
            auto it = profiles_.find(vendor);
            //Если профиль найден - берём его шаблон. В противном случае - запасной вариант. Возвращаем результат
            return (it != profiles_.end()) ? it->second.fdb_command : "show mac address-table";//TODO убрать. Вынести во внешний конфиг
        }

        /**
         * @brief Фаза 2: Универсальный построчный парсер MAC-таблиц (Eltex / SNR / TFortis)
         */
        /*std::vector<ParsedFdbEntry> parse_fdb_output(
                const std::string& vendor,
                const std::string& raw_output) override
        {
            //Контейнер записей fdb
            std::vector<ParsedFdbEntry> entries;
            //Инициализируем поток выводом
            std::istringstream stream(raw_output);
            //Текущая строка
            std::string line;


            // Для межсетевого экрана UserGate разбираем ARP-таблицу формата: IP-адрес | MAC-адрес | Имя_интерфейса
            if (vendor == "usergate") {
                // Парсинг строк ARP UserGate: IP | MAC | Interface (например, "port1.10" или "eth0")
                // Регулярное выражение для захвата IP (группа 1), MAC (группа 2) и интерфейса (группа 4)
                std::regex ug_arp_regex(
                        R"((\d+\.\d+\.\d+\.\d+)\s+(([0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2})\s+(\S+))"
                );
                //Пока поток читается
                while (std::getline(stream, line)) {
                    // Структура для хранения найденного совпадения в строке
                    std::smatch m;
                    //Если в строке найдено
                    if (std::regex_search(line, m, ug_arp_regex)) {
                        //Получаем мас-адрес
                        auto mac_opt = parse_mac_to_u64(m[2].str());
                        //Если значения нет - продолжаем со следующей строчки
                        if (!mac_opt.has_value()) continue;

                        //Получаем имя интерфейса
                        std::string iface_name = m[4].str();
                        // Если интерфейс вида "port1.10" или "vlan10", можно извлечь тег VLAN после точки
                        // Если интерфейс тегированный (например, "port1.10"), извлекаем номер VLAN после точки
                        uint16_t vlan = 0;
                        size_t dot_pos = iface_name.find('.');
                        //Если точка найдена - интерфейс тегированный
                        if (dot_pos != std::string::npos) {
                            try {
                                //Получаем номер вилана
                                vlan = static_cast<uint16_t>(std::stoul(iface_name.substr(dot_pos + 1)));
                            } catch (...) {}
                        }
                        //Добавляем в контейнер записей fdb
                        entries.push_back(ParsedFdbEntry{ vlan, iface_name, *mac_opt });
                    }
                }
                return entries;
            }

            if (vendor == "tfortis") {
                // Формат вывода show fdb у TFortis: <Индекс/VLAN> <MAC-адрес> <Имя порта>
                std::regex tf_fdb_re(R"(^\s*\d+\s+(([0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2})\s+([^\r\n]+))");
                //Пока поток читается
                while (std::getline(stream, line)) {
                    // Структура для хранения найденного совпадения в строке
                    std::smatch m;
                    //Если в строке найдено
                    if (std::regex_search(line, m, tf_fdb_re)) {
                        // Группа 1 — полный MAC-адрес (группа 2 — внутренний последний октет)
                        //Получаем мас-адрес
                        auto mac_opt = parse_mac_to_u64(m[1].str());
                        //Если значения нет - продолжаем со следующей строчки
                        if (!mac_opt.has_value()) continue;

                        // Группа 3 — имя порта; обрезаем возможные пробелы в конце строки
                        //Получаем имя порта
                        std::string port_name = m[3].str();
                        //Обрезаем возможные пробелы в конце строки
                        size_t last = port_name.find_last_not_of(" \t\r\n");
                        if (last != std::string::npos) port_name.erase(last + 1);

                        // Пропускаем служебные записи самого процессора коммутатора
                        std::string low_p = to_lower(port_name);
                        if (low_p == "cpu" || low_p == "self" || low_p == "0") continue;

                        //Добавляем в контейнер записей fdb
                        entries.push_back(ParsedFdbEntry{ 0, port_name, *mac_opt });
                    }
                }
                return entries;
            }


            // Типичные строки таблиц FDB у Eltex, SNR и TFortis:
            // Eltex MES: "  10    68:13:e2:da:31:40    gi1/0/24     dynamic"
            // SNR:       "  10    68-13-e2-da-31-40    DYNAMIC      Ethernet1/0/24"
            // TFortis:   "  10    68:13:e2:da:31:40    Port 8       Dynamic"
            // Универсальный шаблон строки FDB: VLAN (группа 1), MAC любого формата (группа 2), далее 3-я и опционально 4-я колонки
            std::regex row_regex(
                    R"(^\s*(\d{1,4})\s+(([0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}|([0-9a-fA-F]{4}\.){2}[0-9a-fA-F]{4})\s+(\S+)(?:\s+(\S+))?)"
            );

            //Пока поток читается
            while (std::getline(stream, line)) {
                // Структура для хранения найденного совпадения в строке
                std::smatch m;
                //Если в строке найдено
                if (std::regex_search(line, m, row_regex)) {
                    // Преобразуем номер VLAN из 1-й группы в беззнаковое 16-битное число
                    uint16_t vlan = static_cast<uint16_t>(std::stoul(m[1].str()));
                    // Переводим MAC-адрес из 2-й группы в 64-битное число; некорректные строки пропускаем
                    auto mac_opt = parse_mac_to_u64(m[2].str());
                    //Если значения нет - продолжаем со следующей строчки
                    if (!mac_opt.has_value()) {
                        continue;
                    }

                    // Определяем, в какой колонке лежит имя порта (у Eltex сразу после MAC, у SNR — после слова DYNAMIC)
                    // Берём две колонки после MAC: у Eltex/Cisco порт лежит в 3-й, у SNR после слова DYNAMIC/STATIC в 4-й
                    std::string col3 = m[5].str();
                    std::string col4 = m[6].matched ? m[6].str() : "";
                    std::string lower_col3 = to_lower(col3);
                    std::string port_name = col3;
                    // Если в 3-й колонке указан тип записи (dynamic/static/secure), переключаем имя порта на 4-ю колонку
                    if ((lower_col3 == "dynamic" || lower_col3 == "static" || lower_col3 == "secure") && !col4.empty()) {
                        port_name = col4;
                    }
                    // Игнорируем служебные CPU-записи самого коммутатора
                    std::string lower_port = to_lower(port_name);
                    // Отбрасываем системные MAC-записи самого процессора коммутатора (cpu, self, 0)
                    if (lower_port == "cpu" || lower_port == "self" || lower_port == "0") {
                        continue;
                    }
                    //Добавляем в контейнер записей fdb
                    entries.push_back(ParsedFdbEntry{ vlan, port_name, *mac_opt });
                }
            }
            return entries;
        }
         */

        std::vector<ParsedFdbEntry> parse_fdb_output(const std::string&, const std::string& raw) override {
            std::vector<ParsedFdbEntry> out;
            std::istringstream ss(raw);
            std::string line;
            std::regex re_arp(R"((\d+\.\d+\.\d+\.\d+)\s+(([0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2})\s+(\S+))");
            std::regex re_std(R"(^\s*(\d{1,4})\s+(([0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}|([0-9a-fA-F]{4}\.){2}[0-9a-fA-F]{4})\s+(\S+)(?:\s+(\S+))?)");
            std::regex re_novlan(R"(^\s*\d+\s+(([0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2})\s+([^\r\n]+))");



            while (std::getline(ss, line)) {
                std::smatch m;
                if (std::regex_search(line, m, re_arp)) {
                    if (auto mac = parse_mac_to_u64(m[2].str())) {
                        std::string iface = m[4].str();
                        uint16_t vlan = 0;
                        if (auto dot = iface.find('.'); dot != std::string::npos)
                            try { vlan = static_cast<uint16_t>(std::stoul(iface.substr(dot + 1))); } catch (...) {}
                        out.push_back({vlan, iface, *mac});
                    }
                } else if (std::regex_search(line, m, re_std)) {
                    if (auto mac = parse_mac_to_u64(m[2].str())) {
                        std::string p3 = m[5].str(), p4 = m[6].matched ? m[6].str() : "", low3 = to_lower(p3);
                        std::string port = ((low3 == "dynamic" || low3 == "static" || low3 == "secure") && !p4.empty()) ? p4 : p3;//TODO убрать. Вынести во внешний конфиг
                        std::string low_p = to_lower(port);
                        if (low_p != "cpu" && low_p != "self" && low_p != "0")//TODO убрать. Вынести во внешний конфиг
                            out.push_back({static_cast<uint16_t>(std::stoul(m[1].str())), port, *mac});
                    }
                } else if (std::regex_search(line, m, re_novlan)) {
                    if (auto mac = parse_mac_to_u64(m[1].str())) {
                        std::string port = m[3].str();
                        if (auto last = port.find_last_not_of(" \t\r\n"); last != std::string::npos) port.erase(last + 1);
                        std::string low_p = to_lower(port);
                        if (low_p != "cpu" && low_p != "self" && low_p != "0")//TODO убрать. Вынести во внешний конфиг
                            out.push_back({0, port, *mac});
                    }
                }
            }
            return out;
        }

    };
} // namespace net_discovery

#endif //TEST_TELNET_SSH_SOLUTION_VENDORPARSER_H
