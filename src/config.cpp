#include "config.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <unordered_set>

#include "json.hpp"
#include "provider_autodetect.hpp"
#include "sha256.hpp"

namespace xctf {
namespace {

std::string_view trim_ascii(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

bool read_string(const JsonValue& value, std::string_view key, std::string& out) {
    const auto* field = value.find(key);
    if (!field) return true;
    if (!field->is_string()) return false;
    out = field->as_string();
    return true;
}

bool read_bool(const JsonValue& value, std::string_view key, bool& out) {
    const auto* field = value.find(key);
    if (!field) return true;
    if (!field->is_bool()) return false;
    out = field->as_bool();
    return true;
}

bool read_strings(const JsonValue& value, std::string_view key, std::vector<std::string>& out) {
    const auto* field = value.find(key);
    if (!field) return true;
    if (!field->is_array()) return false;
    std::unordered_set<std::string> seen;
    for (const auto& item : field->as_array()) {
        if (!item.is_string() || item.as_string().empty()) return false;
        if (seen.insert(item.as_string()).second) out.push_back(item.as_string());
    }
    return true;
}

bool read_int(const JsonValue* field, int& out) {
    if (!field || (!field->is_number() && !field->is_string())) return false;
    const auto text = trim_ascii(field->str_val);
    int value = 0;
    const auto converted = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || converted.ec != std::errc() || converted.ptr != text.data() + text.size()) return false;
    out = value;
    return true;
}

} // namespace

bool parse_fold_rule(const JsonValue& value, FoldRule& out) {
    FoldRule rule;
    if (!value.is_object() ||
        !read_string(value, "id", rule.id) || rule.id.empty() ||
        !read_string(value, "provider_key", rule.provider_key) ||
        !read_string(value, "provider_type", rule.provider_type) ||
        !read_string(value, "provider_name", rule.provider_name) ||
        !read_string(value, "base_url", rule.base_url) ||
        !read_strings(value, "models", rule.models) ||
        !read_strings(value, "legacy_auth_ids", rule.legacy_auth_ids) ||
        !read_strings(value, "allowed_auth_ids", rule.allowed_auth_ids) ||
        !read_strings(value, "fallback_models", rule.fallback_models) ||
        !read_bool(value, "enabled", rule.enabled) ||
        !read_bool(value, "pending_provider", rule.pending_provider) ||
        !read_bool(value, "auto_enrolled", rule.auto_enrolled) ||
        !read_bool(value, "manually_disabled", rule.manually_disabled)) return false;
    if (rule.enabled && (rule.pending_provider || rule.provider_key.empty() || rule.models.empty())) return false;
    out = std::move(rule);
    return true;
}

PluginConfig parse_plugin_config_yaml(std::string_view yaml_text, std::vector<std::string>* warnings) {
    if (trim_ascii(yaml_text).empty()) return {};
    JsonValue root;
    ScopedJsonZero root_guard(root);
    parse_yaml_to_json(yaml_text, root);
    return parse_plugin_config_node(root, warnings);
}

PluginConfig parse_plugin_config_node(const JsonValue& root, std::vector<std::string>* warnings) {
    PluginConfig cfg;
    const auto invalid = [&](const char* message) {
        cfg.valid = false;
        if (warnings) warnings->push_back(message);
    };
    if (!root.is_object()) {
        invalid("invalid plugin configuration YAML");
        return cfg;
    }
    if (!read_bool(root, "rules_migrated", cfg.rules_migrated) ||
        !read_string(root, "management_server_id", cfg.management_server_id) ||
        !read_string(root, "last_commit_id", cfg.last_commit_id)) invalid("invalid plugin configuration fields");
    if (root.find("data-dir")) {
        if (!read_string(root, "data-dir", cfg.data_dir)) invalid("invalid data-dir");
    } else if (root.find("data_dir")) {
        if (!read_string(root, "data_dir", cfg.data_dir)) invalid("invalid data_dir");
    }
    cfg.data_dir = std::string(trim_ascii(cfg.data_dir));
    if (const auto* version = root.find("config_version")) {
        if (!read_int(version, cfg.config_version) || (cfg.config_version != 1 && cfg.config_version != 2)) {
            invalid("unsupported plugin config_version");
        }
    }
    if (cfg.rules_migrated && cfg.config_version != 2) invalid("migrated rules require config_version 2");
    cfg.management_server_id = to_lower_ascii(trim_ascii(cfg.management_server_id));
    cfg.has_enabled = root.find("enabled") != nullptr;
    cfg.has_priority = root.find("priority") != nullptr;
    if (!read_bool(root, "enabled", cfg.enabled) ||
        (cfg.has_priority && !read_int(root.find("priority"), cfg.priority))) invalid("invalid host plugin fields");

    if (const auto* host = root.find("target_host")) {
        if (!host->is_string()) invalid("invalid target_host");
        else {
            auto normalized = to_lower_ascii(trim_ascii(host->as_string()));
            if (!normalized.empty() && normalized.back() == '.') normalized.pop_back();
            if (!normalized.empty()) cfg.target_host = std::move(normalized);
        }
    }
    if (!read_string(root, "target_name_prefix", cfg.target_name_prefix) ||
        !read_string(root, "management_key", cfg.management_key)) invalid("invalid legacy plugin fields");
    cfg.target_name_prefix = std::string(trim_ascii(cfg.target_name_prefix));
    cfg.management_key = std::string(trim_ascii(cfg.management_key));
    if (const auto* auths = root.find("target_auth_ids")) {
        if (auths->is_string()) {
            std::string_view rest = auths->as_string();
            while (!rest.empty()) {
                const auto comma = rest.find(',');
                const auto item = trim_ascii(rest.substr(0, comma));
                if (!item.empty()) cfg.target_auth_ids.emplace_back(item);
                if (comma == std::string_view::npos) break;
                rest.remove_prefix(comma + 1);
            }
        } else if (!read_strings(root, "target_auth_ids", cfg.target_auth_ids)) invalid("invalid target_auth_ids");
    }
    if (const auto* url = root.find("management_url")) {
        if (!url->is_string()) {
            cfg.management_url_valid = false;
        } else {
            std::string normalized(trim_ascii(url->as_string()));
            while (!normalized.empty() && normalized.back() == '/') normalized.pop_back();
            const auto scheme = to_lower_ascii(normalized.substr(0, 8));
            cfg.management_url_valid = (scheme.rfind("http://", 0) == 0 || scheme.rfind("https://", 0) == 0) &&
                                      !extract_url_host(normalized).empty();
            if (cfg.management_url_valid) cfg.management_url = std::move(normalized);
        }
        if (!cfg.management_url_valid && warnings) warnings->push_back("invalid management_url in plugin config");
    }
    if (const auto* interval = root.find("refresh_interval_seconds")) {
        if (!read_int(interval, cfg.refresh_interval_seconds) || cfg.refresh_interval_seconds <= 0) {
            cfg.refresh_interval_seconds = 60;
            if (warnings) warnings->push_back("invalid refresh_interval_seconds; falling back to 60");
        }
    }
    int trigger = cfg.trigger_turns, keep = cfg.keep_turns;
    const auto* trigger_field = root.find("trigger_turns");
    const auto* keep_field = root.find("keep_turns");
    if ((trigger_field && !read_int(trigger_field, trigger)) ||
        (keep_field && !read_int(keep_field, keep)) || trigger < 2 || keep < 1 || keep >= trigger) {
        if (warnings) warnings->push_back("invalid trigger_turns/keep_turns; falling back to (95, 40)");
        if (cfg.rules_migrated) cfg.valid = false;
    } else {
        cfg.trigger_turns = trigger;
        cfg.keep_turns = keep;
    }
    const auto* rules = root.find("rules");
    if (rules) {
        if (!rules->is_array()) invalid("rules must be an array");
        else {
            std::unordered_set<std::string> ids;
            for (const auto& item : rules->as_array()) {
                FoldRule rule;
                if (!parse_fold_rule(item, rule) || !ids.insert(rule.id).second) {
                    invalid("invalid or duplicate fold rule");
                    cfg.rules.clear();
                    break;
                }
                cfg.rules.push_back(std::move(rule));
            }
        }
    } else if (cfg.rules_migrated) invalid("migrated configuration requires explicit rules");
    return cfg;
}

std::string extract_url_host(std::string_view url) {
    url = trim_ascii(url);
    if (url.empty()) return {};
    size_t scheme_sep = url.find("://");
    if (scheme_sep != std::string_view::npos) url.remove_prefix(scheme_sep + 3);
    size_t path_pos = url.find_first_of("/?#");
    if (path_pos != std::string_view::npos) url = url.substr(0, path_pos);
    size_t at_pos = url.rfind('@');
    if (at_pos != std::string_view::npos) url.remove_prefix(at_pos + 1);
    if (url.empty()) return {};
    std::string_view host;
    if (url.front() == '[') {
        size_t close_bracket = url.find(']');
        if (close_bracket == std::string_view::npos) return {};
        host = url.substr(1, close_bracket - 1);
    } else {
        size_t colon = url.find(':');
        host = colon == std::string_view::npos ? url : url.substr(0, colon);
    }
    std::string normalized = to_lower_ascii(trim_ascii(host));
    if (!normalized.empty() && normalized.back() == '.') normalized.pop_back();
    return normalized;
}

bool host_matches(std::string_view base_url, std::string_view target_host) {
    const auto actual = extract_url_host(base_url);
    auto expected = to_lower_ascii(trim_ascii(target_host));
    if (!expected.empty() && expected.back() == '.') expected.pop_back();
    return !actual.empty() && !expected.empty() && actual == expected;
}

} // namespace xctf
