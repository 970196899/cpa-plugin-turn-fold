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
    // 错实例锁在同一宿主进程中跨 DLL 保留，仅含带进程身份的连接摘要。
    const auto current_prefix = std::to_string(boot->process_id) + ":" + std::to_string(boot->created_at) + ":";
    boot->read_identity_lock = [current_prefix]() -> std::string {
        wchar_t identity_lock[256] = {};
        SetLastError(ERROR_SUCCESS);
        const DWORD lock_size = GetEnvironmentVariableW(L"CPA_XINGCHI_TURN_FOLD_IDENTITY_LOCK", identity_lock, 256);
        if (lock_size >= 256 || (!lock_size && GetLastError() != ERROR_ENVVAR_NOT_FOUND && GetLastError() != ERROR_SUCCESS)) return "invalid";
        std::string recorded;
        for (DWORD i = 0; i < lock_size; ++i) {
            if (identity_lock[i] > 127) return "invalid";
            recorded.push_back(static_cast<char>(identity_lock[i]));
        }
        if (recorded.compare(0, current_prefix.size(), current_prefix) == 0) return recorded.substr(current_prefix.size());
        return {};
    };
    boot->previous_identity_lock = boot->read_identity_lock();
    boot->save_identity_lock = [current_prefix](std::string_view digest) {
        const auto raw = current_prefix + std::string(digest);
        const std::wstring wide(raw.begin(), raw.end());
        return SetEnvironmentVariableW(L"CPA_XINGCHI_TURN_FOLD_IDENTITY_LOCK", digest.empty() ? nullptr : wide.c_str()) != 0;
    };
    // 只认明确的本地启动文件，不从当前工作目录猜测真实配置。
    int argc = 0;
    LPWSTR* raw_args = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!raw_args) return boot;
    const std::unique_ptr<void, decltype(&LocalFree)> args_guard(raw_args, &LocalFree);
    std::wstring config_path;
    int paths = 0;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(raw_args[i]);
        if (arg == L"-config" || arg == L"--config") {
            if (i + 1 >= argc) return boot;
            config_path = raw_args[++i];
            ++paths;
        } else if (arg.substr(0, 8) == L"-config=") {
            config_path = arg.substr(8);
            ++paths;
        } else if (arg.substr(0, 9) == L"--config=") {
            config_path = arg.substr(9);
            ++paths;
        }
    }
    if (paths != 1 || config_path.size() < 3 || config_path[1] != L':' ||
        (config_path[2] != L'\\' && config_path[2] != L'/')) return boot;
    HANDLE file = CreateFileW(config_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return boot;
    const std::unique_ptr<void, decltype(&CloseHandle)> file_guard(file, &CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return boot;
    stamp.LowPart = info.ftLastWriteTime.dwLowDateTime;
    stamp.HighPart = info.ftLastWriteTime.dwHighDateTime;
    boot->config_modified_at = stamp.QuadPart;
    if (boot->config_modified_at > boot->created_at) return boot;
    std::string text;
    xctf::ScopedStringZero text_guard(text);
    std::string buffer(8192, '\0');
    xctf::ScopedStringZero buffer_guard(buffer);
    DWORD count = 0;
    for (;;) {
        if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr)) return boot;
        if (!count) break;
        text.append(buffer.data(), count);
        SecureZeroMemory(buffer.data(), buffer.size());
    }
    xctf::JsonValue config;
    xctf::ScopedJsonZero config_guard(config);
    if (!xctf::parse_yaml_to_json(text, config)) return boot;
    const auto* plugins = config.find("plugins");
    const auto* configs = plugins ? plugins->find("configs") : nullptr;
    const auto* node = configs ? configs->find("xingchi-turn-fold") : nullptr;
    if (!node || !node->is_object()) return boot;
    boot->plugin_fingerprint = xctf::plugin_node_fingerprint(*node);
    boot->startup_catalog_fingerprint = xctf::non_plugin_config_fingerprint(config);
    boot->startup_settings_fingerprint = xctf::plugin_settings_fingerprint(*node);
    boot->config_sha256 = xctf::sha256_hex(text);
    boot->startup_config_unchanged = [config_path, info] {
        HANDLE current = CreateFileW(config_path.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (current == INVALID_HANDLE_VALUE) return false;
        const std::unique_ptr<void, decltype(&CloseHandle)> current_guard(current, &CloseHandle);
        BY_HANDLE_FILE_INFORMATION observed{};
        return GetFileInformationByHandle(current, &observed) &&
            observed.dwVolumeSerialNumber == info.dwVolumeSerialNumber &&
            observed.nFileIndexHigh == info.nFileIndexHigh && observed.nFileIndexLow == info.nFileIndexLow &&
            CompareFileTime(&observed.ftCreationTime, &info.ftCreationTime) == 0 &&
            CompareFileTime(&observed.ftLastWriteTime, &info.ftLastWriteTime) == 0 &&
            observed.nFileSizeHigh == info.nFileSizeHigh && observed.nFileSizeLow == info.nFileSizeLow;
    };
    const int size = WideCharToMultiByte(CP_UTF8, 0, config_path.data(), static_cast<int>(config_path.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) return boot;
    boot->config_path.resize(static_cast<size_t>(size));
    WideCharToMultiByte(CP_UTF8, 0, config_path.data(), static_cast<int>(config_path.size()), boot->config_path.data(), size, nullptr, nullptr);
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
