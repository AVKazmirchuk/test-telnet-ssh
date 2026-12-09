//
// Created by AKazmirchuk on 02.12.2026.
//

#ifndef TEST_TELNET_SSH_SOLUTION_CONFIGLOADER_H
#define TEST_TELNET_SSH_SOLUTION_CONFIGLOADER_H

#pragma once

#include <string>
#include <vector>
#include <optional>

#include "DeviceWorkerTypes.h"
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/json_parser.hpp>



namespace net_discovery {

    struct AuthCredential {
        std::string id, username, password;
        std::vector<std::string> protocols;
    };

    struct VendorProfile {
        std::string id, display_name, protocol, config_command, ping_template, fdb_command;
        std::vector<std::string> detect_keywords, error_markers;
    };

    struct DeviceOverride {
        std::string ip, vendor_id, credential_id, protocol;
    };

    struct ExternalAppConfig {
        std::vector<uint16_t> scan_ports = {22, 23};
        uint32_t auth_retry_delay_ms = 2000;
        std::string default_vendor = "mes";
        std::vector<AuthCredential> credentials;
        std::vector<DeviceOverride> overrides;
        std::vector<VendorProfile> vendors;
    };

    // Внешние настройки сканирования из JSON: список TCP-портов и упорядоченный список профилей доступа
    struct ExternalCredentialsConfig  {
        std::vector<uint16_t> scan_ports = { 22, 23, 2200 };
        std::vector<CredentialProfile> profiles;
    };
    class ConfigLoader {
    public:

        static ExternalAppConfig load_from_json(const std::string& path) {
            ExternalAppConfig cfg;
            boost::property_tree::ptree root;
            boost::property_tree::read_json(path, root);
            cfg.auth_retry_delay_ms = root.get<uint32_t>("auth_retry_delay_ms", 2000);
            cfg.default_vendor = root.get<std::string>("default_vendor", "mes");

            auto read_str_list = [](const boost::property_tree::ptree& n, const std::string& key) {
                std::vector<std::string> out;
                if (auto ch = n.get_child_optional(key))
                    for (const auto& item : *ch)
                        if (auto s = item.second.get_value<std::string>(""); !s.empty()) out.push_back(s);
                return out;
            };

            if (auto p_node = root.get_child_optional("scan_ports")) {
                cfg.scan_ports.clear();
                for (const auto& p : *p_node)
                    if (uint16_t v = p.second.get_value<uint16_t>(0); v > 0) cfg.scan_ports.push_back(v);
            }
            if (auto c_node = root.get_child_optional("credentials"))
                for (const auto& item : *c_node)
                    cfg.credentials.push_back({item.second.get<std::string>("id", ""),
                                               item.second.get<std::string>("username", ""), item.second.get<std::string>("password", ""),
                                               read_str_list(item.second, "protocols")});
            if (auto o_node = root.get_child_optional("overrides"))
                for (const auto& item : *o_node)
                    cfg.overrides.push_back({item.second.get<std::string>("ip", ""),
                                             item.second.get<std::string>("vendor_id", ""), item.second.get<std::string>("credential_id", ""),
                                             item.second.get<std::string>("protocol", "ssh")});
            if (auto v_node = root.get_child_optional("vendors"))
                for (const auto& item : *v_node)
                    cfg.vendors.push_back({item.second.get<std::string>("id", ""),
                                           item.second.get<std::string>("display_name", ""), item.second.get<std::string>("protocol", "ssh"),
                                           item.second.get<std::string>("config_command", ""), item.second.get<std::string>("ping_template", "ping {IP} count 1"),
                                           item.second.get<std::string>("fdb_command", "show mac address-table"),
                                           read_str_list(item.second, "detect_keywords"), read_str_list(item.second, "error_markers")});
            return cfg;
        }
    };
} // namespace net_discovery
#endif //TEST_TELNET_SSH_SOLUTION_CONFIGLOADER_H
