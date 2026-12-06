#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>

#include "plugin_core.hpp"
#include "sha256.hpp"
#include "state_store.hpp"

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

std::shared_ptr<xctf::HostBootContext> capture_boot_context() {
    auto boot = std::make_shared<xctf::HostBootContext>();
    boot->process_id = static_cast<uint64_t>(GetCurrentProcessId());
    FILETIME creation{}, exit_time{}, kernel{}, user{};
    HANDLE process = GetCurrentProcess();
    if (!GetProcessTimes(process, &creation, &exit_time, &kernel, &user)) return nullptr;
    ULARGE_INTEGER stamp{};
    stamp.LowPart = creation.dwLowDateTime;
    stamp.HighPart = creation.dwHighDateTime;
    boot->created_at = stamp.QuadPart;
    wchar_t marker[256] = {};
    SetLastError(ERROR_SUCCESS);
    const DWORD length = GetEnvironmentVariableW(L"CPA_XINGCHI_TURN_FOLD_RUNTIME", marker, 256);
    if (length >= 256 || (length == 0 && GetLastError() != ERROR_ENVVAR_NOT_FOUND && GetLastError() != ERROR_SUCCESS)) return boot;
    for (DWORD i = 0; i < length; ++i) {
        if (marker[i] > 127) return boot;
        boot->previous_process_marker.push_back(static_cast<char>(marker[i]));
    }
    boot->save_process_marker = [pid = boot->process_id, created = boot->created_at](std::string_view state) {
        const std::string value = std::to_string(pid) + ":" + std::to_string(created) + ":" + std::string(state);
        const std::wstring wide(value.begin(), value.end());
        return SetEnvironmentVariableW(L"CPA_XINGCHI_TURN_FOLD_RUNTIME", wide.c_str()) != 0;
    };
    // 清理旧版残留实例锁（v0.4.0 零配置模式不再启用实例锁）
    SetEnvironmentVariableW(L"CPA_XINGCHI_TURN_FOLD_IDENTITY_LOCK", nullptr);

    // 采集进程工作目录、命令行与非文件模式环境变量 / .env
    auto wide_to_utf8 = [](std::wstring_view w) -> std::string {
        if (w.empty()) return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        if (n <= 0) return {};
        std::string out(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
        return out;
    };
    DWORD cwd_len = GetCurrentDirectoryW(0, nullptr);
    std::string working_dir;
    if (cwd_len > 0) {
        std::wstring cwd_w(cwd_len, L'\0');
        DWORD got = GetCurrentDirectoryW(cwd_len, cwd_w.data());
        if (got > 0 && got < cwd_len) {
            cwd_w.resize(got);
            working_dir = wide_to_utf8(cwd_w);
        }
    }
    int argc = 0;
    LPWSTR* raw_args = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> argv_utf8;
    if (raw_args) {
        const std::unique_ptr<void, decltype(&LocalFree)> args_guard(raw_args, &LocalFree);
        argv_utf8.reserve(static_cast<size_t>(argc));
        for (int i = 0; i < argc; ++i) argv_utf8.push_back(wide_to_utf8(raw_args[i]));
    }
    std::unordered_map<std::string, std::string> env_map;
    static constexpr const wchar_t* kNonFileEnvKeys[] = {
        L"HOME_JWT", L"PGSTORE_DSN", L"OBJECTSTORE_ENDPOINT", L"OBJECTSTORE_BUCKET",
        L"OBJECTSTORE_ACCESS_KEY", L"OBJECTSTORE_SECRET_KEY", L"GITSTORE_GIT_URL"
    };
    for (const wchar_t* key_w : kNonFileEnvKeys) {
        DWORD need = GetEnvironmentVariableW(key_w, nullptr, 0);
        if (need > 1) {
            std::wstring val_w(need, L'\0');
            DWORD got = GetEnvironmentVariableW(key_w, val_w.data(), need);
            if (got > 0) {
                val_w.resize(got);
                env_map[wide_to_utf8(key_w)] = wide_to_utf8(val_w);
            }
        }
    }
    std::string dotenv_text;
    xctf::ScopedStringZero dotenv_guard(dotenv_text);
    if (!working_dir.empty()) {
        std::string sha_unused, err_unused;
        xctf::read_stable_disk_file(working_dir + "\\.env", dotenv_text, sha_unused, err_unused);
    }

    auto located = xctf::locate_host_config(argv_utf8, working_dir, env_map, dotenv_text);
    boot->is_non_file_mode = located.is_non_file_mode;
    boot->non_file_mode_reason = located.non_file_mode_reason;
    boot->working_dir = located.working_dir;
    boot->config_path = located.config_path;
    boot->config_dir = located.config_dir;
    boot->config_error = located.config_error;
    if (boot->is_non_file_mode || !boot->config_error.empty() || boot->config_path.empty()) {
        return boot;
    }

    const std::string cfg_path = boot->config_path;
    boot->read_disk_config = [cfg_path](std::string& out_yaml, std::string& out_sha256, std::string& out_err) {
        return xctf::read_stable_disk_file(cfg_path, out_yaml, out_sha256, out_err);
    };

    std::string text;
    xctf::ScopedStringZero text_guard(text);
    std::string sha256;
    std::string read_err;
    if (!xctf::read_stable_disk_file(cfg_path, text, sha256, read_err)) {
        boot->config_error = read_err;
        return boot;
    }
    xctf::JsonValue config;
    xctf::ScopedJsonZero config_guard(config);
    if (!xctf::parse_yaml_to_json(text, config) || !config.is_object()) {
        boot->config_error = "invalid_yaml";
        return boot;
    }
    const auto* plugins = config.find("plugins");
    const auto* configs = plugins ? plugins->find("configs") : nullptr;
    const auto* node = configs ? configs->find("xingchi-turn-fold") : nullptr;
    if (node && node->is_object()) {
        boot->plugin_fingerprint = xctf::plugin_node_fingerprint(*node);
        boot->startup_settings_fingerprint = xctf::plugin_settings_fingerprint(*node);
    }
    boot->startup_catalog_fingerprint = xctf::non_plugin_config_fingerprint(config);
    boot->config_sha256 = sha256;
    boot->startup_config_unchanged = [cfg_path, sha256]() {
        std::string cur_text, cur_sha, cur_err;
        xctf::ScopedStringZero g(cur_text);
        return xctf::read_stable_disk_file(cfg_path, cur_text, cur_sha, cur_err) && cur_sha == sha256;
    };
    return boot;
}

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
            g_core = std::make_shared<xctf::PluginCore>(call_host_bridge, nullptr, nullptr, capture_boot_context());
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
