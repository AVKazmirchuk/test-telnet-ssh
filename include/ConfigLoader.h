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

    struct ProtocolConfig {
        std::string name;
        std::vector<uint16_t> ports;
    };

    struct AuthCredential {
        std::string id, username, password;
    };

    struct VendorProfile {
        std::string id, display_name, prompt_user_for_telnet, prompt_password_for_telnet, error_auth_for_telnet;//TODO display_name не используется
        std::string pager_off_command, general_info_command, config_command, ping_template, fdb_command;
        std::vector<std::string> detect_keywords, prompts, error_markers;
        std::vector<std::string> reboot_methods;//TODO reboot_methods не используется
        uint32_t reboot_boot_wait_sec = 120;//TODO reboot_boot_wait_sec не используется. Вынести значение во внешний конфиг
        std::string reboot_profile_id;
        bool fragile_cli = false;
    };

    struct RebootProfile {
        std::string id;
        std::vector<std::string> methods;
        uint32_t boot_wait_sec = 90;//TODO вынести значение во внешний конфиг
    };

    struct DeviceOverride {
        std::string ip, vendor_id, credential_id, protocol;
    };

    //TODO все тайм-ауты вынести в одну группу. В будущем как и все настройки будут в таблице с описанием
    struct TimeoutsConfig {
        uint32_t post_scan_settle_ms = 60000;//TODO вынести значение во внешний конфиг
        uint32_t telnet_round_gap_ms = 5000;//TODO вынести значение во внешний конфиг
        uint32_t phase1_to_phase2_settle_ms = 6000;//TODO вынести значение во внешний конфиг
        uint32_t phase2_retry_pause_ms = 15000;//TODO вынести значение во внешний конфиг
        uint32_t auth_step_ms = 5000;//TODO auth_step_ms не используется. Вынести значение во внешний конфиг
        uint32_t cli_cmd_ms = 15000;//TODO cli_cmd_ms не используется. Вынести значение во внешний конфиг
    };

    struct ExternalAppConfig {
        uint32_t auth_retry_delay_ms = 2000;//TODO вынести значение во внешний конфиг
        std::string default_vendor = "mes";//TODO не должно быть всяких дефолтных производителей
        std::vector<ProtocolConfig> protocols;
        std::vector<AuthCredential> credentials;
        std::vector<DeviceOverride> overrides;
        std::vector<VendorProfile> vendors;
        std::vector<RebootProfile> reboot_profiles;
        TimeoutsConfig timeouts;



        std::vector<uint16_t> get_all_ports() const {
            std::vector<uint16_t> out;
            for (const auto& pr : protocols)
                for (uint16_t p : pr.ports) out.push_back(p);
            return out.empty() ? std::vector<uint16_t>{22, 23} : out;//TODO всё должно быть в конфиге
        }
    };

    class ConfigLoader {
    public:

        static ExternalAppConfig load_from_json(const std::string& path) {
            ExternalAppConfig cfg;
            boost::property_tree::ptree root;
            boost::property_tree::read_json(path, root);
            cfg.auth_retry_delay_ms = root.get<uint32_t>("auth_retry_delay_ms", 2000);//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
            cfg.default_vendor = root.get<std::string>("default_vendor", "mes");//TODO не должно быть всяких дефолтных производителей

            if (auto pr_node = root.get_child_optional("protocols")) {
                for (const auto& item : *pr_node) {
                    ProtocolConfig p;
                    p.name = item.second.get<std::string>("name", "");
                    if (auto ports_n = item.second.get_child_optional("ports"))
                        for (const auto& port_el : *ports_n)
                        {
                            uint16_t v = port_el.second.get_value<uint16_t>(0);
                            if ( v > 0) p.ports.push_back(v);
                        }

                    cfg.protocols.push_back(std::move(p));
                }
            }

            auto read_arr = [](const boost::property_tree::ptree& node, const std::string& key) {
                std::vector<std::string> res;
                if (auto child = node.get_child_optional(key))
                    for (const auto& entry : *child)
                    {
                        auto val = entry.second.get_value<std::string>("");
                        if ( !val.empty()) res.push_back(val);
                    }

                return res;
            };

            if (auto c_node = root.get_child_optional("credentials")) {
                for (const auto& item : *c_node) {
                    cfg.credentials.push_back({
                                                      item.second.get<std::string>("id", ""),
                                                      item.second.get<std::string>("username", ""),
                                                      item.second.get<std::string>("password", "")
                                              });
                }
            }

            if (auto rb_node = root.get_child_optional("reboot_profiles")) {
                for (const auto& item : *rb_node) {
                    cfg.reboot_profiles.push_back({
                                                          item.second.get<std::string>("id", ""),
                                                          read_arr(item.second, "methods"),
                                                          item.second.get<uint32_t>("boot_wait_sec", 90)//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
                                                  });
                }
            }

            if (auto tm_node = root.get_child_optional("timeouts")) {
                cfg.timeouts.post_scan_settle_ms = tm_node->get<uint32_t>("post_scan_settle_ms", 5000);//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
                cfg.timeouts.telnet_round_gap_ms = tm_node->get<uint32_t>("telnet_round_gap_ms", 5000);//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
                cfg.timeouts.phase1_to_phase2_settle_ms = tm_node->get<uint32_t>("phase1_to_phase2_settle_ms", 6000);//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
                cfg.timeouts.phase2_retry_pause_ms = tm_node->get<uint32_t>("phase2_retry_pause_ms", 15000);//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
                cfg.timeouts.auth_step_ms = tm_node->get<uint32_t>("auth_step_ms", 5000);//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
                cfg.timeouts.cli_cmd_ms = tm_node->get<uint32_t>("cli_cmd_ms", 15000);//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
            }

            if (auto o_node = root.get_child_optional("overrides")) {
                for (const auto& item : *o_node) {
                    cfg.overrides.push_back({
                                                    item.second.get<std::string>("ip", ""),
                                                    item.second.get<std::string>("vendor_id", ""),
                                                    item.second.get<std::string>("credential_id", ""),
                                                    item.second.get<std::string>("protocol", "")
                                            });
                }
            }

            if (auto v_node = root.get_child_optional("vendors")) {
                for (const auto& item : *v_node) {
                    const auto& n = item.second;
                    VendorProfile vp;
                    vp.id = n.get<std::string>("id", "");
                    vp.display_name = n.get<std::string>("display_name", "");
                    vp.prompt_user_for_telnet = n.get<std::string>("prompt_user_for_telnet", "");
                    vp.prompt_password_for_telnet = n.get<std::string>("prompt_password_for_telnet", "");
                    vp.error_auth_for_telnet = n.get<std::string>("error_auth_for_telnet", "");
                    vp.pager_off_command = n.get<std::string>("pager_off_command", "");
                    vp.general_info_command = n.get<std::string>("general_info_command", "");
                    vp.config_command = n.get<std::string>("config_command", "");
                    vp.ping_template = n.get<std::string>("ping_template", "ping {IP} count 1");//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
                    vp.fdb_command = n.get<std::string>("fdb_command", "show mac address-table");//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
                    vp.detect_keywords = read_arr(n, "detect_keywords");
                    vp.prompts = read_arr(n, "prompts");
                    vp.error_markers = read_arr(n, "error_markers");
                    vp.reboot_profile_id = n.get<std::string>("reboot_profile_id", "");
                    vp.fragile_cli = n.get<bool>("fragile_cli", false);
                    cfg.vendors.push_back(std::move(vp));
                }
            }

            return cfg;
        }
    };

} // namespace net_discovery
#endif //TEST_TELNET_SSH_SOLUTION_CONFIGLOADER_H
