#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "plugin_core.hpp"

extern "C" {

struct cliproxy_buffer {
    void* ptr;
    size_t len;
};

typedef int (*cliproxy_host_call_fn)(void*, const char*, const uint8_t*, size_t, cliproxy_buffer*);
typedef void (*cliproxy_host_free_fn)(void*, size_t);

struct cliproxy_host_api {
    uint32_t abi_version;
    void* host_ctx;
    cliproxy_host_call_fn call;
    cliproxy_host_free_fn free_buffer;
};

typedef int (*cliproxy_plugin_call_fn)(const char*, const uint8_t*, size_t, cliproxy_buffer*);
typedef void (*cliproxy_plugin_free_fn)(void*, size_t);
typedef void (*cliproxy_plugin_shutdown_fn)(void);

struct cliproxy_plugin_api {
    uint32_t abi_version;
    cliproxy_plugin_call_fn call;
    cliproxy_plugin_free_fn free_buffer;
    cliproxy_plugin_shutdown_fn shutdown;
};

} // extern "C"

namespace {

constexpr uint32_t kABIVersion = 1;

std::mutex g_state_mu;
cliproxy_host_api g_host_api{};
bool g_has_host_api = false;
std::shared_ptr<xctf::PluginCore> g_core;

class HostBufferGuard {
public:
    HostBufferGuard(cliproxy_host_free_fn free_fn, cliproxy_buffer* buf)
        : free_fn_(free_fn), buf_(buf) {}
    ~HostBufferGuard() {
        if (free_fn_ && buf_ && buf_->ptr) {
            free_fn_(buf_->ptr, buf_->len);
            buf_->ptr = nullptr;
            buf_->len = 0;
        }
    }
    HostBufferGuard(const HostBufferGuard&) = delete;
    HostBufferGuard& operator=(const HostBufferGuard&) = delete;

private:
    cliproxy_host_free_fn free_fn_;
    cliproxy_buffer* buf_;
};

bool write_plugin_response(cliproxy_buffer* response, std::string_view data) {
    if (!response) {
        return true;
    }
    response->ptr = nullptr;
    response->len = 0;
    if (data.empty()) {
        return true;
    }
    void* buf = std::malloc(data.size());
    if (!buf) {
        return false;
    }
    std::memcpy(buf, data.data(), data.size());
    response->ptr = buf;
    response->len = data.size();
    return true;
}

bool call_host_bridge(std::string_view method, std::string_view req_json, std::string& resp_json) {
    resp_json.clear();
    cliproxy_host_api local_host{};
    {
        std::lock_guard<std::mutex> lk(g_state_mu);
        if (!g_has_host_api || !g_host_api.call) {
            return false;
        }
        local_host = g_host_api;
    }

    std::string method_z(method);
    cliproxy_buffer raw_resp{nullptr, 0};
    HostBufferGuard guard(local_host.free_buffer, &raw_resp);

    int rc = local_host.call(local_host.host_ctx,
                             method_z.c_str(),
                             req_json.empty() ? nullptr
                                              : reinterpret_cast<const uint8_t*>(req_json.data()),
                             req_json.size(),
                             &raw_resp);
    if (rc != 0) {
        return false;
    }
    if (raw_resp.ptr && raw_resp.len > 0) {
        resp_json.assign(static_cast<const char*>(raw_resp.ptr), raw_resp.len);
    }
    return true;
}

int plugin_call_impl(const char* method,
                     const uint8_t* request,
                     size_t request_len,
                     cliproxy_buffer* response) {
    if (response) {
        response->ptr = nullptr;
        response->len = 0;
    }
    try {
        if (!method) {
            write_plugin_response(
                response, R"({"ok":false,"error":{"code":"invalid_method","message":"method is required"}})");
            return 1;
        }
        if (!request && request_len > 0) {
            write_plugin_response(
                response,
                R"({"ok":false,"error":{"code":"invalid_request","message":"null request with non-zero length"}})");
            return 1;
        }

        std::shared_ptr<xctf::PluginCore> core;
        {
            std::lock_guard<std::mutex> lk(g_state_mu);
            core = g_core;
        }
        if (!core) {
            write_plugin_response(
                response, R"({"ok":false,"error":{"code":"not_initialized","message":"plugin not initialized"}})");
            return 1;
        }

        std::string_view req_view(request ? reinterpret_cast<const char*>(request) : "", request_len);
        std::string out;
        int rc = core->handle_call(method, req_view, out);
        if (!write_plugin_response(response, out)) {
            return 1;
        }
        return rc;
    } catch (...) {
        write_plugin_response(
            response, R"({"ok":false,"error":{"code":"internal_error","message":"unhandled exception"}})");
        return 1;
    }
}

void plugin_free_impl(void* ptr, size_t) {
    if (ptr) {
        std::free(ptr);
    }
}

void plugin_shutdown_impl(void) {
    try {
        std::shared_ptr<xctf::PluginCore> core;
        {
            std::lock_guard<std::mutex> lk(g_state_mu);
            core = g_core;
        }
        if (core) {
            core->shutdown();
        }
    } catch (...) {
        // Never propagate exceptions across C ABI boundary
    }
}

} // namespace

extern "C" __declspec(dllexport) int cliproxy_plugin_init(const cliproxy_host_api* host,
                                                          cliproxy_plugin_api* plugin) {
    try {
        if (!plugin) {
            return 1;
        }
        {
            std::lock_guard<std::mutex> lk(g_state_mu);
            if (host) {
                g_host_api = *host;
                g_has_host_api = true;
            } else {
                g_host_api = cliproxy_host_api{};
                g_has_host_api = false;
            }
            g_core = std::make_shared<xctf::PluginCore>(call_host_bridge, nullptr);
        }
        plugin->abi_version = kABIVersion;
        plugin->call = plugin_call_impl;
        plugin->free_buffer = plugin_free_impl;
        plugin->shutdown = plugin_shutdown_impl;
        return 0;
    } catch (...) {
        return 1;
    }
}
