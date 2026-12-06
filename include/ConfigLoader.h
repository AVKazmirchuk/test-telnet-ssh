//
// Created by AKazmirchuk on 02.12.2026.
//

#ifndef TEST_TELNET_SSH_SOLUTION_CONFIGLOADER_H
#define TEST_TELNET_SSH_SOLUTION_CONFIGLOADER_H

#pragma once

#include <string>
#include <vector>

#include "DeviceWorkerTypes.h"
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/json_parser.hpp>



namespace net_discovery {
    // Внешние настройки сканирования из JSON: список TCP-портов и упорядоченный список профилей доступа
    struct ExternalCredentialsConfig  {
        std::vector<uint16_t> scan_ports = { 22, 23, 2200 };
        std::vector<CredentialProfile> profiles;
    };
    class ConfigLoader {
    public:

        static ExternalCredentialsConfig  load_from_json(const std::string& json_path) {

            //Объект чтения из JSON-файла
            ExternalCredentialsConfig  cfg;

            // Создаём корневой узел дерева свойств Boost.PropertyTree и загружаем в него структуру JSON-файла
            boost::property_tree::ptree root;
            boost::property_tree::read_json(json_path, root);

            // Если в файле задан массив scan_ports, заменяем дефолтный набор {22, 23, 2200} на порты пользователя
            if (auto ports_node = root.get_child_optional("scan_ports")) {
                //Очистить поле со значениями по умолчанию
                cfg.scan_ports.clear();
                //Для каждого значения
                for (const auto& p : *ports_node) {
                    //Получить номер порта
                    // Читаем значение порта как uint16_t (при ошибке парсинга вернётся значение по умолчанию 0, без выброса исключения)
                    uint16_t port = p.second.get_value<uint16_t>(0);
                    //Если номер приемлемый - добавить в структуру
                    if (port > 0) cfg.scan_ports.push_back(port);
                }
            }

            // Лямбда разбора одного JSON-объекта в CredentialProfile; флаг has_ip включает чтение целевого IP для исключений
            auto parse_entry = [](const boost::property_tree::ptree& node, bool has_ip) {
                //Профиль учёиных данных
                CredentialProfile prof;
                //Получить учётные данные текущего узла
                prof.username = node.get<std::string>("username", "");
                prof.password = node.get<std::string>("password", "");

                //Если адрес указан (должен быть учитан)
                if (has_ip) {
                    //Получить адрес
                    std::string ip_str = node.get<std::string>("ip", "");
                    //Если адрес непустой - записать в профиль
                    if (!ip_str.empty()) prof.target_ip = ip_str;
                }
                //Получить команду
                prof.initial_command = node.get<std::string>("config_command", "");
                //Получить имя. Если адрес указан - читать из единичных точных профилей. В противном случае - в общих
                // Читаем отображаемое имя профиля из поля "name"; если оно не задано в JSON, ставим метку по умолчанию ("override" или "profile")
                prof.profile_name = node.get<std::string>("name", has_ip ? "override" : "profile");
                //Читать протокол
                prof.protocol = node.get<std::string>("protocol", "");

                // Загружаем фразы-маркеры ошибок CLI, по которым воркеры отличают отказ свитча от валидного ответа
                if (auto err_node = node.get_child_optional("error_markers")) {
                    //Для каждого маркера
                    for (const auto& e : *err_node) {
                        //Получить значение
                        std::string marker = e.second.get_value<std::string>("");
                        //Если значение не пустое - добавить в профиль
                        if (!marker.empty()) prof.error_markers.push_back(marker);
                    }
                }
                //Вернуть профиль
                return prof;
            };

            // Сначала загружаем точечные переопределения (overrides), затем общие профили — это задаёт строгий приоритет проверки
            if (auto ov = root.get_child_optional("overrides")) {
                //Для каждого объекта
                for (const auto& item : *ov) {
                    //Заполнить профиль
                    cfg.profiles.push_back(parse_entry(item.second, true));
                }
            }
            if (auto pr = root.get_child_optional("profiles")) {
                //Для каждого объекта
                for (const auto& item : *pr) {
                    //Заполнить профиль
                    cfg.profiles.push_back(parse_entry(item.second, false));
                }
            }
            return cfg;
        }
    };
} // namespace net_discovery
#endif //TEST_TELNET_SSH_SOLUTION_CONFIGLOADER_H
