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

#include "config.hpp"
#include "local_http.hpp"

namespace xctf {

constexpr uint32_t kPluginSchemaVersion = 7;
constexpr int64_t kAuthHostCacheTTLSeconds = 30;

using HostCallFn =
    std::function<bool(std::string_view method, std::string_view req_json, std::string& resp_json)>;
using ClockFn = std::function<int64_t()>;

class PluginCore {
public:
    PluginCore(HostCallFn host_call, ClockFn clock_fn, LocalHttpGetFn http_get = nullptr);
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
    int handle_intercept_after(std::string_view request, std::string& response_envelope);

    HostCallFn host_call_;
    ClockFn clock_fn_;
    LocalHttpGetFn http_get_;

    mutable std::mutex mu_;
    std::condition_variable refresh_cv_;
    RequestConfigSnapshot req_config_;
    RefreshConfig refresh_config_;
    uint64_t cache_gen_ = 0;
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
