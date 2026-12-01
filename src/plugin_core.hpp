#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include "config.hpp"

namespace xctf {

constexpr uint32_t kPluginSchemaVersion = 7;
constexpr int64_t kAuthHostCacheTTLSeconds = 30;

using HostCallFn =
    std::function<bool(std::string_view method, std::string_view req_json, std::string& resp_json)>;
using ClockFn = std::function<int64_t()>;

class PluginCore {
public:
    PluginCore(HostCallFn host_call, ClockFn clock_fn);

    int handle_call(std::string_view method,
                    std::string_view request,
                    std::string& response_envelope);
    void shutdown();

private:
    struct AuthHostCacheEntry {
        std::string host;
        int64_t expires_at = 0;
    };

    int64_t now_seconds() const;
    PluginConfig snapshot_config() const;
    void emit_log(std::string_view callback_id,
                  std::string_view level,
                  std::string_view message,
                  std::string_view auth_index = "",
                  std::string_view source_format = "") const;

    bool lookup_auth_host(std::string_view auth_index,
                          std::string_view callback_id,
                          std::string& out_host);

    std::string build_register_result_json() const;
    int handle_register_or_reconfigure(std::string_view request, std::string& response_envelope);
    int handle_intercept_after(std::string_view request, std::string& response_envelope);

    HostCallFn host_call_;
    ClockFn clock_fn_;

    mutable std::mutex mu_;
    PluginConfig config_;
    uint64_t cache_gen_ = 0;
    std::unordered_map<std::string, AuthHostCacheEntry> auth_host_cache_;
};

} // namespace xctf
