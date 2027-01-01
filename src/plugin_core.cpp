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
#ifdef XCTF_TESTING
void test_gpt_before_commit();
void test_gpt_after_lifecycle_advance();
void test_observation_construct();
void test_observation_publish();
#endif

namespace {

std::string make_ok_envelope(const JsonValue& result) {
    JsonValue env = JsonValue::make_object();
    env.set("ok", JsonValue::make_bool(true));
    env.set("result", result);
    return json_stringify(env);
}

std::string make_body_envelope(std::string_view body, std::string* digest = nullptr) {
    JsonValue result = JsonValue::make_object();
    auto encoded = base64_encode(body);
    if (digest) *digest = sha256_hex(encoded);
    result.set("Body", JsonValue::make_string(std::move(encoded)));
    return make_ok_envelope(result);
}

bool try_restore_response(std::string_view raw, const GptToolAliases& aliases, bool stream,
                          std::string& envelope) noexcept {
    try {
        const auto restored = restore_gpt_compat_response(raw, aliases, stream);
        if (!restored.error.empty()) return false;
#ifdef XCTF_TESTING
        if (!aliases.empty()) test_gpt_before_commit();
#endif
        envelope = make_body_envelope(restored.body);
        return true;
    } catch (...) {
        return false;
    }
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

int64_t observation_now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

template<class Fn> struct OnObservationExit {
    Fn& publish;
    ~OnObservationExit() noexcept { publish(); }
};

bool ordinary_generation(const JsonValue& request) {
    const auto* metadata = request.find("Metadata");
    const auto* source = request.find("SourceFormat");
    if (!metadata || !metadata->is_object() || !source || !source->is_string()) return false;
    const auto* origin = metadata->find("source");
    if (origin && origin->is_string() && origin->as_string() == "plugin_host_model_callback") return false;
    const auto* path = metadata->find("request_path");
    return path && path->is_string() && is_positive_auto_enroll_entry(path->as_string(), source->as_string());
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
    try {
#ifdef XCTF_TESTING
        test_observation_construct();
#endif
        observation_ = std::make_unique<SessionObservationStore>(observation_now_ms());
    } catch (...) { /* 观测不可用不影响原插件初始化。 */ }
    config_client_ = std::make_unique<HostConfigClient>(std::move(http_request));
    if (boot_) config_client_->inherit_identity_lock(boot_->previous_identity_lock, boot_->save_identity_lock, boot_->read_identity_lock);
    config_client_->set_invalidated([this] {
        std::lock_guard<std::mutex> lock(mu_);
        active_snapshot_.reset();
        clear_routes_locked();
        auto_auth_ids_.clear();
        ++cache_gen_;
        auto_refresh_dirty_ = false;
    });
    if (boot_ && boot_->save_process_marker && !boot_->is_non_file_mode && !boot_->read_disk_config &&
        !boot_->read_config_file && boot_->config_dir.empty() && boot_->config_error.empty()) {
        restart_required_ = !boot_->previous_process_marker.empty() &&
            !startup_evidence_matches(*boot_, "\"" + boot_->config_sha256 + "\"", boot_->plugin_fingerprint);
        process_marker_ok_ = boot_->save_process_marker(restart_required_ ? "restart" : "seen");
    }
    if (boot_ && boot_->process_id != 0 && boot_->created_at != 0) {
        handover_ = std::make_unique<HandoverManager>(boot_->process_id, boot_->created_at);
    }
    state_lineage_ = new_lineage_uuid();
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

void PluginCore::clear_routes_locked() noexcept {
    if (observation_) for (auto& entry : route_contexts_)
        observation_->abandon(entry.second.observation, ObservationLoss::ContextDropped);
    route_contexts_.clear();
}

void PluginCore::reset_observation_locked() noexcept {
    accept_observations_ = false;
    for (auto& entry : route_contexts_) entry.second.observing = false;
    if (!observation_) return;
    try {
        std::unique_lock<std::shared_mutex> lock(observation_identity_mu_);
        observation_->reset(observation_now_ms());
    } catch (...) { observation_->mark_incomplete(); }
}

ObservationRoute PluginCore::observation_route_locked(const std::string& auth_id, std::string_view model) const {
    if (model.empty() || !catalog_ready_) return {};
    if (zero_config_mode_ && (observation_catalog_lifecycle_ != lifecycle_sequence_ || !ready_auth_ids_.count(auth_id))) return {};
    const auto owners = catalog_.by_auth_id.find(auth_id);
    if (owners == catalog_.by_auth_id.end() || owners->second.size() != 1 || owners->second.front() >= catalog_.providers.size()) return {};
    const auto& provider = catalog_.providers[owners->second.front()];
    if (provider.ambiguous) return {};
    const ProviderCredential* unique = nullptr;
    for (const auto& credential : provider.credentials) if (credential.auth_id == auth_id) {
        if (unique) return {};
        unique = &credential;
    }
    if (!unique) return {};
    return observation_->route(public_provider_key(provider.provider_key), unique->identity_digest, model);
}

void PluginCore::shutdown() {
    std::shared_ptr<HttpCancelState> cancel_to_stop;
    std::thread thread_to_join;
    {
        std::lock_guard<std::mutex> lk(mu_);
        shutdown_requested_ = true;
        reset_observation_locked();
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
        clear_routes_locked();
        active_snapshot_.reset();
    }
    refresh_cv_.notify_all();
    if (thread_to_join.joinable()) {
        thread_to_join.join();
    }
    if (handover_) {
        handover_->close();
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

uint64_t PluginCore::enqueue_local_refresh_locked(LocalRefreshReason reason) {
    if (static_cast<int>(reason) > static_cast<int>(pending_local_reason_)) pending_local_reason_ = reason;
    ++local_refresh_requested_;
    refresh_cv_.notify_all();
    return local_refresh_requested_;
}

void PluginCore::maybe_queue_unknown_credential_locked(const std::string& auth_id, int64_t now) {
    if (auth_id.empty() || !lifecycle_valid_ || shutdown_requested_ || local_worker_stopped_ ||
        !refresh_thread_.joinable() || !boot_ || boot_->is_non_file_mode || catalog_.by_auth_id.count(auth_id) ||
        (next_unknown_refresh_ && now < *next_unknown_refresh_)) return;
    next_unknown_refresh_ = now + 3;
    enqueue_local_refresh_locked(LocalRefreshReason::UnknownCredential);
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
                    if (!lifecycle_valid_ || (!zero_config_mode_ && !config_client_->enabled())) {
                        refresh_cv_.wait(lk, [this]() {
                            return shutdown_requested_ || (lifecycle_valid_ && (zero_config_mode_ || config_client_->enabled()));
                        });
                        continue;
                    }
                    if (zero_config_mode_) {
                        if (boot_ && boot_->is_non_file_mode) {
                            refresh_cv_.wait(lk, [this]() { return shutdown_requested_; });
                            continue;
                        }
                        int64_t now = now_seconds_nothrow();
                        if (applied_local_lifecycle_ != lifecycle_sequence_) {
                            refresh_cv_.wait(lk);
                            continue;
                        }
                        int64_t due = next_refresh_at_;
                        for (const auto& entry : local_retries_) {
                            if (entry.second.attempts < 5) due = std::min(due, entry.second.due);
                        }
                        if (local_refresh_requested_ > local_refresh_completed_ || now >= due) {
                            const auto reason = pending_local_reason_;
                            const auto ticket = local_refresh_requested_;
                            const auto sequence = lifecycle_sequence_;
                            pending_local_reason_ = LocalRefreshReason::Periodic;
                            lk.unlock();
                            const bool settled = run_local_catalog_refresh(reason, sequence);
                            lk.lock();
                            const auto completed_at = now_seconds_nothrow();
                            next_refresh_at_ = completed_at + state_.refresh_interval_seconds;
                            if (!settled || sequence != lifecycle_sequence_) {
                                // 保留未完成票号，等待新一代刷新，而不是对旧目录报成功。
                                if (ticket > local_refresh_completed_ && reason > pending_local_reason_)
                                    pending_local_reason_ = reason;
                                continue;
                            }
                            local_refresh_completed_ = ticket;
                            refresh_cv_.notify_all();
                            if (sequence == lifecycle_sequence_) {
                                for (auto it = local_retries_.begin(); it != local_retries_.end();) {
                                    if (catalog_ready_ && !pending_auth_ids_.count(it->first)) {
                                        it = local_retries_.erase(it);
                                    } else {
                                        if (it->second.attempts < 5 && it->second.due <= now) {
                                            ++it->second.attempts;
                                            it->second.due = completed_at + 2;
                                        }
                                        ++it;
                                    }
                                }
                                if (catalog_ready_) for (const auto& id : pending_auth_ids_)
                                    local_retries_.try_emplace(id, LocalRetry{0, completed_at + 2});
                            }
                            continue;
                        }
                        if (clock_fn_) refresh_cv_.wait_for(lk, std::chrono::milliseconds(5));
                        else refresh_cv_.wait_for(lk, std::chrono::seconds(due - now));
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
        {
            std::lock_guard<std::mutex> lk(mu_);
            local_worker_stopped_ = true;
        }
        refresh_cv_.notify_all();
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
    clear_routes_locked();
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
            clear_routes_locked();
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
    meta.set("Name", JsonValue::make_string(u8"破除百限"));
    meta.set("Version", JsonValue::make_string("0.10.0"));
    meta.set("Author", JsonValue::make_string("970196899"));
    meta.set("GitHubRepository", JsonValue::make_string("https://github.com/970196899/cpa-plugin-turn-fold"));
    meta.set("Logo", JsonValue::make_string(""));

    JsonValue fields = JsonValue::make_array();
    {
        JsonValue f = JsonValue::make_object();
        f.set("Name", JsonValue::make_string("data-dir"));
        f.set("Type", JsonValue::make_string("string"));
        f.set("Default", JsonValue::make_string(""));
        f.set("Description", JsonValue::make_string(u8"独立状态文件目录（留空默认使用 CPA 配置目录）"));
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
    caps.set("response_interceptor", JsonValue::make_bool(true));
    caps.set("response_stream_interceptor", JsonValue::make_bool(true));
    caps.set("websocket_response_observer", JsonValue::make_bool(true));
    caps.set("request_lifecycle_plugin", JsonValue::make_bool(true));
    caps.set("management_api", JsonValue::make_bool(true));
    caps.set("request_interceptor_omit_body_before", JsonValue::make_bool(true));
    caps.set("request_interceptor_omit_body_after", JsonValue::make_bool(false));
    result.set("capabilities", std::move(caps));

    return make_ok_envelope(result);
}

int PluginCore::handle_register_or_reconfigure(std::string_view request,
                                               std::string& response_envelope) {
    const bool local = boot_ && (boot_->is_non_file_mode || boot_->read_disk_config || boot_->read_config_file ||
                                 !boot_->config_dir.empty() || !boot_->config_error.empty());
    std::shared_ptr<HttpCancelState> entry_cancel;
    uint64_t callback_generation = 0;
    {
        std::unique_lock<std::mutex> operation(config_op_mu_, std::defer_lock);
        if (local) operation.lock();
        std::lock_guard<std::mutex> lock(mu_);
        callback_generation = ++lifecycle_sequence_;
        reset_observation_locked();
        ++catalog_epoch_;
        if (!local) {
            ++cache_gen_;
            lifecycle_valid_ = false;
            catalog_ready_ = false;
            active_snapshot_.reset();
            clear_routes_locked();
            auto_auth_ids_.clear();
            auto_refresh_dirty_ = false;
            entry_cancel = active_cancel_;
        }
    }
    if (entry_cancel) entry_cancel->cancel();
#ifdef XCTF_TESTING
    if (local) test_gpt_after_lifecycle_advance();
#endif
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
    JsonValue configured_node;
    ScopedJsonZero node_guard(configured_node);
    const bool parsed_node = parse_yaml_to_json(yaml_text, configured_node);
    PluginConfig parsed = !parsed_node && yaml_text.find_first_not_of(" \t\r\n") == std::string::npos
        ? PluginConfig{} : parse_plugin_config_node(configured_node, &warnings);
    ScopedStringZero parsed_key_guard(parsed.management_key);
    if (!parsed.valid) {
        if (local) {
            std::lock_guard<std::mutex> lock(mu_);
            if (lifecycle_sequence_ == callback_generation) {
                lifecycle_valid_ = false;
                pause_local_catalog_locked(u8"插件配置无效，已暂停折叠", false);
            }
            refresh_cv_.notify_all();
        }
        emit_log_nothrow(callback_id, "warn", "invalid plugin configuration; preserving current rules");
        response_envelope = build_register_result_json();
        return 0;
    }
    std::string fingerprint = parsed_node ? plugin_node_fingerprint(configured_node) : std::string();
    bool startup_unchanged = false;
    if (!local && boot_ && boot_->startup_config_unchanged) {
        try { startup_unchanged = boot_->startup_config_unchanged(); } catch (...) {}
    }
    RequestConfigSnapshot new_req_cfg = parsed.request_snapshot();
    RefreshConfig new_ref_cfg = parsed.refresh_config();
    PluginConfig rules_config = parsed;
    secure_zero(rules_config.management_key.data(), rules_config.management_key.size());
    rules_config.management_key.clear();

    if (local) {
        {
            std::unique_lock<std::mutex> lk(mu_);
            if (lifecycle_sequence_ != callback_generation || shutdown_requested_) {
                response_envelope = build_register_result_json(); return 0;
            }
            const bool startup = !registered_;
            zero_config_mode_ = true;
            rules_mode_ = true;
            lifecycle_valid_ = true;
            lifecycle_fingerprint_ = std::move(fingerprint);
            applied_local_lifecycle_ = callback_generation;
            local_config_ = std::move(rules_config);
            registered_ = true;
            for (auto& entry : route_contexts_) {
                // 重配使普通回调失效；已发出新增别名的请求只能凭宿主回传的执行请求继续还原。
                if (entry.second.gpt_request_digest.empty()) entry.second.gpt_tool_aliases.clear();
                entry.second.gpt_compat_applied = false;
            }
            req_config_ = std::move(new_req_cfg);
            accept_observations_ = true;
            if (boot_->is_non_file_mode) {
                pause_local_catalog_locked(u8"当前 CPA 运行在非文件配置模式（" + boot_->non_file_mode_reason +
                    u8"），破除百限不支持该模式，已暂停折叠", false);
            } else {
                ensure_refresh_thread_started_locked();
                const auto ticket = enqueue_local_refresh_locked(LocalRefreshReason::Lifecycle);
                if (startup) refresh_cv_.wait(lk, [&] {
                    return shutdown_requested_ || local_worker_stopped_ || !lifecycle_valid_ || local_refresh_completed_ >= ticket;
                });
            }
        }
        refresh_cv_.notify_all();
        for (const auto& w : warnings) emit_log_nothrow(callback_id, "warn", w);
        response_envelope = build_register_result_json();
        return 0;
    }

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
        clear_routes_locked();
        accept_observations_ = !shutdown_requested_;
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
    if (id && id->is_string() && !id->as_string().empty()) {
        std::string entry_path;
        const auto* meta = req.find("Metadata");
        if (meta && meta->is_object()) {
            if (const auto* rp = meta->find("request_path"); rp && rp->is_string()) {
                entry_path = rp->as_string();
            }
        }
        const bool ws_hdr = has_ws_upgrade_headers(req.find("Headers"), meta);
        std::lock_guard<std::mutex> lk(mu_);
        const auto existing = route_contexts_.find(id->as_string());
        const bool repeated = existing != route_contexts_.end();
        if (!repeated && route_contexts_.size() >= 4096) {
            auto oldest = route_contexts_.begin();
            for (auto it = route_contexts_.begin(); it != route_contexts_.end(); ++it) {
                if (it->second.entry_seq < oldest->second.entry_seq) oldest = it;
            }
            if (observation_) observation_->abandon(oldest->second.observation, ObservationLoss::ContextDropped);
            route_contexts_.erase(oldest);
        }
        RouteContext ctx;
        if (model && model->is_string()) ctx.routed_model = model->as_string();
        if (requested && requested->is_string()) ctx.requested_model = requested->as_string();
        if (source && source->is_string()) ctx.source_format = source->as_string();
        ctx.generation = cache_gen_;
        ctx.entry_seq = ++entry_seq_counter_;
        ctx.directory_epoch = catalog_epoch_;
        ctx.entry_trigger_turns = state_loaded_ ? state_.trigger_turns : req_config_.trigger_turns;
        ctx.entry_keep_turns = state_loaded_ ? state_.keep_turns : req_config_.keep_turns;
        ctx.auto_enroll_eligible_at_entry = state_.auto_enroll_enabled && !restart_required_ &&
                                            !state_corrupt_ && !handover_corrupt_ &&
                                            (!boot_ || !boot_->is_non_file_mode);
        ctx.entry_path = std::move(entry_path);
        ctx.has_ws_upgrade_header = ws_hdr;
        if (repeated) {
            ctx.observation = std::move(existing->second.observation);
            ctx.observing = existing->second.observing;
        }
        auto& stored = route_contexts_[id->as_string()];
        stored = std::move(ctx);
        if (!repeated && observation_ && accept_observations_ && !ws_hdr && ordinary_generation(req)) {
            try {
                // before 不提供完整正文，不能把尚未看到的子代理误认为主会话。
                stored.observation = observation_->begin({stored.entry_seq, observation_now_ms(),
                    {ObservationIdentityState::PendingEvidence, {}, false}});
                stored.observing = true;
            } catch (...) { observation_->mark_incomplete(); }
        }
    } else if (ordinary_generation(req)) {
        try {
            if (!has_ws_upgrade_headers(req.find("Headers"), req.find("Metadata"))) {
                std::lock_guard<std::mutex> lock(mu_);
                if (observation_ && accept_observations_) observation_->mark_uncorrelated();
            }
        } catch (...) { /* 缺少关联信息不能影响正常请求。 */ }
    }
    response_envelope = make_ok_empty_envelope();
    return 0;
}

int PluginCore::handle_intercept_stream_chunk(std::string_view request, std::string& response_envelope) {
    JsonValue req;
    if (!json_parse(request, req) || !req.is_object()) {
        response_envelope = make_ok_empty_envelope();
        return 0;
    }
    std::string request_id;
    std::string callback_id;
    GptToolAliases aliases;
    const auto* id = req.find("RequestID");
    if (id && id->is_string()) request_id = id->as_string();
    if (const auto* cb = req.find("host_callback_id"); cb && cb->is_string()) callback_id = cb->as_string();
    const auto* idx = req.find("ChunkIndex");
    int64_t chunk_index = -2;
    const bool indexed = idx && idx->as_int64(chunk_index);
    {
        std::unique_lock<std::mutex> lk(mu_);
        auto it = route_contexts_.find(request_id);
        if (it != route_contexts_.end()) {
            if (it->second.observing) observation_->touch(it->second.observation, observation_now_ms());
            if (indexed && chunk_index >= 0) it->second.has_emitted_stream_chunk = true;
            // Schema 7 只在流头回传实际请求。锁外计算摘要，回锁后核对仍是同一次尝试。
            if (indexed && chunk_index == -1 && !it->second.gpt_request_digest.empty()) {
                const auto seq = it->second.entry_seq;
                const auto attempt = it->second.after_auth_count;
                lk.unlock();
                const auto* executed = req.find("RequestBody");
                const auto digest = executed && executed->is_string() ? sha256_hex(executed->as_string()) : std::string();
                lk.lock();
                it = route_contexts_.find(request_id);
                if (it == route_contexts_.end() || it->second.entry_seq != seq || it->second.after_auth_count != attempt) {
                    response_envelope = make_ok_empty_envelope();
                    return 0;
                }
                it->second.gpt_stream_verified = !digest.empty() && digest == it->second.gpt_request_digest;
            }
            if (it->second.gpt_compat_applied || (indexed && chunk_index >= 0 && it->second.gpt_stream_verified))
                aliases = it->second.gpt_tool_aliases;
        }
    }
    const auto* body = req.find("Body");
    if (!body || !body->is_string()) {
        response_envelope = make_ok_empty_envelope();
        return 0;
    }
    std::string raw_body;
    if (!base64_decode(body->as_string(), raw_body)) {
        emit_log_nothrow(callback_id, "warn", "failed to decode response stream Body; passing through");
        response_envelope = make_ok_empty_envelope();
        return 0;
    }
    if (!try_restore_response(raw_body, aliases, true, response_envelope)) {
        emit_log_nothrow(callback_id, "warn", "gpt compatibility response stream restore failed; passing through");
        response_envelope = make_body_envelope(raw_body);
    }
    return 0;
}

int PluginCore::handle_response_intercept_after(std::string_view request,
                                                std::string& response_envelope) {
    JsonValue req;
    if (!json_parse(request, req) || !req.is_object()) {
        response_envelope = make_ok_empty_envelope();
        return 0;
    }
    std::string request_id;
    std::string callback_id;
    GptToolAliases aliases;
    if (const auto* id = req.find("RequestID"); id && id->is_string()) request_id = id->as_string();
    if (const auto* cb = req.find("host_callback_id"); cb && cb->is_string()) callback_id = cb->as_string();
    std::string required_digest;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const auto it = route_contexts_.find(request_id);
        if (it != route_contexts_.end()) {
            if (it->second.observing) observation_->touch(it->second.observation, observation_now_ms());
            aliases = it->second.gpt_tool_aliases;
            if (!it->second.gpt_compat_applied) required_digest = it->second.gpt_request_digest;
        }
    }
    if (!required_digest.empty()) {
        const auto* executed = req.find("RequestBody");
        if (!executed || !executed->is_string() || sha256_hex(executed->as_string()) != required_digest) aliases.clear();
    }
    const auto* body = req.find("Body");
    if (!body || !body->is_string()) {
        response_envelope = make_ok_empty_envelope();
        return 0;
    }
    std::string raw_body;
    if (!base64_decode(body->as_string(), raw_body)) {
        emit_log_nothrow(callback_id, "warn", "failed to decode response Body; passing through");
        response_envelope = make_ok_empty_envelope();
        return 0;
    }
    if (!try_restore_response(raw_body, aliases, false, response_envelope)) {
        emit_log_nothrow(callback_id, "warn", "gpt compatibility response restore failed; passing through");
        response_envelope = make_body_envelope(raw_body);
    }
    return 0;
}

int PluginCore::handle_websocket_response_event(std::string_view request, std::string& response_envelope) {
    JsonValue req;
    if (json_parse(request, req) && req.is_object()) {
        if (const auto* id = req.find("RequestID"); id && id->is_string()) {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = route_contexts_.find(id->as_string());
            if (it != route_contexts_.end()) {
                it->second.observed_websocket_event = true;
            }
        }
    }
    response_envelope = make_ok_empty_envelope();
    return 0;
}

void PluginCore::sync_entry_seq_floor_locked(const PersistedState& st) {
    uint64_t floor_seq = std::max(st.entry_seq_high_water, std::max(st.auto_reopen_seq, st.records_clear_seq));
    for (const auto& kv : st.deleted_rule_seqs) {
        if (kv.second > floor_seq) floor_seq = kv.second;
    }
    if (floor_seq > entry_seq_counter_) entry_seq_counter_ = floor_seq;
}

void PluginCore::rebuild_active_snapshot_locked() {
    if (lifecycle_valid_ && !shutdown_requested_ && state_loaded_ &&
        catalog_ready_ && !restart_required_ && !state_corrupt_ && !handover_corrupt_ &&
        !disk_conflict_ && !needs_browser_fallback_ && (!boot_ || !boot_->is_non_file_mode)) {
        active_snapshot_ = zero_config_mode_ ? build_zero_config_snapshot(state_, catalog_, &ready_auth_ids_) :
                                               build_runtime_match_snapshot(state_, catalog_);
        ++cache_gen_;
    } else {
        active_snapshot_.reset();
    }
}

bool PluginCore::publish_handover_under_state_op(
    const std::string& active_path_hash,
    uint64_t ui_counter,
    const std::unordered_map<std::string, HandoverPendingEntry>& pending_map,
    std::string& out_err) {
    if (!handover_) return true;
    HandoverPayload hp;
    {
        std::lock_guard<std::mutex> lk(mu_);
        hp.lineage = state_lineage_;
        hp.restart_required = !zero_config_mode_ && restart_required_;
    }
    hp.ui_counter = ui_counter;
    hp.active_path_hash = active_path_hash;
    hp.pending_by_path = pending_map;
    return handover_->publish(hp, out_err);
}

void PluginCore::apply_auto_enroll_or_record(const TerminalRequestEvidence& ev,
                                             uint64_t entry_seq,
                                             uint64_t ctx_directory_epoch,
                                             int64_t completed_wall_ns,
                                             bool eligible_at_entry) {
    std::string status_label, reason;
    AutoEnrollDecision decision = evaluate_terminal_auto_enroll(ev, status_label, reason);
    if (decision == AutoEnrollDecision::Ignore) return;

    std::lock_guard<std::mutex> cfg_lk(config_op_mu_);
    std::lock_guard<std::mutex> op_lk(state_op_mu_);
    PersistedState next;
    std::string prov_name;
    bool do_enroll = (decision == AutoEnrollDecision::AutoEnroll);
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (completed_wall_ns > 0 && state_.records_clear_wall_ns > 0 &&
            completed_wall_ns < state_.records_clear_wall_ns) {
            return;
        }
        if (entry_seq <= state_.records_clear_seq && completed_wall_ns == 0) {
            return;
        }
        next = state_;
        if (do_enroll) {
            if (!eligible_at_entry || !ev.credential_in_scope || !state_.auto_enroll_enabled ||
                entry_seq <= state_.auto_reopen_seq || !catalog_ready_ || ctx_directory_epoch != catalog_epoch_ ||
                restart_required_ || state_corrupt_ || handover_corrupt_ || disk_conflict_) {
                do_enroll = false;
                status_label = u8"只记不收（自动收录未开启或目录已变化/暂停）";
                reason = "auto_enroll_disabled_or_paused";
            }
        }
        auto pit = catalog_.by_key.find(ev.provider_key);
        if (pit != catalog_.by_key.end()) prov_name = catalog_.providers[pit->second].provider_name;
    }

    if (do_enroll) {
        auto del_it = next.deleted_rule_seqs.find(ev.provider_key);
        if (del_it != next.deleted_rule_seqs.end() && entry_seq <= del_it->second) {
            do_enroll = false;
            status_label = u8"只记不收（早于最近一次删除规则）";
            reason = "older_than_delete_seq";
        }
    }
    if (do_enroll) {
        for (const auto& rule : next.rules) {
            if (rule.provider_key == ev.provider_key && (rule.manually_disabled || !rule.enabled)) {
                do_enroll = false;
                status_label = u8"只记不收（已人工停用）";
                reason = "manually_disabled";
                break;
            }
        }
    }

    if (do_enroll) {
        auto it = std::find_if(next.rules.begin(), next.rules.end(),
                               [&](const FoldRule& r) { return !r.pending_provider && r.provider_key == ev.provider_key; });
        if (it != next.rules.end()) {
            if (!it->allowed_auth_ids.empty() &&
                std::find(it->allowed_auth_ids.begin(), it->allowed_auth_ids.end(), ev.auth_id) == it->allowed_auth_ids.end()) {
                do_enroll = false;
                status_label = u8"只记不收（凭据不在规则范围内）";
                reason = "credential_out_of_scope";
            } else {
                const auto same = [&](const std::string& value) {
                    return go_to_lower_utf8(go_trim_space(value)) == go_to_lower_utf8(go_trim_space(ev.resolved_model));
                };
                if (std::none_of(it->models.begin(), it->models.end(), same)) it->models.push_back(ev.resolved_model);
                if (ev.resolved_model_is_fallback && std::none_of(it->fallback_models.begin(), it->fallback_models.end(), same))
                    it->fallback_models.push_back(ev.resolved_model);
                it->auto_enrolled = true;
                it->enabled = true;
            }
        } else {
            FoldRule r;
            r.id = new_rule_id();
            r.provider_key = ev.provider_key;
            r.provider_type = ev.provider_type;
            r.provider_name = prov_name;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto pit = catalog_.by_key.find(ev.provider_key);
                if (pit != catalog_.by_key.end()) r.base_url = catalog_.providers[pit->second].base_url;
            }
            r.models.push_back(ev.resolved_model);
            if (ev.resolved_model_is_fallback) r.fallback_models.push_back(ev.resolved_model);
            r.enabled = true;
            r.auto_enrolled = true;
            next.rules.push_back(std::move(r));
        }
    }

    TriggerRecord rec;
    rec.id = new_rule_id();
    rec.provider_key = ev.provider_key;
    rec.provider_name = prov_name;
    rec.auth_id = ev.auth_id;
    rec.model = ev.resolved_model.empty() ? ev.entry_path : ev.resolved_model;
    rec.entry_path = ev.entry_path;
    rec.kind = do_enroll ? "auto_enrolled" : (decision == AutoEnrollDecision::RecordSuspected ? "suspected" : "recorded_only");
    rec.status_label = status_label;
    rec.error_category = classify_upstream_error(ev.error_message);
    rec.detail = safe_error_detail(rec.error_category);
    rec.created_at_ms = completed_wall_ns > 0 ? (completed_wall_ns / 1000000LL) : (now_seconds_nothrow() * 1000LL);
    rec.entry_seq = entry_seq;
    rec.stable_key = ev.provider_key + "|" + rec.model + "|" + ev.entry_path + "|" + rec.kind +
                     "|" + std::string(error_category_name(rec.error_category));
    append_trigger_record(next.records, std::move(rec));
    next.entry_seq_high_water = std::max(next.entry_seq_high_water, entry_seq);

    const std::string p_hash = state_file_path_.empty() ? std::string() : state_path_hash(state_file_path_);
    const uint64_t next_ui = ui_revision_counter_ + 1;
    bool try_disk = !state_file_path_.empty() && !write_failed_ && !disk_conflict_ && !handover_unconfirmed_;
    if (try_disk) {
        // Re-verify epoch right before disk write when enrolling
        if (do_enroll) {
            std::lock_guard<std::mutex> lk(mu_);
            if (!catalog_ready_ || ctx_directory_epoch != catalog_epoch_ || !lifecycle_valid_) return;
        }
        uint64_t obs = expected_disk_version_;
        std::string werr;
        auto wr = save_state_cas(state_file_path_, expected_disk_version_, next, obs, werr);
        if (wr == StateWriteOutcome::Ok) {
            const bool had_pending = !p_hash.empty() && handover_pending_by_path_.count(p_hash) != 0;
            auto next_map = handover_pending_by_path_;
            if (had_pending) next_map.erase(p_hash);
            std::string herr;
            bool handover_ok = publish_handover_under_state_op(p_hash, next_ui, next_map, herr);
            if (handover_ok) handover_pending_by_path_ = std::move(next_map);
            std::lock_guard<std::mutex> lk(mu_);
            expected_disk_version_ = obs;
            if (!handover_ok && had_pending) {
                handover_unconfirmed_ = true;
                save_warning_ = u8"已落盘但换库交接映射未更新，请确认保存";
            }
            state_ = std::move(next);
            ui_revision_counter_ = next_ui;
            if (do_enroll) rebuild_active_snapshot_locked();
            return;
        }
        if (wr == StateWriteOutcome::DiskVersionConflict) {
            std::lock_guard<std::mutex> lk(mu_);
            disk_conflict_ = true;
            observed_disk_version_ = obs;
            has_observed_disk_version_ = true;
            save_warning_ = u8"状态文件已被其他修改更新，请确认采用磁盘最新状态";
            return;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            write_failed_ = true;
            save_warning_ = u8"未落盘，重启丢失";
        }
    }
    // Stage handover BEFORE publishing in-memory state when dirty/unpersisted
    if (handover_ && !p_hash.empty()) {
        HandoverPendingEntry pe;
        pe.expected_disk_version = expected_disk_version_;
        {
            std::lock_guard<std::mutex> lk(mu_);
            pe.disk_conflict = disk_conflict_;
            pe.has_observed_disk_version = has_observed_disk_version_;
            pe.observed_disk_version = observed_disk_version_;
            pe.save_warning = save_warning_;
        }
        pe.state = next;
        auto next_map = handover_pending_by_path_;
        next_map[p_hash] = std::move(pe);
        std::string herr;
        if (!publish_handover_under_state_op(p_hash, next_ui, next_map, herr)) {
            return;
        }
        handover_pending_by_path_ = std::move(next_map);
    }
    std::lock_guard<std::mutex> lk(mu_);
    state_ = std::move(next);
    ui_revision_counter_ = next_ui;
    if (do_enroll) rebuild_active_snapshot_locked();
}

int PluginCore::handle_request_complete(std::string_view request, std::string& response_envelope) {
    JsonValue req;
    if (json_parse(request, req) && req.is_object()) {
        std::string request_id;
        if (const auto* id = req.find("RequestID"); id && id->is_string()) request_id = id->as_string();
        const auto* outcome = req.find("Outcome");
        const auto* detail = req.find("Error");
        if (!detail || !detail->is_string()) detail = req.find("ErrorMessage");
        const auto terminal = outcome && outcome->is_string() ? parse_observation_outcome(outcome->as_string()) : ObservationOutcome::Unknown;
        const auto category = (terminal == ObservationOutcome::Failed || terminal == ObservationOutcome::Rejected) && detail && detail->is_string()
            ? classify_upstream_error(detail->as_string()) : UpstreamErrorCategory::Unknown;
        RouteContext ctx;
        bool had_ctx = false;
        uint64_t cur_epoch = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cur_epoch = catalog_epoch_;
            auto it = route_contexts_.find(request_id);
            if (it != route_contexts_.end()) {
                ctx = std::move(it->second);
                route_contexts_.erase(it);
                if (ctx.observing) observation_->finish(ctx.observation, terminal, category, observation_now_ms());
                had_ctx = true;
            }
        }
        if (had_ctx) {
            TerminalRequestEvidence ev;
            ev.entry_path = ctx.entry_path;
            ev.source_format = ctx.source_format;
            if (const auto* o = req.find("Outcome"); o && o->is_string()) ev.outcome = o->as_string();
            int64_t sc = 0;
            if (const auto* s = req.find("StatusCode"); s && s->as_int64(sc)) ev.status_code = static_cast<int>(sc);
            if (const auto* em = req.find("Error"); em && em->is_string()) ev.error_message = em->as_string();
            else if (const auto* em2 = req.find("ErrorMessage"); em2 && em2->is_string()) ev.error_message = em2->as_string();
            ev.after_auth_count = ctx.after_auth_count;
            ev.multi_auth_or_model_retry = ctx.multi_auth_or_model_retry;
            ev.has_ws_upgrade_header = ctx.has_ws_upgrade_header;
            ev.observed_websocket_event = ctx.observed_websocket_event;
            ev.has_emitted_stream_chunk = ctx.has_emitted_stream_chunk;
            ev.provider_type = ctx.provider_type;
            ev.auth_id = ctx.auth_id;
            ev.provider_key = ctx.provider_key;
            ev.resolved_model = ctx.resolved_model;
            ev.resolved_model_is_fallback = ctx.resolved_model_is_fallback;
            ev.credential_in_scope = ctx.credential_in_scope;
            ev.directory_epoch_matches = (ctx.directory_epoch == cur_epoch);
            ev.observed_turns = ctx.observed_turns;
            ev.entry_trigger_turns = ctx.entry_trigger_turns;
            int64_t completed_wall_ns = 0;
            if (const auto* ca = req.find("CompletedAt"); ca && ca->is_string()) {
                parse_rfc3339_utc_ns(ca->as_string(), completed_wall_ns);
            }
            apply_auto_enroll_or_record(ev, ctx.entry_seq, ctx.directory_epoch, completed_wall_ns, ctx.auto_enroll_eligible_at_entry);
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
    bool compat_matched = false;
    bool compat_builtin = false;
    bool compat_enabled = false;
    std::vector<GptIdentityReplacement> compat_replacements;
    bool rules_mode = false;
    bool zero_config = false;
    uint64_t matched_generation = 0;
    std::string routed_model;
    std::shared_ptr<const RuntimeMatchSnapshot> snapshot;
    std::string request_id;
    uint64_t probe_entry_seq = 0;
    int auth_attempt = 0;
    uint64_t applied_lifecycle = 0, started_lifecycle = 0;
    int probe_trigger_turns = 0;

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

    std::string raw_body;
    bool observe = false, decoded = false;
    ObservationAttempt observed;
    uint64_t observed_lifecycle = 0;
    // 所有提前返回均先确定原响应；锁外只使用当前回调的输入，回锁后复核代次和尝试序号。
    const auto publish_observation = [&]() noexcept {
        if (!observe) return;
        try {
            if (!decoded) {
                const auto* body = req_json.find("Body");
                decoded = body && body->is_string() && base64_decode(body->as_string(), raw_body);
            }
            if (decoded) {
                JsonValue identity_fields;
                ScopedJsonZero clear(identity_fields);
                observed.metrics = scan_observation_input(source_format, raw_body, identity_fields);
                std::shared_lock<std::shared_mutex> read(observation_identity_mu_);
                observed.identity = observation_->identify_fields(req_json, identity_fields);
            } else observed.identity.incomplete = true;
            if (observed.metrics.incomplete && observed.fold != ObservationFold::Folded) observed.fold = ObservationFold::Unknown;
#ifdef XCTF_TESTING
            test_observation_publish();
#endif
            std::lock_guard<std::mutex> lock(mu_);
            const auto it = route_contexts_.find(request_id);
            if (it == route_contexts_.end() || !it->second.observing || it->second.entry_seq != probe_entry_seq ||
                it->second.after_auth_count != auth_attempt || observed_lifecycle != lifecycle_sequence_) return;
            observation_->observe_attempt(it->second.observation, observed, observation_now_ms());
        } catch (...) {
            try {
                std::lock_guard<std::mutex> lock(mu_);
                const auto it = route_contexts_.find(request_id);
                if (it != route_contexts_.end() && it->second.observing && it->second.entry_seq == probe_entry_seq &&
                    it->second.after_auth_count == auth_attempt && observed_lifecycle == lifecycle_sequence_) {
                    observation_->abandon(it->second.observation, ObservationLoss::ObservationFault);
                    it->second.observing = false;
                }
            } catch (...) { /* 不得影响已确定的请求响应。 */ }
        }
    };
    OnObservationExit<decltype(publish_observation)> publish{publish_observation};
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (shutdown_requested_) {
            response_envelope = make_ok_empty_envelope();
            return 0;
        }
        if (zero_config_mode_ && !auth_id.empty() && !catalog_.by_auth_id.count(auth_id))
            maybe_queue_unknown_credential_locked(auth_id, now_seconds_nothrow());
        // Record after-auth telemetry on RouteContext for auto-enroll attribution
        if (!request_id.empty()) {
            auto rit = route_contexts_.find(request_id);
            if (rit != route_contexts_.end()) {
                auto& rc = rit->second;
                rc.gpt_tool_aliases.clear();
                rc.gpt_compat_applied = false;
                rc.gpt_request_digest.clear();
                rc.gpt_stream_verified = false;
                probe_entry_seq = rc.entry_seq;
                probe_trigger_turns = rc.entry_trigger_turns;
                auth_attempt = ++rc.after_auth_count;
                if (rc.observing && accept_observations_) {
                    observe = true;
                    observed_lifecycle = lifecycle_sequence_;
                    observed.fold = ObservationFold::NotFolded;
                    try {
                        if (model_value && model_value->is_string() && source_format == rc.source_format &&
                            requested_value && requested_value->is_string() && requested_value->as_string() == rc.requested_model)
                            observed.route = observation_route_locked(auth_id, model_value->as_string());
                    } catch (...) { observation_->mark_incomplete(); }
                }
                std::string cur_model = (model_value && model_value->is_string()) ? model_value->as_string() : std::string();
                if (rc.after_auth_count > 1) {
                    if (rc.auth_id != auth_id || rc.actual_model != cur_model) {
                        rc.multi_auth_or_model_retry = true;
                    }
                } else {
                    rc.auth_id = auth_id;
                    rc.actual_model = cur_model;
                    auto oit = catalog_.by_auth_id.find(auth_id);
                    const bool route_verified = requested_value && requested_value->is_string() &&
                        requested_value->as_string() == rc.requested_model && source_format == rc.source_format;
                    if (oit != catalog_.by_auth_id.end() && oit->second.size() == 1 &&
                        (!zero_config_mode_ || (route_verified && catalog_ready_ && ready_auth_ids_.count(auth_id)))) {
                        const auto& prov = catalog_.providers[oit->second[0]];
                        if (!prov.ambiguous) {
                            rc.provider_key = prov.provider_key;
                            rc.provider_type = prov.provider_type;
                            for (const auto& cred : prov.credentials) {
                                if (cred.auth_id == auth_id) {
                                    bool is_fallback = false;
                                    const bool resolved = zero_config_mode_
                                        ? resolve_enrollment_model(cred, rc.routed_model, cur_model, rc.resolved_model, is_fallback)
                                        : resolve_selected_model(cred, rc.routed_model, cur_model, rc.resolved_model);
                                    if (resolved) {
                                        rc.resolved_model_is_fallback = zero_config_mode_ && is_fallback;
                                        rc.credential_in_scope = !zero_config_mode_ || std::none_of(state_.rules.begin(), state_.rules.end(),
                                            [&](const FoldRule& rule) {
                                                return rule.provider_key == prov.provider_key &&
                                                       !rule.allowed_auth_ids.empty() &&
                                                       std::find(rule.allowed_auth_ids.begin(), rule.allowed_auth_ids.end(), auth_id) ==
                                                           rule.allowed_auth_ids.end();
                                            });
                                    }
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
        rules_mode = rules_mode_;
        zero_config = zero_config_mode_;
        applied_lifecycle = applied_local_lifecycle_;
        started_lifecycle = lifecycle_sequence_;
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
            cfg.trigger_turns = route->second.entry_trigger_turns;
            cfg.keep_turns = route->second.entry_keep_turns;
        } else {
            matched = !auth_id.empty() && (auto_auth_ids_.count(auth_id) != 0 ||
                std::find(cfg.target_auth_ids.begin(), cfg.target_auth_ids.end(), auth_id) != cfg.target_auth_ids.end());
        }
        compat_enabled = !state_loaded_ || state_.gpt_client_compat;
        compat_replacements = state_loaded_ ? state_.gpt_identity_replacements : default_gpt_identity_replacements();
        if (compat_enabled && source_format == "claude" && model_value && model_value->is_string() &&
            !request_id.empty()) {
            const auto route = route_contexts_.find(request_id);
            const auto owners = catalog_.by_auth_id.find(auth_id);
            if (route != route_contexts_.end() && owners != catalog_.by_auth_id.end()) {
                for (const auto owner : owners->second) {
                    if (owner >= catalog_.providers.size()) continue;
                    const auto& provider = catalog_.providers[owner];
                    const std::string provider_prefix = u8"星驰API";
                    const bool built_in_site = !provider.ambiguous && provider.from_api_keys_codex &&
                        provider.provider_name.compare(0, provider_prefix.size(), provider_prefix) == 0;
                    const bool manual_site = zero_config_mode_ && state_loaded_ && catalog_ready_ &&
                        !disk_conflict_ && lifecycle_valid_ && !shutdown_requested_ &&
                        std::any_of(state_.gpt_compat_sites.begin(), state_.gpt_compat_sites.end(),
                            [&](const GptCompatSite& site) { return site.provider_key == provider.provider_key; }) &&
                        manual_gpt_compat_site_matches(catalog_, provider.provider_key, auth_id);
                    if (!built_in_site && !manual_site) continue;
                    for (const auto& credential : provider.credentials) {
                        if (credential.auth_id != auth_id) continue;
                        std::string resolved;
                        if (resolve_selected_model(credential, route->second.routed_model,
                                                   model_value->as_string(), resolved) &&
                            resolved.rfind("gpt-", 0) == 0) {
                            compat_matched = true;
                            compat_builtin = built_in_site;
                            break;
                        }
                    }
                    if (compat_matched) break;
                }
            }
        }
    }
    if (rules_mode && model_value && model_value->is_string() && !model_value->as_string().empty()) {
        const auto key = snapshot->credentials.find(auth_id);
        if (key != snapshot->credentials.end()) {
            if (zero_config) {
                matched = matches_execution_model(key->second, routed_model, model_value->as_string());
            } else {
                std::string resolved;
                matched = resolve_selected_model(key->second.credential, routed_model, model_value->as_string(), resolved) &&
                          key->second.selected_models.count(resolved) != 0;
            }
        }
    }
    const auto passthrough = [&] { response_envelope = make_ok_empty_envelope(); return 0; };
    const JsonValue* body_v = req_json.find("Body");
    if ((!matched && !compat_matched && !probe_entry_seq) || !supports_fold_source(source_format) ||
        !body_v || !body_v->is_string() || body_v->as_string().empty()) return passthrough();
    const auto record_turns = [&](int turns) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = route_contexts_.find(request_id);
        if (it != route_contexts_.end() && it->second.entry_seq == probe_entry_seq) it->second.observed_turns = turns;
    };
    if (!matched && !compat_matched && body_cannot_reach_turn_threshold(body_v->as_string(), probe_trigger_turns)) {
        record_turns(-1);
        return passthrough();
    }

#ifdef XCTF_TESTING
    ++test_body_probe.decodes;
#endif
    if (!base64_decode(body_v->as_string(), raw_body)) {
        if (matched || compat_builtin)
            emit_log_nothrow(callback_id, "warn", "failed to base64-decode request Body; passing through", auth_index, source_format);
        return passthrough();
    }
    decoded = true;
    const auto scanned = scan_request_turns(source_format, raw_body, matched ? cfg.trigger_turns : probe_trigger_turns);
    if (scanned.state == TurnScanState::BelowThreshold) {
        if (!matched) record_turns(scanned.turns);
        if (!compat_matched) return passthrough();
    }
    if (!matched) {
        PluginConfig probe_cfg;
        probe_cfg.trigger_turns = (std::numeric_limits<int>::max)();
        probe_cfg.keep_turns = 1;
        const auto probe = fold_request_body(source_format, raw_body, probe_cfg);
        if (probe.status != FoldStatus::ParseError) record_turns(probe.total_turns);
        if (!compat_matched) return passthrough();
    }

    std::string working_body = raw_body;
    bool folded = false;
    uint64_t folded_turns = 0;
    if (matched) {
        PluginConfig fold_cfg;
        fold_cfg.target_host = cfg.target_host;
        fold_cfg.trigger_turns = cfg.trigger_turns;
        fold_cfg.keep_turns = cfg.keep_turns;
        const FoldResult fold_res = fold_request_body(source_format, raw_body, fold_cfg);
        if (fold_res.status == FoldStatus::ParseError) {
            emit_log_nothrow(callback_id, "warn",
                             "turn-fold parse/validation failed (" + fold_res.error + "); passing through",
                             auth_index, source_format);
            if (!compat_matched) {
                response_envelope = make_ok_empty_envelope();
                return 0;
            }
            JsonValue result = JsonValue::make_object();
            result.set("Body", JsonValue::make_string(base64_encode(raw_body)));
            response_envelope = make_ok_envelope(result);
            return 0;
        }
        if (fold_res.status == FoldStatus::Folded) {
            working_body = fold_res.body;
            folded = true;
            folded_turns = static_cast<uint64_t>(fold_res.folded_turns);
        }
    }

    GptCompatResult compat;
    std::string rewritten, request_digest;
    if (compat_matched) {
        const auto failed = [&] {
            emit_log_nothrow(callback_id, "warn", "gpt compatibility rewrite failed; passing through",
                             auth_index, source_format);
            response_envelope = make_body_envelope(raw_body);
            return 0;
        };
        try {
            compat = rewrite_gpt_compat_request(working_body, compat_replacements, compat_builtin);
            if (!compat.error.empty()) return failed();
            if (compat.changed) {
                const bool needs_proof = zero_config && compat_builtin && !compat.tool_aliases.empty();
                rewritten = make_body_envelope(compat.body, needs_proof ? &request_digest : nullptr);
#ifdef XCTF_TESTING
                test_gpt_before_commit();
#endif
            }
        } catch (...) {
            return failed();
        }
    }

    if (!folded && !compat.changed) return passthrough();
    {
        std::lock_guard<std::mutex> lk(mu_);
        bool stale = cache_gen_ != matched_generation || active_snapshot_ != snapshot;
        if (matched && zero_config && active_snapshot_ && snapshot && cache_gen_ == matched_generation) {
            const auto current = active_snapshot_->credentials.find(auth_id);
            const auto previous = snapshot->credentials.find(auth_id);
            stale = current == active_snapshot_->credentials.end() || previous == snapshot->credentials.end() ||
                current->second.credential.identity_digest != previous->second.credential.identity_digest ||
                (active_snapshot_ != snapshot && model_value && model_value->is_string() &&
                 !execution_model_allowed(current->second.credential, routed_model, model_value->as_string()));
        }
        if (matched && rules_mode && (stale || (zero_config && (shutdown_requested_ || !catalog_ready_ || disk_conflict_)))) {
            response_envelope = make_ok_empty_envelope();
            return 0;
        }
        if (compat.changed) {
            auto it = route_contexts_.find(request_id);
            if (it == route_contexts_.end() || it->second.entry_seq != probe_entry_seq ||
                it->second.after_auth_count != auth_attempt) return passthrough();
            // 重配先推进代次，再应用配置并清表。两步之间取得的旧快照也不能发布别名。
            if (!zero_config || (applied_lifecycle == started_lifecycle &&
                started_lifecycle == lifecycle_sequence_ && applied_lifecycle == applied_local_lifecycle_)) {
                it->second.gpt_tool_aliases.swap(compat.tool_aliases);
                it->second.gpt_request_digest.swap(request_digest);
                it->second.gpt_compat_applied = true;
                response_envelope.swap(rewritten);
                if (folded) { observed.fold = ObservationFold::Folded; observed.folded_turns = folded_turns; }
                return 0;
            }
        }
    }
    if (!folded) return passthrough();
    response_envelope = make_body_envelope(working_body);
    observed.fold = ObservationFold::Folded;
    observed.folded_turns = folded_turns;
    return 0;
}

void PluginCore::observation_response(JsonValue& body, std::string& envelope) const noexcept {
    // 原管理响应已经完整编码；快照、附加字段或最终编码失败均可直接退回原包。
    const auto attach = [&](JsonValue data) {
        body.set("session_observation", std::move(data));
        JsonValue original;
        if (!json_parse(envelope, original)) return;
        auto* result = original.find("result");
        if (!result || !result->is_object()) return;
        result->set("Body", JsonValue::make_string(base64_encode(json_stringify(body))));
        auto encoded = json_stringify(original);
        envelope.swap(encoded);
    };
    try {
        if (observation_) {
            JsonValue data;
            { std::lock_guard<std::mutex> lock(mu_); data = observation_->snapshot(); }
            attach(std::move(data));
            return;
        }
    } catch (...) { /* 仅退化观测字段。 */ }
    try {
        auto unavailable = JsonValue::make_object();
        unavailable.set("available", JsonValue::make_bool(false));
        attach(std::move(unavailable));
    } catch (...) { /* 保留原管理响应。 */ }
}

JsonValue PluginCore::panel_state() const {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (zero_config_mode_) {
            // Released before calling zero_config_panel_state
        } else {
            goto legacy_panel;
        }
    }
    return zero_config_panel_state();
legacy_panel:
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
    bool is_zero_cfg = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        is_zero_cfg = zero_config_mode_;
    }
    if (method == "GET" && path == "/state") {
        auto body = panel_state();
        response(200, body);
        observation_response(body, response_envelope);
        return 0;
    }
    if (is_zero_cfg) {
        return handle_zero_config_management(method, path, req, response_envelope);
    }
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
            clear_routes_locked();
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
            ++catalog_epoch_;
            reset_observation_locked();
            lifecycle_valid_ = false;
            auto_refresh_dirty_ = false;
            active_snapshot_.reset();
            clear_routes_locked();
            auto_auth_ids_.clear();
            if (zero_config_mode_) catalog_ready_ = false;
            else if (rules_mode_) require_restart_locked();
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
    if (method == "response.intercept_stream_chunk") {
        return handle_intercept_stream_chunk(request, response_envelope);
    }
    if (method == "response.intercept_after") {
        return handle_response_intercept_after(request, response_envelope);
    }
    if (method == "websocket.response_event") {
        return handle_websocket_response_event(request, response_envelope);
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

std::string PluginCore::current_ui_revision_locked() const {
    return state_lineage_ + ":" + std::to_string(ui_revision_counter_);
}

void PluginCore::init_zero_config_session(const PluginConfig& parsed, const ProviderCatalog* startup_catalog) {
    // 1. Resolve state.json path (data-dir priority, relative to config_dir, never .shadow/temp)
    std::string resolved_state_path, path_err;
    const bool path_ok = resolve_state_file_path(parsed.data_dir, boot_ ? boot_->config_dir : std::string(),
                                                 resolved_state_path, path_err);
    const std::string cur_path_hash = path_ok ? state_path_hash(resolved_state_path) : std::string();
    const std::string prev_path_hash = state_file_path_.empty() ? std::string() : state_path_hash(state_file_path_);

    // Finding #8: If switching data-dir while holding dirty state for old path, stash old path independently first!
    if (state_loaded_ && prev_path_hash != cur_path_hash) {
        if ((write_failed_ || disk_conflict_ || handover_unconfirmed_) && !prev_path_hash.empty()) {
            HandoverPendingEntry pe;
            pe.expected_disk_version = expected_disk_version_;
            {
                std::lock_guard<std::mutex> lk(mu_);
                pe.disk_conflict = disk_conflict_;
                pe.has_observed_disk_version = has_observed_disk_version_;
                pe.observed_disk_version = observed_disk_version_;
                pe.save_warning = save_warning_;
                pe.state = state_;
            }
            handover_pending_by_path_[prev_path_hash] = std::move(pe);
            std::string herr;
            if (!publish_handover_under_state_op(cur_path_hash, ui_revision_counter_, handover_pending_by_path_, herr)) {
                std::lock_guard<std::mutex> lk(mu_);
                handover_corrupt_ = true;
                pause_local_catalog_locked(u8"无法交接未落盘状态，已暂停折叠", false);
                return;
            }
        }
        std::lock_guard<std::mutex> lk(mu_);
        pause_local_catalog_locked(u8"正在切换状态目录", false);
        state_loaded_ = false;
        write_failed_ = false;
        handover_unconfirmed_ = false;
        disk_conflict_ = false;
        has_observed_disk_version_ = false;
        save_warning_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        state_file_path_ = path_ok ? resolved_state_path : std::string();
    }

    // 2. Check handover BEFORE touching disk or migrating (and never silently overwrite dirty in-memory state on same path)
    bool restored_from_handover = false;
    if (!state_loaded_) {
        if (handover_ && handover_pending_by_path_.empty()) {
            HandoverPayload hp;
            bool found = false;
            std::string herr;
            if (!handover_->open_and_takeover(hp, found, herr)) {
                std::lock_guard<std::mutex> lk(mu_);
                handover_corrupt_ = true;
                catalog_ready_ = false;
                active_snapshot_.reset();
                directory_message_ = u8"同进程换库交接状态异常，已暂停折叠且不回读旧盘";
                return;
            }
            if (found) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    state_lineage_ = hp.lineage;
                    ui_revision_counter_ = std::max(ui_revision_counter_, hp.ui_counter);
                }
                handover_pending_by_path_ = std::move(hp.pending_by_path);
            }
        }
        if (!cur_path_hash.empty()) {
            auto pit = handover_pending_by_path_.find(cur_path_hash);
            if (pit != handover_pending_by_path_.end()) {
                // Verify disk has not already advanced past the pending handover's CAS baseline
                PersistedState disk_probe;
                std::string probe_err;
                bool disk_ahead = false;
                uint64_t disk_ahead_ver = 0;
                if (path_ok && load_state_file(resolved_state_path, disk_probe, probe_err) == StateLoadOutcome::Ok &&
                    disk_probe.disk_version > pit->second.expected_disk_version) {
                    disk_ahead = true;
                    disk_ahead_ver = disk_probe.disk_version;
                }
                std::lock_guard<std::mutex> lk(mu_);
                state_ = pit->second.state;
                expected_disk_version_ = pit->second.expected_disk_version;
                disk_conflict_ = disk_ahead || pit->second.disk_conflict;
                has_observed_disk_version_ = disk_ahead || pit->second.has_observed_disk_version;
                observed_disk_version_ = disk_ahead ? disk_ahead_ver : pit->second.observed_disk_version;
                save_warning_ = disk_ahead
                                    ? u8"检测到磁盘已有更新版本（旧交接状态已过期），请刷新采用磁盘最新状态"
                                    : (pit->second.save_warning.empty()
                                           ? u8"已接管未落盘状态（重启将丢失），请点击保存恢复落盘"
                                           : pit->second.save_warning);
                write_failed_ = !disk_ahead;
                handover_unconfirmed_ = true;
                state_loaded_ = true;
                restored_from_handover = true;
                sync_entry_seq_floor_locked(state_);
            }
        }
    }

    // 加载或导入状态时不覆盖尚未落盘的内存副本。
    if (!restored_from_handover && !(state_loaded_ && (write_failed_ || disk_conflict_ || handover_unconfirmed_))) {
        if (!path_ok) {
            std::lock_guard<std::mutex> lk(mu_);
            active_snapshot_.reset();
            directory_message_ = u8"未找到可用状态目录（禁止写入 .shadow 或系统临时目录），已暂停折叠";
            return;
        }
        PersistedState disk_st;
        std::string load_err;
        auto lo = load_state_file(state_file_path_, disk_st, load_err);
        if (lo == StateLoadOutcome::Ok) {
            uint64_t disk_ver = disk_st.disk_version;
            if (startup_catalog && backfill_pending_legacy_state(disk_st, *startup_catalog)) {
                uint64_t obs = disk_ver;
                std::string werr;
                if (save_state_cas(state_file_path_, disk_ver, disk_st, obs, werr) == StateWriteOutcome::Ok) {
                    disk_ver = obs;
                }
            }
            std::lock_guard<std::mutex> lk(mu_);
            state_ = std::move(disk_st);
            expected_disk_version_ = disk_ver;
            state_loaded_ = true;
            state_corrupt_ = false;
            sync_entry_seq_floor_locked(state_);
        } else if (lo == StateLoadOutcome::NotFound) {
            PersistedState migrated = migrate_legacy_config_to_state(parsed, startup_catalog);
            uint64_t obs = 0;
            std::string werr;
            auto wr = save_state_cas(state_file_path_, 0, migrated, obs, werr);
            if (wr == StateWriteOutcome::Ok) {
                std::lock_guard<std::mutex> lk(mu_);
                state_ = std::move(migrated);
                expected_disk_version_ = obs;
                state_loaded_ = true;
                state_corrupt_ = false;
                write_failed_ = false;
                save_warning_.clear();
                sync_entry_seq_floor_locked(state_);
            } else {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    state_ = std::move(migrated);
                    expected_disk_version_ = 0;
                    state_loaded_ = true;
                    state_corrupt_ = false;
                    write_failed_ = true;
                    save_warning_ = u8"未落盘，重启丢失";
                    sync_entry_seq_floor_locked(state_);
                }
                if (handover_ && !cur_path_hash.empty()) {
                    HandoverPendingEntry pe;
                    pe.expected_disk_version = 0;
                    pe.save_warning = u8"未落盘，重启丢失";
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        pe.state = state_;
                    }
                    handover_pending_by_path_[cur_path_hash] = std::move(pe);
                    std::string herr;
                    publish_handover_under_state_op(cur_path_hash, ui_revision_counter_, handover_pending_by_path_, herr);
                }
            }
        } else {
            std::lock_guard<std::mutex> lk(mu_);
            state_corrupt_ = true;
            catalog_ready_ = false;
            active_snapshot_.reset();
            directory_message_ = u8"状态文件读取失败或版本不受支持，已暂停折叠且禁止重新导入";
            return;
        }
    }

}

void PluginCore::pause_local_catalog_locked(std::string message, bool browser_fallback) {
    if (catalog_ready_ || active_snapshot_) {
        ++cache_gen_;
        ++catalog_epoch_;
    }
    active_snapshot_.reset();
    catalog_ready_ = false;
    needs_browser_fallback_ = browser_fallback;
    directory_message_ = std::move(message);
}

static bool decode_local_catalog(std::string_view yaml, std::string_view expected_fp,
                                 ProviderCatalog& catalog, std::string& error) {
    JsonValue doc;
    ScopedJsonZero doc_guard(doc);
    if (!parse_catalog_document(yaml, doc, catalog, &error) || !doc.is_object()) return false;
    const auto* plugins = doc.find("plugins");
    const auto* cfgs = plugins ? plugins->find("configs") : nullptr;
    const auto* node = cfgs ? cfgs->find("xingchi-turn-fold") : nullptr;
    const auto fp = node && node->is_object() ? plugin_node_fingerprint(*node) : std::string();
    if (fp == expected_fp) return true;
    error = "plugin_fingerprint_mismatch";
    return false;
}

bool PluginCore::verify_local_catalog(const ProviderCatalog& next, CatalogReadiness& readiness, std::string& error) {
    std::shared_ptr<const RuntimeMatchSnapshot> previous;
    {
        std::lock_guard<std::mutex> lk(mu_);
        previous = active_snapshot_;
    }
    std::unordered_set<std::string> prior;
    if (previous) for (const auto& provider : next.providers) for (const auto& credential : provider.credentials) {
        const auto it = previous->credentials.find(credential.auth_id);
        if (it != previous->credentials.end() && it->second.credential.identity_digest == credential.identity_digest)
            prior.insert(credential.auth_id);
    }
    std::string raw_host;
    JsonValue host;
    if (host_call_ && host_call_("host.auth.models", "{}", raw_host) && json_parse(raw_host, host))
        readiness = reconcile_runtime_catalog(next, prior, host);
    if (!readiness.valid) { error = "host_auth_models_failed"; return false; }
    return true;
}

bool PluginCore::publish_local_catalog(ProviderCatalog catalog, CatalogReadiness readiness, std::string sha,
                                       uint64_t epoch, bool force_epoch, bool browser_fallback) {
    for (;;) {
        PersistedState state;
        uint64_t revision = 0;
        bool usable = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (catalog_epoch_ != epoch || !lifecycle_valid_ || shutdown_requested_) return false;
            revision = ui_revision_counter_;
            usable = state_loaded_ && !state_corrupt_ && !handover_corrupt_ && !disk_conflict_;
            if (usable) state = state_;
        }
        auto snapshot = usable ? build_zero_config_snapshot(state, catalog, &readiness.ready_auth_ids) : nullptr;
        std::lock_guard<std::mutex> cfg(config_op_mu_);
        std::lock_guard<std::mutex> op(state_op_mu_);
        std::lock_guard<std::mutex> lk(mu_);
        if (catalog_epoch_ != epoch || !lifecycle_valid_ || shutdown_requested_) return false;
        // 浏览器返回的投影目录可能带宿主生成的站点名，不能替换已验证的本地目录。
        if (browser_fallback && !needs_browser_fallback_) return catalog_ready_;
        if (ui_revision_counter_ != revision || usable != (state_loaded_ && !state_corrupt_ && !handover_corrupt_ && !disk_conflict_))
            continue;
        if (force_epoch || !catalog_ready_ || sha != verified_catalog_sha256_ || ready_auth_ids_ != readiness.ready_auth_ids)
            ++catalog_epoch_;
        catalog_ = std::move(catalog);
        ready_auth_ids_ = std::move(readiness.ready_auth_ids);
        pending_auth_ids_ = std::move(readiness.pending_auth_ids);
        verified_catalog_sha256_ = std::move(sha);
        // 只有本代核对完成后才能用于观测归组，折叠仍沿用原来的热切换策略。
        observation_catalog_lifecycle_ = applied_local_lifecycle_;
        catalog_ready_ = true;
        needs_browser_fallback_ = false;
        if (usable) directory_message_ = pending_auth_ids_.empty() ? "" : u8"部分凭据尚未加载，其余凭据正常生效";
        active_snapshot_ = std::move(snapshot);
        return true;
    }
}

bool PluginCore::run_local_catalog_refresh(LocalRefreshReason reason, uint64_t sequence) noexcept {
    uint64_t epoch = 0;
    try {
        std::string expected_fp;
        PluginConfig parsed;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (shutdown_requested_ || !lifecycle_valid_ || sequence != lifecycle_sequence_) return false;
            epoch = catalog_epoch_;
            expected_fp = lifecycle_fingerprint_;
            parsed = local_config_;
        }
        std::string yaml, sha, err;
        ScopedStringZero yaml_guard(yaml);
        ProviderCatalog catalog;
        CatalogReadiness readiness;
        ConfigFileStamp stamp;
        const auto* cached = reason == LocalRefreshReason::Periodic && local_disk_cache_ &&
            local_disk_cache_->plugin_fingerprint == expected_fp ? &local_disk_cache_->stamp : nullptr;
        const auto outcome = boot_->read_config_file ? boot_->read_config_file(cached, stamp, yaml, sha, err) :
            (boot_->read_disk_config && boot_->read_disk_config(yaml, sha, err) ? ConfigReadOutcome::Read : ConfigReadOutcome::Failed);
        bool decoded = false;
        if (outcome == ConfigReadOutcome::Unchanged && cached) {
            catalog = local_disk_cache_->catalog;
            sha = local_disk_cache_->sha;
            decoded = true;
        } else {
            if (outcome == ConfigReadOutcome::Read) decoded = decode_local_catalog(yaml, expected_fp, catalog, err);
            if (decoded && boot_->read_config_file) local_disk_cache_ = LocalDiskCache{stamp, catalog, expected_fp, sha};
            else local_disk_cache_.reset();
        }
        const bool prepared = decoded && verify_local_catalog(catalog, readiness, err);
        {
            std::lock_guard<std::mutex> cfg(config_op_mu_);
            std::lock_guard<std::mutex> op(state_op_mu_);
            bool load_state = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (shutdown_requested_ || !lifecycle_valid_ || sequence != lifecycle_sequence_ || catalog_epoch_ != epoch) return false;
                load_state = reason == LocalRefreshReason::Lifecycle || !state_loaded_ || state_corrupt_;
            }
            if (load_state) init_zero_config_session(parsed, decoded ? &catalog : nullptr);
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (shutdown_requested_ || !lifecycle_valid_ || sequence != lifecycle_sequence_) return false;
                epoch = catalog_epoch_; // 真正换库时会撤销旧快照。
                if (!prepared && !state_corrupt_ && !handover_corrupt_) {
                    pause_local_catalog_locked(err == "host_auth_models_failed"
                        ? u8"无法核对宿主运行模型列表，已暂停折叠"
                        : u8"无法确认本地配置，等待面板同步", true);
                }
            }
        }
        return !prepared || publish_local_catalog(std::move(catalog), std::move(readiness), std::move(sha), epoch,
                                                   reason != LocalRefreshReason::Periodic);
    } catch (...) {
        // 候选准备失败不破坏生效快照，后台下一周期可重试。
        emit_log_nothrow("", "warn", "local provider refresh failed; keeping previous directory");
        return true;
    }
}

JsonValue PluginCore::zero_config_panel_state() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::string status = "ready";
    if (shutdown_requested_) status = "stopped";
    else if (boot_ && boot_->is_non_file_mode) status = "non_file_mode";
    else if (handover_corrupt_) status = "handover_corrupt";
    else if (state_corrupt_) status = "state_corrupt";
    else if (needs_browser_fallback_) status = "pending_browser_sync";
    else if (handover_unconfirmed_) status = "handover_unconfirmed";
    else if (!active_snapshot_ || !active_snapshot_->ready) {
        if (boot_ && boot_->config_error == "missing_config_file") status = "config_missing";
        else if (boot_ && boot_->config_error == "invalid_yaml") status = "config_invalid";
        else status = "refreshing";
    }

    PluginConfig view_cfg;
    view_cfg.valid = true;
    view_cfg.rules_migrated = true;
    view_cfg.trigger_turns = state_.trigger_turns;
    view_cfg.keep_turns = state_.keep_turns;
    view_cfg.refresh_interval_seconds = state_.refresh_interval_seconds;
    view_cfg.rules = state_.rules;

    SaveResult sr;
    sr.outcome = write_failed_ ? SaveOutcome::NotWritten : SaveOutcome::Applied;
    sr.message = save_warning_;
    std::string ui_rev = current_ui_revision_locked();
    JsonValue out = management_state(view_cfg, catalog_, ui_rev, status, sr);
    out.set("ui_revision", JsonValue::make_string(ui_rev));
    out.set("expected_disk_version", JsonValue::make_string(std::to_string(expected_disk_version_)));
    out.set("catalog_epoch", JsonValue::make_uint(catalog_epoch_));
    out.set("directory_status", JsonValue::make_string(status));
    out.set("directory_message", JsonValue::make_string(directory_message_));
    out.set("needs_browser_catalog_fallback", JsonValue::make_bool(needs_browser_fallback_));
    out.set("state_file_path", JsonValue::make_string(state_file_path_));
    out.set("write_failed", JsonValue::make_bool(write_failed_));
    out.set("handover_unconfirmed", JsonValue::make_bool(handover_unconfirmed_));
    out.set("disk_conflict", JsonValue::make_bool(disk_conflict_));
    if (has_observed_disk_version_) {
        out.set("observed_disk_version", JsonValue::make_string(std::to_string(observed_disk_version_)));
    } else {
        out.set("observed_disk_version", JsonValue::make_null());
    }
    out.set("save_warning", JsonValue::make_string(save_warning_));
    out.set("auto_enroll_enabled", JsonValue::make_bool(state_.auto_enroll_enabled));
    out.set("gpt_client_compat", JsonValue::make_bool(state_.gpt_client_compat));
    JsonValue gpt_replacements = JsonValue::make_array();
    for (const auto& replacement : state_.gpt_identity_replacements) {
        JsonValue item = JsonValue::make_object();
        item.set("original", JsonValue::make_string(replacement.original));
        item.set("replacement", JsonValue::make_string(replacement.replacement));
        gpt_replacements.as_array().push_back(std::move(item));
    }
    out.set("gpt_identity_replacements", std::move(gpt_replacements));

    const bool identity_catalog_ready = catalog_ready_ && active_snapshot_ && active_snapshot_->ready &&
        !restart_required_ && lifecycle_valid_ && !shutdown_requested_;
    const bool gpt_catalog_ready = identity_catalog_ready && !disk_conflict_;
    out.set("gpt_compat_catalog_ready", JsonValue::make_bool(gpt_catalog_ready));
    if (auto* providers = out.find("providers"); providers && providers->is_array()) {
        auto& rows = providers->as_array();
        for (size_t i = 0; i < rows.size() && i < catalog_.providers.size(); ++i) {
            const auto& provider = catalog_.providers[i];
            rows[i].set("from_api_keys_codex", JsonValue::make_bool(provider.from_api_keys_codex));
            const bool selectable = gpt_catalog_ready && std::any_of(provider.credentials.begin(), provider.credentials.end(),
                [&](const ProviderCredential& credential) {
                    return manual_gpt_compat_site_matches(catalog_, provider.provider_key, credential.auth_id);
                });
            rows[i].set("gpt_compat_selectable", JsonValue::make_bool(selectable));
        }
    }
    JsonValue compat_sites = JsonValue::make_array();
    for (const auto& site : state_.gpt_compat_sites) {
        bool active = false;
        if (identity_catalog_ready) {
            const auto found = catalog_.by_key.find(site.provider_key);
            if (found != catalog_.by_key.end() && found->second < catalog_.providers.size()) {
                for (const auto& credential : catalog_.providers[found->second].credentials) {
                    if (manual_gpt_compat_site_matches(catalog_, site.provider_key, credential.auth_id)) {
                        active = true;
                        break;
                    }
                }
            }
        }
        JsonValue item = JsonValue::make_object();
        item.set("provider_key", JsonValue::make_string(public_provider_key(site.provider_key)));
        item.set("provider_name", JsonValue::make_string(site.provider_name));
        item.set("base_url", JsonValue::make_string(site.base_url));
        item.set("status", JsonValue::make_string(active ? "active" : "invalid_provider"));
        compat_sites.as_array().push_back(std::move(item));
    }
    out.set("gpt_compat_sites", std::move(compat_sites));

    JsonValue params = JsonValue::make_object();
    params.set("trigger_turns", JsonValue::make_int(state_.trigger_turns));
    params.set("keep_turns", JsonValue::make_int(state_.keep_turns));
    params.set("refresh_interval_seconds", JsonValue::make_int(state_.refresh_interval_seconds));
    out.set("params", std::move(params));

    // Augment rules with auto_enrolled & manually_disabled flags
    if (auto* rules_arr = out.find("rules"); rules_arr && rules_arr->is_array()) {
        for (size_t i = 0; i < rules_arr->as_array().size() && i < state_.rules.size(); ++i) {
            rules_arr->as_array()[i].set("auto_enrolled", JsonValue::make_bool(state_.rules[i].auto_enrolled));
            rules_arr->as_array()[i].set("manually_disabled", JsonValue::make_bool(state_.rules[i].manually_disabled));
        }
    }

    JsonValue recs = JsonValue::make_array();
    for (const auto& rec : state_.records) {
        JsonValue r = JsonValue::make_object();
        r.set("id", JsonValue::make_string(rec.id));
        r.set("provider_key", JsonValue::make_string(public_provider_key(rec.provider_key)));
        r.set("provider_name", JsonValue::make_string(rec.provider_name));
        r.set("model", JsonValue::make_string(rec.model));
        r.set("entry_path", JsonValue::make_string(rec.entry_path));
        r.set("kind", JsonValue::make_string(rec.kind));
        r.set("status_label", JsonValue::make_string(std::string(trigger_record_status_label(rec))));
        r.set("error_category", JsonValue::make_string(std::string(error_category_name(rec.error_category))));
        r.set("detail", JsonValue::make_string(std::string(safe_error_detail(rec.error_category))));
        r.set("created_at_ms", JsonValue::make_int(rec.created_at_ms));
        r.set("count", JsonValue::make_uint(rec.count));
        recs.as_array().push_back(std::move(r));
    }
    out.set("records", std::move(recs));
    return out;
}

int PluginCore::handle_zero_config_management(const std::string& method,
                                              const std::string& path,
                                              const JsonValue& req,
                                              std::string& response_envelope) {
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
    const auto error_resp = [&](int code, const char* message) {
        JsonValue body = zero_config_panel_state();
        body.set("error", JsonValue::make_string(message));
        return response(code, body);
    };

    if (method == "POST" && path == "/refresh") {
        bool available = true;
        {
            std::unique_lock<std::mutex> lk(mu_);
            if (boot_ && boot_->is_non_file_mode) {
                lk.unlock();
                return response(200, zero_config_panel_state());
            }
            const auto stopped = [&] { return shutdown_requested_ || !lifecycle_valid_ || local_worker_stopped_; };
            if (!stopped() && refresh_thread_.joinable()) {
                const auto ticket = enqueue_local_refresh_locked(LocalRefreshReason::Manual);
                refresh_cv_.wait(lk, [&] { return stopped() || local_refresh_completed_ >= ticket; });
                available = !stopped();
            } else {
                available = false;
            }
        }
        if (!available) return error_resp(503, u8"目录刷新暂不可用");
        return response(200, zero_config_panel_state());
    }

    auto parse_body = [&](JsonValue& out_json) -> bool {
        const auto* encoded = req.find("Body");
        std::string raw;
        ScopedStringZero raw_guard(raw);
        return encoded && encoded->is_string() && base64_decode(encoded->as_string(), raw) &&
               json_parse(raw, out_json) && out_json.is_object();
    };

    if (method == "POST" && path == "/catalog-sync") {
        JsonValue input;
        ScopedJsonZero input_guard(input);
        if (!parse_body(input)) return error_resp(400, u8"无效的 JSON 请求体");
        int64_t supplied_epoch = 0;
        const auto* ep = input.find("catalog_epoch");
        const auto* yaml_v = input.find("config_yaml");
        if (!ep || !ep->as_int64(supplied_epoch) || !yaml_v || !yaml_v->is_string()) {
            return error_resp(400, u8"缺少目录代次或配置内容");
        }
        uint64_t cur_epoch = 0;
        std::string expected_fp;
        bool allowed = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cur_epoch = catalog_epoch_;
            expected_fp = lifecycle_fingerprint_;
            allowed = lifecycle_valid_ && applied_local_lifecycle_ == lifecycle_sequence_ && !shutdown_requested_ &&
                boot_ && !boot_->is_non_file_mode;
        }
        if (!allowed || static_cast<uint64_t>(supplied_epoch) != cur_epoch) {
            return error_resp(409, u8"目录代次已变更或当前模式不支持");
        }
        std::string err;
        ProviderCatalog catalog;
        CatalogReadiness readiness;
        if (!decode_local_catalog(yaml_v->as_string(), expected_fp, catalog, err) ||
            !verify_local_catalog(catalog, readiness, err) ||
            !publish_local_catalog(std::move(catalog), std::move(readiness), sha256_hex(yaml_v->as_string()), cur_epoch, true, true)) {
            int code = (err == "invalid_yaml") ? 400 : 409;
            return error_resp(code, u8"配置校验未通过或目录代次已变化，已拒绝采用");
        }
        return response(200, zero_config_panel_state());
    }

    // All state-mutating routes serialize on state_op_mu_ and verify ui_revision
    JsonValue input;
    ScopedJsonZero input_guard(input);
    if (!parse_body(input)) return error_resp(400, u8"无效的 JSON 请求体");
    const auto* rev_v = input.find("ui_revision");
    if (!rev_v) rev_v = input.find("revision");
    if (!rev_v || !rev_v->is_string() || rev_v->as_string().empty()) {
        return error_resp(400, u8"缺少状态版本号，请刷新");
    }

    std::lock_guard<std::mutex> st_lk(state_op_mu_);
    std::string cur_rev;
    ProviderCatalog catalog_copy;
    bool ready = false;
    bool gpt_catalog_ready = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cur_rev = current_ui_revision_locked();
        catalog_copy = catalog_;
        ready = active_snapshot_ && active_snapshot_->ready && !restart_required_;
        gpt_catalog_ready = catalog_ready_ && ready && !disk_conflict_ && lifecycle_valid_ && !shutdown_requested_;
    }
    if (rev_v->as_string() != cur_rev) {
        return error_resp(409, "stale_ui_revision");
    }

    // Helper to stage handover & persist state (all mutations to state_ happen under mu_)
    auto commit_next = [&](PersistedState next_st, bool force_save_memory) -> int {
        const std::string p_hash = state_file_path_.empty() ? std::string() : state_path_hash(state_file_path_);
        const uint64_t next_ui = ui_revision_counter_ + 1;
        bool try_disk = !state_file_path_.empty() && (!handover_unconfirmed_ || force_save_memory);
        if (try_disk && !disk_conflict_) {
            uint64_t obs = expected_disk_version_;
            std::string werr;
            auto wr = save_state_cas(state_file_path_, expected_disk_version_, next_st, obs, werr);
            if (wr == StateWriteOutcome::Ok) {
                const bool had_pending = !p_hash.empty() && handover_pending_by_path_.count(p_hash) != 0;
                auto next_map = handover_pending_by_path_;
                if (had_pending) next_map.erase(p_hash);
                std::string herr;
                bool handover_ok = publish_handover_under_state_op(p_hash, next_ui, next_map, herr);
                if (handover_ok) handover_pending_by_path_ = std::move(next_map);
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    expected_disk_version_ = obs;
                    write_failed_ = false;
                    disk_conflict_ = false;
                    has_observed_disk_version_ = false;
                    if (!handover_ok && had_pending) {
                        handover_unconfirmed_ = true;
                        save_warning_ = u8"已落盘但换库交接映射未更新，请重新确认";
                    } else {
                        handover_unconfirmed_ = false;
                        save_warning_.clear();
                    }
                    state_ = std::move(next_st);
                    ui_revision_counter_ = next_ui;
                    rebuild_active_snapshot_locked();
                }
                return response((!handover_ok && had_pending) ? 500 : 200, zero_config_panel_state());
            }
            if (wr == StateWriteOutcome::DiskVersionConflict) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    disk_conflict_ = true;
                    observed_disk_version_ = obs;
                    has_observed_disk_version_ = true;
                    save_warning_ = u8"状态文件已被其他修改更新，请确认采用磁盘最新状态";
                }
                return error_resp(409, "disk_version_conflict");
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                write_failed_ = true;
                save_warning_ = u8"未落盘，重启丢失";
            }
        }
        if (handover_ && !p_hash.empty()) {
            HandoverPendingEntry pe;
            pe.expected_disk_version = expected_disk_version_;
            {
                std::lock_guard<std::mutex> lk(mu_);
                pe.disk_conflict = disk_conflict_;
                pe.has_observed_disk_version = has_observed_disk_version_;
                pe.observed_disk_version = observed_disk_version_;
                pe.save_warning = save_warning_;
            }
            pe.state = next_st;
            auto next_map = handover_pending_by_path_;
            next_map[p_hash] = std::move(pe);
            std::string herr;
            if (!publish_handover_under_state_op(p_hash, next_ui, next_map, herr)) {
                return error_resp(500, u8"交接映射准备失败，已保留原状态");
            }
            handover_pending_by_path_ = std::move(next_map);
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            state_ = std::move(next_st);
            ui_revision_counter_ = next_ui;
            rebuild_active_snapshot_locked();
        }
        return response(200, zero_config_panel_state());
    };

    if (method == "POST" && path == "/state/confirm-recover") {
        const auto* act = input.find("action");
        if (!act || !act->is_string()) return error_resp(400, u8"缺少恢复动作");
        if (act->as_string() == "save_memory") {
            if (disk_conflict_) return error_resp(409, "disk_version_conflict");
            PersistedState cur_copy;
            {
                std::lock_guard<std::mutex> lk(mu_);
                cur_copy = state_;
            }
            return commit_next(std::move(cur_copy), true);
        }
        if (act->as_string() == "reload_disk") {
            PersistedState disk_st;
            std::string lerr;
            if (load_state_file(state_file_path_, disk_st, lerr) != StateLoadOutcome::Ok) {
                return error_resp(409, u8"磁盘状态文件读取失败，已保留当前待存状态");
            }
            const std::string p_hash = state_file_path_.empty() ? std::string() : state_path_hash(state_file_path_);
            const uint64_t next_ui = ui_revision_counter_ + 1;
            auto next_map = handover_pending_by_path_;
            if (!p_hash.empty()) next_map.erase(p_hash);
            std::string herr;
            if (!publish_handover_under_state_op(p_hash, next_ui, next_map, herr)) {
                return error_resp(500, u8"交接映射更新失败，已保留当前待存状态");
            }
            handover_pending_by_path_ = std::move(next_map);
            const uint64_t new_disk_ver = disk_st.disk_version;
            {
                std::lock_guard<std::mutex> lk(mu_);
                expected_disk_version_ = new_disk_ver;
                state_ = std::move(disk_st);
                sync_entry_seq_floor_locked(state_);
                write_failed_ = false;
                handover_unconfirmed_ = false;
                disk_conflict_ = false;
                has_observed_disk_version_ = false;
                state_corrupt_ = false;
                save_warning_.clear();
                ui_revision_counter_ = next_ui;
                rebuild_active_snapshot_locked();
            }
            return response(200, zero_config_panel_state());
        }
        return error_resp(400, u8"不支持的恢复动作");
    }

    if (method == "PUT" && path == "/gpt-compat") {
        const auto* compat_value = input.find("gpt_client_compat");
        const auto* replacements_value = input.find("gpt_identity_replacements");
        const auto* sites_value = input.find("gpt_compat_sites");
        if (!compat_value && !replacements_value && !sites_value) return error_resp(400, u8"缺少兼容设置");
        if (compat_value && !compat_value->is_bool()) return error_resp(400, u8"兼容开关必须是布尔值");
        std::vector<GptIdentityReplacement> replacements;
        if (replacements_value) {
            if (!replacements_value->is_array()) return error_resp(400, u8"身份替换表必须是数组");
            std::unordered_set<std::string> originals;
            replacements.reserve(replacements_value->as_array().size());
            for (const auto& item : replacements_value->as_array()) {
                if (!item.is_object()) return error_resp(400, u8"身份替换表项目无效");
                const auto* original = item.find("original");
                const auto* replacement = item.find("replacement");
                if (!original || !original->is_string() || original->as_string().empty() ||
                    !replacement || !replacement->is_string() || !originals.insert(original->as_string()).second)
                    return error_resp(400, u8"原句不能为空且不能重复，替换文字必须是字符串");
                replacements.push_back({original->as_string(), replacement->as_string()});
            }
        }
        std::vector<std::string> requested_site_keys;
        if (sites_value) {
            if (!sites_value->is_array()) return error_resp(400, u8"手动站点名单必须是数组");
            std::unordered_set<std::string> seen;
            requested_site_keys.reserve(sites_value->as_array().size());
            for (const auto& item : sites_value->as_array()) {
                if (!item.is_string() || item.as_string().empty() || !seen.insert(item.as_string()).second)
                    return error_resp(400, u8"手动站点身份无效或重复");
                requested_site_keys.push_back(item.as_string());
            }
        }
        if (disk_conflict_) return error_resp(409, "disk_version_conflict");
        PersistedState next;
        {
            std::lock_guard<std::mutex> lk(mu_);
            next = state_;
        }
        if (compat_value) next.gpt_client_compat = compat_value->as_bool();
        if (replacements_value) next.gpt_identity_replacements = std::move(replacements);
        if (sites_value) {
            const auto previous_sites = next.gpt_compat_sites;
            std::vector<GptCompatSite> next_sites;
            next_sites.reserve(requested_site_keys.size());
            for (const auto& public_key : requested_site_keys) {
                const auto old = std::find_if(previous_sites.begin(), previous_sites.end(), [&](const GptCompatSite& site) {
                    return public_provider_key(site.provider_key) == public_key;
                });
                if (old != previous_sites.end()) {
                    next_sites.push_back(*old);
                    continue;
                }
                const ProviderEntry* selected = nullptr;
                for (const auto& provider : catalog_copy.providers) {
                    if (public_provider_key(provider.provider_key) == public_key) {
                        selected = &provider;
                        break;
                    }
                }
                if (!selected) return error_resp(400, u8"手动站点不在当前目录中");
                if (!gpt_catalog_ready) return error_resp(409, u8"供应商目录尚未就绪，不能新增手动站点");
                bool valid = false;
                for (const auto& credential : selected->credentials) {
                    if (manual_gpt_compat_site_matches(catalog_copy, selected->provider_key, credential.auth_id)) {
                        valid = true;
                        break;
                    }
                }
                if (!valid) return error_resp(400, u8"手动站点必须是唯一且有效的 Codex 供应商");
                next_sites.push_back({selected->provider_key, selected->provider_name, display_base_url(selected->base_url)});
            }
            next.gpt_compat_sites = std::move(next_sites);
        }
        if (state_file_path_.empty()) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                write_failed_ = true;
                save_warning_ = u8"状态文件路径不可用，兼容设置未生效";
            }
            return error_resp(502, u8"状态文件路径不可用，已保留原有效设置");
        }
        uint64_t observed = expected_disk_version_;
        std::string write_error;
        const auto write = save_state_cas(state_file_path_, expected_disk_version_, next, observed, write_error);
        if (write == StateWriteOutcome::DiskVersionConflict) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                disk_conflict_ = true;
                observed_disk_version_ = observed;
                has_observed_disk_version_ = true;
                save_warning_ = u8"状态文件已被其他修改更新，请确认采用磁盘最新状态";
            }
            return error_resp(409, "disk_version_conflict");
        }
        if (write != StateWriteOutcome::Ok) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                write_failed_ = true;
                save_warning_ = u8"兼容设置未落盘，已保留原有效设置";
            }
            return error_resp(502, u8"保存失败，已保留原有效设置");
        }
        const std::string p_hash = state_path_hash(state_file_path_);
        const uint64_t next_ui = ui_revision_counter_ + 1;
        const bool had_pending = handover_pending_by_path_.count(p_hash) != 0;
        auto next_map = handover_pending_by_path_;
        if (had_pending) next_map.erase(p_hash);
        std::string handover_error;
        const bool handover_ok = publish_handover_under_state_op(p_hash, next_ui, next_map, handover_error);
        if (handover_ok) handover_pending_by_path_ = std::move(next_map);
        const bool handover_failed_pending = !handover_ok && had_pending;
        {
            std::lock_guard<std::mutex> lk(mu_);
            expected_disk_version_ = observed;
            write_failed_ = false;
            disk_conflict_ = false;
            has_observed_disk_version_ = false;
            handover_unconfirmed_ = handover_failed_pending;
            save_warning_ = handover_failed_pending ? u8"设置已落盘但换库交接映射未更新，请重新确认" : std::string();
            state_ = std::move(next);
            ui_revision_counter_ = next_ui;
            if (!sites_value || compat_value || replacements_value) rebuild_active_snapshot_locked();
        }
        return response(handover_failed_pending ? 500 : 200, zero_config_panel_state());
    }

    if (disk_conflict_) return error_resp(409, "disk_version_conflict");

    PersistedState next;
    {
        std::lock_guard<std::mutex> lk(mu_);
        next = state_;
    }
    if (method == "PUT" && path == "/params") {
        const auto* trigger = input.find("trigger_turns");
        const auto* keep = input.find("keep_turns");
        int64_t t = 0, k = 0;
        if (!trigger || !keep || !trigger->as_int64(t) || !keep->as_int64(k) ||
            t < 2 || k < 1 || k >= t || t > (std::numeric_limits<int>::max)()) {
            return error_resp(400, u8"轮数必须为整数，触发轮数至少 2，保留轮数至少 1 且小于触发轮数");
        }
        next.trigger_turns = static_cast<int>(t);
        next.keep_turns = static_cast<int>(k);
        return commit_next(std::move(next), false);
    }

    if (method == "PUT" && path == "/settings") {
        const auto* ae = input.find("auto_enroll_enabled");
        if (!ae || !ae->is_bool()) return error_resp(400, u8"缺少自动收录开关参数");
        const bool was = next.auto_enroll_enabled;
        next.auto_enroll_enabled = ae->as_bool();
        if (!was && next.auto_enroll_enabled) {
            std::lock_guard<std::mutex> lk(mu_);
            const uint64_t seq = ++entry_seq_counter_;
            next.auto_reopen_seq = seq;
            next.entry_seq_high_water = std::max(next.entry_seq_high_water, seq);
        }
        return commit_next(std::move(next), false);
    }

    if (method == "POST" && path == "/records/clear") {
        {
            std::lock_guard<std::mutex> lk(mu_);
            const uint64_t seq = ++entry_seq_counter_;
            next.records_clear_seq = seq;
            next.entry_seq_high_water = std::max(next.entry_seq_high_water, seq);
        }
        auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        next.records_clear_wall_ns = now_ns;
        next.records.clear();
        return commit_next(std::move(next), false);
    }

    if (path == "/rules" && method == "DELETE") {
        const auto* id = input.find("id");
        if (!id || !id->is_string()) return error_resp(400, u8"缺少规则编号");
        auto found = std::find_if(next.rules.begin(), next.rules.end(),
                                  [&](const FoldRule& r) { return r.id == id->as_string(); });
        if (found == next.rules.end()) return error_resp(404, u8"规则已不存在");
        if (!found->provider_key.empty()) {
            std::lock_guard<std::mutex> lk(mu_);
            const uint64_t seq = ++entry_seq_counter_;
            next.deleted_rule_seqs[found->provider_key] = seq;
            next.entry_seq_high_water = std::max(next.entry_seq_high_water, seq);
        }
        if (found->pending_provider) {
            for (const auto& aid : found->legacy_auth_ids) {
                if (std::find(next.cancelled_legacy_auth_ids.begin(), next.cancelled_legacy_auth_ids.end(), aid) ==
                    next.cancelled_legacy_auth_ids.end()) {
                    next.cancelled_legacy_auth_ids.push_back(aid);
                }
            }
        }
        next.rules.erase(found);
        return commit_next(std::move(next), false);
    }

    if (path == "/rules" && (method == "POST" || method == "PUT")) {
        const auto* supplied = input.find("rule");
        if (!supplied || !supplied->is_object()) return error_resp(400, u8"缺少规则内容");
        JsonValue value = *supplied;
        if (method == "POST") value.set("id", JsonValue::make_string(new_rule_id()));
        FoldRule rule;
        if (!parse_fold_rule(value, rule)) return error_resp(400, u8"规则无效，空选模型或待选择供应商不能启用");
        auto prev = std::find_if(next.rules.begin(), next.rules.end(),
                                 [&](const FoldRule& r) { return r.id == rule.id; });
        if (method == "PUT" && prev == next.rules.end()) return error_resp(404, u8"规则已不存在");
        const ProviderEntry* prov = nullptr;
        for (const auto& item : catalog_copy.providers) {
            if (public_provider_key(item.provider_key) == rule.provider_key) { prov = &item; break; }
        }
        if (!prov) {
            if (prev == next.rules.end() || rule.enabled || public_provider_key(prev->provider_key) != rule.provider_key) {
                return error_resp(400, u8"请明确选择当前有效供应商");
            }
            rule.provider_key = prev->provider_key;
            rule.provider_type = prev->provider_type;
            rule.provider_name = prev->provider_name;
            rule.base_url = prev->base_url;
            rule.legacy_auth_ids = prev->legacy_auth_ids;
            rule.allowed_auth_ids = prev->allowed_auth_ids;
            rule.auto_enrolled = prev->auto_enrolled;
            rule.pending_provider = prev->pending_provider;
        } else {
            if (prov->ambiguous && rule.enabled) return error_resp(400, u8"供应商身份不明确，不能绑定");
            rule.provider_key = prov->provider_key;
            rule.provider_type = prov->provider_type;
            rule.provider_name = prov->provider_name;
            rule.base_url = prov->base_url;
            rule.pending_provider = false;
            rule.legacy_auth_ids.clear();
            // Finding #6: Preserve credential scope & auto_enrolled tag on same-provider edit/toggle!
            if (prev != next.rules.end() && prev->provider_key == rule.provider_key) {
                rule.allowed_auth_ids = prev->allowed_auth_ids;
                rule.auto_enrolled = prev->auto_enrolled;
            }
        }
        if (method == "POST") {
            if (!rule.fallback_models.empty()) return error_resp(400, u8"新增规则不能指定自动收录的兜底模型");
            rule.fallback_models.clear();
        } else if (prev != next.rules.end() && prev->provider_key == rule.provider_key) {
            std::vector<std::string> retained;
            for (const auto& fallback : prev->fallback_models) {
                const bool still_selected = std::any_of(rule.models.begin(), rule.models.end(),
                    [&](const std::string& model) {
                        return go_to_lower_utf8(go_trim_space(model)) == go_to_lower_utf8(go_trim_space(fallback));
                    });
                if (still_selected) retained.push_back(fallback);
            }
            rule.fallback_models = std::move(retained);
        } else {
            rule.fallback_models.clear();
        }
        rule.manually_disabled = !rule.enabled;
        if (rule.enabled && !ready && !handover_unconfirmed_) {
            return error_resp(409, u8"运行目录尚未就绪，请刷新供应商后重试");
        }
        if (method == "POST") next.rules.push_back(std::move(rule));
        else *prev = std::move(rule);
        return commit_next(std::move(next), false);
    }

    return error_resp(404, u8"接口不存在");
}

} // namespace xctf
