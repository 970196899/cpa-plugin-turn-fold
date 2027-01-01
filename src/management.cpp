#include "management.hpp"

#include <algorithm>
#include <charconv>
#include <random>
#include <unordered_set>

#include "sha256.hpp"

namespace xctf {
namespace {

JsonValue string_array(const std::vector<std::string>& values) {
    JsonValue array = JsonValue::make_array();
    for (const auto& value : values) array.as_array().push_back(JsonValue::make_string(value));
    return array;
}

bool starts_with(std::string_view text, std::string_view prefix) {
    return !prefix.empty() && text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

struct ModelSuffix {
    std::string model;
    std::string raw;
    bool present = false;
};

ModelSuffix suffix(std::string_view text) {
    const auto open = text.rfind('(');
    if (open == std::string_view::npos || text.empty() || text.back() != ')') return {std::string(text), {}, false};
    return {std::string(text.substr(0, open)), std::string(text.substr(open + 1, text.size() - open - 2)), true};
}

std::string preserve_suffix(std::string name, const ModelSuffix& requested) {
    if (!suffix(name).present && requested.present && !requested.raw.empty()) name += "(" + requested.raw + ")";
    return name;
}

bool same_model(std::string_view first, std::string_view second) {
    return go_to_lower_utf8(first) == go_to_lower_utf8(second);
}

} // namespace

std::string configuration_fingerprint(const JsonValue& value) {
    JsonValue canonical = value;
    ScopedJsonZero guard(canonical);
    std::vector<JsonValue*> pending{&canonical};
    while (!pending.empty()) {
        auto* item = pending.back();
        pending.pop_back();
        if (item->is_object()) {
            auto& fields = item->as_object();
            std::sort(fields.begin(), fields.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (auto& field : fields) pending.push_back(&field.second);
        } else if (item->is_array()) {
            for (auto& child : item->as_array()) pending.push_back(&child);
        }
    }
    std::string serialized = json_stringify(canonical);
    ScopedStringZero text_guard(serialized);
    return sha256_hex(serialized);
}

std::string plugin_node_fingerprint(const JsonValue& value) {
    if (!value.is_object()) return {};
    JsonValue normalized = value;
    ScopedJsonZero guard(normalized);
    if (!normalized.find("enabled")) normalized.set("enabled", JsonValue::make_bool(false));
    if (!normalized.find("priority")) normalized.set("priority", JsonValue::make_int(0));
    return configuration_fingerprint(normalized);
}

bool runtime_catalog_matches(const ProviderCatalog& catalog, const JsonValue& response) {
    const auto* ok = response.find("ok");
    const auto* result = response.find("result");
    const auto* rows = result ? result->find("credentials") : nullptr;
    if (!ok || !ok->is_bool() || !ok->as_bool() || !rows || !rows->is_array()) return false;
    std::unordered_map<std::string, const JsonValue*> by_id;
    for (const auto& row : rows->as_array()) {
        const auto* id = row.find("id");
        if (!id || !id->is_string() || !by_id.emplace(id->as_string(), &row).second) return false;
    }
    for (const auto& provider : catalog.providers) {
        if (provider.ambiguous) continue;
        for (const auto& key : provider.credentials) {
            const auto found = by_id.find(key.auth_id);
            if (found == by_id.end()) return false;
            const auto* models = found->second->find("models");
            if (!models || !models->is_array()) return false;
            std::unordered_set<std::string> registered;
            for (const auto& model : models->as_array()) {
                if (!model.is_string()) return false;
                registered.insert(model.as_string());
            }
            for (const auto& model : key.routing_models) {
                if (model_is_excluded(key, model)) continue;
                const auto& exposed = model.alias.empty() ? model.name : model.alias;
                if (!registered.count(exposed) &&
                    (key.prefix.empty() || !registered.count(key.prefix + "/" + exposed))) return false;
            }
        }
    }
    return true;
}

CatalogReadiness reconcile_runtime_catalog(const ProviderCatalog& catalog,
    const std::unordered_set<std::string>& previous_ready, const JsonValue& response) {
    CatalogReadiness readiness;
    const auto* ok = response.find("ok");
    const auto* result = response.find("result");
    const auto* rows = result ? result->find("credentials") : nullptr;
    if (!ok || !ok->is_bool() || !ok->as_bool() || !rows || !rows->is_array()) return readiness;
    readiness.valid = true;
    std::unordered_map<std::string, const JsonValue*> by_id;
    for (const auto& row : rows->as_array()) {
        const auto* id = row.find("id");
        if (!id || !id->is_string() || id->as_string().empty()) continue;
        const auto [entry, inserted] = by_id.try_emplace(id->as_string(), row.find("models"));
        if (!inserted) entry->second = nullptr;
    }
    for (const auto& provider : catalog.providers) {
        if (provider.ambiguous) continue;
        for (const auto& key : provider.credentials) {
            const auto owners = catalog.by_auth_id.find(key.auth_id);
            if (owners == catalog.by_auth_id.end() || owners->second.size() != 1) continue;
            const auto found = by_id.find(key.auth_id);
            const auto* models = found == by_id.end() ? nullptr : found->second;
            bool ready = models && models->is_array();
            std::unordered_set<std::string> registered;
            if (ready) {
                for (const auto& model : models->as_array()) {
                    if (!model.is_string()) { ready = false; break; }
                    registered.insert(go_to_lower_utf8(go_trim_space(model.as_string())));
                }
            }
            if (ready && !previous_ready.count(key.auth_id)) {
                const auto prefix = go_to_lower_utf8(key.prefix);
                for (const auto& model : key.routing_models) {
                    if (model_is_excluded(key, model)) continue;
                    const auto exposed = go_to_lower_utf8(go_trim_space(model.alias.empty() ? model.name : model.alias));
                    if (!registered.count(exposed) && (prefix.empty() || !registered.count(prefix + "/" + exposed))) {
                        ready = false;
                        break;
                    }
                }
            }
            (ready ? readiness.ready_auth_ids : readiness.pending_auth_ids).insert(key.auth_id);
        }
    }
    return readiness;
}

bool is_closed_static_provider_type(std::string_view provider_type) {
    return provider_type == "gemini" ||
           provider_type == "interactions" ||
           provider_type == "claude" ||
           provider_type == "codex" ||
           provider_type == "xai" ||
           provider_type == "openai-compatibility" ||
           provider_type == "vertex";
}

bool is_closed_static_auth_id(std::string_view auth_id) {
    return starts_with(auth_id, "gemini:apikey:") ||
           starts_with(auth_id, "gemini-interactions:apikey:") ||
           starts_with(auth_id, "claude:apikey:") ||
           starts_with(auth_id, "codex:apikey:") ||
           starts_with(auth_id, "xai:apikey:") ||
           starts_with(auth_id, "openai-compatibility:") ||
           starts_with(auth_id, "vertex:apikey:");
}

bool is_positive_auto_enroll_entry(std::string_view entry_path, std::string_view source_format) {
    if (entry_path == "/v1/messages") return source_format == "claude";
    if (entry_path == "/v1/chat/completions") return source_format == "openai";
    if (entry_path == "/v1/responses" || entry_path == "/backend-api/codex/responses") {
        return source_format == "openai-response" || source_format == "codex";
    }
    return false;
}

namespace {
bool contains_any(std::string_view s, std::initializer_list<std::string_view> words) {
    for (auto word : words) if (s.find(word) != std::string_view::npos) return true;
    return false;
}
bool ascii_word(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}
bool contains_word(std::string_view s, std::string_view word) {
    size_t pos = 0;
    while ((pos = s.find(word, pos)) != std::string_view::npos) {
        if ((pos == 0 || !ascii_word(s[pos - 1])) &&
            (pos + word.size() == s.size() || !ascii_word(s[pos + word.size()]))) return true;
        pos += word.size();
    }
    return false;
}
bool explicit_replied_number(std::string_view s) {
    size_t pos = s.find(u8"已回复");
    if (pos == std::string_view::npos) return false;
    pos += std::string_view(u8"已回复").size();
    while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) ++pos;
    const size_t start = pos;
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
    if (pos == start) return false;
    while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t')) ++pos;
    return s.substr(pos, std::string_view(u8"轮").size()) == u8"轮";
}
// 只将明确修饰 turn(s) 的数字归入轮数，不能把“第 N 轮耗尽别的配额”当作轮数耗尽。
bool english_turn_limit(std::string_view sentence) {
    const bool session = contains_word(sentence, "session") || contains_word(sentence, "conversation") ||
                         contains_word(sentence, "reply");
    while (!sentence.empty()) {
        const size_t comma = sentence.find(',');
        const auto clause = sentence.substr(0, comma);
        sentence = comma == std::string_view::npos ? std::string_view{} : sentence.substr(comma + 1);
        if (contains_word(clause, "no") || contains_word(clause, "not") || contains_word(clause, "never") ||
            contains_any(clause, {"n't", "n’t", "without ", "would ", "might ", "may ", "could ", "will ", "when ", "unless "})) continue;
        std::string phrase;
        size_t i = 0;
        while (i < clause.size()) {
            if (!ascii_word(clause[i])) { ++i; continue; }
            const size_t start = i;
            while (i < clause.size() && ascii_word(clause[i])) ++i;
            const auto word = clause.substr(start, i - start);
            if (!phrase.empty()) phrase += ' ';
            if (word.find_first_not_of("0123456789") == std::string_view::npos) phrase += '#';
            else phrase += word;
        }
        if (contains_word(phrase, "per turn") || contains_word(phrase, "per turns") ||
            contains_word(phrase, "token") || contains_word(phrase, "tokens") || contains_word(phrase, "rate limit") ||
            contains_word(phrase, "request limit") || contains_word(phrase, "request quota") || contains_word(phrase, "daily quota")) continue;
        if (contains_word(phrase, "turn limit exceeded") || contains_word(phrase, "maximum turns exceeded") ||
            contains_word(phrase, "max turns reached")) return true;
        if (!session || !(contains_word(phrase, "reached") || contains_word(phrase, "exceeded") || contains_word(phrase, "exhausted"))) continue;
        for (const auto* quota : {"turn limit", "turns limit", "maximum turns", "max turns", "maximum number of turns",
                 "limit of turns", "limit of # turns", "maximum of # turns", "maximum # turns", "max # turns", "limit of # turn"})
            if (contains_word(phrase, quota)) return true;
    }
    return false;
}
// 只读标准错误字段；重复关键字段不可用，嵌套业务数据不是错误语义证据。
bool error_fields(const JsonValue& object, std::string& messages, std::string& codes) {
    if (!object.is_object()) return false;
    bool message_seen = false, code_seen = false;
    for (const auto& kv : object.as_object()) {
        if (kv.first != "message" && kv.first != "code") continue;
        bool& seen = kv.first == "message" ? message_seen : code_seen;
        if (seen) return false;
        seen = true;
        if (kv.first == "code" && !kv.second.is_string()) continue;
        if (!kv.second.is_string()) return false;
        auto& target = kv.first == "message" ? messages : codes;
        target += '\n'; target += kv.second.as_string();
    }
    return true;
}
}

UpstreamErrorCategory classify_upstream_error(std::string_view text) noexcept {
    try {
        if (text.empty()) return UpstreamErrorCategory::Unknown;
        std::string messages, codes;
        const auto trimmed = go_trim_space(text);
        if (trimmed.empty()) return UpstreamErrorCategory::Unknown;
        if (trimmed.front() == '{' || trimmed.front() == '[') {
            JsonValue error;
            if (!json_parse(trimmed, error)) return UpstreamErrorCategory::Unknown;
            ScopedJsonZero guard(error);
            if (!error_fields(error, messages, codes)) return UpstreamErrorCategory::Unknown;
            bool seen = false;
            for (const auto& field : error.as_object()) if (field.first == "error") {
                if (seen || !error_fields(field.second, messages, codes)) return UpstreamErrorCategory::Unknown;
                seen = true;
            }
        } else messages = trimmed;
        std::string lower = go_to_lower_utf8(messages), lower_codes = go_to_lower_utf8(codes);
        bool shared_code = false;
        for (const auto token : {std::string_view("session_turn_limit_exceeded"), std::string_view("turn_limit_exceeded")}) {
            if (contains_word(lower_codes, token)) shared_code = true;
            size_t pos = 0;
            while ((pos = lower.find(token, pos)) != std::string::npos) {
                const size_t end = pos + token.size();
                if ((pos == 0 || !ascii_word(lower[pos - 1])) && (end == lower.size() || !ascii_word(lower[end]))) {
                    shared_code = true;
                    lower.replace(pos, token.size(), token.size(), ' ');
                }
                pos = end;
            }
        }
        bool turn_limit = false;
        size_t begin = 0;
        for (size_t pos = 0; pos <= lower.size();) {
            size_t width = 0;
            if (pos == lower.size()) width = 1;
            else if (contains_any(std::string_view(lower).substr(pos, 1), {".", ";", "!", "?", "\n", "\r"})) width = 1;
            else if (contains_any(std::string_view(lower).substr(pos, 3), {u8"。", u8"；", u8"！", u8"？"})) width = 3;
            if (!width) { ++pos; continue; }
            const std::string_view s(lower.data() + begin, pos - begin);
            const bool history = contains_any(s, {u8"历史", u8"会话", u8"对话", u8"消息", "history", "conversation", "messages"});
            const bool rewrite = contains_any(s, {u8"回退", u8"滑窗", u8"滑动窗口", u8"改写", u8"重写", u8"截断", "rollback", "roll back", "sliding window", "rewrite", "rewriting", "truncate", "truncation"});
            const bool forbidden = contains_any(s, {u8"禁止", u8"不允许", u8"不支持", u8"不能", u8"不可", u8"不得", "forbidden", "prohibited", "not allowed", "not supported", "cannot", "must not"});
            if ((history && rewrite && forbidden) || contains_any(s, {u8"禁止历史回退", u8"禁止滑窗", u8"禁止历史改写"}))
                return UpstreamErrorCategory::HistoryRewriteForbidden;
            const bool uncertain = contains_any(s, {u8"未达到", u8"未达", u8"没有达到", u8"尚未", u8"未超过", u8"未超出", u8"没有超出",
                "example", "e.g", "if ", "\"", "`", u8"示例", u8"例如", u8"如果", u8"并非", u8"不是", u8"“", u8"‘"});
            if (!uncertain && !contains_any(s, {u8"令牌上限", u8"令牌限制", u8"速率限制", u8"请求上限", u8"请求配额"})) {
                const bool exhausted = contains_any(s, {u8"达到上限", u8"已达上限", u8"超过上限", u8"超出限制"});
                const bool chinese = (explicit_replied_number(s) && exhausted) ||
                    (contains_any(s, {u8"会话轮数", u8"对话轮数", u8"回复轮数"}) &&
                     (exhausted || contains_any(s, {u8"已满", u8"耗尽"})));
                turn_limit = turn_limit || chinese || english_turn_limit(s);
            }
            pos += width; begin = pos;
        }
        if (turn_limit) return UpstreamErrorCategory::TurnLimit;
        return shared_code ? UpstreamErrorCategory::AmbiguousTurnLimitCode : UpstreamErrorCategory::Other;
    } catch (...) { return UpstreamErrorCategory::Unknown; }
}

bool is_turn_limit_error_text(std::string_view text) {
    return classify_upstream_error(text) == UpstreamErrorCategory::TurnLimit;
}

std::string_view error_category_name(UpstreamErrorCategory category) noexcept {
    switch (category) {
    case UpstreamErrorCategory::TurnLimit: return "turn_limit";
    case UpstreamErrorCategory::HistoryRewriteForbidden: return "history_rewrite_forbidden";
    case UpstreamErrorCategory::AmbiguousTurnLimitCode: return "ambiguous_turn_limit_code";
    case UpstreamErrorCategory::Other: return "other";
    default: return "unknown";
    }
}
UpstreamErrorCategory parse_error_category(std::string_view name) noexcept {
    for (auto category : {UpstreamErrorCategory::TurnLimit, UpstreamErrorCategory::HistoryRewriteForbidden,
                          UpstreamErrorCategory::AmbiguousTurnLimitCode, UpstreamErrorCategory::Other})
        if (error_category_name(category) == name) return category;
    return UpstreamErrorCategory::Unknown;
}
std::string_view safe_error_detail(UpstreamErrorCategory category) noexcept {
    switch (category) {
    case UpstreamErrorCategory::TurnLimit: return u8"明确轮数超限";
    case UpstreamErrorCategory::HistoryRewriteForbidden: return u8"禁止历史改写，仅记录";
    case UpstreamErrorCategory::AmbiguousTurnLimitCode: return u8"错误码含义不明，仅记录";
    case UpstreamErrorCategory::Other: return u8"其他错误";
    default: return u8"错误类别未知";
    }
}
std::string_view trigger_record_status_label(const TriggerRecord& rec) noexcept {
    if (rec.error_category == UpstreamErrorCategory::HistoryRewriteForbidden)
        return rec.kind == "auto_enrolled" ? u8"历史记录：禁止历史改写；现有规则未变更" : safe_error_detail(rec.error_category);
    if (rec.error_category == UpstreamErrorCategory::AmbiguousTurnLimitCode)
        return rec.kind == "auto_enrolled" ? u8"历史记录：错误码含义不明；现有规则未变更" : safe_error_detail(rec.error_category);
    for (const auto label : {u8"已自动收录并开启折叠", u8"疑似轮数限制，未自动开启", u8"只记不收（非 400 终态）",
        u8"只记不收（WebSocket 请求）", u8"只记不收（非对话生成入口）", u8"只记不收（已出流后报错）",
        u8"只记不收（存在多凭据或换模型重试）", u8"只记不收（非静态无刷新凭据家族）",
        u8"只记不收（目录未就绪或模型存在歧义）", u8"只记不收（自动收录未开启或目录已变化/暂停）",
        u8"只记不收（早于最近一次删除规则）", u8"只记不收（已人工停用）", u8"只记不收（凭据不在规则范围内）"})
        if (rec.status_label == label) return label;
    return safe_error_detail(rec.error_category);
}

bool has_ws_upgrade_headers(const JsonValue* headers, const JsonValue* metadata) {
    if (metadata && metadata->is_object()) {
        if (const auto* d = metadata->find("disallow_free_auth"); d && d->is_bool() && d->as_bool()) {
            return true;
        }
    }
    if (!headers || !headers->is_object()) return false;
    for (const auto& kv : headers->as_object()) {
        std::string key = go_to_lower_utf8(kv.first);
        if (key == "sec-websocket-key" || key == "sec-websocket-version") return true;
        if (key == "upgrade") {
            if (kv.second.is_string() && go_to_lower_utf8(kv.second.as_string()).find("websocket") != std::string::npos) {
                return true;
            }
            if (kv.second.is_array()) {
                for (const auto& item : kv.second.as_array()) {
                    if (item.is_string() && go_to_lower_utf8(item.as_string()).find("websocket") != std::string::npos) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

bool parse_rfc3339_utc_ns(std::string_view ts, int64_t& out_ns) {
    out_ns = 0;
    if (ts.size() < 20) return false;
    auto parse_part = [&](size_t pos, size_t len, int& val) -> bool {
        if (pos + len > ts.size()) return false;
        int v = 0;
        for (size_t i = 0; i < len; ++i) {
            char c = ts[pos + i];
            if (c < '0' || c > '9') return false;
            v = v * 10 + (c - '0');
        }
        val = v;
        return true;
    };
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (!parse_part(0, 4, year) || ts[4] != '-' ||
        !parse_part(5, 2, month) || ts[7] != '-' ||
        !parse_part(8, 2, day) || (ts[10] != 'T' && ts[10] != 't') ||
        !parse_part(11, 2, hour) || ts[13] != ':' ||
        !parse_part(14, 2, minute) || ts[16] != ':' ||
        !parse_part(17, 2, second)) return false;
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 60) return false;

    size_t idx = 19;
    int64_t frac_ns = 0;
    if (idx < ts.size() && ts[idx] == '.') {
        ++idx;
        int digits = 0;
        int64_t mul = 100000000;
        while (idx < ts.size() && ts[idx] >= '0' && ts[idx] <= '9') {
            if (mul > 0) {
                frac_ns += (ts[idx] - '0') * mul;
                mul /= 10;
            }
            ++digits;
            ++idx;
        }
        if (digits == 0) return false;
    }
    int tz_offset_sec = 0;
    if (idx >= ts.size()) return false;
    if (ts[idx] == 'Z' || ts[idx] == 'z') {
        if (idx + 1 != ts.size()) return false;
    } else if (ts[idx] == '+' || ts[idx] == '-') {
        int sign = (ts[idx] == '+') ? 1 : -1;
        int tzh = 0, tzm = 0;
        if (idx + 6 != ts.size() || !parse_part(idx + 1, 2, tzh) || ts[idx + 3] != ':' || !parse_part(idx + 4, 2, tzm)) {
            return false;
        }
        tz_offset_sec = sign * (tzh * 3600 + tzm * 60);
    } else {
        return false;
    }

    // Civil date to days since 1970-01-01 (Howard Hinnant algorithm)
    int64_t y = year - (month <= 2 ? 1 : 0);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t m = month;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    int64_t secs = days * 86400 + hour * 3600 + minute * 60 + second - tz_offset_sec;
    out_ns = secs * 1000000000LL + frac_ns;
    return true;
}

void append_trigger_record(std::vector<TriggerRecord>& records, TriggerRecord rec) {
    if (!rec.stable_key.empty()) {
        for (auto it = records.begin(); it != records.end(); ++it) {
            if (it->stable_key == rec.stable_key) {
                rec.count = it->count + 1;
                records.erase(it);
                break;
            }
        }
    }
    records.insert(records.begin(), std::move(rec));
    if (records.size() > kMaxTriggerRecords) {
        records.resize(kMaxTriggerRecords);
    }
}

AutoEnrollDecision evaluate_terminal_auto_enroll(const TerminalRequestEvidence& ev,
                                                 std::string& out_status_label,
                                                 std::string& out_reason) {
    out_status_label.clear();
    out_reason.clear();
    if (ev.outcome != "failed") {
        return AutoEnrollDecision::Ignore;
    }
    const auto category = classify_upstream_error(ev.error_message);
    if (category == UpstreamErrorCategory::HistoryRewriteForbidden ||
        category == UpstreamErrorCategory::AmbiguousTurnLimitCode) {
        out_status_label = safe_error_detail(category);
        out_reason = error_category_name(category);
        return AutoEnrollDecision::RecordOnly;
    }
    const bool turn_limit = category == UpstreamErrorCategory::TurnLimit;
    if (ev.status_code != 400) {
        if (turn_limit) {
            out_status_label = u8"只记不收（非 400 终态）";
            out_reason = "non_400_status";
            return AutoEnrollDecision::RecordOnly;
        }
        return AutoEnrollDecision::Ignore;
    }
    if (!turn_limit) {
        if (ev.observed_turns >= ev.entry_trigger_turns && ev.entry_trigger_turns >= 2) {
            out_status_label = u8"疑似轮数限制，未自动开启";
            out_reason = "generic_400_at_threshold";
            return AutoEnrollDecision::RecordSuspected;
        }
        return AutoEnrollDecision::Ignore;
    }
    // Below: status_code == 400 && turn_limit == true
    if (ev.has_ws_upgrade_header || ev.observed_websocket_event) {
        out_status_label = u8"只记不收（WebSocket 请求）";
        out_reason = "websocket";
        return AutoEnrollDecision::RecordOnly;
    }
    if (!is_positive_auto_enroll_entry(ev.entry_path, ev.source_format)) {
        out_status_label = u8"只记不收（非对话生成入口）";
        out_reason = "excluded_entry_path";
        return AutoEnrollDecision::RecordOnly;
    }
    if (ev.has_emitted_stream_chunk) {
        out_status_label = u8"只记不收（已出流后报错）";
        out_reason = "post_first_chunk_stream_error";
        return AutoEnrollDecision::RecordOnly;
    }
    if (ev.after_auth_count != 1 || ev.multi_auth_or_model_retry) {
        out_status_label = u8"只记不收（存在多凭据或换模型重试）";
        out_reason = "multi_attempt";
        return AutoEnrollDecision::RecordOnly;
    }
    if (!is_closed_static_auth_id(ev.auth_id) || !is_closed_static_provider_type(ev.provider_type)) {
        out_status_label = u8"只记不收（非静态无刷新凭据家族）";
        out_reason = "non_static_family";
        return AutoEnrollDecision::RecordOnly;
    }
    if (!ev.directory_epoch_matches || ev.provider_key.empty() || ev.resolved_model.empty()) {
        out_status_label = u8"只记不收（目录未就绪或模型存在歧义）";
        out_reason = "directory_or_model_unverified";
        return AutoEnrollDecision::RecordOnly;
    }
    out_status_label = u8"已自动收录并开启折叠";
    out_reason = "auto_enrolled";
    return AutoEnrollDecision::AutoEnroll;
}

CatalogRefreshVerdict evaluate_catalog_hot_refresh(const ProviderCatalog& prev,
                                                   const ProviderCatalog& next,
                                                   const JsonValue& runtime_models) {
    if (!runtime_catalog_matches(next, runtime_models)) {
        return CatalogRefreshVerdict::RequireRestart;
    }
    const auto* result = runtime_models.find("result");
    const auto* rows = result ? result->find("credentials") : nullptr;
    if (!rows || !rows->is_array()) return CatalogRefreshVerdict::RequireRestart;

    std::unordered_map<std::string, std::unordered_set<std::string>> runtime_by_id;
    for (const auto& row : rows->as_array()) {
        const auto* id = row.find("id");
        const auto* models = row.find("models");
        if (!id || !id->is_string() || !models || !models->is_array()) continue;
        auto& set = runtime_by_id[id->as_string()];
        for (const auto& m : models->as_array()) {
            if (m.is_string()) set.insert(m.as_string());
        }
    }

    auto exposed_map_of = [](const ProviderCredential& cred) {
        std::unordered_map<std::string, std::unordered_set<std::string>> map;
        for (const auto& m : cred.routing_models) {
            if (model_is_excluded(cred, m)) continue;
            std::string exposed = m.alias.empty() ? m.name : m.alias;
            map[exposed].insert(m.name);
        }
        return map;
    };

    std::unordered_map<std::string, const ProviderCredential*> prev_by_id;
    for (const auto& p : prev.providers) {
        if (p.ambiguous) continue;
        for (const auto& c : p.credentials) prev_by_id[c.auth_id] = &c;
    }

    std::unordered_set<std::string> next_ids;
    for (const auto& p : next.providers) {
        if (p.ambiguous) continue;
        for (const auto& c : p.credentials) {
            next_ids.insert(c.auth_id);
            const auto prev_it = prev_by_id.find(c.auth_id);
            if (prev_it == prev_by_id.end()) continue;
            const auto prev_map = exposed_map_of(*prev_it->second);
            const auto next_map = exposed_map_of(c);
            const auto rt_it = runtime_by_id.find(c.auth_id);
            const auto* rt_set = (rt_it != runtime_by_id.end()) ? &rt_it->second : nullptr;

            // 1. Deleted exposed model still present in runtime -> RequireRestart
            for (const auto& kv : prev_map) {
                if (next_map.find(kv.first) == next_map.end()) {
                    const std::string prefixed = c.prefix.empty() ? std::string() : (c.prefix + "/" + kv.first);
                    if (rt_set && (rt_set->count(kv.first) || (!prefixed.empty() && rt_set->count(prefixed)))) {
                        return CatalogRefreshVerdict::RequireRestart;
                    }
                }
            }
            // 2. Same exposed name remapped to different upstream model(s) -> RequireRestart
            for (const auto& kv : next_map) {
                const auto pit = prev_map.find(kv.first);
                if (pit != prev_map.end() && pit->second != kv.second) {
                    return CatalogRefreshVerdict::RequireRestart;
                }
            }
        }
    }

    // 3. Removed credential still active in runtime -> RequireRestart
    for (const auto& kv : prev_by_id) {
        if (!next_ids.count(kv.first) && runtime_by_id.count(kv.first)) {
            return CatalogRefreshVerdict::RequireRestart;
        }
    }
    return CatalogRefreshVerdict::AutoRecover;
}

std::shared_ptr<const RuntimeMatchSnapshot> build_runtime_match_snapshot(const PluginConfig& config,
                                                                          const ProviderCatalog& catalog) {
    auto snapshot = std::make_shared<RuntimeMatchSnapshot>();
    snapshot->request = config.request_snapshot();
    snapshot->request.target_auth_ids.clear();
    snapshot->ready = config.valid && config.rules_migrated;
    if (!snapshot->ready) return snapshot;
    for (const auto& rule : config.rules) {
        if (!rule.enabled || rule.pending_provider || rule.models.empty()) continue;
        const auto provider_it = catalog.by_key.find(rule.provider_key);
        if (provider_it == catalog.by_key.end()) continue;
        const auto& provider = catalog.providers[provider_it->second];
        if (provider.ambiguous) continue;
        const std::unordered_set<std::string> selected(rule.models.begin(), rule.models.end());
        const std::unordered_set<std::string> allowed(rule.allowed_auth_ids.begin(), rule.allowed_auth_ids.end());
        for (const auto& key : provider.credentials) {
            if (!allowed.empty() && !allowed.count(key.auth_id)) continue;
            const auto owners = catalog.by_auth_id.find(key.auth_id);
            if (owners == catalog.by_auth_id.end() || owners->second.size() != 1) continue;
            auto& match = snapshot->credentials[key.auth_id];
            match.credential = key; // 保留完整目录，不能只用勾选项反推别名。
            for (const auto& model : key.routing_models) {
                if (selected.count(model.name) && !model_is_excluded(key, model)) match.selected_models.insert(model.name);
            }
        }
    }
    return snapshot;
}

std::shared_ptr<const RuntimeMatchSnapshot> build_runtime_match_snapshot(const PersistedState& state,
                                                                          const ProviderCatalog& catalog) {
    PluginConfig cfg;
    cfg.valid = true;
    cfg.rules_migrated = true;
    cfg.trigger_turns = state.trigger_turns;
    cfg.keep_turns = state.keep_turns;
    cfg.refresh_interval_seconds = state.refresh_interval_seconds;
    cfg.rules = state.rules;
    return build_runtime_match_snapshot(cfg, catalog);
}

std::shared_ptr<const RuntimeMatchSnapshot> build_zero_config_snapshot(
    const PersistedState& state, const ProviderCatalog& catalog,
    const std::unordered_set<std::string>* ready_auth_ids) {
    auto snapshot = std::make_shared<RuntimeMatchSnapshot>();
    snapshot->request.trigger_turns = state.trigger_turns;
    snapshot->request.keep_turns = state.keep_turns;
    snapshot->request.target_auth_ids.clear();
    snapshot->ready = true;
    for (const auto& provider : catalog.providers) {
        if (provider.ambiguous) continue;
        for (const auto& credential : provider.credentials) {
            const auto owners = catalog.by_auth_id.find(credential.auth_id);
            if (credential.auth_id.empty() || owners == catalog.by_auth_id.end() || owners->second.size() != 1 ||
                (ready_auth_ids && !ready_auth_ids->count(credential.auth_id))) continue;
            snapshot->credentials[credential.auth_id].credential = credential;
        }
    }
    for (const auto& rule : state.rules) {
        if (!rule.enabled || rule.manually_disabled || rule.pending_provider || rule.provider_key.empty()) continue;
        const auto provider_it = catalog.by_key.find(rule.provider_key);
        if (provider_it == catalog.by_key.end()) continue;
        const auto& provider = catalog.providers[provider_it->second];
        if (provider.ambiguous) continue;
        const std::unordered_set<std::string> allowed(rule.allowed_auth_ids.begin(), rule.allowed_auth_ids.end());
        for (const auto& credential : provider.credentials) {
            if (!allowed.empty() && !allowed.count(credential.auth_id)) continue;
            const auto match_it = snapshot->credentials.find(credential.auth_id);
            if (match_it == snapshot->credentials.end()) continue;
            auto& match = match_it->second;
            for (const auto& model : rule.models) {
                const auto fallback = std::find_if(rule.fallback_models.begin(), rule.fallback_models.end(),
                    [&](const std::string& value) { return same_model(value, model); });
                if (fallback != rule.fallback_models.end())
                    match.fallback_models.insert(go_to_lower_utf8(go_trim_space(*fallback)));
                const auto configured = std::find_if(credential.routing_models.begin(), credential.routing_models.end(),
                    [&](const OrderedModel& value) { return same_model(value.name, model) && !model_is_excluded(credential, value); });
                if (configured != credential.routing_models.end())
                    match.selected_models.insert(go_to_lower_utf8(go_trim_space(configured->name)));
            }
        }
    }
    return snapshot;
}

PersistedState migrate_legacy_config_to_state(const PluginConfig& legacy,
                                              const ProviderCatalog* catalog) {
    PersistedState st;
    st.state_version = kStateSchemaVersion;
    st.imported = true;
    if (legacy.trigger_turns >= 2 && legacy.keep_turns >= 1 && legacy.keep_turns < legacy.trigger_turns) {
        st.trigger_turns = legacy.trigger_turns;
        st.keep_turns = legacy.keep_turns;
    }
    if (legacy.refresh_interval_seconds > 0) {
        st.refresh_interval_seconds = legacy.refresh_interval_seconds;
    }
    if (legacy.rules_migrated) {
        st.imported_source = "v0.3.0";
        st.rules = legacy.rules;
        return st;
    }
    st.imported_source = "v0.2.x";
    const std::string trimmed_prefix = go_trim_space(legacy.target_name_prefix);
    if (!catalog) {
        if (!trimmed_prefix.empty()) st.pending_legacy_prefixes.push_back(trimmed_prefix);
        std::unordered_set<std::string> seen_auth;
        for (const auto& auth : legacy.target_auth_ids) {
            if (auth.empty() || !seen_auth.insert(auth).second) continue;
            FoldRule rule;
            rule.id = new_rule_id();
            rule.pending_provider = true;
            rule.legacy_auth_ids.push_back(auth);
            st.rules.push_back(std::move(rule));
        }
        return st;
    }

    std::unordered_set<std::string> manual(legacy.target_auth_ids.begin(), legacy.target_auth_ids.end());
    std::unordered_set<std::string> consumed;
    for (const auto& provider : catalog->providers) {
        const bool prefix_hit = !trimmed_prefix.empty() && starts_with(provider.provider_name, trimmed_prefix);
        std::vector<std::string> matched_manual;
        for (const auto& cred : provider.credentials) {
            if (manual.count(cred.auth_id)) matched_manual.push_back(cred.auth_id);
        }
        if (!prefix_hit && matched_manual.empty()) continue;
        FoldRule rule;
        rule.id = new_rule_id();
        rule.provider_type = provider.provider_type;
        rule.provider_name = provider.provider_name;
        rule.base_url = provider.base_url;
        if (provider.ambiguous) {
            rule.pending_provider = true;
            for (const auto& cred : provider.credentials) {
                if (prefix_hit || manual.count(cred.auth_id)) {
                    rule.legacy_auth_ids.push_back(cred.auth_id);
                    consumed.insert(cred.auth_id);
                }
            }
        } else {
            rule.provider_key = provider.provider_key;
            for (const auto& model : provider.models) rule.models.push_back(model.name);
            rule.enabled = !rule.models.empty();
            if (!prefix_hit && matched_manual.size() < provider.credentials.size()) {
                rule.allowed_auth_ids = matched_manual;
            }
            for (const auto& cred : provider.credentials) {
                if (prefix_hit || manual.count(cred.auth_id)) consumed.insert(cred.auth_id);
            }
        }
        st.rules.push_back(std::move(rule));
    }
    for (const auto& auth : legacy.target_auth_ids) {
        if (auth.empty() || !consumed.insert(auth).second) continue;
        FoldRule rule;
        rule.id = new_rule_id();
        rule.pending_provider = true;
        rule.legacy_auth_ids.push_back(auth);
        st.rules.push_back(std::move(rule));
    }
    return st;
}

bool backfill_pending_legacy_state(PersistedState& state,
                                   const ProviderCatalog& catalog) {
    bool changed = false;
    std::unordered_set<std::string> cancelled_auths(state.cancelled_legacy_auth_ids.begin(),
                                                    state.cancelled_legacy_auth_ids.end());
    std::unordered_set<std::string> cancelled_prefixes(state.cancelled_legacy_prefixes.begin(),
                                                       state.cancelled_legacy_prefixes.end());
    std::unordered_set<std::string> existing_provider_keys;
    for (const auto& r : state.rules) {
        if (!r.pending_provider && !r.provider_key.empty()) existing_provider_keys.insert(r.provider_key);
    }

    // 1. Resolve pending_provider rules with legacy_auth_ids
    for (auto& rule : state.rules) {
        if (!rule.pending_provider || rule.legacy_auth_ids.empty()) continue;
        std::vector<std::string> active_auths;
        for (const auto& aid : rule.legacy_auth_ids) {
            if (!cancelled_auths.count(aid)) active_auths.push_back(aid);
        }
        if (active_auths.empty()) continue;
        const ProviderEntry* matched = nullptr;
        bool multiple = false;
        for (const auto& aid : active_auths) {
            const auto it = catalog.by_auth_id.find(aid);
            if (it == catalog.by_auth_id.end() || it->second.size() != 1) { multiple = true; break; }
            const auto& p = catalog.providers[it->second[0]];
            if (p.ambiguous) { multiple = true; break; }
            if (!matched) matched = &p;
            else if (matched->provider_key != p.provider_key) { multiple = true; break; }
        }
        if (!matched || multiple) continue;
        rule.pending_provider = false;
        rule.provider_key = matched->provider_key;
        rule.provider_type = matched->provider_type;
        rule.provider_name = matched->provider_name;
        rule.base_url = matched->base_url;
        if (rule.models.empty()) {
            for (const auto& m : matched->models) rule.models.push_back(m.name);
        }
        if (active_auths.size() < matched->credentials.size()) {
            rule.allowed_auth_ids = active_auths;
        }
        rule.enabled = !rule.models.empty() && !rule.manually_disabled;
        existing_provider_keys.insert(matched->provider_key);
        changed = true;
    }

    // 2. Resolve pending_legacy_prefixes
    if (!state.pending_legacy_prefixes.empty()) {
        for (const auto& prefix : state.pending_legacy_prefixes) {
            if (prefix.empty() || cancelled_prefixes.count(prefix)) continue;
            for (const auto& provider : catalog.providers) {
                if (provider.ambiguous || !starts_with(provider.provider_name, prefix)) continue;
                if (existing_provider_keys.count(provider.provider_key)) continue;
                FoldRule rule;
                rule.id = new_rule_id();
                rule.provider_key = provider.provider_key;
                rule.provider_type = provider.provider_type;
                rule.provider_name = provider.provider_name;
                rule.base_url = provider.base_url;
                for (const auto& m : provider.models) rule.models.push_back(m.name);
                rule.enabled = !rule.models.empty();
                existing_provider_keys.insert(provider.provider_key);
                state.rules.push_back(std::move(rule));
                changed = true;
            }
        }
        state.pending_legacy_prefixes.clear();
    }
    return changed;
}

std::string new_rule_id() {
    std::random_device random;
    static constexpr char hex[] = "0123456789abcdef";
    std::string id = "r-";
    for (int i = 0; i < 4; ++i) {
        const auto value = random();
        for (int shift = 28; shift >= 0; shift -= 4) id.push_back(hex[(value >> shift) & 15]);
    }
    return id;
}

PluginConfig migrate_legacy_config(const PluginConfig& legacy, const ProviderCatalog& catalog) {
    PluginConfig migrated = legacy;
    if (!legacy.valid || legacy.rules_migrated) return migrated;
    migrated.config_version = 2;
    migrated.rules_migrated = true;
    migrated.rules.clear();
    std::unordered_set<std::string> manual(legacy.target_auth_ids.begin(), legacy.target_auth_ids.end());
    std::unordered_set<std::string> consumed;
    for (const auto& provider : catalog.providers) {
        bool chosen = starts_with(provider.provider_name, go_trim_space(legacy.target_name_prefix));
        for (const auto& credential : provider.credentials) {
            if (manual.count(credential.auth_id)) chosen = true;
        }
        if (!chosen) continue;
        FoldRule rule;
        rule.id = new_rule_id();
        rule.provider_type = provider.provider_type;
        rule.provider_name = provider.provider_name;
        rule.base_url = provider.base_url;
        if (provider.ambiguous) {
            rule.pending_provider = true;
            for (const auto& credential : provider.credentials) {
                rule.legacy_auth_ids.push_back(credential.auth_id);
                consumed.insert(credential.auth_id);
            }
        } else {
            rule.provider_key = provider.provider_key;
            for (const auto& model : provider.models) rule.models.push_back(model.name);
            rule.enabled = !rule.models.empty();
            for (const auto& credential : provider.credentials) consumed.insert(credential.auth_id);
        }
        migrated.rules.push_back(std::move(rule));
    }
    for (const auto& auth : legacy.target_auth_ids) {
        if (auth.empty() || !consumed.insert(auth).second) continue;
        FoldRule rule;
        rule.id = new_rule_id();
        rule.pending_provider = true;
        rule.legacy_auth_ids.push_back(auth);
        migrated.rules.push_back(std::move(rule));
    }
    return migrated;
}

JsonValue plugin_config_write_fields(const PluginConfig& config, std::string_view commit_id) {
    JsonValue result = JsonValue::make_object();
    result.set("config_version", JsonValue::make_int(config.config_version));
    result.set("rules_migrated", JsonValue::make_bool(config.rules_migrated));
    result.set("trigger_turns", JsonValue::make_int(config.trigger_turns));
    result.set("keep_turns", JsonValue::make_int(config.keep_turns));
    result.set("last_commit_id", JsonValue::make_string(std::string(commit_id)));
    JsonValue rules = JsonValue::make_array();
    for (const auto& rule : config.rules) {
        JsonValue value = JsonValue::make_object();
        value.set("id", JsonValue::make_string(rule.id));
        value.set("provider_key", JsonValue::make_string(rule.provider_key));
        value.set("provider_type", JsonValue::make_string(rule.provider_type));
        value.set("provider_name", JsonValue::make_string(rule.provider_name));
        value.set("base_url", JsonValue::make_string(rule.base_url));
        value.set("models", string_array(rule.models));
        value.set("enabled", JsonValue::make_bool(rule.enabled));
        value.set("pending_provider", JsonValue::make_bool(rule.pending_provider));
        value.set("legacy_auth_ids", string_array(rule.legacy_auth_ids));
        rules.as_array().push_back(std::move(value));
    }
    result.set("rules", std::move(rules));
    return result;
}

bool resolve_selected_model(const ProviderCredential& credential, std::string_view routed_model,
                            std::string_view actual_model, std::string& configured_name) {
    configured_name.clear();
    std::string requested = go_trim_space(routed_model);
    const auto actual = go_trim_space(actual_model);
    if (requested.empty() || actual.empty() || credential.routing_models.empty()) return false;
    const auto prefix = credential.prefix + "/";
    if (!credential.prefix.empty() && starts_with(requested, prefix)) requested.erase(0, prefix.size());
    const auto requested_suffix = suffix(requested);
    std::vector<std::string> candidates{requested};
    if (!requested_suffix.model.empty() && requested_suffix.model != requested) candidates.push_back(requested_suffix.model);
    const bool pooled = starts_with(credential.auth_id, "openai-compatibility:");
    if (!pooled) {
        // 对应宿主 compileAPIKeyModelAliasForModels：精确键和基础键按首次出现登记。
        std::unordered_map<std::string, std::string> table;
        for (const auto& model : credential.routing_models) {
            if (model.alias.empty() || model.name.empty()) continue;
            for (const auto& key : {model.alias, suffix(model.alias).model, model.name, suffix(model.name).model}) {
                if (!key.empty()) table.emplace(go_to_lower_utf8(go_trim_space(key)), model.name);
            }
        }
        for (const auto& candidate : candidates) {
            const auto found = table.find(go_to_lower_utf8(candidate));
            if (found == table.end()) continue;
            if (!same_model(preserve_suffix(found->second, requested_suffix), actual)) return false;
            // 执行字符串合并后的不同配置身份，仍按方案 A 透传。
            for (const auto& other : credential.routing_models) {
                if (other.name != found->second && same_model(other.alias, candidate) &&
                    same_model(preserve_suffix(other.name, requested_suffix), actual)) return false;
            }
            configured_name = found->second;
            return true;
        }
    }
    for (const auto& candidate : candidates) {
        bool matched_alias = false;
        std::string first_execution;
        std::unordered_set<std::string> interpretations;
        for (const auto& model : credential.routing_models) {
            if (model.alias.empty() || !same_model(model.alias, candidate)) continue;
            const auto execution = preserve_suffix(go_trim_space(model.name), requested_suffix);
            if (!matched_alias) first_execution = execution;
            matched_alias = true;
            if (same_model(execution, actual)) interpretations.insert(model.name);
        }
        if (matched_alias) {
            // 标量家族不轮转到第二项，但仍拒绝相同执行字符串的原模型歧义。
            if ((!pooled && !same_model(first_execution, actual)) || interpretations.size() != 1) return false;
            configured_name = *interpretations.begin();
            return true;
        }
    }
    for (const auto& candidate : candidates) {
        std::unordered_set<std::string> interpretations;
        for (const auto& model : credential.routing_models) {
            if (!same_model(model.name, candidate)) continue;
            if (same_model(preserve_suffix(go_trim_space(model.name), requested_suffix), actual)) interpretations.insert(model.name);
        }
        if (!interpretations.empty()) {
            if (interpretations.size() != 1) return false;
            configured_name = *interpretations.begin();
            return true;
        }
    }
    return false;
}

namespace {

std::string normalized_uuid(std::string_view raw) {
    std::string value = go_to_lower_utf8(go_trim_space(raw));
    if (value.size() != 36) return {};
    for (size_t i = 0; i < value.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (value[i] != '-') return {}; }
        else if (!((value[i] >= '0' && value[i] <= '9') || (value[i] >= 'a' && value[i] <= 'f'))) return {};
    }
    return value;
}

bool valid_management_origin(std::string_view url) {
    const auto scheme = url.find("://");
    if (scheme == std::string_view::npos) return false;
    const bool tls = url.substr(0, scheme) == "https";
    if (!tls && url.substr(0, scheme) != "http") return false;
    const auto authority = url.substr(scheme + 3);
    if (authority.empty() || authority.find_first_of("/\\?#@\r\n\t ") != std::string_view::npos ||
        authority.find('\0') != std::string_view::npos) return false;
    std::string_view host = authority, port;
    if (authority.front() == '[') {
        const auto end = authority.find(']');
        if (end == std::string_view::npos) return false;
        host = authority.substr(0, end + 1);
        if (end + 1 < authority.size()) {
            if (authority[end + 1] != ':') return false;
            port = authority.substr(end + 2);
            if (port.empty()) return false;
        }
    } else if (const auto colon = authority.find(':'); colon != std::string_view::npos) {
        host = authority.substr(0, colon);
        port = authority.substr(colon + 1);
        if (port.empty()) return false;
    }
    if (host.empty() || (!tls && host != "127.0.0.1" && host != "[::1]")) return false;
    if (!port.empty()) {
        unsigned number = 0;
        const auto converted = std::from_chars(port.data(), port.data() + port.size(), number);
        if (converted.ec != std::errc() || converted.ptr != port.data() + port.size() || !number || number > 65535) return false;
    }
    return true;
}

std::string providers_fingerprint(const JsonValue& root) {
    // 原始供应商配置（含模型顺序、每 key 覆盖）及其他路由插件的配置均参与摘要。
    // 剔除本插件节点及已知的 v8 格式标记；供应商和路由内容仍完整参与比较。
    JsonValue rest = JsonValue::make_object();
    ScopedJsonZero guard(rest);
    for (const auto& field : root.as_object()) {
        int64_t format_version = 0;
        if (field.first == "config-version" && field.second.as_int64(format_version) && format_version == 8) continue;
        if (field.first == "plugins" && field.second.is_object()) {
            JsonValue plugins = JsonValue::make_object();
            ScopedJsonZero plugins_guard(plugins);
            for (const auto& p : field.second.as_object()) {
                if (p.first != "configs" || !p.second.is_object()) plugins.set(p.first, p.second);
                else {
                    JsonValue configs = JsonValue::make_object();
                    ScopedJsonZero configs_guard(configs);
                    for (const auto& c : p.second.as_object()) if (c.first != "xingchi-turn-fold") configs.set(c.first, c.second);
                    plugins.set(p.first, std::move(configs));
                }
            }
            rest.set(field.first, std::move(plugins));
        } else rest.set(field.first, field.second);
    }
    return configuration_fingerprint(rest);
}

} // namespace

std::string non_plugin_config_fingerprint(const JsonValue& root) { return providers_fingerprint(root); }

std::string plugin_settings_fingerprint(const JsonValue& node) {
    JsonValue settings = JsonValue::make_object();
    ScopedJsonZero guard(settings);
    for (const auto& field : node.as_object()) {
        if (field.first != "management_url" && field.first != "management_key" && field.first != "management_server_id")
            settings.set(field.first, field.second);
    }
    return plugin_node_fingerprint(settings);
}

bool execution_model_allowed(const ProviderCredential& credential, std::string_view routed,
                             std::string_view executed) {
    const std::string actual = go_to_lower_utf8(go_trim_space(executed));
    if (actual.empty()) return false;
    std::string route = go_trim_space(routed);
    const std::string prefix = credential.prefix + "/";
    if (!credential.prefix.empty() && starts_with(route, prefix)) route.erase(0, prefix.size());
    const auto route_suffix = suffix(route);
    const std::string route_base = go_to_lower_utf8(go_trim_space(route_suffix.present ? route_suffix.model : route));
    const auto actual_suffix = suffix(go_trim_space(executed));
    const std::string actual_base = go_to_lower_utf8(go_trim_space(actual_suffix.present ? actual_suffix.model : executed));
    if (actual_base.empty()) return false;

    if (model_is_excluded(credential, {actual, go_to_lower_utf8(route)}) ||
        model_is_excluded(credential, {actual_base, route_base})) return false;
    const auto uses_route = [&](const OrderedModel& model) {
        const auto alias = go_to_lower_utf8(go_trim_space(model.alias.empty() ? model.name : model.alias));
        const auto parsed = suffix(alias);
        return alias == go_to_lower_utf8(route) || parsed.model == route_base;
    };
    const bool known_route = std::any_of(credential.routing_models.begin(), credential.routing_models.end(), uses_route);
    for (const auto& model : credential.routing_models) {
        const auto name = go_to_lower_utf8(go_trim_space(model.name));
        const bool candidate = name == actual || (actual_suffix.present && name == actual_base);
        if (candidate && model_is_excluded(credential, {model.name, {}})) return false;
        if ((uses_route(model) || (candidate && !known_route)) && model_is_excluded(credential, model)) return false;
    }
    return true;
}

bool matches_execution_model(const RuntimeCredentialMatch& match, std::string_view routed,
                             std::string_view executed) {
    if (!execution_model_allowed(match.credential, routed, executed)) return false;
    const auto actual = go_to_lower_utf8(go_trim_space(executed));
    const auto actual_suffix = suffix(go_trim_space(executed));
    const auto base = go_to_lower_utf8(go_trim_space(actual_suffix.present ? actual_suffix.model : executed));
    std::unordered_set<std::string> exact_names;
    std::unordered_set<std::string> base_names;
    for (const auto& model : match.credential.routing_models) {
        const auto name = go_to_lower_utf8(go_trim_space(model.name));
        const auto model_suffix = suffix(go_trim_space(model.name));
        const auto model_base = go_to_lower_utf8(go_trim_space(model_suffix.present ? model_suffix.model : model.name));
        if (name == actual) exact_names.insert(name);
        // 后缀兼容只把实际模型映射到不带字面后缀的配置项；带后缀配置项必须走精确匹配。
        if (!model_suffix.present && model_base == base) base_names.insert(name);
    }
    const auto selected = [&](const std::unordered_set<std::string>& names) {
        return std::any_of(names.begin(), names.end(), [&](const auto& name) { return match.selected_models.count(name) != 0; });
    };
    if (!exact_names.empty()) {
        // 同一执行串也可能来自基础名附加思考后缀；仅选其中一种解释时不能扩大折叠。
        return selected(exact_names) && (!actual_suffix.present || base_names.empty() || selected(base_names));
    }
    if (!base_names.empty()) return base_names.size() == 1 && selected(base_names);
    std::unordered_set<std::string> fallback_bases;
    for (const auto& fallback : match.fallback_models) {
        const auto normalized = go_to_lower_utf8(go_trim_space(fallback));
        const auto fallback_suffix = suffix(go_trim_space(fallback));
        const auto fallback_base = go_to_lower_utf8(go_trim_space(fallback_suffix.present ? fallback_suffix.model : fallback));
        if (normalized == actual || fallback_base == base) fallback_bases.insert(fallback_base);
    }
    return fallback_bases.size() == 1;
}

bool resolve_enrollment_model(const ProviderCredential& credential, std::string_view routed,
                              std::string_view executed, std::string& stored_name, bool& is_fallback) {
    stored_name.clear();
    is_fallback = false;
    if (!execution_model_allowed(credential, routed, executed)) return false;
    const auto actual = go_to_lower_utf8(go_trim_space(executed));
    const auto actual_suffix = suffix(go_trim_space(executed));
    const auto base = go_to_lower_utf8(go_trim_space(actual_suffix.present ? actual_suffix.model : executed));
    if (actual.empty() || base.empty()) return false;
    std::unordered_set<std::string> exact;
    std::unordered_set<std::string> bases;
    std::string exact_name, base_name;
    for (const auto& model : credential.routing_models) {
        const auto name = go_to_lower_utf8(go_trim_space(model.name));
        const auto model_suffix = suffix(go_trim_space(model.name));
        const auto model_base = go_to_lower_utf8(go_trim_space(model_suffix.present ? model_suffix.model : model.name));
        if (name == actual) { exact.insert(name); exact_name = model.name; }
        if (!model_suffix.present && model_base == base) { bases.insert(name); base_name = model.name; }
    }
    if (!exact.empty()) {
        if (exact.size() != 1) return false;
        stored_name = std::move(exact_name);
        return true;
    }
    if (!bases.empty()) {
        if (bases.size() != 1) return false;
        stored_name = std::move(base_name);
        return true;
    }
    stored_name = actual_suffix.present ? go_trim_space(actual_suffix.model) : go_trim_space(executed);
    is_fallback = !stored_name.empty();
    return is_fallback;
}

bool provider_model_available(const ProviderEntry& provider, std::string_view model) {
    if (provider.ambiguous) return false;
    for (const auto& key : provider.credentials) for (const auto& candidate : key.routing_models) {
        if (candidate.name == model && !model_is_excluded(key, candidate)) return true;
    }
    return false;
}

std::string public_provider_key(std::string_view key) {
    return key.empty() ? std::string() : "p-" + sha256_hex(key);
}

std::string display_base_url(std::string_view url) {
    const auto scheme = url.find("://");
    if (scheme == std::string_view::npos) return {};
    const auto end = url.find_first_of("?#", scheme + 3);
    std::string display(url.substr(0, end));
    const auto authority_end = display.find('/', scheme + 3);
    const auto at = display.rfind('@', authority_end == std::string::npos ? display.size() : authority_end);
    if (at != std::string::npos && at >= scheme + 3) display.erase(scheme + 3, at - scheme - 2);
    return display;
}

bool manual_gpt_compat_site_matches(const ProviderCatalog& catalog,
                                    const std::string& provider_key,
                                    const std::string& auth_id) {
    if (provider_key.empty() || auth_id.empty()) return false;
    const auto by_key = catalog.by_key.find(provider_key);
    if (by_key == catalog.by_key.end() || by_key->second >= catalog.providers.size()) return false;
    const auto& provider = catalog.providers[by_key->second];
    if (provider.provider_key != provider_key || provider.ambiguous || !provider.from_api_keys_codex) return false;
    const auto owners = catalog.by_auth_id.find(auth_id);
    if (owners == catalog.by_auth_id.end() || owners->second.size() != size_t(1) ||
        owners->second.front() != by_key->second) return false;
    return std::any_of(provider.credentials.begin(), provider.credentials.end(), [&](const ProviderCredential& credential) {
        return credential.auth_id == auth_id && credential.from_api_keys_codex;
    });
}

JsonValue management_registration() {
    JsonValue result = JsonValue::make_object();
    JsonValue routes = JsonValue::make_array();
    for (const auto& route : {std::pair<const char*, const char*>{"GET", "/state"},
            {"POST", "/refresh"}, {"POST", "/catalog-sync"},
            {"POST", "/rules"}, {"PUT", "/rules"}, {"DELETE", "/rules"},
            {"PUT", "/params"}, {"PUT", "/settings"}, {"PUT", "/gpt-compat"},
            {"POST", "/records/clear"}, {"POST", "/state/confirm-recover"}}) {
        JsonValue row = JsonValue::make_object();
        row.set("Method", JsonValue::make_string(route.first));
        row.set("Path", JsonValue::make_string(std::string("/plugins/xingchi-turn-fold") + route.second));
        routes.as_array().push_back(std::move(row));
    }
    JsonValue resources = JsonValue::make_array();
    JsonValue resource = JsonValue::make_object();
    resource.set("Path", JsonValue::make_string("/open"));
    resource.set("Menu", JsonValue::make_string(u8"破除百限"));
    resource.set("Description", JsonValue::make_string(u8"零配置自动折叠超长对话历史，触限自动收录站点与模型"));
    resources.as_array().push_back(std::move(resource));
    result.set("Routes", std::move(routes));
    result.set("Resources", std::move(resources));
    return result;
}

JsonValue management_state(const PluginConfig& config, const ProviderCatalog& catalog,
                           std::string_view revision, std::string_view directory_status, const SaveResult& saved) {
    JsonValue result = JsonValue::make_object();
    result.set("revision", JsonValue::make_string(std::string(revision)));
    result.set("migrated", JsonValue::make_bool(config.rules_migrated));
    result.set("directory_status", JsonValue::make_string(std::string(directory_status)));
    JsonValue params = JsonValue::make_object();
    params.set("trigger_turns", JsonValue::make_int(config.trigger_turns));
    params.set("keep_turns", JsonValue::make_int(config.keep_turns));
    result.set("params", std::move(params));
    const char* outcome = "not_written";
    switch (saved.outcome) {
        case SaveOutcome::Conflict: outcome = "conflict"; break;
        case SaveOutcome::WrittenPending: outcome = "written_pending"; break;
        case SaveOutcome::Unknown: outcome = "unknown"; break;
        case SaveOutcome::Applied: outcome = "applied"; break;
        default: break;
    }
    JsonValue save = JsonValue::make_object();
    save.set("status", JsonValue::make_string(outcome));
    save.set("message", JsonValue::make_string(saved.message));
    result.set("save", std::move(save));
    JsonValue providers = JsonValue::make_array();
    for (const auto& provider : catalog.providers) {
        JsonValue row = JsonValue::make_object();
        row.set("provider_key", JsonValue::make_string(public_provider_key(provider.provider_key)));
        row.set("provider_type", JsonValue::make_string(provider.provider_type));
        row.set("provider_name", JsonValue::make_string(provider.provider_name));
        row.set("display_name", JsonValue::make_string(provider.provider_name.empty() ? provider.provider_type : provider.provider_name));
        row.set("base_url", JsonValue::make_string(display_base_url(provider.base_url)));
        row.set("prefix", JsonValue::make_string(provider.prefix));
        row.set("ambiguous", JsonValue::make_bool(provider.ambiguous));
        row.set("key_count", JsonValue::make_uint(provider.credentials.size()));
        JsonValue models = JsonValue::make_array();
        for (const auto& model : provider.models) {
            JsonValue item = JsonValue::make_object();
            item.set("name", JsonValue::make_string(model.name));
            item.set("aliases", string_array(model.aliases));
            item.set("available", JsonValue::make_bool(provider_model_available(provider, model.name)));
            models.as_array().push_back(std::move(item));
        }
        row.set("models", std::move(models));
        providers.as_array().push_back(std::move(row));
    }
    result.set("providers", std::move(providers));
    JsonValue rules = JsonValue::make_array();
    for (const auto& rule : config.rules) {
        JsonValue row = JsonValue::make_object();
        row.set("id", JsonValue::make_string(rule.id));
        row.set("provider_key", JsonValue::make_string(public_provider_key(rule.provider_key)));
        row.set("provider_type", JsonValue::make_string(rule.provider_type));
        row.set("provider_name", JsonValue::make_string(rule.provider_name));
        row.set("base_url", JsonValue::make_string(display_base_url(rule.base_url)));
        row.set("models", string_array(rule.models));
        row.set("fallback_models", string_array(rule.fallback_models));
        row.set("enabled", JsonValue::make_bool(rule.enabled));
        row.set("pending_provider", JsonValue::make_bool(rule.pending_provider));
        row.set("legacy_auth_ids", string_array(rule.legacy_auth_ids));
        const auto found = catalog.by_key.find(rule.provider_key);
        const ProviderEntry* provider = found == catalog.by_key.end() ? nullptr : &catalog.providers[found->second];
        JsonValue invalid = JsonValue::make_array();
        size_t valid_models = 0;
        for (const auto& model : rule.models) {
            const bool fallback = std::any_of(rule.fallback_models.begin(), rule.fallback_models.end(),
                [&](const std::string& item) { return same_model(item, model); });
            if (fallback || (provider && provider_model_available(*provider, model))) ++valid_models;
            else invalid.as_array().push_back(JsonValue::make_string(model));
        }
        const char* status = "active";
        if (rule.pending_provider) status = "pending_provider";
        else if (!provider || provider->ambiguous) status = "invalid_provider";
        else if (rule.models.empty()) status = "pending_models";
        else if (!valid_models) status = "invalid_models";
        else if (!rule.enabled) status = "disabled";
        row.set("status", JsonValue::make_string(status));
        const char* runtime = directory_status == "ready" ? status : "paused";
        row.set("runtime_status", JsonValue::make_string(runtime));
        row.set("effective_model_count", JsonValue::make_uint(rule.enabled && directory_status == "ready" ? valid_models : 0));
        row.set("invalid_models", std::move(invalid));
        rules.as_array().push_back(std::move(row));
    }
    result.set("rules", std::move(rules));
    return result;
}

HostConfigClient::HostConfigClient(LocalHttpRequestFn transfer)
    : transfer_(transfer ? std::move(transfer) : LocalHttpRequestFn(winhttp_local_request)),
      recovery_cancel_(std::make_shared<HttpCancelState>()) {}

HostConfigClient::~HostConfigClient() { secure_zero(key_.data(), key_.size()); }

void HostConfigClient::set_invalidated(std::function<void()> callback) {
    std::lock_guard<std::mutex> lock(mu_);
    invalidated_ = std::move(callback);
}

void HostConfigClient::inherit_identity_lock(std::string digest, std::function<bool(std::string_view)> save,
                                             std::function<std::string()> read) {
    std::lock_guard<std::mutex> lock(mu_);
    inherited_identity_lock_ = std::move(digest);
    save_identity_lock_ = std::move(save);
    read_identity_lock_ = std::move(read);
}

bool HostConfigClient::persist_identity_lock_locked(std::string_view digest) {
    if (!save_identity_lock_) return true;
    try { return save_identity_lock_(digest); } catch (...) { return false; }
}

void HostConfigClient::halt(bool final_stop) {
    std::shared_ptr<HttpCancelState> active, recovery;
    {
        std::lock_guard<std::mutex> lock(mu_);
        stopping_ = true;
        final_stop_ = final_stop_ || final_stop;
        drained_ = false;
        active = active_transfer_cancel_;
        recovery = recovery_cancel_;
    }
    if (active) active->cancel();
    recovery->cancel();
}

void HostConfigClient::stop() { halt(true); }

void HostConfigClient::drain() {
    halt(false);
    // read/persist 全程持有此锁；等待响应分类及进程锁写入完成后再交给新 DLL。
    std::lock_guard<std::mutex> operation(io_mu_);
    std::lock_guard<std::mutex> lock(mu_);
    drained_ = true;
}

void HostConfigClient::resume() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!stopping_ || final_stop_ || !drained_) return;
    recovery_cancel_ = std::make_shared<HttpCancelState>();
    active_transfer_cancel_.reset();
    trusted_ = false;
    stopping_ = false;
    drained_ = false;
}

void HostConfigClient::configure(const PluginConfig& config) {
    const auto id = normalized_uuid(config.management_server_id);
    std::string url = go_trim_space(config.management_url);
    while (!url.empty() && url.back() == '/') url.pop_back();
    const bool valid = config.management_url_valid && valid_management_origin(url) && !id.empty() &&
                       !config.management_key.empty() && config.management_key.find_first_of("\r\n") == std::string::npos;
    JsonValue identity = JsonValue::make_array();
    ScopedJsonZero identity_guard(identity);
    identity.as_array().push_back(JsonValue::make_string(url));
    identity.as_array().push_back(JsonValue::make_string(config.management_key));
    identity.as_array().push_back(JsonValue::make_string(id));
    const auto digest = configuration_fingerprint(identity);
    std::lock_guard<std::mutex> lock(mu_);
    if (read_identity_lock_) {
        try { inherited_identity_lock_ = read_identity_lock_(); }
        catch (...) { inherited_identity_lock_ = "invalid"; }
    }
    if (configured_ && url_ == url && key_ == config.management_key && server_id_ == id && valid_ == valid) return;
    const bool inherited_lock = !inherited_identity_lock_.empty() &&
        (inherited_identity_lock_.size() != 64 || inherited_identity_lock_ == digest);
    const bool clear_record = (configured_ && connection_digest_ != digest) ||
        (!configured_ && !inherited_identity_lock_.empty() && !inherited_lock);
    bool record_ok = true;
    if (clear_record) record_ok = persist_identity_lock_locked({});
    secure_zero(key_.data(), key_.size());
    url_ = std::move(url);
    key_ = config.management_key;
    server_id_ = id;
    configured_ = true;
    valid_ = valid;
    trusted_ = false;
    blocked_ = inherited_lock || !record_ok;
    connection_digest_ = digest;
    if (clear_record && record_ok) inherited_identity_lock_.clear();
    save_ = {};
    pending_fields_.clear();
    pending_catalog_.clear();
    ++generation_;
}

bool HostConfigClient::enabled() const {
    std::lock_guard<std::mutex> lock(mu_);
    return valid_ && !blocked_ && !stopping_;
}

std::string HostConfigClient::connection_status() const {
    std::lock_guard<std::mutex> lock(mu_);
    if (server_id_.empty()) return "missing_instance";
    if (blocked_) return "identity_locked";
    if (!valid_) return "connection_not_configured";
    return trusted_ ? "verified" : "verifying";
}

LocalHttpResult HostConfigClient::exchange(const Connection& connection, std::string_view method,
    std::string_view path, std::string_view body, std::string_view revision, std::shared_ptr<HttpCancelState> cancel) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (connection.generation != generation_ || blocked_ || stopping_ || !valid_) return {};
    }
    HttpRequest request;
    ScopedStringZero key_guard(request.bearer_token);
    ScopedStringZero body_guard(request.body);
    request.method = method;
    request.url = connection.url + std::string(path);
    request.bearer_token = connection.key;
    request.expected_server_id = connection.server_id;
    request.body = body;
    request.if_match = revision;
    if (!cancel) cancel = std::make_shared<HttpCancelState>();
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (connection.generation != generation_ || blocked_ || stopping_ || !valid_) return {};
        active_transfer_cancel_ = cancel;
    }
    LocalHttpResult response;
    try { response = transfer_(request, cancel); }
    catch (...) {
        std::lock_guard<std::mutex> lock(mu_);
        if (active_transfer_cancel_ == cancel) active_transfer_cancel_.reset();
        throw;
    }
    std::function<void()> invalidate;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (active_transfer_cancel_ == cancel) active_transfer_cancel_.reset();
        if (connection.generation != generation_) {
            secure_zero(response.body.data(), response.body.size());
            return {};
        }
        const bool denied = response.status_code == 401 || response.status_code == 403;
        if (denied || ((response.ok || !response.server_id.empty()) && normalized_uuid(response.server_id) != connection.server_id)) {
            blocked_ = true;
            trusted_ = false;
            inherited_identity_lock_ = connection_digest_;
            if (!persist_identity_lock_locked(connection_digest_)) valid_ = false;
            secure_zero(response.body.data(), response.body.size());
            response.body.clear();
            response.ok = false;
            response.error_code = denied ? "auth_rejected" : "instance_mismatch";
            invalidate = invalidated_;
        }
    }
    if (invalidate) invalidate(); // 先撤下运行快照，再向管理入口返回错误。
    return response;
}

bool HostConfigClient::connect(Connection& connection, std::shared_ptr<HttpCancelState> cancel, std::string& error) {
    bool trusted = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        // 初始化快照可能早于旧 DLL 的迟到响应；真正鉴权前读取最终进程锁。
        if (read_identity_lock_) {
            std::string current;
            try { current = read_identity_lock_(); } catch (...) { current = "invalid"; }
            if (!current.empty() && (current.size() != 64 || current == connection_digest_)) {
                inherited_identity_lock_ = std::move(current);
                blocked_ = true;
                trusted_ = false;
            }
        }
        if (!valid_ || blocked_ || stopping_) { error = blocked_ ? "instance_locked" : "connection_not_configured"; return false; }
        connection.url = url_;
        connection.key = key_;
        connection.server_id = server_id_;
        connection.generation = generation_;
        trusted = trusted_;
    }
    if (trusted) return true;
    auto response = exchange(connection, "GET", "/v8/management/server/server-id", {}, {}, cancel);
    ScopedStringZero body_guard(response.body);
    JsonValue identity;
    ScopedJsonZero guard(identity);
    if (!response.ok || response.status_code != 200 || !json_parse(response.body, identity)) {
        error = "identity_not_confirmed";
        return false;
    }
    const auto* id = identity.find("server-id");
    std::function<void()> invalidate;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (connection.generation != generation_) { error = "configuration_changed"; return false; }
        if (!id || !id->is_string() || normalized_uuid(id->as_string()) != connection.server_id) {
            blocked_ = true;
            inherited_identity_lock_ = connection_digest_;
            if (!persist_identity_lock_locked(connection_digest_)) valid_ = false;
            invalidate = invalidated_;
            error = "instance_mismatch";
        } else if (stopping_) error = "configuration_changed";
        else trusted_ = true;
    }
    if (invalidate) invalidate();
    return error.empty();
}

HostConfigRead HostConfigClient::read_current(const Connection& connection, std::shared_ptr<HttpCancelState> cancel) {
    HostConfigRead result;
    auto response = exchange(connection, "GET", "/v8/management/config.yaml", {}, {}, cancel);
    ScopedStringZero body_guard(response.body);
    if (!response.ok || response.cancelled || response.status_code != 200 || response.etag.empty()) {
        result.error = "config_read_failed";
        return result;
    }
    JsonValue root;
    ScopedJsonZero root_guard(root);
    if (!parse_yaml_to_json(response.body, root) || !extract_provider_catalog(response.body, result.snapshot.catalog)) {
        result.error = "invalid_config";
        return result;
    }
    const auto* plugins = root.find("plugins");
    const auto* configs = plugins ? plugins->find("configs") : nullptr;
    const auto* node = configs ? configs->find("xingchi-turn-fold") : nullptr;
    if (!node || !node->is_object()) { result.error = "plugin_node_missing"; return result; }
    std::string yaml = json_stringify(*node);
    ScopedStringZero yaml_guard(yaml);
    result.snapshot.config = parse_plugin_config_yaml(yaml);
    secure_zero(result.snapshot.config.management_key.data(), result.snapshot.config.management_key.size());
    result.snapshot.config.management_key.clear();
    if (!result.snapshot.config.valid) { result.error = "invalid_plugin_config"; return result; }
    result.snapshot.revision = response.etag;
    result.snapshot.plugin_fingerprint = plugin_node_fingerprint(*node);
    result.snapshot.catalog_fingerprint = providers_fingerprint(root);
    result.snapshot.settings_fingerprint = plugin_settings_fingerprint(*node);
    result.ok = true;
    return result;
}

void HostConfigClient::reconcile(const HostConfigSnapshot& snapshot) {
    std::lock_guard<std::mutex> lock(mu_);
    if ((save_.outcome != SaveOutcome::Unknown && save_.outcome != SaveOutcome::WrittenPending) || save_.commit_id.empty()) return;
    const auto fields = plugin_config_write_fields(snapshot.config, save_.commit_id);
    if (snapshot.config.last_commit_id == save_.commit_id && configuration_fingerprint(fields) == pending_fields_) {
        save_.outcome = SaveOutcome::WrittenPending;
        save_.message = u8"已写入，运行生效待确认";
    } else {
        save_.outcome = SaveOutcome::Unknown;
        save_.message = u8"结果未知：当前内容与原提交不符，请核对配置";
    }
}

HostConfigRead HostConfigClient::read(std::shared_ptr<HttpCancelState> cancel) {
    std::lock_guard<std::mutex> operation(io_mu_);
    Connection connection;
    ScopedStringZero key_guard(connection.key);
    std::string error;
    if (!connect(connection, cancel, error)) return {false, {}, error};
    auto result = read_current(connection, cancel);
    if (result.ok) reconcile(result.snapshot);
    return result;
}

SaveResult HostConfigClient::persist(const PluginConfig& config, std::string_view expected_revision,
                                     std::shared_ptr<HttpCancelState> cancel) {
    std::lock_guard<std::mutex> operation(io_mu_);
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (save_.outcome == SaveOutcome::Unknown || save_.outcome == SaveOutcome::WrittenPending) return save_;
    }
    Connection connection;
    ScopedStringZero key_guard(connection.key);
    std::string error;
    if (!connect(connection, cancel, error)) return {SaveOutcome::NotWritten, {}, error};
    auto before = read_current(connection, cancel);
    if (!before.ok) return {SaveOutcome::NotWritten, {}, before.error};
    if (expected_revision.empty() || before.snapshot.revision != expected_revision)
        return {SaveOutcome::Conflict, {}, u8"配置已变化，请刷新后重试"};
    const auto commit = new_rule_id();
    const auto fields = plugin_config_write_fields(config, commit);
    const std::string body = json_stringify(fields);
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (generation_ != connection.generation) return {SaveOutcome::NotWritten, {}, "configuration_changed"};
        save_ = {SaveOutcome::Unknown, commit, u8"结果未知"};
        pending_fields_ = configuration_fingerprint(fields);
        pending_catalog_ = before.snapshot.catalog_fingerprint;
    }
    LocalHttpResult written;
    try {
        written = exchange(connection, "PATCH", "/v8/management/config/plugins/configs/xingchi-turn-fold", body, before.snapshot.revision, cancel);
    } catch (...) { /* 可能已提交，走回读而非再次写。 */ }
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (generation_ != connection.generation) return {SaveOutcome::Unknown, commit, u8"结果未知"};
        if (written.ok && !written.cancelled && (written.status_code == 409 || written.status_code == 412)) {
            save_ = {SaveOutcome::Conflict, commit, u8"保存冲突，未写入"};
            return save_;
        }
        if (written.ok && !written.cancelled && written.status_code == 200) {
            save_ = {SaveOutcome::WrittenPending, commit, u8"已写入，运行生效待确认"};
            return save_;
        }
    }
    try {
        // 原操作取消不应阻止核对；新读也必须经过相同实例门禁。
        auto after = read_current(connection, recovery_cancel_);
        if (after.ok) reconcile(after.snapshot);
    } catch (...) {}
    return save_state();
}

SaveResult HostConfigClient::save_state() const { std::lock_guard<std::mutex> lock(mu_); return save_; }

bool HostConfigClient::pending_matches(const PluginConfig& config) const {
    const auto digest = configuration_fingerprint(plugin_config_write_fields(config, config.last_commit_id));
    std::lock_guard<std::mutex> lock(mu_);
    return !stopping_ && !blocked_ && !save_.commit_id.empty() && save_.commit_id == config.last_commit_id &&
           (save_.outcome == SaveOutcome::WrittenPending || save_.outcome == SaveOutcome::Unknown) && digest == pending_fields_;
}

bool HostConfigClient::confirm_applied(std::string_view commit_id, std::string_view catalog_fingerprint,
                                     const PluginConfig* applied_config) {
    const auto digest = applied_config ? configuration_fingerprint(plugin_config_write_fields(*applied_config, applied_config->last_commit_id)) : std::string();
    std::lock_guard<std::mutex> lock(mu_);
    if (blocked_ || stopping_ || save_.outcome != SaveOutcome::WrittenPending || save_.commit_id != commit_id ||
        pending_catalog_ != catalog_fingerprint || (applied_config && digest != pending_fields_)) return false;
    save_.outcome = SaveOutcome::Applied;
    save_.message = u8"保存成功，已生效";
    return true;
}

} // namespace xctf
