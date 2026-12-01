#include "plugin_core.hpp"

#include <chrono>
#include <optional>
#include <vector>

#include "base64.hpp"
#include "folder.hpp"
#include "json.hpp"
#include "provider_autodetect.hpp"
#include "sha256.hpp"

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

int64_t startup_backoff_seconds(int fail_count) {
    if (fail_count <= 1) return 1;
    if (fail_count == 2) return 2;
    return 5;
}

} // namespace

PluginCore::PluginCore(HostCallFn host_call, ClockFn clock_fn, LocalHttpGetFn http_get)
    : host_call_(std::move(host_call)),
      clock_fn_(std::move(clock_fn)),
      http_get_(http_get ? std::move(http_get) : LocalHttpGetFn(winhttp_local_get)) {}

PluginCore::~PluginCore() {
    shutdown();
}

int64_t PluginCore::now_seconds_nothrow() const noexcept {
    try {
        if (clock_fn_) {
            return clock_fn_();
        }
    } catch (...) {
    }
    return default_clock_seconds();
}

RequestConfigSnapshot PluginCore::snapshot_request_config() const {
    std::lock_guard<std::mutex> lk(mu_);
    return req_config_;
}

void PluginCore::shutdown() {
    std::shared_ptr<HttpCancelState> cancel_to_stop;
    std::thread thread_to_join;
    {
        std::lock_guard<std::mutex> lk(mu_);
        shutdown_requested_ = true;
        ++cache_gen_;
        auth_host_cache_.clear();
        auto_auth_ids_.clear();
        last_config_sha256_.clear();
        if (!refresh_config_.management_key.empty()) {
            secure_zero(&refresh_config_.management_key[0], refresh_config_.management_key.size());
            refresh_config_.management_key.clear();
        }
        cancel_to_stop = active_cancel_;
        if (refresh_thread_.joinable() && refresh_thread_.get_id() != std::this_thread::get_id()) {
            thread_to_join = std::move(refresh_thread_);
        }
    }
    if (cancel_to_stop) {
        cancel_to_stop->cancel();
    }
    refresh_cv_.notify_all();
    if (thread_to_join.joinable()) {
        thread_to_join.join();
    }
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

void PluginCore::emit_log_nothrow(std::string_view callback_id,
                                  std::string_view level,
                                  std::string_view message,
                                  std::string_view auth_index,
                                  std::string_view source_format) const noexcept {
    try {
        emit_log(callback_id, level, message, auth_index, source_format);
    } catch (...) {
        // Never allow logging failures to escape background thread
    }
}

void PluginCore::ensure_refresh_thread_started_locked() {
    if (!refresh_thread_.joinable() && !shutdown_requested_) {
        refresh_thread_ = std::thread([this]() { refresh_loop(); });
    }
}

void PluginCore::refresh_loop() noexcept {
    // Outer exception firewall: guarantee no exception ever escapes std::thread entry
    try {
        while (true) {
            uint64_t observed_gen = 0;
            bool has_observed_gen = false;

            // Per-iteration firewall: zero-allocation scheduling wait happens BEFORE any
            // heap-allocating RefreshConfig/string/shared_ptr construction, so sustained
            // bad_alloc still obeys backoff and wakes promptly on shutdown/reconfigure.
            try {
                std::unique_lock<std::mutex> lk(mu_);
                while (true) {
                    if (shutdown_requested_) {
                        return;
                    }
                    if (refresh_config_.management_key.empty() ||
                        refresh_config_.target_name_prefix.empty()) {
                        refresh_cv_.wait(lk, [this]() {
                            return shutdown_requested_ ||
                                   (!refresh_config_.management_key.empty() &&
                                    !refresh_config_.target_name_prefix.empty());
                        });
                        continue;
                    }
                    int64_t now = now_seconds_nothrow();
                    if (auto_refresh_dirty_ || now >= next_refresh_at_) {
                        break;
                    }
                    if (clock_fn_) {
                        // Injected fake clock: bounded 5ms step waits
                        refresh_cv_.wait_for(lk, std::chrono::milliseconds(5), [this]() {
                            return shutdown_requested_ || auto_refresh_dirty_;
                        });
                    } else {
                        int64_t remain_sec = next_refresh_at_ - now;
                        if (remain_sec < 1) remain_sec = 1;
                        refresh_cv_.wait_for(lk, std::chrono::seconds(remain_sec), [this]() {
                            return shutdown_requested_ || auto_refresh_dirty_;
                        });
                    }
                }

                // Capture generation BEFORE any potentially-throwing allocation
                observed_gen = cache_gen_;
                has_observed_gen = true;

                RefreshConfig refresh_cfg;
                ScopedStringZero key_guard(refresh_cfg.management_key);
                refresh_cfg = refresh_config_;
                std::string observed_sha = last_config_sha256_;
                std::shared_ptr<HttpCancelState> cancel = std::make_shared<HttpCancelState>();
                active_cancel_ = cancel;
                lk.unlock();

                run_one_refresh(observed_gen, std::move(refresh_cfg), std::move(observed_sha),
                                std::move(cancel));
            } catch (...) {
                bool should_log = false;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (shutdown_requested_) {
                        return;
                    }
                    // Generation isolation: ONLY mutate dirty/backoff if still on the same generation!
                    if (has_observed_gen && cache_gen_ == observed_gen) {
                        int64_t now = now_seconds_nothrow();
                        auto_refresh_dirty_ = false;
                        if (!has_succeeded_once_) {
                            ++startup_fail_count_;
                            next_refresh_at_ = now + startup_backoff_seconds(startup_fail_count_);
                        } else {
                            next_refresh_at_ = now + refresh_config_.refresh_interval_seconds;
                        }
                        should_log = true;
                    }
                }
                if (should_log) {
                    emit_log_nothrow("", "warn",
                                     "auto-detect refresh preparation failed; keeping previous list");
                }
            }
        }
    } catch (...) {
        emit_log_nothrow("", "warn", "background provider refresh loop terminated unexpectedly");
    }
}

void PluginCore::run_one_refresh(uint64_t observed_gen,
                                 RefreshConfig refresh_cfg,
                                 std::string observed_sha,
                                 std::shared_ptr<HttpCancelState> cancel) noexcept {
    ScopedStringZero key_guard(refresh_cfg.management_key);
    bool succeeded = false;
    bool changed = false;
    std::string new_sha;
    // Empty std::optional construction is strictly noexcept & zero-allocation;
    // unordered_set itself is emplaced inside try/catch so bad_alloc cannot call std::terminate.
    std::optional<std::unordered_set<std::string>> candidate_set;
    std::string warn_msg;

    // Inner exception firewall: build complete candidate_set outside mu_ so commit uses noexcept swap()
    try {
        if (!cancel || !cancel->valid()) {
            warn_msg = "auto-detect cancel event creation failed; keeping previous list";
        } else {
            std::string full_url = refresh_cfg.management_url + "/v0/management/config.yaml";
            LocalHttpResult http_res = http_get_(full_url, refresh_cfg.management_key, cancel);
            ScopedStringZero body_guard(http_res.body);

            if (http_res.cancelled) {
                warn_msg.clear();
            } else if (!http_res.ok) {
                warn_msg = "auto-detect config refresh http failed (" + http_res.error_code +
                           "); keeping previous list";
            } else if (http_res.status_code != 200) {
                warn_msg = "auto-detect config refresh returned HTTP " +
                           std::to_string(http_res.status_code) + "; keeping previous list";
            } else if (http_res.body.empty()) {
                warn_msg = "auto-detect config refresh returned empty body; keeping previous list";
            } else {
                new_sha = sha256_hex(http_res.body);
                if (!observed_sha.empty() && new_sha == observed_sha) {
                    succeeded = true;
                    changed = false;
                } else {
                    std::vector<std::string> new_ids;
                    std::string parse_err;
                    if (!extract_matching_auth_ids(http_res.body, refresh_cfg.target_name_prefix,
                                                   new_ids, &parse_err)) {
                        warn_msg = "auto-detect config YAML parse failed (" + parse_err +
                                   "); keeping previous list";
                    } else {
                        candidate_set.emplace();
                        candidate_set->reserve(new_ids.size());
                        for (auto& id : new_ids) {
                            candidate_set->insert(std::move(id));
                        }
                        succeeded = true;
                        changed = true;
                    }
                }
            }
        }
    } catch (...) {
        succeeded = false;
        changed = false;
        candidate_set.reset();
        try {
            warn_msg = "auto-detect config refresh threw unexpected exception; keeping previous list";
        } catch (...) {
            warn_msg.clear();
        }
    }

    // Commit phase: strictly non-throwing operations only (swap + integer updates + now_seconds_nothrow)
    bool should_log_warn = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (active_cancel_ == cancel) {
            active_cancel_.reset();
        }
        if (shutdown_requested_) {
            return;
        }
        // Generation mismatch: discard stale result without clearing new generation's dirty or advancing backoff
        if (cache_gen_ != observed_gen) {
            return;
        }
        int64_t now = now_seconds_nothrow();
        auto_refresh_dirty_ = false;
        if (succeeded) {
            if (changed && candidate_set.has_value()) {
                auto_auth_ids_.swap(*candidate_set);
                last_config_sha256_.swap(new_sha);
            }
            has_succeeded_once_ = true;
            startup_fail_count_ = 0;
            next_refresh_at_ = now + refresh_cfg.refresh_interval_seconds;
        } else {
            // Preserve previous auto_auth_ids_ untouched!
            if (!has_succeeded_once_) {
                ++startup_fail_count_;
                next_refresh_at_ = now + startup_backoff_seconds(startup_fail_count_);
            } else {
                next_refresh_at_ = now + refresh_cfg.refresh_interval_seconds;
            }
            should_log_warn = !warn_msg.empty();
        }
    }

    if (should_log_warn) {
        emit_log_nothrow("", "warn", warn_msg);
    }
}

std::string PluginCore::build_register_result_json() const {
    JsonValue result = JsonValue::make_object();
    result.set("schema_version", JsonValue::make_uint(kPluginSchemaVersion));

    JsonValue meta = JsonValue::make_object();
    meta.set("Name", JsonValue::make_string("xingchi-turn-fold"));
    meta.set("Version", JsonValue::make_string("0.2.0"));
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
        f.set("Description", JsonValue::make_string(u8"手填生效凭据编号列表（逗号分隔，与自动识别名单合并生效）"));
        fields.as_array().push_back(std::move(f));
    }
    {
        JsonValue f = JsonValue::make_object();
        f.set("Name", JsonValue::make_string("target_name_prefix"));
        f.set("Type", JsonValue::make_string("string"));
        f.set("Default", JsonValue::make_string(u8"星驰API"));
        f.set("Description", JsonValue::make_string(u8"自动识别的 AI 供应商名称前缀（留空关闭自动识别）"));
        fields.as_array().push_back(std::move(f));
    }
    {
        JsonValue f = JsonValue::make_object();
        f.set("Name", JsonValue::make_string("management_url"));
        f.set("Type", JsonValue::make_string("string"));
        f.set("Default", JsonValue::make_string("http://127.0.0.1:8317"));
        f.set("Description", JsonValue::make_string(u8"本机 CPA 管理接口地址（直连绕过全局代理）"));
        fields.as_array().push_back(std::move(f));
    }
    {
        JsonValue f = JsonValue::make_object();
        f.set("Name", JsonValue::make_string("management_key"));
        f.set("Type", JsonValue::make_string("string"));
        f.set("Default", JsonValue::make_string(""));
        f.set("Description", JsonValue::make_string(u8"本机 CPA 管理口令（仅用于拉取配置计算编号，绝不落盘或写日志）"));
        fields.as_array().push_back(std::move(f));
    }
    {
        JsonValue f = JsonValue::make_object();
        f.set("Name", JsonValue::make_string("refresh_interval_seconds"));
        f.set("Type", JsonValue::make_string("integer"));
        f.set("Default", JsonValue::make_int(60));
        f.set("Description", JsonValue::make_string(u8"自动比对配置并刷新凭据名单的周期（秒）"));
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
    ScopedStringZero yaml_guard(yaml_text);
    std::string callback_id;
    if (!request.empty()) {
        JsonValue req_json;
        if (json_parse(request, req_json) && req_json.is_object()) {
            if (const JsonValue* cb = req_json.find("host_callback_id"); cb && cb->is_string()) {
                callback_id = cb->as_string();
            }
            if (JsonValue* cy = req_json.find("config_yaml"); cy && cy->is_string() && !cy->as_string().empty()) {
                std::string decoded;
                if (base64_decode(cy->as_string(), decoded)) {
                    yaml_text = std::move(decoded);
                } else {
                    emit_log_nothrow(callback_id, "warn", "failed to base64-decode config_yaml; using defaults");
                }
                secure_zero(&cy->str_val[0], cy->str_val.size());
                cy->str_val.clear();
            }
        }
    }

    std::vector<std::string> warnings;
    PluginConfig parsed = parse_plugin_config_yaml(yaml_text, &warnings);
    ScopedStringZero parsed_key_guard(parsed.management_key);
    RequestConfigSnapshot new_req_cfg = parsed.request_snapshot();
    RefreshConfig new_ref_cfg = parsed.refresh_config();

    std::shared_ptr<HttpCancelState> old_cancel;
    {
        std::lock_guard<std::mutex> lk(mu_);
        bool prefix_changed = (refresh_config_.target_name_prefix != new_ref_cfg.target_name_prefix);
        if (!refresh_config_.management_key.empty()) {
            secure_zero(&refresh_config_.management_key[0], refresh_config_.management_key.size());
            refresh_config_.management_key.clear();
        }
        req_config_ = std::move(new_req_cfg);
        refresh_config_ = std::move(new_ref_cfg);
        ++cache_gen_;
        auth_host_cache_.clear();
        startup_fail_count_ = 0;
        old_cancel = active_cancel_;
        if (refresh_config_.target_name_prefix.empty()) {
            auto_auth_ids_.clear();
            last_config_sha256_.clear();
            auto_refresh_dirty_ = false;
        } else {
            if (prefix_changed) {
                last_config_sha256_.clear();
            }
            auto_refresh_dirty_ = true;
            if (!refresh_config_.management_key.empty()) {
                ensure_refresh_thread_started_locked();
            }
        }
    }

    if (old_cancel) {
        old_cancel->cancel();
    }
    refresh_cv_.notify_one();

    for (const auto& w : warnings) {
        emit_log_nothrow(callback_id, "warn", w);
    }

    response_envelope = build_register_result_json();
    return 0;
}

int PluginCore::handle_intercept_after(std::string_view request,
                                       std::string& response_envelope) {
    // O(1) lock-only snapshot: NEVER blocks on HTTP, NEVER copies management_key
    RequestConfigSnapshot cfg;
    bool auto_matched = false;

    JsonValue req_json;
    std::string err;
    if (!json_parse(request, req_json, &err) || !req_json.is_object()) {
        emit_log_nothrow("", "warn", "failed to parse request.intercept_after envelope; passing through");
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

    {
        std::lock_guard<std::mutex> lk(mu_);
        cfg = req_config_;
        if (!auth_id.empty() && auto_auth_ids_.find(auth_id) != auto_auth_ids_.end()) {
            auto_matched = true;
        }
    }

    // Strict O(1) credential-ID match: auto_auth_ids_ (name-prefix detected) UNION target_auth_ids (manual).
    // Never performs blocking host.auth.get_runtime callback and never misfolds non-xingchi providers by host.
    bool matched = auto_matched;
    if (!matched && !auth_id.empty() && !cfg.target_auth_ids.empty()) {
        for (const auto& candidate : cfg.target_auth_ids) {
            if (candidate == auth_id) {
                matched = true;
                break;
            }
        }
    }
    if (!matched) {
        response_envelope = make_ok_empty_envelope();
        return 0;
    }

    const JsonValue* body_v = req_json.find("Body");
    if (!body_v || !body_v->is_string() || body_v->as_string().empty()) {
        response_envelope = make_ok_empty_envelope();
        return 0;
    }

    std::string raw_body;
    if (!base64_decode(body_v->as_string(), raw_body)) {
        emit_log_nothrow(callback_id, "warn", "failed to base64-decode request Body; passing through", auth_index, source_format);
        response_envelope = make_ok_empty_envelope();
        return 0;
    }

    PluginConfig fold_cfg;
    fold_cfg.target_host = cfg.target_host;
    fold_cfg.trigger_turns = cfg.trigger_turns;
    fold_cfg.keep_turns = cfg.keep_turns;

    FoldResult fold_res = fold_request_body(source_format, raw_body, fold_cfg);
    if (fold_res.status == FoldStatus::Unchanged) {
        response_envelope = make_ok_empty_envelope();
        return 0;
    }
    if (fold_res.status == FoldStatus::ParseError) {
        emit_log_nothrow(callback_id, "warn",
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
