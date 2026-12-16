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
        std::string pager_off_command, pager_prompt, general_info_command, config_command, ping_template, fdb_command, exit_command;
        std::vector<std::string> detect_keywords, prompts, error_markers;
        std::string reboot_profile_id;
        bool fragile_cli = false;
    };

    struct RebootProfile {
        std::string id;
        std::string method;          // "http_digest", "http_basic", ...
        uint16_t port = 80;
        std::string probe_uri;
        std::string probe_signature;
        std::string default_realm;
        std::string reboot_method = "POST";
        std::string reboot_uri;
        std::string reboot_body;
        std::string content_type = "application/x-www-form-urlencoded";
        std::vector<std::string> success_statuses = {"200", "302"};
        uint32_t boot_wait_sec = 120;
    };

    struct DeviceOverride {
        std::string ip, vendor_id, credential_id, protocol;
    };

    //TODO все тайм-ауты вынести в одну группу. В будущем как и все настройки будут в таблице с описанием
    struct TimeoutsConfig {
        uint32_t scan_port_ms = 800, post_scan_settle_ms = 60000, auth_retry_delay_ms = 2000;
        uint32_t ssh_connect_retry_ms = 1500, phase1_session_ms = 25000, phase1_to_phase2_settle_ms = 6000;
        uint32_t fdb_warmup_delay_ms = 2500, phase2_session_ms = 40000, phase2_retry_pause_ms = 15000;
        uint32_t telnet_init_delay_ms = 350, telnet_step_delay_ms = 400, telnet_char_pace_ms = 20;
        uint32_t telnet_auth_step_ms = 5000, telnet_cli_cmd_ms = 15000, telnet_cli_quiet_ms = 1500;
        uint32_t telnet_exit_wait_ms = 3500, telnet_round_gap_ms = 5000;
        uint32_t web_reboot_http_ms = 15000, web_reboot_retry_ms = 2000;

        //unt32_t auth_step_ms = 5000;//TODO auth_step_ms не используется. Вынести значение во внешний конфиг
        //uint32_t cli_cmd_ms = 15000;//TODO cli_cmd_ms не используется. Вынести значение во внешний конфиг
    };

    struct LimitsConfig {
        size_t scanner_concurrency = 64, ssh_max_workers = 20, telnet_max_workers = 4;
        int phase2_max_retries = 2;
        size_t max_fragile_reboots = 60;
        uint16_t min_subnet_prefix = 20, max_subnet_prefix = 30;
        int phase2_reboot_on_attempt = 2;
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
        LimitsConfig limits;

        std::string ssh_kex_methods = "diffie-hellman-group-exchange-sha256,diffie-hellman-group14-sha256,diffie-hellman-group14-sha1,diffie-hellman-group1-sha1,diffie-hellman-group-exchange-sha1";
        std::string ssh_hostkey_methods = "rsa-sha2-512,rsa-sha2-256,ssh-rsa,ecdsa-sha2-nistp256";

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
                    const auto& n = item.second;
                    RebootProfile rp;
                    rp.id = n.get<std::string>("id", "");
                    rp.method = n.get<std::string>("method", "");
                    rp.port = n.get<uint16_t>("port", 80);
                    rp.probe_uri = n.get<std::string>("probe_uri", "");
                    rp.probe_signature = n.get<std::string>("probe_signature", "");
                    rp.default_realm = n.get<std::string>("default_realm", "");
                    rp.reboot_method = n.get<std::string>("reboot_method", "POST");
                    rp.reboot_uri = n.get<std::string>("reboot_uri", "");
                    rp.reboot_body = n.get<std::string>("reboot_body", "");
                    rp.content_type = n.get<std::string>("content_type", "application/x-www-form-urlencoded");
                    auto statuses = read_arr(n, "success_statuses");
                    if (!statuses.empty()) rp.success_statuses = std::move(statuses);
                    rp.boot_wait_sec = n.get<uint32_t>("boot_wait_sec", 120);
                    cfg.reboot_profiles.push_back(std::move(rp));
                }
            }

            auto tm_node = root.get_child_optional("timeouts_ms");
            if (!tm_node) tm_node = root.get_child_optional("timeouts"); // совместимость со старым ключом
            if (tm_node) {
                auto& t = cfg.timeouts;
                t.scan_port_ms = tm_node->get<uint32_t>("scan_port_ms", t.scan_port_ms);
                t.post_scan_settle_ms = tm_node->get<uint32_t>("post_scan_settle_ms", t.post_scan_settle_ms);
                t.auth_retry_delay_ms = tm_node->get<uint32_t>("auth_retry_delay_ms", t.auth_retry_delay_ms);
                t.ssh_connect_retry_ms = tm_node->get<uint32_t>("ssh_connect_retry_ms", t.ssh_connect_retry_ms);
                t.phase1_session_ms = tm_node->get<uint32_t>("phase1_session_ms", t.phase1_session_ms);
                t.phase1_to_phase2_settle_ms = tm_node->get<uint32_t>("phase1_to_phase2_settle_ms", t.phase1_to_phase2_settle_ms);
                t.fdb_warmup_delay_ms = tm_node->get<uint32_t>("fdb_warmup_delay_ms", t.fdb_warmup_delay_ms);
                t.phase2_session_ms = tm_node->get<uint32_t>("phase2_session_ms", t.phase2_session_ms);
                t.phase2_retry_pause_ms = tm_node->get<uint32_t>("phase2_retry_pause_ms", t.phase2_retry_pause_ms);
                t.telnet_init_delay_ms = tm_node->get<uint32_t>("telnet_init_delay_ms", t.telnet_init_delay_ms);
                t.telnet_step_delay_ms = tm_node->get<uint32_t>("telnet_step_delay_ms", t.telnet_step_delay_ms);
                t.telnet_char_pace_ms = tm_node->get<uint32_t>("telnet_char_pace_ms", t.telnet_char_pace_ms);
                t.telnet_auth_step_ms = tm_node->get<uint32_t>("telnet_auth_step_ms", t.telnet_auth_step_ms);
                t.telnet_cli_cmd_ms = tm_node->get<uint32_t>("telnet_cli_cmd_ms", t.telnet_cli_cmd_ms);
                t.telnet_cli_quiet_ms = tm_node->get<uint32_t>("telnet_cli_quiet_ms", t.telnet_cli_quiet_ms);
                t.telnet_exit_wait_ms = tm_node->get<uint32_t>("telnet_exit_wait_ms", t.telnet_exit_wait_ms);
                t.telnet_round_gap_ms = tm_node->get<uint32_t>("telnet_round_gap_ms", t.telnet_round_gap_ms);
                t.web_reboot_http_ms = tm_node->get<uint32_t>("web_reboot_http_ms", t.web_reboot_http_ms);
                t.web_reboot_retry_ms = tm_node->get<uint32_t>("web_reboot_retry_ms", t.web_reboot_retry_ms);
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
                    vp.pager_prompt = n.get<std::string>("pager_prompt", "");
                    vp.general_info_command = n.get<std::string>("general_info_command", "");
                    vp.config_command = n.get<std::string>("config_command", "");
                    vp.ping_template = n.get<std::string>("ping_template", "ping {IP} count 1");//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
                    vp.fdb_command = n.get<std::string>("fdb_command", "show mac address-table");//TODO вынести значение во внешний конфиг. Всё должно быть в конфиге
                    vp.exit_command = n.get<std::string>("exit_command", "");
                    vp.detect_keywords = read_arr(n, "detect_keywords");
                    vp.prompts = read_arr(n, "prompts");
                    vp.error_markers = read_arr(n, "error_markers");
                    vp.reboot_profile_id = n.get<std::string>("reboot_profile_id", "");
                    vp.fragile_cli = n.get<bool>("fragile_cli", false);
                    cfg.vendors.push_back(std::move(vp));
                }
            }

            if (auto tm = root.get_child_optional("timeouts_ms")) {
                auto& t = cfg.timeouts;
                t.scan_port_ms = tm->get<uint32_t>("scan_port_ms", t.scan_port_ms);
                t.post_scan_settle_ms = tm->get<uint32_t>("post_scan_settle_ms", t.post_scan_settle_ms);
                // ... аналогично остальные поля из TimeoutsConfig
            }
            if (auto lm = root.get_child_optional("limits")) {
                auto& l = cfg.limits;
                l.scanner_concurrency = lm->get<size_t>("scanner_concurrency", l.scanner_concurrency);
                l.ssh_max_workers = lm->get<size_t>("ssh_max_workers", l.ssh_max_workers);
                l.telnet_max_workers = lm->get<size_t>("telnet_max_workers", l.telnet_max_workers);
                l.phase2_max_retries = lm->get<int>("phase2_max_retries", l.phase2_max_retries);
                l.max_fragile_reboots = lm->get<size_t>("max_fragile_reboots", l.max_fragile_reboots);
                l.min_subnet_prefix = lm->get<uint16_t>("min_subnet_prefix", l.min_subnet_prefix);
                l.max_subnet_prefix = lm->get<uint16_t>("max_subnet_prefix", l.max_subnet_prefix);
            }

            if (auto rb_node = root.get_child_optional("reboot_profiles")) {
                for (const auto& item : *rb_node) {
                    const auto& n = item.second;
                    RebootProfile rp;
                    rp.id = n.get<std::string>("id", "");
                    rp.method = n.get<std::string>("method", "");
                    rp.port = n.get<uint16_t>("port", 80);
                    rp.probe_uri = n.get<std::string>("probe_uri", "");
                    rp.probe_signature = n.get<std::string>("probe_signature", "");
                    rp.default_realm = n.get<std::string>("default_realm", "");
                    rp.reboot_method = n.get<std::string>("reboot_method", "POST");
                    rp.reboot_uri = n.get<std::string>("reboot_uri", "");
                    rp.reboot_body = n.get<std::string>("reboot_body", "");
                    rp.content_type = n.get<std::string>("content_type", "application/x-www-form-urlencoded");
                    auto statuses = read_arr(n, "success_statuses");
                    if (!statuses.empty()) rp.success_statuses = std::move(statuses);
                    rp.boot_wait_sec = n.get<uint32_t>("boot_wait_sec", 120);
                    cfg.reboot_profiles.push_back(std::move(rp));
                }
            }

            cfg.ssh_kex_methods = root.get<std::string>("ssh_kex_methods", cfg.ssh_kex_methods);
            cfg.ssh_hostkey_methods = root.get<std::string>("ssh_hostkey_methods", cfg.ssh_hostkey_methods);

            return cfg;
        }
    };

} // namespace net_discovery
#endif //TEST_TELNET_SSH_SOLUTION_CONFIGLOADER_H
