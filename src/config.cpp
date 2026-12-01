#include "config.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>

namespace xctf {

namespace {

std::string_view trim_ascii(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

std::string parse_yaml_scalar(std::string_view raw) {
    raw = trim_ascii(raw);
    if (raw.empty()) {
        return {};
    }
    if (raw.front() == '"') {
        std::string out;
        bool escaped = false;
        for (size_t i = 1; i < raw.size(); ++i) {
            char c = raw[i];
            if (escaped) {
                switch (c) {
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case '\\': out.push_back('\\'); break;
                    case '"': out.push_back('"'); break;
                    default: out.push_back(c); break;
                }
                escaped = false;
                continue;
            }
            if (c == '\\') {
                escaped = true;
                continue;
            }
            if (c == '"') {
                break;
            }
            out.push_back(c);
        }
        return out;
    }
    if (raw.front() == '\'') {
        std::string out;
        for (size_t i = 1; i < raw.size(); ++i) {
            if (raw[i] == '\'') {
                if (i + 1 < raw.size() && raw[i + 1] == '\'') {
                    out.push_back('\'');
                    ++i;
                    continue;
                }
                break;
            }
            out.push_back(raw[i]);
        }
        return out;
    }
    // Unquoted scalar: strip inline comment starting with '#' preceded by whitespace or at start
    size_t comment_pos = std::string_view::npos;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '#' && (i == 0 || raw[i - 1] == ' ' || raw[i - 1] == '\t')) {
            comment_pos = i;
            break;
        }
    }
    if (comment_pos != std::string_view::npos) {
        raw = raw.substr(0, comment_pos);
    }
    return std::string(trim_ascii(raw));
}

bool parse_strict_int(std::string_view s, int& out) {
    s = trim_ascii(s);
    if (s.empty()) {
        return false;
    }
    int val = 0;
    const char* begin = s.data();
    const char* end = begin + s.size();
    auto res = std::from_chars(begin, end, val);
    if (res.ec != std::errc() || res.ptr != end) {
        return false;
    }
    out = val;
    return true;
}

} // namespace

PluginConfig parse_plugin_config_yaml(std::string_view yaml_text,
                                      std::vector<std::string>* warnings) {
    PluginConfig cfg;
    bool trigger_invalid = false;
    bool keep_invalid = false;
    int parsed_trigger = cfg.trigger_turns;
    int parsed_keep = cfg.keep_turns;

    // Strip UTF-8 BOM if present
    if (yaml_text.size() >= 3 &&
        static_cast<unsigned char>(yaml_text[0]) == 0xEF &&
        static_cast<unsigned char>(yaml_text[1]) == 0xBB &&
        static_cast<unsigned char>(yaml_text[2]) == 0xBF) {
        yaml_text.remove_prefix(3);
    }

    size_t pos = 0;
    while (pos < yaml_text.size()) {
        size_t eol = yaml_text.find('\n', pos);
        std::string_view line = (eol == std::string_view::npos)
                                    ? yaml_text.substr(pos)
                                    : yaml_text.substr(pos, eol - pos);
        pos = (eol == std::string_view::npos) ? yaml_text.size() : eol + 1;

        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (line.empty()) {
            continue;
        }
        // Only top-level keys (zero leading indentation)
        if (line.front() == ' ' || line.front() == '\t' || line.front() == '#' || line.front() == '-') {
            continue;
        }
        size_t colon = line.find(':');
        if (colon == std::string_view::npos) {
            continue;
        }
        std::string_view key = trim_ascii(line.substr(0, colon));
        std::string_view val_raw = line.substr(colon + 1);
        std::string val = parse_yaml_scalar(val_raw);

        if (key == "target_host") {
            std::string normalized = to_lower_ascii(trim_ascii(val));
            if (!normalized.empty() && normalized.back() == '.') {
                normalized.pop_back();
            }
            if (!normalized.empty()) {
                cfg.target_host = std::move(normalized);
            }
        } else if (key == "trigger_turns") {
            if (!parse_strict_int(val, parsed_trigger)) {
                trigger_invalid = true;
            }
        } else if (key == "keep_turns") {
            if (!parse_strict_int(val, parsed_keep)) {
                keep_invalid = true;
            }
        }
    }

    if (trigger_invalid || keep_invalid || parsed_trigger < 2 || parsed_keep < 1 ||
        parsed_keep >= parsed_trigger) {
        if (warnings) {
            warnings->push_back(
                "invalid trigger_turns/keep_turns in plugin config; falling back to (95, 40)");
        }
        cfg.trigger_turns = 95;
        cfg.keep_turns = 40;
    } else {
        cfg.trigger_turns = parsed_trigger;
        cfg.keep_turns = parsed_keep;
    }

    return cfg;
}

std::string extract_url_host(std::string_view url) {
    url = trim_ascii(url);
    if (url.empty()) {
        return {};
    }
    size_t scheme_sep = url.find("://");
    if (scheme_sep != std::string_view::npos) {
        url.remove_prefix(scheme_sep + 3);
    }
    size_t path_pos = url.find_first_of("/?#");
    if (path_pos != std::string_view::npos) {
        url = url.substr(0, path_pos);
    }
    size_t at_pos = url.rfind('@');
    if (at_pos != std::string_view::npos) {
        url.remove_prefix(at_pos + 1);
    }
    if (url.empty()) {
        return {};
    }
    std::string_view host;
    if (url.front() == '[') {
        size_t close_bracket = url.find(']');
        if (close_bracket == std::string_view::npos) {
            return {};
        }
        host = url.substr(1, close_bracket - 1);
    } else {
        size_t colon = url.find(':');
        host = (colon == std::string_view::npos) ? url : url.substr(0, colon);
    }
    std::string normalized = to_lower_ascii(trim_ascii(host));
    if (!normalized.empty() && normalized.back() == '.') {
        normalized.pop_back();
    }
    return normalized;
}

bool host_matches(std::string_view base_url, std::string_view target_host) {
    std::string actual = extract_url_host(base_url);
    std::string expected = to_lower_ascii(trim_ascii(target_host));
    if (!expected.empty() && expected.back() == '.') {
        expected.pop_back();
    }
    if (actual.empty() || expected.empty()) {
        return false;
    }
    return actual == expected;
}

} // namespace xctf
