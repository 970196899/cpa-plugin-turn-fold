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

struct FoldRule {
    std::string id;
    std::string provider_key;
    std::string provider_type;
    std::string provider_name;
    std::string base_url;
    std::vector<std::string> models;
    bool enabled = false;
    bool pending_provider = false;
    bool auto_enrolled = false;
    bool manually_disabled = false;
    std::vector<std::string> legacy_auth_ids;
    std::vector<std::string> allowed_auth_ids;
    std::vector<std::string> fallback_models;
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

    bool valid = true;
    int config_version = 1;
    bool rules_migrated = false;
    std::vector<FoldRule> rules;
    std::string management_server_id;
    std::string data_dir;
    std::string last_commit_id;
    bool management_url_valid = true;
    bool has_enabled = false;
    bool enabled = true;
    bool has_priority = false;
    int priority = 0;

    RequestConfigSnapshot request_snapshot() const {
        return RequestConfigSnapshot{target_host, target_auth_ids, trigger_turns, keep_turns};
    }

    RefreshConfig refresh_config() const {
        return RefreshConfig{target_name_prefix, management_url, management_key,
                             refresh_interval_seconds};
    }
};

struct JsonValue;
bool parse_fold_rule(const JsonValue& value, FoldRule& rule);
PluginConfig parse_plugin_config_node(const JsonValue& node, std::vector<std::string>* warnings = nullptr);

PluginConfig parse_plugin_config_yaml(std::string_view yaml_text,
                                      std::vector<std::string>* warnings = nullptr);

std::string extract_url_host(std::string_view url);
bool host_matches(std::string_view base_url, std::string_view target_host);

} // namespace xctf
