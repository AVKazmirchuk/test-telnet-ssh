//
// Created by AKazmirchuk on 02.12.2026.
//

#ifndef TEST_TELNET_SSH_SOLUTION_CONFIGLOADER_H
#define TEST_TELNET_SSH_SOLUTION_CONFIGLOADER_H

#pragma once
#include "DeviceWorkerTypes.h"
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/json_parser.hpp>



namespace net_discovery {
    struct ExternalCredentialsConfig  {
        std::vector<uint16_t> scan_ports = { 22, 23, 2200 };
        std::vector<CredentialProfile> profiles;
    };
    class ConfigLoader {
    public:
        static ExternalCredentialsConfig  load_from_json(const std::string& json_path) {
            ExternalCredentialsConfig  cfg;
            boost::property_tree::ptree root;
            boost::property_tree::read_json(json_path, root);
            if (auto ports_node = root.get_child_optional("scan_ports")) {
                cfg.scan_ports.clear();
                for (const auto& p : *ports_node) {
                    uint16_t port = p.second.get_value(uint16_t(0));
                    if (port > 0) cfg.scan_ports.push_back(port);
                }
            }
            auto parse_entry = [](const boost::property_tree::ptree& node, bool has_ip) {
                CredentialProfile prof;
                prof.username = node.get("username", "");
                prof.password = node.get("password", "");
                if (has_ip) {
                    std::string ip_str = node.get("ip", "");
                    if (!ip_str.empty()) prof.target_ip = ip_str;
                }
                prof.initial_command = node.get("config_command", "");
                prof.profile_name = node.get("name", has_ip ? "override" : "profile");

                prof.protocol = node.get("protocol", "");

                if (auto err_node = node.get_child_optional("error_markers")) {
                    for (const auto& e : *err_node) {
                        std::string marker = e.second.get_value("");
                        if (!marker.empty()) prof.error_markers.push_back(marker);
                    }
                }
                return prof;
            };
            if (auto ov = root.get_child_optional("overrides")) {
                for (const auto& item : *ov) {
                    cfg.profiles.push_back(parse_entry(item.second, true));
                }
            }
            if (auto pr = root.get_child_optional("profiles")) {
                for (const auto& item : *pr) {
                    cfg.profiles.push_back(parse_entry(item.second, false));
                }
            }
            return cfg;
        }
    };
} // namespace net_discovery
#endif //TEST_TELNET_SSH_SOLUTION_CONFIGLOADER_H
