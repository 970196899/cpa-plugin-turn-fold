#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace xctf {

// Request-path configuration snapshot (deliberately excludes management_key).
struct RequestConfigSnapshot {
    std::string target_host = "api.xingchiapi.com";
    std::vector<std::string> target_auth_ids;
    int trigger_turns = 95;
    int keep_turns = 40;
};

// Background auto-detect refresh configuration.
struct RefreshConfig {
    std::string target_name_prefix = u8"星驰API";
    std::string management_url = "http://127.0.0.1:8317";
    std::string management_key;
    int refresh_interval_seconds = 60;
};

// Full plugin configuration (keeps trigger_turns/keep_turns directly accessible for folder.cpp).
struct PluginConfig {
    std::string target_host = "api.xingchiapi.com";
    std::vector<std::string> target_auth_ids;
    int trigger_turns = 95;
    int keep_turns = 40;

    std::string target_name_prefix = u8"星驰API";
    std::string management_url = "http://127.0.0.1:8317";
    std::string management_key;
    int refresh_interval_seconds = 60;

    RequestConfigSnapshot request_snapshot() const {
        return RequestConfigSnapshot{target_host, target_auth_ids, trigger_turns, keep_turns};
    }

    RefreshConfig refresh_config() const {
        return RefreshConfig{target_name_prefix, management_url, management_key,
                             refresh_interval_seconds};
    }
};

PluginConfig parse_plugin_config_yaml(std::string_view yaml_text,
                                      std::vector<std::string>* warnings = nullptr);

std::string extract_url_host(std::string_view url);
bool host_matches(std::string_view base_url, std::string_view target_host);

} // namespace xctf
