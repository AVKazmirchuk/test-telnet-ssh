//
// Created by AKazmirchuk on 02.12.2026.
//

#ifndef TEST_TELNET_SSH_SOLUTION_CONFIGLOADER_H
#define TEST_TELNET_SSH_SOLUTION_CONFIGLOADER_H

#pragma once

#include <string>
#include <vector>
#include <optional>
#include <filesystem>
#include <fstream>
#include <unordered_set>
#include <map>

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
        std::string id, prompt_user_for_telnet, prompt_password_for_telnet, error_auth_for_telnet;
        std::string pager_off_command, pager_prompt, general_info_command, config_command, ping_template, fdb_command, exit_command;
        std::vector<std::string> detect_keywords, prompts, error_markers;
        std::string reboot_profile_id;
        std::string display_name;
        bool fragile_cli = false;
    };

    struct RebootProfile {
        std::string id;
        std::string method;          // "http_digest", "http_basic", ...
        uint16_t port{};
        std::string probe_uri;
        std::string probe_signature;
        std::string default_realm;
        std::string reboot_method = "";
        std::string reboot_uri;
        std::string reboot_body;
        std::string content_type = "";
        std::vector<std::string> success_statuses;
        uint32_t boot_wait_sec{};
    };

    struct DeviceOverride {
        std::string ip, vendor_id, credential_id, protocol;
    };

    struct TimeoutsConfig {
        uint32_t scan_port_ms{}, post_scan_settle_ms{}, auth_retry_delay_ms{};
        uint32_t ssh_connect_retry_ms{}, phase1_session_ms{}, phase1_to_phase2_settle_ms{};
        uint32_t fdb_warmup_delay_ms{}, phase2_session_ms{}, phase2_retry_pause_ms{};
        uint32_t telnet_init_delay_ms{}, telnet_step_delay_ms{}, telnet_char_pace_ms{};
        uint32_t telnet_auth_step_ms{}, telnet_cli_cmd_ms{}, telnet_cli_quiet_ms{};
        uint32_t telnet_exit_wait_ms{}, telnet_round_gap_ms{};
        uint32_t web_reboot_http_ms{}, web_reboot_retry_ms{};


    };

    struct LimitsConfig {
        size_t scanner_concurrency{}, ssh_max_workers{}, telnet_max_workers{};
        int phase2_max_retries{};
        size_t max_fragile_reboots{};
        uint16_t min_subnet_prefix{}, max_subnet_prefix{};
        int phase2_reboot_on_attempt{};
    };

    struct SshConfig {
        std::string kex_methods;
        std::string hostkey_methods;
    };

    struct ExternalAppConfig {
        std::vector<ProtocolConfig> protocols;
        std::vector<AuthCredential> credentials;
        std::vector<DeviceOverride> overrides;
        std::vector<VendorProfile> vendors;
        std::vector<RebootProfile> reboot_profiles;
        TimeoutsConfig timeouts;
        LimitsConfig limits;

        SshConfig ssh;

        std::vector<uint16_t> get_all_ports() const {
            std::vector<uint16_t> out;
            for (const auto& pr : protocols) {
                for (uint16_t p : pr.ports) {
                    if (std::find(out.begin(), out.end(), p) == out.end()) {
                        out.push_back(p);
                    }
                }
            }
            return out;
        }
    };



    class ConfigLoader {
    public:


        static std::filesystem::path get_cache_path(const std::string& cfg_path) {
            std::filesystem::path p(cfg_path);
            return p.parent_path() / "discovered_cache.json";
        }

        static void load_cache(const std::string& cfg_path, ExternalAppConfig& cfg) {
            auto cache_file = get_cache_path(cfg_path);
            std::error_code ec;
            if (!std::filesystem::exists(cache_file, ec)) return;

            std::unordered_set<std::string> existing_ips;
            for (const auto& ov : cfg.overrides) {
                existing_ips.insert(ov.ip);
            }

            try {
                boost::property_tree::ptree root;
                boost::property_tree::read_json(cache_file.string(), root);
                if (auto devs = root.get_child_optional("devices")) {
                    for (const auto& item : *devs) {
                        const auto& n = item.second;
                        DeviceOverride ov;
                        ov.ip = n.get<std::string>("ip", "");
                        ov.vendor_id = n.get<std::string>("vendor_id", "");
                        ov.credential_id = n.get<std::string>("credential_id", "");
                        ov.protocol = n.get<std::string>("protocol", "");
                        if (!ov.ip.empty() && !ov.vendor_id.empty() && !ov.credential_id.empty() &&
                            existing_ips.insert(ov.ip).second) {
                            cfg.overrides.push_back(std::move(ov));
                        }
                    }
                }
            } catch (...) {
                // Если файл кэша повреждён — игнорируем и работаем по полному перебору
            }
        }

        template <typename MapT>
        static void save_cache(const std::string& path, const MapT& found) {
            if (found.empty()) return;
            namespace pt = boost::property_tree;
            std::map<std::string, pt::ptree> store;
            auto file = get_cache_path(path);
            std::error_code ec;
            if (std::filesystem::exists(file, ec)) {
                try {
                    pt::ptree prev;
                    pt::read_json(file.string(), prev);
                    if (auto arr = prev.get_child_optional("devices")) {
                        for (const auto& el : *arr) {
                            auto addr = el.second.get<std::string>("ip", "");
                            if (!addr.empty()) store[addr] = el.second;
                        }
                    }
                } catch (...) {}
            }
            for (const auto& [addr, info] : found) {
                if (info.matched_profile.id.empty() || info.vendor_profile.empty()) continue;
                pt::ptree rec;
                rec.put("ip", info.ip);
                rec.put("vendor_id", info.vendor_profile);
                rec.put("credential_id", info.matched_profile.id);
                rec.put("protocol", info.matched_profile.protocol);
                rec.put("port", info.access_port);
                std::ostringstream hex_mac;
                hex_mac << "0x" << std::hex << info.base_mac;
                rec.put("base_mac", hex_mac.str());
                store[info.ip] = std::move(rec);
            }
            pt::ptree out, list;
            for (auto& [addr, rec] : store) list.push_back({"", std::move(rec)});
            out.add_child("devices", std::move(list));
            pt::write_json(file.string(), out);
        }

        template <typename DeviceMap, typename FdbVec>
        static void save_fdb_snapshot(const std::string& cfg_path,
                                      const DeviceMap& discovered_devices,
                                      const FdbVec& fdb_records) {
            boost::property_tree::ptree root;

            boost::property_tree::ptree switches_list;
            for (const auto& [ip, dev] : discovered_devices) {
                boost::property_tree::ptree node;
                node.put("ip", dev.ip);
                node.put("vendor", dev.vendor_profile);
                std::ostringstream mac_ss;
                mac_ss << "0x" << std::hex << dev.base_mac;
                node.put("base_mac", mac_ss.str());
                switches_list.push_back(std::make_pair("", std::move(node)));
            }
            root.add_child("switches", std::move(switches_list));

            boost::property_tree::ptree records_list;
            for (const auto& r : fdb_records) {
                boost::property_tree::ptree item;
                item.put("switch_ip", r.local_switch_ip);
                std::ostringstream smac, nmac;
                smac << "0x" << std::hex << r.local_base_mac;
                nmac << "0x" << std::hex << r.neighbor_mac;
                item.put("switch_mac", smac.str());
                item.put("port", r.port_name);
                item.put("vlan", r.vlan_tag);
                item.put("neighbor_mac", nmac.str());
                records_list.push_back(std::make_pair("", std::move(item)));
            }
            root.add_child("fdb_records", std::move(records_list));

            auto snap_file = std::filesystem::path(cfg_path).parent_path() / "fdb_snapshot.json";
            boost::property_tree::write_json(snap_file.string(), root);
        }

        static ExternalAppConfig load_from_json(const std::string& path) {
            ExternalAppConfig cfg;
            boost::property_tree::ptree root;
            boost::property_tree::read_json(path, root);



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
                    rp.port = n.get<uint16_t>("port", 0);
                    rp.probe_uri = n.get<std::string>("probe_uri", "");
                    rp.probe_signature = n.get<std::string>("probe_signature", "");
                    rp.default_realm = n.get<std::string>("default_realm", "");
                    rp.reboot_method = n.get<std::string>("reboot_method", "");
                    rp.reboot_uri = n.get<std::string>("reboot_uri", "");
                    rp.reboot_body = n.get<std::string>("reboot_body", "");
                    rp.content_type = n.get<std::string>("content_type", "");
                    auto statuses = read_arr(n, "success_statuses");
                    if (!statuses.empty()) rp.success_statuses = std::move(statuses);
                    rp.boot_wait_sec = n.get<uint32_t>("boot_wait_sec", 0);
                    cfg.reboot_profiles.push_back(std::move(rp));
                }
            }

            auto tm_node = root.get_child_optional("timeouts_ms");

            if (auto t_node = root.get_child_optional("timeouts")) {
                cfg.timeouts.scan_port_ms = t_node->get<uint32_t>("scan_port_ms", 0);
                cfg.timeouts.post_scan_settle_ms = t_node->get<uint32_t>("post_scan_settle_ms", 0);
                cfg.timeouts.auth_retry_delay_ms = t_node->get<uint32_t>("auth_retry_delay_ms", 0);
                cfg.timeouts.ssh_connect_retry_ms = t_node->get<uint32_t>("ssh_connect_retry_ms", 0);
                cfg.timeouts.phase1_session_ms = t_node->get<uint32_t>("phase1_session_ms", 0);
                cfg.timeouts.phase1_to_phase2_settle_ms = t_node->get<uint32_t>("phase1_to_phase2_settle_ms", 0);
                cfg.timeouts.fdb_warmup_delay_ms = t_node->get<uint32_t>("fdb_warmup_delay_ms", 0);
                cfg.timeouts.phase2_session_ms = t_node->get<uint32_t>("phase2_session_ms", 0);
                cfg.timeouts.phase2_retry_pause_ms = t_node->get<uint32_t>("phase2_retry_pause_ms", 0);
                cfg.timeouts.telnet_init_delay_ms = t_node->get<uint32_t>("telnet_init_delay_ms", 0);
                cfg.timeouts.telnet_step_delay_ms = t_node->get<uint32_t>("telnet_step_delay_ms", 0);
                cfg.timeouts.telnet_char_pace_ms = t_node->get<uint32_t>("telnet_char_pace_ms", 0);
                cfg.timeouts.telnet_auth_step_ms = t_node->get<uint32_t>("telnet_auth_step_ms", 0);
                cfg.timeouts.telnet_cli_cmd_ms = t_node->get<uint32_t>("telnet_cli_cmd_ms", 0);
                cfg.timeouts.telnet_cli_quiet_ms = t_node->get<uint32_t>("telnet_cli_quiet_ms", 0);
                cfg.timeouts.telnet_exit_wait_ms = t_node->get<uint32_t>("telnet_exit_wait_ms", 0);
                cfg.timeouts.telnet_round_gap_ms = t_node->get<uint32_t>("telnet_round_gap_ms", 0);
                cfg.timeouts.web_reboot_http_ms = t_node->get<uint32_t>("web_reboot_http_ms", 0);
                cfg.timeouts.web_reboot_retry_ms = t_node->get<uint32_t>("web_reboot_retry_ms", 0);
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
                    vp.ping_template = n.get<std::string>("ping_template", "");
                    vp.fdb_command = n.get<std::string>("fdb_command", "");
                    vp.exit_command = n.get<std::string>("exit_command", "");
                    vp.detect_keywords = read_arr(n, "detect_keywords");
                    vp.prompts = read_arr(n, "prompts");
                    vp.error_markers = read_arr(n, "error_markers");
                    vp.reboot_profile_id = n.get<std::string>("reboot_profile_id", "");
                    vp.fragile_cli = n.get<bool>("fragile_cli", false);
                    cfg.vendors.push_back(std::move(vp));
                }
            }


            if (auto l_node = root.get_child_optional("limits")) {
                cfg.limits.scanner_concurrency = l_node->get<size_t>("scanner_concurrency", 0);
                cfg.limits.ssh_max_workers = l_node->get<size_t>("ssh_max_workers", 0);
                cfg.limits.telnet_max_workers = l_node->get<size_t>("telnet_max_workers", 0);
                cfg.limits.phase2_max_retries = l_node->get<int>("phase2_max_retries", 0);
                cfg.limits.max_fragile_reboots = l_node->get<size_t>("max_fragile_reboots", 0);
                cfg.limits.min_subnet_prefix = l_node->get<uint16_t>("min_subnet_prefix", 0);
                cfg.limits.max_subnet_prefix = l_node->get<uint16_t>("max_subnet_prefix", 0);
                cfg.limits.phase2_reboot_on_attempt = l_node->get<int>("phase2_reboot_on_attempt", 0);
            }



            if (auto s_node = root.get_child_optional("ssh")) {
                cfg.ssh.kex_methods = s_node->get<std::string>("kex_methods", "");
                cfg.ssh.hostkey_methods = s_node->get<std::string>("hostkey_methods", "");
            }

            if (cfg.limits.scanner_concurrency == 0 || cfg.limits.ssh_max_workers == 0 || cfg.limits.telnet_max_workers == 0) {
                throw std::runtime_error("Config error: 'limits' section is missing or has zero workers");
            }

            load_cache(path, cfg);

            return cfg;
        }
    };

} // namespace net_discovery
#endif //TEST_TELNET_SSH_SOLUTION_CONFIGLOADER_H
