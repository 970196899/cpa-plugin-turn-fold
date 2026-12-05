#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "config.hpp"
#include "local_http.hpp"
#include "management.hpp"

namespace xctf {

constexpr uint32_t kPluginSchemaVersion = 7;
constexpr int64_t kAuthHostCacheTTLSeconds = 30;

using HostCallFn =
    std::function<bool(std::string_view method, std::string_view req_json, std::string& resp_json)>;
struct HostBootContext {
    uint64_t process_id = 0;
    uint64_t created_at = 0;
    uint64_t config_modified_at = 0;
    std::string config_path;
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
    int handle_request_complete(std::string_view request, std::string& response_envelope);
    int handle_management(std::string_view request, std::string& response_envelope);
    JsonValue panel_state() const;
    void run_rules_refresh(uint64_t observed_gen, RefreshConfig refresh_cfg,
                           std::shared_ptr<HttpCancelState> cancel) noexcept;
    void require_restart_locked();

    struct RouteContext {
        std::string routed_model;
        std::string requested_model;
        std::string source_format;
        uint64_t generation = 0;
    };

    HostCallFn host_call_;
    ClockFn clock_fn_;
    LocalHttpGetFn http_get_;
    std::unique_ptr<HostConfigClient> config_client_;
    std::mutex config_op_mu_;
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
