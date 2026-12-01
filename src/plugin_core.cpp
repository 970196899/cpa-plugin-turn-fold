#include "plugin_core.hpp"

#include <chrono>
#include <vector>

#include "base64.hpp"
#include "folder.hpp"
#include "json.hpp"

namespace xctf {

namespace {

std::string make_ok_envelope(const JsonValue& result) {
    JsonValue env = JsonValue::make_object();
    env.set("ok", JsonValue::make_bool(true));
    env.set("result", result);
    return json_stringify(env);
}

std::string make_ok_empty_envelope() {
    return R"({"ok":true,"result":{}})";
}

std::string make_error_envelope(std::string_view code, std::string_view message) {
    JsonValue env = JsonValue::make_object();
    env.set("ok", JsonValue::make_bool(false));
    JsonValue err = JsonValue::make_object();
    err.set("code", JsonValue::make_string(std::string(code)));
    err.set("message", JsonValue::make_string(std::string(message)));
    env.set("error", std::move(err));
    return json_stringify(env);
}

int64_t default_clock_seconds() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::seconds>(now).count();
}

} // namespace

PluginCore::PluginCore(HostCallFn host_call, ClockFn clock_fn)
    : host_call_(std::move(host_call)), clock_fn_(std::move(clock_fn)) {}

int64_t PluginCore::now_seconds() const {
    if (clock_fn_) {
        return clock_fn_();
    }
    return default_clock_seconds();
}

PluginConfig PluginCore::snapshot_config() const {
    std::lock_guard<std::mutex> lk(mu_);
    return config_;
}

void PluginCore::shutdown() {
    std::lock_guard<std::mutex> lk(mu_);
    ++cache_gen_;
    auth_host_cache_.clear();
}

void PluginCore::emit_log(std::string_view callback_id,
                          std::string_view level,
                          std::string_view message,
                          std::string_view auth_index,
                          std::string_view source_format) const {
    if (!host_call_) {
        return;
    }
    JsonValue req = JsonValue::make_object();
    if (!callback_id.empty()) {
        req.set("host_callback_id", JsonValue::make_string(std::string(callback_id)));
    }
    req.set("level", JsonValue::make_string(std::string(level)));
    req.set("message", JsonValue::make_string(std::string(message)));
    JsonValue fields = JsonValue::make_object();
    fields.set("plugin", JsonValue::make_string("xingchi-turn-fold"));
    if (!auth_index.empty()) {
        fields.set("auth_index", JsonValue::make_string(std::string(auth_index)));
    }
    if (!source_format.empty()) {
        fields.set("source_format", JsonValue::make_string(std::string(source_format)));
    }
    req.set("fields", std::move(fields));

    std::string ignored_resp;
    host_call_("host.log", json_stringify(req), ignored_resp);
}

bool PluginCore::lookup_auth_host(std::string_view auth_index,
                                  std::string_view callback_id,
                                  std::string& out_host) {
    out_host.clear();
    if (auth_index.empty()) {
        return false;
    }
    const int64_t now = now_seconds();
    uint64_t observed_gen = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        observed_gen = cache_gen_;
        auto it = auth_host_cache_.find(std::string(auth_index));
        if (it != auth_host_cache_.end() && it->second.expires_at > now) {
            out_host = it->second.host;
            return true;
        }
    }

    if (!host_call_) {
        return false;
    }

    JsonValue req = JsonValue::make_object();
    req.set("auth_index", JsonValue::make_string(std::string(auth_index)));
    if (!callback_id.empty()) {
        req.set("host_callback_id", JsonValue::make_string(std::string(callback_id)));
    }

    std::string raw_resp;
    if (!host_call_("host.auth.get_runtime", json_stringify(req), raw_resp)) {
        emit_log(callback_id, "warn", "host.auth.get_runtime callback failed; passing through", auth_index);
        return false;
    }

    JsonValue env;
    std::string err;
    if (!json_parse(raw_resp, env, &err) || !env.is_object()) {
        emit_log(callback_id, "warn", "failed to parse host.auth.get_runtime response; passing through", auth_index);
        return false;
    }
    const JsonValue* ok_v = env.find("ok");
    if (!ok_v || !ok_v->is_bool() || !ok_v->as_bool()) {
        emit_log(callback_id, "warn", "host.auth.get_runtime returned ok=false; passing through", auth_index);
        return false;
    }
    const JsonValue* res_v = env.find("result");
    if (!res_v || !res_v->is_object()) {
        emit_log(callback_id, "warn", "host.auth.get_runtime missing result object; passing through", auth_index);
        return false;
    }
    const JsonValue* auth_v = res_v->find("auth");
    if (!auth_v || !auth_v->is_object()) {
        emit_log(callback_id, "warn", "host.auth.get_runtime missing auth object; passing through", auth_index);
        return false;
    }

    std::string base_url;
    if (const JsonValue* bu = auth_v->find("base_url"); bu && bu->is_string()) {
        base_url = bu->as_string();
    }
    std::string host = extract_url_host(base_url);

    {
        std::lock_guard<std::mutex> lk(mu_);
        if (cache_gen_ == observed_gen) {
            auth_host_cache_[std::string(auth_index)] =
                AuthHostCacheEntry{host, now + kAuthHostCacheTTLSeconds};
        }
    }
    out_host = std::move(host);
    return true;
}

std::string PluginCore::build_register_result_json() const {
    JsonValue result = JsonValue::make_object();
    result.set("schema_version", JsonValue::make_uint(kPluginSchemaVersion));

    JsonValue meta = JsonValue::make_object();
    meta.set("Name", JsonValue::make_string("xingchi-turn-fold"));
    meta.set("Version", JsonValue::make_string("0.1.1"));
    meta.set("Author", JsonValue::make_string("970196899"));
    meta.set("GitHubRepository", JsonValue::make_string("https://github.com/970196899/cpa-plugin-turn-fold"));
    meta.set("Logo", JsonValue::make_string(""));

    JsonValue fields = JsonValue::make_array();
    {
        JsonValue f = JsonValue::make_object();
        f.set("Name", JsonValue::make_string("target_host"));
        f.set("Type", JsonValue::make_string("string"));
        f.set("Default", JsonValue::make_string("api.xingchiapi.com"));
        f.set("Description", JsonValue::make_string(u8"生效的上游 base-url 主机名（精确匹配）"));
        fields.as_array().push_back(std::move(f));
    }
    {
        JsonValue f = JsonValue::make_object();
        f.set("Name", JsonValue::make_string("target_auth_ids"));
        f.set("Type", JsonValue::make_string("string"));
        f.set("Default", JsonValue::make_string(""));
        f.set("Description", JsonValue::make_string(u8"生效的凭据编号列表（逗号分隔，精确匹配 selected_auth_id；用于 config.yaml API-Key 凭据）"));
        fields.as_array().push_back(std::move(f));
    }
    {
        JsonValue f = JsonValue::make_object();
        f.set("Name", JsonValue::make_string("trigger_turns"));
        f.set("Type", JsonValue::make_string("integer"));
        f.set("Default", JsonValue::make_int(95));
        f.set("Description", JsonValue::make_string(u8"触发折叠的模型回复轮数阈值"));
        fields.as_array().push_back(std::move(f));
    }
    {
        JsonValue f = JsonValue::make_object();
        f.set("Name", JsonValue::make_string("keep_turns"));
        f.set("Type", JsonValue::make_string("integer"));
        f.set("Default", JsonValue::make_int(40));
        f.set("Description", JsonValue::make_string(u8"折叠后保留原样的模型回复轮数"));
        fields.as_array().push_back(std::move(f));
    }
    meta.set("ConfigFields", std::move(fields));
    result.set("metadata", std::move(meta));

    JsonValue caps = JsonValue::make_object();
    caps.set("request_interceptor", JsonValue::make_bool(true));
    caps.set("request_interceptor_omit_body_before", JsonValue::make_bool(true));
    caps.set("request_interceptor_omit_body_after", JsonValue::make_bool(false));
    result.set("capabilities", std::move(caps));

    return make_ok_envelope(result);
}

int PluginCore::handle_register_or_reconfigure(std::string_view request,
                                               std::string& response_envelope) {
    std::string yaml_text;
    std::string callback_id;
    if (!request.empty()) {
        JsonValue req_json;
        if (json_parse(request, req_json) && req_json.is_object()) {
            if (const JsonValue* cb = req_json.find("host_callback_id"); cb && cb->is_string()) {
                callback_id = cb->as_string();
            }
            if (const JsonValue* cy = req_json.find("config_yaml"); cy && cy->is_string() && !cy->as_string().empty()) {
                std::string decoded;
                if (base64_decode(cy->as_string(), decoded)) {
                    yaml_text = std::move(decoded);
                } else {
                    emit_log(callback_id, "warn", "failed to base64-decode config_yaml; using defaults");
                }
            }
        }
    }

    std::vector<std::string> warnings;
    PluginConfig new_cfg = parse_plugin_config_yaml(yaml_text, &warnings);
    {
        std::lock_guard<std::mutex> lk(mu_);
        config_ = std::move(new_cfg);
        ++cache_gen_;
        auth_host_cache_.clear();
    }
    for (const auto& w : warnings) {
        emit_log(callback_id, "warn", w);
    }

    response_envelope = build_register_result_json();
    return 0;
}

int PluginCore::handle_intercept_after(std::string_view request,
                                       std::string& response_envelope) {
    // Snapshot config once for the entire request to avoid mid-request reconfigure tearing
    const PluginConfig cfg = snapshot_config();

    JsonValue req_json;
    std::string err;
    if (!json_parse(request, req_json, &err) || !req_json.is_object()) {
        emit_log("", "warn", "failed to parse request.intercept_after envelope; passing through");
        response_envelope = make_ok_empty_envelope();
        return 0;
    }

    std::string callback_id;
    if (const JsonValue* cb = req_json.find("host_callback_id"); cb && cb->is_string()) {
        callback_id = cb->as_string();
    }

    std::string source_format;
    if (const JsonValue* sf = req_json.find("SourceFormat"); sf && sf->is_string()) {
        source_format = sf->as_string();
    }

    std::string auth_index;
    std::string auth_id;
    if (const JsonValue* meta = req_json.find("Metadata"); meta && meta->is_object()) {
        if (const JsonValue* ai = meta->find("selected_auth_index"); ai && ai->is_string()) {
            auth_index = ai->as_string();
        }
        if (const JsonValue* aid = meta->find("selected_auth_id"); aid && aid->is_string()) {
            auth_id = aid->as_string();
        }
    }

    bool matched = false;
    if (!auth_id.empty() && !cfg.target_auth_ids.empty()) {
        for (const auto& candidate : cfg.target_auth_ids) {
            if (candidate == auth_id) {
                matched = true;
                break;
            }
        }
    }
    if (!matched) {
        if (auth_index.empty()) {
            response_envelope = make_ok_empty_envelope();
            return 0;
        }
        std::string auth_host;
        if (!lookup_auth_host(auth_index, callback_id, auth_host)) {
            response_envelope = make_ok_empty_envelope();
            return 0;
        }
        if (auth_host.empty() || auth_host != cfg.target_host) {
            response_envelope = make_ok_empty_envelope();
            return 0;
        }
    }

    const JsonValue* body_v = req_json.find("Body");
    if (!body_v || !body_v->is_string() || body_v->as_string().empty()) {
        response_envelope = make_ok_empty_envelope();
        return 0;
    }

    std::string raw_body;
    if (!base64_decode(body_v->as_string(), raw_body)) {
        emit_log(callback_id, "warn", "failed to base64-decode request Body; passing through", auth_index, source_format);
        response_envelope = make_ok_empty_envelope();
        return 0;
    }

    FoldResult fold_res = fold_request_body(source_format, raw_body, cfg);
    if (fold_res.status == FoldStatus::Unchanged) {
        response_envelope = make_ok_empty_envelope();
        return 0;
    }
    if (fold_res.status == FoldStatus::ParseError) {
        emit_log(callback_id, "warn",
                 "turn-fold parse/validation failed (" + fold_res.error + "); passing through",
                 auth_index, source_format);
        response_envelope = make_ok_empty_envelope();
        return 0;
    }

    JsonValue result = JsonValue::make_object();
    result.set("Body", JsonValue::make_string(base64_encode(fold_res.body)));
    response_envelope = make_ok_envelope(result);
    return 0;
}

int PluginCore::handle_call(std::string_view method,
                            std::string_view request,
                            std::string& response_envelope) {
    if (method == "plugin.register" || method == "plugin.reconfigure") {
        return handle_register_or_reconfigure(request, response_envelope);
    }
    if (method == "plugin.quiesce") {
        response_envelope = make_ok_empty_envelope();
        return 0;
    }
    if (method == "plugin.shutdown") {
        shutdown();
        response_envelope = make_ok_empty_envelope();
        return 0;
    }
    if (method == "request.intercept_before") {
        response_envelope = make_ok_empty_envelope();
        return 0;
    }
    if (method == "request.intercept_after") {
        return handle_intercept_after(request, response_envelope);
    }
    response_envelope = make_error_envelope("not_implemented", "unsupported plugin method");
    return 1;
}

} // namespace xctf
