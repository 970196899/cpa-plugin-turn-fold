#include "plugin_core.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>

#include "base64.hpp"
#include "folder.hpp"
#include "json.hpp"
#include "panel_html.hpp"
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

PluginCore::PluginCore(HostCallFn host_call, ClockFn clock_fn, LocalHttpGetFn http_get,
                       std::shared_ptr<HostBootContext> boot, LocalHttpRequestFn http_request)
    : host_call_(std::move(host_call)),
      clock_fn_(std::move(clock_fn)),
      http_get_(http_get),
      boot_(std::move(boot)) {
    if (!http_request && http_get) {
        http_request = [get = std::move(http_get)](const HttpRequest& request, auto cancel) {
            if (request.method == "GET") return get(request.url, request.bearer_token, std::move(cancel));
            return LocalHttpResult{};
        };
    }
    config_client_ = std::make_unique<HostConfigClient>(std::move(http_request));
    if (boot_) config_client_->inherit_identity_lock(boot_->previous_identity_lock, boot_->save_identity_lock, boot_->read_identity_lock);
    config_client_->set_invalidated([this] {
        std::lock_guard<std::mutex> lock(mu_);
        active_snapshot_.reset();
        route_contexts_.clear();
        auto_auth_ids_.clear();
        ++cache_gen_;
        auto_refresh_dirty_ = false;
    });
    if (boot_ && boot_->save_process_marker) {
        restart_required_ = !boot_->previous_process_marker.empty() &&
            !startup_evidence_matches(*boot_, "\"" + boot_->config_sha256 + "\"", boot_->plugin_fingerprint);
        process_marker_ok_ = boot_->save_process_marker(restart_required_ ? "restart" : "seen");
    }
}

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
    config_client_->stop(); // 包括独立于原 PATCH 取消的核对读回。
    if (cancel_to_stop) {
        cancel_to_stop->cancel();
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        route_contexts_.clear();
        active_snapshot_.reset();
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
                    if (!lifecycle_valid_ || !config_client_->enabled()) {
                        refresh_cv_.wait(lk, [this]() {
                            return shutdown_requested_ || (lifecycle_valid_ && config_client_->enabled());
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
    (void)observed_sha;
    run_rules_refresh(observed_gen, std::move(refresh_cfg), std::move(cancel));
}

void PluginCore::require_restart_locked() {
    restart_required_ = true;
    active_snapshot_.reset();
    route_contexts_.clear();
    if (boot_ && boot_->save_process_marker && !boot_->save_process_marker("restart")) process_marker_ok_ = false;
}

void PluginCore::run_rules_refresh(uint64_t observed_gen, RefreshConfig refresh_cfg,
                                   std::shared_ptr<HttpCancelState> cancel) noexcept {
    ScopedStringZero key_guard(refresh_cfg.management_key);
    std::shared_ptr<const RuntimeMatchSnapshot> candidate;
    std::string current_etag;
    bool verified_start = false;
    bool legacy_refreshed = false;
    PluginConfig applied_candidate;
    std::string confirmed_catalog;
    try {
        std::lock_guard<std::mutex> operation(config_op_mu_);
        PluginConfig config;
        std::string fingerprint;
        {
            std::lock_guard<std::mutex> lk(mu_);
            config = rules_config_;
            fingerprint = lifecycle_fingerprint_;
        }
        if (!cancel || !cancel->valid()) throw std::runtime_error("not_ready");
        auto read = config_client_->read(cancel);
        if (!read.ok) throw std::runtime_error("refresh_failed");
        auto& host = read.snapshot;
        auto& catalog = host.catalog;
        if (host.plugin_fingerprint != fingerprint) throw std::runtime_error("config_not_applied");
        current_etag = host.revision;
        if (!config.rules_migrated) {
            std::unordered_set<std::string> automatic;
            for (const auto& provider : catalog.providers) {
                if (provider.ambiguous || config.target_name_prefix.empty() ||
                    provider.provider_name.compare(0, config.target_name_prefix.size(), config.target_name_prefix) != 0) continue;
                for (const auto& credential : provider.credentials) automatic.insert(credential.auth_id);
            }
            std::lock_guard<std::mutex> lk(mu_);
            if (shutdown_requested_ || cache_gen_ != observed_gen) throw std::runtime_error("stale_generation");
            auto_auth_ids_.swap(automatic);
            legacy_refreshed = true;
        }
        if (!boot_) throw std::runtime_error("no_boot_evidence");
        bool verify_boot = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!process_marker_ok_) throw std::runtime_error("no_boot_evidence");
            verify_boot = !boot_verified_;
            if (restart_required_) throw std::runtime_error("restart_required");
        }
        if (verify_boot && !startup_evidence_matches(*boot_, current_etag, fingerprint)) {
            // 缺号启动后仅修正连接字段：启动时的其余配置、规则和目录必须完全一致。
            const bool connection_only = !config.rules_migrated &&
                startup_evidence_matches(*boot_, "\"" + boot_->config_sha256 + "\"", boot_->plugin_fingerprint) &&
                !boot_->startup_catalog_fingerprint.empty() && !boot_->startup_settings_fingerprint.empty() &&
                boot_->startup_catalog_fingerprint == host.catalog_fingerprint &&
                boot_->startup_settings_fingerprint == host.settings_fingerprint;
            if (!connection_only) throw std::runtime_error("boot_evidence_mismatch");
        }
        if (!verify_boot) {
            std::lock_guard<std::mutex> lk(mu_);
            if (verified_catalog_ != host.catalog_fingerprint) {
                require_restart_locked();
                throw std::runtime_error("config_changed");
            }
        }
        std::string runtime_response;
        ScopedStringZero runtime_guard(runtime_response);
        JsonValue runtime;
        ScopedJsonZero runtime_json_guard(runtime);
        if (!host_call_ || !host_call_("host.auth.models", "{}", runtime_response) ||
            !json_parse(runtime_response, runtime) || !runtime_catalog_matches(catalog, runtime))
            throw std::runtime_error("runtime_not_ready");
        if (!config.rules_migrated) {
            std::unordered_set<std::string> automatic;
            for (const auto& provider : catalog.providers) {
                if (provider.ambiguous || config.target_name_prefix.empty() ||
                    provider.provider_name.compare(0, config.target_name_prefix.size(), config.target_name_prefix) != 0) continue;
                for (const auto& credential : provider.credentials) automatic.insert(credential.auth_id);
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (shutdown_requested_ || cache_gen_ != observed_gen) throw std::runtime_error("stale_generation");
                boot_verified_ = true;
                verified_catalog_ = host.catalog_fingerprint;
                last_config_sha256_ = host.revision;
                auto_auth_ids_.swap(automatic);
                catalog_ = catalog;
                config_revision_ = host.revision;
            }
            const auto next = migrate_legacy_config(config, catalog);
            config_client_->persist(next, host.revision, cancel);
            // 迁移确认回调负责唤醒下一代；本代决不能提前发布新规则。
            throw std::runtime_error("migration_pending");
        }
        const auto pending = config_client_->save_state();
        if (pending.outcome == SaveOutcome::Unknown) throw std::runtime_error("save_unknown");
        if (pending.outcome == SaveOutcome::WrittenPending && !config_client_->pending_matches(config))
            throw std::runtime_error("application_pending");
        candidate = build_runtime_match_snapshot(config, catalog);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (cache_gen_ != observed_gen || shutdown_requested_) throw std::runtime_error("stale_generation");
            verified_catalog_ = host.catalog_fingerprint;
            catalog_ = catalog;
            config_revision_ = host.revision;
        }
        applied_candidate = config;
        confirmed_catalog = host.catalog_fingerprint;
        verified_start = true;
    } catch (...) {
        // 失败不发布候选；已明确失效的 Rules 目录必须继续透传。
        emit_log_nothrow("", "warn", "provider refresh or application confirmation incomplete");
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (active_cancel_ == cancel) active_cancel_.reset();
        if (shutdown_requested_ || cache_gen_ != observed_gen) return;
        if (candidate && verified_start) {
            const auto saved = config_client_->save_state();
            if (saved.outcome == SaveOutcome::Unknown ||
                (saved.outcome == SaveOutcome::WrittenPending &&
                 (applied_commit_id_ != applied_candidate.last_commit_id ||
                  !config_client_->confirm_applied(applied_candidate.last_commit_id, confirmed_catalog, &applied_candidate)))) {
                candidate.reset();
            }
        }
        auto_refresh_dirty_ = false;
        const auto now = now_seconds_nothrow();
        if (candidate && verified_start && !restart_required_ && lifecycle_valid_) {
            active_snapshot_ = std::move(candidate);
            boot_verified_ = true;
            last_config_sha256_ = std::move(current_etag);
            has_succeeded_once_ = true;
            startup_fail_count_ = 0;
            next_refresh_at_ = now + refresh_cfg.refresh_interval_seconds;
        } else {
            active_snapshot_.reset();
            route_contexts_.clear();
            if (legacy_refreshed) {
                has_succeeded_once_ = true;
                startup_fail_count_ = 0;
            } else ++startup_fail_count_;
            next_refresh_at_ = now + (has_succeeded_once_ ? refresh_cfg.refresh_interval_seconds : startup_backoff_seconds(startup_fail_count_));
        }
    }
}

std::string PluginCore::build_register_result_json() const {
    JsonValue result = JsonValue::make_object();
    result.set("schema_version", JsonValue::make_uint(kPluginSchemaVersion));

    JsonValue meta = JsonValue::make_object();
    meta.set("Name", JsonValue::make_string("xingchi-turn-fold"));
    meta.set("Version", JsonValue::make_string("0.3.0"));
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
        f.set("Description", JsonValue::make_string(u8"配置的 CPA 管理口令，仅用于已校验目标的配置读取与本插件条件保存，不返回历史折叠页或日志"));
        fields.as_array().push_back(std::move(f));
    }
    {
        JsonValue f = JsonValue::make_object();
        f.set("Name", JsonValue::make_string("management_server_id"));
        f.set("Type", JsonValue::make_string("string"));
        f.set("Default", JsonValue::make_string(""));
        f.set("Description", JsonValue::make_string(u8"目标 CPA 实例编号：从可信 CPA 配置页核实后填写，缺失不连接，错误锁定至修正"));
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
    caps.set("request_lifecycle_plugin", JsonValue::make_bool(true));
    caps.set("management_api", JsonValue::make_bool(true));
    caps.set("request_interceptor_omit_body_before", JsonValue::make_bool(true));
    caps.set("request_interceptor_omit_body_after", JsonValue::make_bool(false));
    result.set("capabilities", std::move(caps));

    return make_ok_envelope(result);
}

int PluginCore::handle_register_or_reconfigure(std::string_view request,
                                               std::string& response_envelope) {
    std::shared_ptr<HttpCancelState> entry_cancel;
    uint64_t callback_generation = 0;
    {
        std::lock_guard<std::mutex> lock(mu_);
        callback_generation = ++lifecycle_sequence_;
        ++cache_gen_;
        lifecycle_valid_ = false;
        active_snapshot_.reset();
        route_contexts_.clear();
        auto_auth_ids_.clear();
        auto_refresh_dirty_ = false;
        entry_cancel = active_cancel_;
    }
    if (entry_cancel) entry_cancel->cancel();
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
    if (!parsed.valid) {
        emit_log_nothrow(callback_id, "warn", "invalid plugin configuration; preserving current rules");
        response_envelope = build_register_result_json();
        return 0;
    }
    JsonValue configured_node;
    ScopedJsonZero node_guard(configured_node);
    std::string fingerprint;
    if (parse_yaml_to_json(yaml_text, configured_node)) fingerprint = plugin_node_fingerprint(configured_node);
    bool startup_unchanged = false;
    if (boot_ && boot_->startup_config_unchanged) {
        try { startup_unchanged = boot_->startup_config_unchanged(); } catch (...) {}
    }
    RequestConfigSnapshot new_req_cfg = parsed.request_snapshot();
    RefreshConfig new_ref_cfg = parsed.refresh_config();
    PluginConfig rules_config = parsed;
    secure_zero(rules_config.management_key.data(), rules_config.management_key.size());
    rules_config.management_key.clear();

    std::shared_ptr<HttpCancelState> old_cancel;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (lifecycle_sequence_ != callback_generation) { response_envelope = build_register_result_json(); return 0; }
        // 刷新只推进目录代次，不能丢弃已到达的权威回调；旧回调也不能修改连接。
        config_client_->configure(parsed);
        config_client_->resume(); // 仅已排空的交接暂停可恢复；最终停机及身份锁不解除。
        const auto pending_save = config_client_->save_state();
        const bool callback_matches_pending = config_client_->pending_matches(parsed);
        lifecycle_valid_ = true;
        const bool was_rules = rules_mode_;
        const bool prefix_changed = (refresh_config_.target_name_prefix != new_ref_cfg.target_name_prefix);
        // 仅未改写的原启动文件可承接重复启动回调；盘面回滚不证明运行已回滚。
        const bool same_plugin_config = registered_ && startup_unchanged && boot_ &&
            fingerprint == lifecycle_fingerprint_ && fingerprint == boot_->plugin_fingerprint &&
            startup_evidence_matches(*boot_, "\"" + boot_->config_sha256 + "\"", fingerprint);
        const bool own_commit = callback_matches_pending && !parsed.last_commit_id.empty() && parsed.last_commit_id == pending_save.commit_id &&
                                (pending_save.outcome == SaveOutcome::Unknown || pending_save.outcome == SaveOutcome::WrittenPending) &&
                                boot_verified_ && !restart_required_;
        if (registered_ && was_rules && !same_plugin_config && !own_commit) require_restart_locked();
        applied_commit_id_ = parsed.last_commit_id;
        rules_mode_ = parsed.rules_migrated;
        rules_config_ = std::move(rules_config);
        lifecycle_fingerprint_ = std::move(fingerprint);
        registered_ = true;
        if (!refresh_config_.management_key.empty()) {
            secure_zero(&refresh_config_.management_key[0], refresh_config_.management_key.size());
            refresh_config_.management_key.clear();
        }
        req_config_ = std::move(new_req_cfg);
        refresh_config_ = std::move(new_ref_cfg);
        route_contexts_.clear();
        active_snapshot_.reset();
        ++cache_gen_;
        auth_host_cache_.clear();
        startup_fail_count_ = 0;
        old_cancel = active_cancel_;
        auto_auth_ids_.clear();
        (void)prefix_changed;
        auto_refresh_dirty_ = config_client_->enabled();
        if (auto_refresh_dirty_) ensure_refresh_thread_started_locked();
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

bool startup_evidence_matches(const HostBootContext& boot, std::string_view expected_etag,
                              std::string_view expected_plugin_fingerprint) {
    if (boot.process_id == 0 || boot.created_at == 0 || boot.config_modified_at == 0 || boot.config_path.empty() ||
        boot.config_modified_at > boot.created_at || boot.config_sha256.size() != 64) return false;
    if (!boot.previous_process_marker.empty()) {
        const std::string_view marker = boot.previous_process_marker;
        const auto first = marker.find(':');
        const auto second = first == std::string_view::npos ? first : marker.find(':', first + 1);
        if (first == std::string_view::npos || second == std::string_view::npos) return false;
        uint64_t pid = 0, created = 0;
        const auto read_pid = std::from_chars(marker.data(), marker.data() + first, pid);
        const auto read_created = std::from_chars(marker.data() + first + 1, marker.data() + second, created);
        const auto state = marker.substr(second + 1);
        if (!pid || !created || read_pid.ec != std::errc() || read_pid.ptr != marker.data() + first ||
            read_created.ec != std::errc() || read_created.ptr != marker.data() + second ||
            (state != "seen" && state != "restart")) return false;
        if (pid == boot.process_id && created == boot.created_at) return false;
    }
    if (expected_etag != "\"" + boot.config_sha256 + "\"") return false;
    return !expected_plugin_fingerprint.empty() && boot.plugin_fingerprint == expected_plugin_fingerprint;
}

int PluginCore::handle_intercept_before(std::string_view request, std::string& response_envelope) {
    JsonValue req;
    if (!json_parse(request, req) || !req.is_object()) {
        response_envelope = make_ok_empty_envelope();
        return 0;
    }
    const auto* id = req.find("RequestID");
    const auto* model = req.find("Model");
    const auto* requested = req.find("RequestedModel");
    const auto* source = req.find("SourceFormat");
    if (id && id->is_string() && !id->as_string().empty() && model && model->is_string() && !model->as_string().empty() &&
        requested && requested->is_string() && source && source->is_string()) {
        std::lock_guard<std::mutex> lk(mu_);
        if (active_snapshot_ && active_snapshot_->ready) {
            route_contexts_[id->as_string()] = RouteContext{model->as_string(), requested->as_string(), source->as_string(), cache_gen_};
        }
    }
    response_envelope = make_ok_empty_envelope();
    return 0;
}

int PluginCore::handle_request_complete(std::string_view request, std::string& response_envelope) {
    JsonValue req;
    if (json_parse(request, req) && req.is_object()) {
        if (const auto* id = req.find("RequestID"); id && id->is_string()) {
            std::lock_guard<std::mutex> lk(mu_);
            route_contexts_.erase(id->as_string());
        }
    }
    response_envelope = make_ok_empty_envelope();
    return 0;
}

int PluginCore::handle_intercept_after(std::string_view request,
                                       std::string& response_envelope) {
    // O(1) lock-only snapshot: NEVER blocks on HTTP, NEVER copies management_key
    RequestConfigSnapshot cfg;
    bool matched = false;
    bool rules_mode = false;
    uint64_t matched_generation = 0;
    std::string routed_model;
    std::shared_ptr<const RuntimeMatchSnapshot> snapshot;
    std::string request_id;

    JsonValue req_json;
    std::string err;
    if (!json_parse(request, req_json, &err) || !req_json.is_object()) {
        emit_log_nothrow("", "warn", "failed to parse request.intercept_after envelope; passing through");
        response_envelope = make_ok_empty_envelope();
        return 0;
    }

    if (const auto* id = req_json.find("RequestID"); id && id->is_string()) request_id = id->as_string();
    const auto* model_value = req_json.find("Model");
    const auto* requested_value = req_json.find("RequestedModel");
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
        if (shutdown_requested_) {
            response_envelope = make_ok_empty_envelope();
            return 0;
        }
        rules_mode = rules_mode_;
        matched_generation = cache_gen_;
        cfg = req_config_;
        snapshot = active_snapshot_;
        if (rules_mode) {
            const auto route = route_contexts_.find(request_id);
            if (!snapshot || !snapshot->ready || route == route_contexts_.end() ||
                route->second.generation != cache_gen_ || route->second.source_format != source_format ||
                !requested_value || !requested_value->is_string() || requested_value->as_string() != route->second.requested_model) {
                response_envelope = make_ok_empty_envelope();
                return 0;
            }
            routed_model = route->second.routed_model;
            cfg = snapshot->request;
        } else {
            matched = !auth_id.empty() && (auto_auth_ids_.count(auth_id) != 0 ||
                std::find(cfg.target_auth_ids.begin(), cfg.target_auth_ids.end(), auth_id) != cfg.target_auth_ids.end());
        }
    }
    if (rules_mode && model_value && model_value->is_string() && !model_value->as_string().empty()) {
        const auto key = snapshot->credentials.find(auth_id);
        if (key != snapshot->credentials.end()) {
            std::string resolved;
            matched = resolve_selected_model(key->second.credential, routed_model, model_value->as_string(), resolved) &&
                      key->second.selected_models.count(resolved) != 0;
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
    std::string folded_response = make_ok_envelope(result);
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (rules_mode && (cache_gen_ != matched_generation || active_snapshot_ != snapshot)) {
            response_envelope = make_ok_empty_envelope();
            return 0;
        }
    }
    response_envelope = std::move(folded_response);
    return 0;
}

JsonValue PluginCore::panel_state() const {
    const auto connection = config_client_->connection_status();
    const auto saved = config_client_->save_state();
    std::lock_guard<std::mutex> lock(mu_);
    std::string status = connection;
    if (connection == "verified") {
        if (shutdown_requested_) status = "stopped";
        else if (restart_required_) status = "restart_required";
        else if (active_snapshot_ && active_snapshot_->ready) status = "ready";
        else status = "refreshing";
    }
    auto result = management_state(rules_config_, catalog_, config_revision_, status, saved);
    // Applied 只描述本次提交，目录暂停不能冒称整个运行态已就绪。
    if (status != "ready" && saved.outcome == SaveOutcome::Applied) {
        auto* save = result.find("save");
        save->set("status", JsonValue::make_string("written_pending"));
        save->set("message", JsonValue::make_string(u8"已写入，运行生效待确认"));
    }
    return result;
}

int PluginCore::handle_management(std::string_view request, std::string& response_envelope) {
    const auto response = [&](int code, const JsonValue& body) {
        JsonValue headers = JsonValue::make_object();
        JsonValue type = JsonValue::make_array();
        type.as_array().push_back(JsonValue::make_string("application/json; charset=utf-8"));
        headers.set("Content-Type", std::move(type));
        JsonValue cache = JsonValue::make_array();
        cache.as_array().push_back(JsonValue::make_string("no-store"));
        headers.set("Cache-Control", std::move(cache));
        JsonValue result = JsonValue::make_object();
        result.set("StatusCode", JsonValue::make_int(code));
        result.set("Headers", std::move(headers));
        result.set("Body", JsonValue::make_string(base64_encode(json_stringify(body))));
        response_envelope = make_ok_envelope(result);
        return 0;
    };
    const auto error = [&](int code, const char* message) {
        JsonValue body = panel_state();
        body.set("error", JsonValue::make_string(message));
        return response(code, body);
    };
    JsonValue req;
    ScopedJsonZero req_guard(req); // 请求可能携带页面 Bearer，不进入网络客户端。
    if (!json_parse(request, req) || !req.is_object()) return error(400, u8"无效的管理请求");
    const auto* method_value = req.find("Method");
    const auto* path_value = req.find("Path");
    if (!method_value || !method_value->is_string() || !path_value || !path_value->is_string())
        return error(400, u8"缺少请求方法或路径");
    const auto& method = method_value->as_string();
    std::string path = path_value->as_string();
    if (method == "GET" && path == "/v0/resource/plugins/xingchi-turn-fold/open") {
        JsonValue headers = JsonValue::make_object();
        for (const auto& entry : {std::pair<const char*, const char*>{"Content-Type", "text/html; charset=utf-8"},
                 {"Cache-Control", "no-store"}, {"Referrer-Policy", "no-referrer"},
                 {"X-Content-Type-Options", "nosniff"}}) {
            JsonValue values = JsonValue::make_array();
            values.as_array().push_back(JsonValue::make_string(entry.second));
            headers.set(entry.first, std::move(values));
        }
        JsonValue result = JsonValue::make_object();
        result.set("StatusCode", JsonValue::make_int(200));
        result.set("Headers", std::move(headers));
        result.set("Body", JsonValue::make_string(base64_encode(kPanelHtml)));
        response_envelope = make_ok_envelope(result);
        return 0;
    }
    const std::string prefix = "/v0/management/plugins/xingchi-turn-fold";
    if (path.compare(0, prefix.size(), prefix) != 0) return error(404, u8"接口不存在");
    path.erase(0, prefix.size());
    if (method == "GET" && path == "/state") return response(200, panel_state());
    if (method == "POST" && path == "/refresh") {
        if (!config_client_->enabled()) return error(503, u8"管理连接未配置或实例校验已锁定，请在 CPA 插件配置页修正");
        std::shared_ptr<HttpCancelState> cancel = std::make_shared<HttpCancelState>();
        std::shared_ptr<HttpCancelState> old;
        RefreshConfig refresh;
        ScopedStringZero refresh_key(refresh.management_key);
        uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(mu_);
            active_snapshot_.reset();
            route_contexts_.clear();
            generation = ++cache_gen_;
            old = active_cancel_;
            active_cancel_ = cancel;
            refresh = refresh_config_;
            auto_refresh_dirty_ = false;
            next_refresh_at_ = now_seconds_nothrow() + refresh.refresh_interval_seconds;
        }
        if (old) old->cancel();
        run_rules_refresh(generation, std::move(refresh), cancel);
        return response(200, panel_state());
    }
    const bool rules_route = path == "/rules" && (method == "POST" || method == "PUT" || method == "DELETE");
    const bool params_route = path == "/params" && method == "PUT";
    if (!rules_route && !params_route) return error(404, u8"接口不存在");
    if (!config_client_->enabled()) return error(503, u8"缺少有效管理连接或实例已锁定，禁止保存");
    JsonValue input;
    ScopedJsonZero input_guard(input);
    const auto* encoded = req.find("Body");
    std::string raw;
    ScopedStringZero raw_guard(raw);
    if (!encoded || !encoded->is_string() || !base64_decode(encoded->as_string(), raw) ||
        !json_parse(raw, input) || !input.is_object()) return error(400, u8"无效的 JSON 请求体");
    const auto* revision = input.find("revision");
    if (!revision || !revision->is_string() || revision->as_string().empty()) return error(400, u8"缺少配置版本，请刷新");
    std::unique_lock<std::mutex> operation(config_op_mu_);
    PluginConfig next;
    ProviderCatalog catalog;
    bool ready = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        next = rules_config_;
        catalog = catalog_;
        ready = active_snapshot_ && active_snapshot_->ready && !restart_required_;
    }
    if (!next.valid || !next.rules_migrated) return error(409, u8"迁移尚未确认，暂时不能保存新规则");
    auto current = config_client_->read(std::make_shared<HttpCancelState>());
    if (!current.ok) return error(502, u8"读取配置失败，已保留原有效配置");
    if (current.snapshot.revision != revision->as_string()) return error(409, u8"配置已变化，请刷新后重试");
    if (params_route) {
        const auto* trigger = input.find("trigger_turns");
        const auto* keep = input.find("keep_turns");
        int64_t t = 0, k = 0;
        if (!trigger || !keep || !trigger->as_int64(t) || !keep->as_int64(k) || t < 2 || k < 1 || k >= t ||
            t > (std::numeric_limits<int>::max)()) return error(400, u8"轮数必须为整数，触发轮数至少 2，保留轮数至少 1 且小于触发轮数");
        next.trigger_turns = static_cast<int>(t);
        next.keep_turns = static_cast<int>(k);
    } else if (method == "DELETE") {
        const auto* id = input.find("id");
        if (!id || !id->is_string()) return error(400, u8"缺少规则编号");
        const auto found = std::find_if(next.rules.begin(), next.rules.end(), [&](const auto& rule) { return rule.id == id->as_string(); });
        if (found == next.rules.end()) return error(404, u8"规则已不存在");
        next.rules.erase(found);
    } else {
        const auto* supplied = input.find("rule");
        if (!supplied || !supplied->is_object()) return error(400, u8"缺少规则内容");
        JsonValue value = *supplied;
        if (method == "POST") value.set("id", JsonValue::make_string(new_rule_id()));
        const auto* selected_provider = value.find("provider_key");
        if (selected_provider && selected_provider->is_string()) {
            const auto valid = std::find_if(catalog.providers.begin(), catalog.providers.end(), [&](const auto& provider) {
                return !provider.ambiguous && public_provider_key(provider.provider_key) == selected_provider->as_string();
            });
            if (valid != catalog.providers.end()) {
                value.set("pending_provider", JsonValue::make_bool(false));
                value.set("legacy_auth_ids", JsonValue::make_array());
            }
        }
        FoldRule rule;
        if (!parse_fold_rule(value, rule)) return error(400, u8"规则无效，空选模型或待选择供应商不能启用");
        auto previous = std::find_if(next.rules.begin(), next.rules.end(), [&](const auto& old) { return old.id == rule.id; });
        if (method == "PUT" && previous == next.rules.end()) return error(404, u8"规则已不存在");
        const ProviderEntry* provider = nullptr;
        for (const auto& item : catalog.providers) if (public_provider_key(item.provider_key) == rule.provider_key) { provider = &item; break; }
        if (!provider) {
            if (previous == next.rules.end() || rule.enabled || public_provider_key(previous->provider_key) != rule.provider_key)
                return error(400, u8"请明确选择当前有效供应商");
            rule.provider_key = previous->provider_key;
            rule.provider_type = previous->provider_type;
            rule.provider_name = previous->provider_name;
            rule.base_url = previous->base_url;
            rule.legacy_auth_ids = previous->legacy_auth_ids;
            rule.pending_provider = previous->pending_provider;
        } else {
            const bool disabling_original = previous != next.rules.end() && !rule.enabled &&
                previous->provider_key == provider->provider_key && previous->models == rule.models;
            if (provider->ambiguous && !disabling_original) return error(400, u8"供应商身份不明确，不能绑定");
            for (const auto& model : rule.models) {
                const bool valid_model = provider_model_available(*provider, model);
                const bool previously_selected = previous != next.rules.end() && previous->provider_key == provider->provider_key &&
                    std::find(previous->models.begin(), previous->models.end(), model) != previous->models.end();
                if (!valid_model && !previously_selected) return error(400, u8"所选模型不属于该供应商");
            }
            rule.provider_key = provider->provider_key;
            rule.provider_type = provider->provider_type;
            rule.provider_name = provider->provider_name;
            rule.base_url = provider->base_url;
            rule.pending_provider = false;
            rule.legacy_auth_ids.clear();
        }
        if (rule.enabled && provider && std::none_of(rule.models.begin(), rule.models.end(), [&](const auto& model) {
                return provider_model_available(*provider, model);
            })) return error(400, u8"所选模型已全部失效，不能启用");
        if (rule.enabled && !ready) return error(409, u8"运行目录尚未就绪，请核对应用或完成受控重启");
        if (method == "POST") next.rules.push_back(std::move(rule));
        else *previous = std::move(rule);
    }
    const auto saved = config_client_->persist(next, revision->as_string(), std::make_shared<HttpCancelState>());
    if (saved.outcome == SaveOutcome::Conflict) return error(409, u8"保存冲突，未覆盖其他配置，请刷新");
    if (saved.outcome == SaveOutcome::NotWritten) return error(502, u8"保存失败，已保留原有效配置");
    // PATCH 响应不证明应用完成；后台拿到对应回调后才能发布运行快照。
    operation.unlock();
    refresh_cv_.notify_one();
    return response(202, panel_state());
}

int PluginCore::handle_call(std::string_view method,
                            std::string_view request,
                            std::string& response_envelope) {
    if (method == "plugin.register" || method == "plugin.reconfigure") {
        return handle_register_or_reconfigure(request, response_envelope);
    }
    if (method == "management.register") {
        response_envelope = make_ok_envelope(management_registration());
        return 0;
    }
    if (method == "management.handle") return handle_management(request, response_envelope);
    if (method == "plugin.quiesce") {
        {
            std::lock_guard<std::mutex> lk(mu_);
            ++cache_gen_;
            lifecycle_valid_ = false;
            auto_refresh_dirty_ = false;
            active_snapshot_.reset();
            route_contexts_.clear();
            auto_auth_ids_.clear();
            if (rules_mode_) require_restart_locked();
        }
        config_client_->drain();
        refresh_cv_.notify_all();
        response_envelope = make_ok_empty_envelope();
        return 0;
    }
    if (method == "plugin.shutdown") {
        shutdown();
        response_envelope = make_ok_empty_envelope();
        return 0;
    }
    if (method == "request.intercept_before") {
        return handle_intercept_before(request, response_envelope);
    }
    if (method == "request.complete") {
        return handle_request_complete(request, response_envelope);
    }
    if (method == "request.intercept_after") {
        return handle_intercept_after(request, response_envelope);
    }
    response_envelope = make_error_envelope("not_implemented", "unsupported plugin method");
    return 1;
}

} // namespace xctf
