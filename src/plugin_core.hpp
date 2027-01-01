#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "config.hpp"
#include "gpt_compat.hpp"
#include "local_http.hpp"
#include "management.hpp"
#include "session_observation.hpp"
#include <shared_mutex>

namespace xctf {

constexpr uint32_t kPluginSchemaVersion = 7;
constexpr int64_t kAuthHostCacheTTLSeconds = 30;

using HostCallFn =
    std::function<bool(std::string_view method, std::string_view req_json, std::string& resp_json)>;
struct HostBootContext {
    uint64_t process_id = 0;
    uint64_t created_at = 0;
    uint64_t config_modified_at = 0;
    bool is_non_file_mode = false;
    std::string non_file_mode_reason;
    std::string working_dir;
    std::string config_dir;
    std::string config_path;
    std::string config_error;
    std::string config_sha256;
    std::string plugin_fingerprint;
    std::string startup_catalog_fingerprint;
    std::string startup_settings_fingerprint;
    std::string previous_process_marker;
    std::function<bool(std::string_view)> save_process_marker;
    std::string previous_identity_lock;
    std::function<bool(std::string_view)> save_identity_lock;
    std::function<std::string()> read_identity_lock;
    std::function<bool()> startup_config_unchanged;
    std::function<bool(std::string& out_yaml, std::string& out_sha256, std::string& out_err)> read_disk_config;
    std::function<ConfigReadOutcome(const ConfigFileStamp*, ConfigFileStamp&, std::string&, std::string&, std::string&)> read_config_file;
};

bool startup_evidence_matches(const HostBootContext& boot,
                              std::string_view expected_etag,
                              std::string_view expected_plugin_fingerprint);

using ClockFn = std::function<int64_t()>;

class PluginCore {
public:
    PluginCore(HostCallFn host_call, ClockFn clock_fn, LocalHttpGetFn http_get = nullptr,
               std::shared_ptr<HostBootContext> boot = nullptr,
               LocalHttpRequestFn http_request = nullptr);
    ~PluginCore();

    int handle_call(std::string_view method,
                    std::string_view request,
                    std::string& response_envelope);
    void shutdown();

private:
    struct AuthHostCacheEntry {
        std::string host;
        int64_t expires_at = 0;
    };

    int64_t now_seconds_nothrow() const noexcept;
    RequestConfigSnapshot snapshot_request_config() const;
    void emit_log(std::string_view callback_id,
                  std::string_view level,
                  std::string_view message,
                  std::string_view auth_index = "",
                  std::string_view source_format = "") const;
    void emit_log_nothrow(std::string_view callback_id,
                          std::string_view level,
                          std::string_view message,
                          std::string_view auth_index = "",
                          std::string_view source_format = "") const noexcept;

    void ensure_refresh_thread_started_locked();
    void refresh_loop() noexcept;
    void run_one_refresh(uint64_t observed_gen,
                         RefreshConfig refresh_cfg,
                         std::string observed_sha,
                         std::shared_ptr<HttpCancelState> cancel) noexcept;

    std::string build_register_result_json() const;
    int handle_register_or_reconfigure(std::string_view request, std::string& response_envelope);
    int handle_intercept_before(std::string_view request, std::string& response_envelope);
    int handle_intercept_after(std::string_view request, std::string& response_envelope);
    int handle_response_intercept_after(std::string_view request, std::string& response_envelope);
    int handle_intercept_stream_chunk(std::string_view request, std::string& response_envelope);
    int handle_websocket_response_event(std::string_view request, std::string& response_envelope);
    int handle_request_complete(std::string_view request, std::string& response_envelope);
    int handle_management(std::string_view request, std::string& response_envelope);
    JsonValue panel_state() const;
    void run_rules_refresh(uint64_t observed_gen, RefreshConfig refresh_cfg,
                           std::shared_ptr<HttpCancelState> cancel) noexcept;
    void require_restart_locked();
    void apply_auto_enroll_or_record(const TerminalRequestEvidence& ev,
                                     uint64_t entry_seq,
                                     uint64_t ctx_directory_epoch,
                                     int64_t completed_wall_ns,
                                     bool eligible_at_entry);
    std::string current_ui_revision_locked() const;
    void sync_entry_seq_floor_locked(const PersistedState& st);
    bool publish_handover_under_state_op(const std::string& active_path_hash,
                                         uint64_t ui_counter,
                                         const std::unordered_map<std::string, HandoverPendingEntry>& pending_map,
                                         std::string& out_err);
    void rebuild_active_snapshot_locked();
    // 换库与状态初始化由调用方持配置、状态操作锁；不在此处读取宿主配置或发 RPC。
    void init_zero_config_session(const PluginConfig& parsed, const ProviderCatalog* startup_catalog);
    enum class LocalRefreshReason { Periodic, UnknownCredential, Manual, Lifecycle };
    uint64_t enqueue_local_refresh_locked(LocalRefreshReason reason);
    bool run_local_catalog_refresh(LocalRefreshReason reason, uint64_t lifecycle_sequence) noexcept;
    bool verify_local_catalog(const ProviderCatalog& catalog, CatalogReadiness& readiness, std::string& error);
    void maybe_queue_unknown_credential_locked(const std::string& auth_id, int64_t now);
    bool publish_local_catalog(ProviderCatalog catalog, CatalogReadiness readiness, std::string sha,
                               uint64_t expected_catalog_epoch, bool force_epoch, bool browser_fallback = false);
    void pause_local_catalog_locked(std::string message, bool browser_fallback);
    JsonValue zero_config_panel_state() const;
    int handle_zero_config_management(const std::string& method,
                                      const std::string& path,
                                      const JsonValue& req,
                                      std::string& response_envelope);

    struct RouteContext {
        std::string routed_model;
        std::string requested_model;
        std::string source_format;
        uint64_t generation = 0;
        uint64_t entry_seq = 0;
        uint64_t directory_epoch = 0;
        int entry_trigger_turns = 95;
        int entry_keep_turns = 40;
        bool auto_enroll_eligible_at_entry = false;
        std::string entry_path;
        bool has_ws_upgrade_header = false;
        int after_auth_count = 0;
        std::string auth_id;
        std::string actual_model;
        std::string provider_key;
        std::string provider_type;
        std::string resolved_model;
        bool resolved_model_is_fallback = false;
        bool credential_in_scope = false;
        bool multi_auth_or_model_retry = false;
        int observed_turns = -1;
        bool has_emitted_stream_chunk = false;
        bool observed_websocket_event = false;
        GptToolAliases gpt_tool_aliases;
        bool gpt_compat_applied = false;
        std::string gpt_request_digest;
        bool gpt_stream_verified = false;
        ObservationToken observation;
        bool observing = false;
    };

    void clear_routes_locked() noexcept;
    void reset_observation_locked() noexcept;
    void observation_response(JsonValue& body, std::string& envelope) const noexcept;
    ObservationRoute observation_route_locked(const std::string& auth_id, std::string_view model) const;
    std::unique_ptr<SessionObservationStore> observation_;
    // 正文解析不持业务锁。仅重置摘要随机数时独占，读取者在回到业务锁前释放。
    mutable std::shared_mutex observation_identity_mu_;
    bool accept_observations_ = false;
    uint64_t observation_catalog_lifecycle_ = 0;

    HostCallFn host_call_;
    ClockFn clock_fn_;
    LocalHttpGetFn http_get_;
    std::unique_ptr<HostConfigClient> config_client_;
    std::mutex config_op_mu_;
    std::mutex state_op_mu_;
    PersistedState state_;
    std::string state_file_path_;
    std::string state_lineage_;
    uint64_t ui_revision_counter_ = 1;
    uint64_t expected_disk_version_ = 0;
    uint64_t observed_disk_version_ = 0;
    bool has_observed_disk_version_ = false;
    uint64_t catalog_epoch_ = 1;
    std::unordered_set<std::string> ready_auth_ids_, pending_auth_ids_;
    PluginConfig local_config_; // 不持有管理口令。
    LocalRefreshReason pending_local_reason_ = LocalRefreshReason::Periodic;
    uint64_t local_refresh_requested_ = 0, local_refresh_completed_ = 0;
    uint64_t applied_local_lifecycle_ = 0;
    bool local_worker_stopped_ = false;
    struct LocalRetry { int attempts; int64_t due; };
    std::unordered_map<std::string, LocalRetry> local_retries_;
    std::optional<int64_t> next_unknown_refresh_;
    struct LocalDiskCache {
        ConfigFileStamp stamp;
        ProviderCatalog catalog;
        std::string plugin_fingerprint, sha;
    };
    std::optional<LocalDiskCache> local_disk_cache_; // 仅后台刷新线程访问。
    uint64_t entry_seq_counter_ = 0;
    bool state_loaded_ = false;
    bool state_corrupt_ = false;
    bool write_failed_ = false;
    bool handover_unconfirmed_ = false;
    bool handover_corrupt_ = false;
    bool disk_conflict_ = false;
    bool needs_browser_fallback_ = false;
    bool catalog_ready_ = false;
    bool zero_config_mode_ = false;
    std::string directory_message_;
    std::string save_warning_;
    std::string verified_catalog_sha256_;
    std::unique_ptr<HandoverManager> handover_;
    std::unordered_map<std::string, HandoverPendingEntry> handover_pending_by_path_;
    std::string verified_catalog_;
    std::string applied_commit_id_;
    ProviderCatalog catalog_;
    std::string config_revision_;
    std::shared_ptr<HostBootContext> boot_;
    std::shared_ptr<const RuntimeMatchSnapshot> active_snapshot_;
    std::unordered_map<std::string, RouteContext> route_contexts_;
    PluginConfig rules_config_; // 不持有 management_key，口令仅在 refresh_config_ 中。
    std::string lifecycle_fingerprint_;
    bool registered_ = false;
    bool lifecycle_valid_ = true;
    bool rules_mode_ = false;
    bool restart_required_ = false;
    bool boot_verified_ = false;
    bool process_marker_ok_ = false;

    mutable std::mutex mu_;
    std::condition_variable refresh_cv_;
    RequestConfigSnapshot req_config_;
    RefreshConfig refresh_config_;
    uint64_t cache_gen_ = 0;
    uint64_t lifecycle_sequence_ = 0;
    std::unordered_map<std::string, AuthHostCacheEntry> auth_host_cache_;

    // Background auto-detect refresh state (all guarded by mu_)
    std::unordered_set<std::string> auto_auth_ids_;
    std::string last_config_sha256_;
    bool auto_refresh_dirty_ = false;
    bool has_succeeded_once_ = false;
    int startup_fail_count_ = 0;
    int64_t next_refresh_at_ = 0;
    bool shutdown_requested_ = false;
    std::shared_ptr<HttpCancelState> active_cancel_;
    std::thread refresh_thread_;
};

} // namespace xctf
