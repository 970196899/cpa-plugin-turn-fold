#include "state_store.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_set>

#define NOMINMAX
#include <windows.h>
#include <objbase.h>

#include "json.hpp"
#include "management.hpp"
#include "sha256.hpp"

namespace xctf {
namespace {

constexpr DWORD kStateLockTimeoutMs = 5000;
std::atomic<uint64_t> g_tmp_seq{0};

std::string_view trim_ascii(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string wide_to_utf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

bool is_abs_win_path(std::string_view p) {
    if (p.size() >= 3 && ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) &&
        p[1] == ':' && (p[2] == '\\' || p[2] == '/')) return true;
    if (p.size() >= 2 && (p[0] == '\\' || p[0] == '/') && (p[1] == '\\' || p[1] == '/')) return true;
    return false;
}

std::string normalize_win_path_against(std::string_view raw, std::string_view base_dir) {
    std::string combined;
    if (is_abs_win_path(raw)) {
        combined.assign(raw);
    } else if (!base_dir.empty()) {
        combined.assign(base_dir);
        if (!combined.empty() && combined.back() != '\\' && combined.back() != '/') combined.push_back('\\');
        combined.append(raw);
    } else {
        combined.assign(raw);
    }
    std::wstring w = utf8_to_wide(combined);
    if (w.empty()) return combined;
    DWORD needed = GetFullPathNameW(w.c_str(), 0, nullptr, nullptr);
    if (needed == 0) return combined;
    std::wstring resolved(needed, L'\0');
    DWORD got = GetFullPathNameW(w.c_str(), needed, resolved.data(), nullptr);
    if (got == 0 || got >= needed) return combined;
    resolved.resize(got);
    while (resolved.size() > 3 && (resolved.back() == L'\\' || resolved.back() == L'/')) resolved.pop_back();
    return wide_to_utf8(resolved);
}

std::string parent_dir_of(std::string_view path) {
    size_t pos = path.find_last_of("\\/");
    if (pos == std::string_view::npos) return {};
    if (pos == 2 && path.size() >= 3 && path[1] == ':') return std::string(path.substr(0, 3));
    return std::string(path.substr(0, pos));
}

bool has_shadow_segment(std::string_view path) {
    std::string lower = to_lower_ascii(path);
    size_t i = 0;
    while (i < lower.size()) {
        size_t j = lower.find_first_of("\\/", i);
        std::string_view seg = (j == std::string::npos) ? std::string_view(lower).substr(i)
                                                        : std::string_view(lower).substr(i, j - i);
        if (seg == ".shadow") return true;
        if (j == std::string::npos) break;
        i = j + 1;
    }
    return false;
}

bool is_non_file_env_key(std::string_view key_lower, std::string& reason_out) {
    if (key_lower == "home_jwt") { reason_out = "home"; return true; }
    if (key_lower == "pgstore_dsn") { reason_out = "postgres"; return true; }
    if (key_lower == "objectstore_endpoint" || key_lower == "objectstore_bucket" ||
        key_lower == "objectstore_access_key" || key_lower == "objectstore_secret_key") {
        reason_out = "objectstore";
        return true;
    }
    if (key_lower == "gitstore_git_url") { reason_out = "gitstore"; return true; }
    return false;
}

bool parse_dotenv_non_file_mode(std::string_view dotenv_text, std::string& reason_out) {
    size_t pos = 0;
    while (pos < dotenv_text.size()) {
        size_t nl = dotenv_text.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos)
                                    ? dotenv_text.substr(pos)
                                    : dotenv_text.substr(pos, nl - pos);
        line = trim_ascii(line);
        if (!line.empty() && line.front() != '#') {
            if (line.rfind("export ", 0) == 0) line = trim_ascii(line.substr(7));
            size_t eq = line.find('=');
            if (eq != std::string_view::npos) {
                std::string key = to_lower_ascii(trim_ascii(line.substr(0, eq)));
                std::string_view val = trim_ascii(line.substr(eq + 1));
                if (val.size() >= 2 && ((val.front() == '"' && val.back() == '"') ||
                                        (val.front() == '\'' && val.back() == '\''))) {
                    val = trim_ascii(val.substr(1, val.size() - 2));
                }
                if (!val.empty() && is_non_file_env_key(key, reason_out)) return true;
            }
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return false;
}

bool ensure_directory_recursive(const std::wstring& dir) {
    if (dir.empty()) return false;
    DWORD attr = GetFileAttributesW(dir.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES) return (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos && pos > 2) {
        if (!ensure_directory_recursive(dir.substr(0, pos))) return false;
    }
    if (CreateDirectoryW(dir.c_str(), nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

bool parse_u64_field(const JsonValue* v, uint64_t& out) {
    if (!v) return false;
    if (v->is_number()) {
        const auto s = trim_ascii(v->as_number_raw());
        uint64_t val = 0;
        auto r = std::from_chars(s.data(), s.data() + s.size(), val);
        if (r.ec == std::errc() && r.ptr == s.data() + s.size()) { out = val; return true; }
    } else if (v->is_string()) {
        const auto s = trim_ascii(v->as_string());
        uint64_t val = 0;
        auto r = std::from_chars(s.data(), s.data() + s.size(), val);
        if (r.ec == std::errc() && r.ptr == s.data() + s.size()) { out = val; return true; }
    }
    return false;
}

bool parse_i64_field(const JsonValue* v, int64_t& out) {
    if (!v) return false;
    if (v->is_number()) return v->as_int64(out);
    if (v->is_string()) {
        const auto s = trim_ascii(v->as_string());
        int64_t val = 0;
        auto r = std::from_chars(s.data(), s.data() + s.size(), val);
        if (r.ec == std::errc() && r.ptr == s.data() + s.size()) { out = val; return true; }
    }
    return false;
}

bool read_string_array(const JsonValue& obj, std::string_view key, std::vector<std::string>& out) {
    const auto* arr = obj.find(key);
    if (!arr) return true;
    if (!arr->is_array()) return false;
    out.clear();
    for (const auto& item : arr->as_array()) {
        if (!item.is_string()) return false;
        out.push_back(item.as_string());
    }
    return true;
}

JsonValue make_string_array(const std::vector<std::string>& items) {
    JsonValue arr = JsonValue::make_array();
    for (const auto& s : items) arr.as_array().push_back(JsonValue::make_string(s));
    return arr;
}

JsonValue fold_rule_to_json(const FoldRule& r) {
    JsonValue obj = JsonValue::make_object();
    obj.set("id", JsonValue::make_string(r.id));
    obj.set("provider_key", JsonValue::make_string(r.provider_key));
    obj.set("provider_type", JsonValue::make_string(r.provider_type));
    obj.set("provider_name", JsonValue::make_string(r.provider_name));
    obj.set("base_url", JsonValue::make_string(r.base_url));
    obj.set("models", make_string_array(r.models));
    obj.set("enabled", JsonValue::make_bool(r.enabled));
    obj.set("pending_provider", JsonValue::make_bool(r.pending_provider));
    obj.set("auto_enrolled", JsonValue::make_bool(r.auto_enrolled));
    obj.set("manually_disabled", JsonValue::make_bool(r.manually_disabled));
    obj.set("legacy_auth_ids", make_string_array(r.legacy_auth_ids));
    obj.set("allowed_auth_ids", make_string_array(r.allowed_auth_ids));
    obj.set("fallback_models", make_string_array(r.fallback_models));
    return obj;
}

JsonValue trigger_record_to_json(const TriggerRecord& rec) {
    JsonValue obj = JsonValue::make_object();
    obj.set("id", JsonValue::make_string(rec.id));
    obj.set("stable_key", JsonValue::make_string(rec.stable_key));
    obj.set("provider_key", JsonValue::make_string(rec.provider_key));
    obj.set("provider_name", JsonValue::make_string(rec.provider_name));
    obj.set("auth_id", JsonValue::make_string(rec.auth_id));
    obj.set("model", JsonValue::make_string(rec.model));
    obj.set("entry_path", JsonValue::make_string(rec.entry_path));
    obj.set("kind", JsonValue::make_string(rec.kind));
    obj.set("status_label", JsonValue::make_string(std::string(trigger_record_status_label(rec))));
    obj.set("error_category", JsonValue::make_string(std::string(error_category_name(rec.error_category))));
    obj.set("detail", JsonValue::make_string(std::string(safe_error_detail(rec.error_category))));
    obj.set("created_at_ms", JsonValue::make_int(rec.created_at_ms));
    obj.set("count", JsonValue::make_uint(rec.count));
    obj.set("entry_seq", JsonValue::make_uint(rec.entry_seq));
    obj.set("completed_seq", JsonValue::make_uint(rec.completed_seq));
    return obj;
}

bool parse_trigger_record(const JsonValue& v, TriggerRecord& out) {
    if (!v.is_object()) return false;
    auto get_s = [&](std::string_view k, std::string& dst) {
        const auto* f = v.find(k);
        if (!f) return true;
        if (!f->is_string()) return false;
        dst = f->as_string();
        return true;
    };
    TriggerRecord rec;
    if (!get_s("id", rec.id) || !get_s("stable_key", rec.stable_key) ||
        !get_s("provider_key", rec.provider_key) || !get_s("provider_name", rec.provider_name) ||
        !get_s("auth_id", rec.auth_id) || !get_s("model", rec.model) ||
        !get_s("entry_path", rec.entry_path) || !get_s("kind", rec.kind) ||
        !get_s("status_label", rec.status_label) || !get_s("detail", rec.detail)) return false;
    if (v.find("created_at_ms") && !parse_i64_field(v.find("created_at_ms"), rec.created_at_ms)) return false;
    if (v.find("count") && !parse_u64_field(v.find("count"), rec.count)) return false;
    if (v.find("entry_seq") && !parse_u64_field(v.find("entry_seq"), rec.entry_seq)) return false;
    if (v.find("completed_seq") && !parse_u64_field(v.find("completed_seq"), rec.completed_seq)) return false;
    if (const auto* category = v.find("error_category")) {
        rec.error_category = category->is_string() ? parse_error_category(category->as_string()) : UpstreamErrorCategory::Unknown;
    } else {
        rec.error_category = classify_upstream_error(rec.detail);
        const auto legacy_key = rec.provider_key + "|" + rec.model + "|" + rec.entry_path + "|" + rec.kind;
        if (rec.stable_key == legacy_key) rec.stable_key += "|" + std::string(error_category_name(rec.error_category));
    }
    rec.detail = safe_error_detail(rec.error_category);
    rec.status_label = trigger_record_status_label(rec);
    out = std::move(rec);
    return true;
}

std::shared_ptr<std::mutex> get_local_path_mutex(const std::string& path_hash) {
    static std::mutex table_mu;
    static std::unordered_map<std::string, std::shared_ptr<std::mutex>> table;
    std::lock_guard<std::mutex> lk(table_mu);
    auto& ptr = table[path_hash];
    if (!ptr) ptr = std::make_shared<std::mutex>();
    return ptr;
}

void sweep_dead_tmp_files(const std::wstring& dir_w) {
    if (dir_w.empty()) return;
    std::wstring pattern = dir_w + L"\\state.json.tmp.*";
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring name(fd.cFileName);
        const std::wstring prefix = L"state.json.tmp.";
        if (name.rfind(prefix, 0) != 0) continue;
        size_t dot = name.find(L'.', prefix.size());
        if (dot == std::wstring::npos) continue;
        std::wstring pid_w = name.substr(prefix.size(), dot - prefix.size());
        DWORD pid = 0;
        try { pid = static_cast<DWORD>(std::stoul(pid_w)); } catch (...) { continue; }
        if (pid == 0 || pid == GetCurrentProcessId()) continue;
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        bool alive = false;
        if (proc) {
            DWORD code = 0;
            if (GetExitCodeProcess(proc, &code) && code == STILL_ACTIVE) alive = true;
            CloseHandle(proc);
        } else if (GetLastError() == ERROR_ACCESS_DENIED) {
            alive = true;
        }
        if (!alive) {
            std::wstring full = dir_w + L"\\" + name;
            DeleteFileW(full.c_str());
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

class ScopedStatePathLock {
public:
    ScopedStatePathLock() = default;
    ~ScopedStatePathLock() { unlock(); }
    ScopedStatePathLock(const ScopedStatePathLock&) = delete;
    ScopedStatePathLock& operator=(const ScopedStatePathLock&) = delete;

    bool lock(const std::string& hash, bool& out_abandoned) {
        out_abandoned = false;
        local_mu_ = get_local_path_mutex(hash);
        local_lk_ = std::unique_lock<std::mutex>(*local_mu_);
        std::wstring name = L"Local\\xctf-state-" + utf8_to_wide(hash.substr(0, 32));
        hmutex_ = CreateMutexW(nullptr, FALSE, name.c_str());
        if (!hmutex_) {
            local_lk_.unlock();
            return false;
        }
        DWORD wait = WaitForSingleObject(hmutex_, kStateLockTimeoutMs);
        if (wait == WAIT_OBJECT_0) {
            held_ = true;
            return true;
        }
        if (wait == WAIT_ABANDONED) {
            held_ = true;
            out_abandoned = true;
            return true;
        }
        CloseHandle(hmutex_);
        hmutex_ = nullptr;
        local_lk_.unlock();
        return false;
    }

    void unlock() {
        if (hmutex_) {
            if (held_) ReleaseMutex(hmutex_);
            CloseHandle(hmutex_);
            hmutex_ = nullptr;
            held_ = false;
        }
        if (local_lk_.owns_lock()) local_lk_.unlock();
    }

private:
    std::shared_ptr<std::mutex> local_mu_;
    std::unique_lock<std::mutex> local_lk_;
    HANDLE hmutex_ = nullptr;
    bool held_ = false;
};

StateLoadOutcome load_state_file_unlocked(std::string_view path, PersistedState& out_state, std::string& out_err) {
    out_err.clear();
    std::wstring wpath = utf8_to_wide(path);
    if (wpath.empty()) {
        out_err = "empty_state_path";
        return StateLoadOutcome::ReadError;
    }
    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return StateLoadOutcome::NotFound;
        out_err = "state_open_failed:" + std::to_string(e);
        return StateLoadOutcome::ReadError;
    }
    const std::unique_ptr<void, decltype(&CloseHandle)> guard(h, &CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        out_err = "state_is_directory";
        return StateLoadOutcome::ReadError;
    }
    std::string raw;
    char buf[8192];
    DWORD got = 0;
    for (;;) {
        if (!ReadFile(h, buf, sizeof(buf), &got, nullptr)) {
            out_err = "state_read_failed:" + std::to_string(GetLastError());
            return StateLoadOutcome::ReadError;
        }
        if (got == 0) break;
        raw.append(buf, got);
    }
    bool unsupported = false;
    PersistedState parsed;
    if (!deserialize_persisted_state(raw, parsed, unsupported)) {
        out_err = unsupported ? "state_version_unsupported" : "state_json_corrupt";
        return StateLoadOutcome::CorruptOrUnsupportedVersion;
    }
    out_state = std::move(parsed);
    return StateLoadOutcome::Ok;
}

} // namespace

ConfigLocateResult locate_host_config(
    const std::vector<std::string>& argv,
    std::string_view working_dir,
    const std::unordered_map<std::string, std::string>& env_vars,
    std::string_view dotenv_text) {
    ConfigLocateResult res;
    res.working_dir = normalize_win_path_against(working_dir, {});

    // 1. Check CLI flags (strict Go flag semantics: stop at "--", last -config wins)
    std::string raw_config_arg;
    bool has_config_flag = false;
    for (size_t i = 1; i < argv.size(); ++i) {
        std::string_view arg = argv[i];
        if (arg == "--") break;
        if (arg == "-home-jwt" || arg == "--home-jwt") {
            res.is_non_file_mode = true;
            res.non_file_mode_reason = "home";
            if (i + 1 < argv.size()) ++i;
            continue;
        }
        if (arg.rfind("-home-jwt=", 0) == 0 || arg.rfind("--home-jwt=", 0) == 0) {
            std::string_view val = arg.substr(arg.find('=') + 1);
            if (!trim_ascii(val).empty()) {
                res.is_non_file_mode = true;
                res.non_file_mode_reason = "home";
            }
            continue;
        }
        if (arg == "-config" || arg == "--config") {
            if (i + 1 >= argv.size()) {
                res.config_error = "invalid_config_flag";
                return res;
            }
            raw_config_arg = argv[++i];
            has_config_flag = true;
            continue;
        }
        if (arg.rfind("-config=", 0) == 0) {
            raw_config_arg = std::string(arg.substr(8));
            has_config_flag = true;
            continue;
        }
        if (arg.rfind("--config=", 0) == 0) {
            raw_config_arg = std::string(arg.substr(9));
            has_config_flag = true;
            continue;
        }
    }

    // 2. Check environment variables and .env for non-file modes
    if (!res.is_non_file_mode) {
        for (const auto& kv : env_vars) {
            if (trim_ascii(kv.second).empty()) continue;
            std::string reason;
            if (is_non_file_env_key(to_lower_ascii(kv.first), reason)) {
                res.is_non_file_mode = true;
                res.non_file_mode_reason = reason;
                break;
            }
        }
    }
    if (!res.is_non_file_mode && !dotenv_text.empty()) {
        std::string reason;
        if (parse_dotenv_non_file_mode(dotenv_text, reason)) {
            res.is_non_file_mode = true;
            res.non_file_mode_reason = reason;
        }
    }
    if (res.is_non_file_mode) return res;

    // 3. Resolve file path: -config (if non-empty) else <working_dir>\config.yaml
    std::string trimmed_cfg = std::string(trim_ascii(raw_config_arg));
    if (has_config_flag && !trimmed_cfg.empty()) {
        res.config_path = normalize_win_path_against(trimmed_cfg, res.working_dir);
    } else if (!res.working_dir.empty()) {
        res.config_path = normalize_win_path_against("config.yaml", res.working_dir);
    } else {
        res.config_error = "missing_working_dir";
        return res;
    }
    res.config_dir = parent_dir_of(res.config_path);
    return res;
}

bool resolve_state_file_path(std::string_view data_dir,
                             std::string_view config_dir,
                             std::string& out_path,
                             std::string& out_err) {
    out_path.clear();
    out_err.clear();
    std::string trimmed_data = std::string(trim_ascii(data_dir));
    std::string trimmed_cfg = std::string(trim_ascii(config_dir));

    std::string base;
    if (!trimmed_data.empty()) {
        if (is_abs_win_path(trimmed_data)) {
            base = normalize_win_path_against(trimmed_data, {});
        } else {
            if (trimmed_cfg.empty()) {
                out_err = "relative_data_dir_without_config_dir";
                return false;
            }
            base = normalize_win_path_against(trimmed_data, trimmed_cfg);
        }
    } else if (!trimmed_cfg.empty()) {
        base = normalize_win_path_against(trimmed_cfg, {});
    } else {
        out_err = "no_state_base_dir";
        return false;
    }

    if (base.empty() || has_shadow_segment(base)) {
        out_err = "forbidden_shadow_dir";
        return false;
    }

    if (trimmed_data.empty()) {
        wchar_t tmp_w[MAX_PATH] = {};
        DWORD n = GetTempPathW(MAX_PATH, tmp_w);
        if (n > 0 && n < MAX_PATH) {
            std::string tmp_norm = to_lower_ascii(normalize_win_path_against(wide_to_utf8(std::wstring_view(tmp_w, n)), {}));
            std::string base_lower = to_lower_ascii(base);
            if (!tmp_norm.empty() && base_lower == tmp_norm) {
                out_err = "forbidden_temp_dir";
                return false;
            }
        }
    }

    out_path = normalize_win_path_against(R"(xingchi-turn-fold-data\state.json)", base);
    if (has_shadow_segment(out_path)) {
        out_path.clear();
        out_err = "forbidden_shadow_dir";
        return false;
    }
    return true;
}

std::string canonicalize_state_path(std::string_view path) {
    std::string norm = normalize_win_path_against(path, {});
    std::string parent = parent_dir_of(norm);
    std::string leaf;
    size_t sep = norm.find_last_of("\\/");
    if (sep != std::string::npos) leaf = norm.substr(sep + 1);
    if (!parent.empty()) {
        std::wstring wp = utf8_to_wide(parent);
        HANDLE h = CreateFileW(wp.c_str(), FILE_READ_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            wchar_t final_buf[MAX_PATH * 2] = {};
            DWORD len = GetFinalPathNameByHandleW(h, final_buf, static_cast<DWORD>(std::size(final_buf)), FILE_NAME_NORMALIZED);
            CloseHandle(h);
            if (len > 0 && len < std::size(final_buf)) {
                std::wstring_view fv(final_buf, len);
                if (fv.rfind(L"\\\\?\\UNC\\", 0) == 0) {
                    norm = "\\\\" + wide_to_utf8(fv.substr(8)) + (leaf.empty() ? "" : "\\" + leaf);
                } else if (fv.rfind(L"\\\\?\\", 0) == 0) {
                    norm = wide_to_utf8(fv.substr(4)) + (leaf.empty() ? "" : "\\" + leaf);
                } else {
                    norm = wide_to_utf8(fv) + (leaf.empty() ? "" : "\\" + leaf);
                }
            }
        }
    }
    std::wstring wnorm = utf8_to_wide(norm);
    if (!wnorm.empty()) {
        int needed = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                                   wnorm.data(), static_cast<int>(wnorm.size()), nullptr, 0, nullptr, nullptr, 0);
        if (needed > 0) {
            std::wstring lower_w(static_cast<size_t>(needed), L'\0');
            if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                              wnorm.data(), static_cast<int>(wnorm.size()),
                              lower_w.data(), needed, nullptr, nullptr, 0) > 0) {
                return wide_to_utf8(lower_w);
            }
        }
    }
    return to_lower_ascii(norm);
}

std::string state_path_hash(std::string_view path) {
    return sha256_hex(canonicalize_state_path(path));
}

std::string serialize_persisted_state(const PersistedState& state) {
    JsonValue root = JsonValue::make_object();
    root.set("state_version", JsonValue::make_uint(state.state_version));
    root.set("disk_version", JsonValue::make_uint(state.disk_version));
    root.set("imported", JsonValue::make_bool(state.imported));
    root.set("imported_source", JsonValue::make_string(state.imported_source));
    root.set("trigger_turns", JsonValue::make_int(state.trigger_turns));
    root.set("keep_turns", JsonValue::make_int(state.keep_turns));
    root.set("refresh_interval_seconds", JsonValue::make_int(state.refresh_interval_seconds));
    root.set("auto_enroll_enabled", JsonValue::make_bool(state.auto_enroll_enabled));
    root.set("gpt_client_compat", JsonValue::make_bool(state.gpt_client_compat));
    JsonValue replacements = JsonValue::make_array();
    for (const auto& replacement : state.gpt_identity_replacements) {
        JsonValue item = JsonValue::make_object();
        item.set("original", JsonValue::make_string(replacement.original));
        item.set("replacement", JsonValue::make_string(replacement.replacement));
        replacements.as_array().push_back(std::move(item));
    }
    root.set("gpt_identity_replacements", std::move(replacements));
    JsonValue compat_sites = JsonValue::make_array();
    for (const auto& site : state.gpt_compat_sites) {
        JsonValue item = JsonValue::make_object();
        item.set("provider_key", JsonValue::make_string(site.provider_key));
        item.set("provider_name", JsonValue::make_string(site.provider_name));
        item.set("base_url", JsonValue::make_string(site.base_url));
        compat_sites.as_array().push_back(std::move(item));
    }
    root.set("gpt_compat_sites", std::move(compat_sites));
    root.set("entry_seq_high_water", JsonValue::make_uint(state.entry_seq_high_water));
    root.set("auto_reopen_seq", JsonValue::make_uint(state.auto_reopen_seq));
    root.set("records_clear_seq", JsonValue::make_uint(state.records_clear_seq));
    root.set("records_clear_wall_ns", JsonValue::make_int(state.records_clear_wall_ns));

    JsonValue del_obj = JsonValue::make_object();
    std::vector<std::string> del_keys;
    del_keys.reserve(state.deleted_rule_seqs.size());
    for (const auto& kv : state.deleted_rule_seqs) del_keys.push_back(kv.first);
    std::sort(del_keys.begin(), del_keys.end());
    for (const auto& k : del_keys) del_obj.set(k, JsonValue::make_uint(state.deleted_rule_seqs.at(k)));
    root.set("deleted_rule_seqs", std::move(del_obj));

    root.set("cancelled_legacy_auth_ids", make_string_array(state.cancelled_legacy_auth_ids));
    root.set("cancelled_legacy_prefixes", make_string_array(state.cancelled_legacy_prefixes));
    root.set("pending_legacy_prefixes", make_string_array(state.pending_legacy_prefixes));

    JsonValue rules_arr = JsonValue::make_array();
    for (const auto& r : state.rules) rules_arr.as_array().push_back(fold_rule_to_json(r));
    root.set("rules", std::move(rules_arr));

    JsonValue recs_arr = JsonValue::make_array();
    for (const auto& rec : state.records) recs_arr.as_array().push_back(trigger_record_to_json(rec));
    root.set("records", std::move(recs_arr));

    return json_stringify(root);
}

bool deserialize_persisted_state(std::string_view json_text,
                                 PersistedState& out_state,
                                 bool& out_unsupported_version) {
    out_unsupported_version = false;
    JsonValue root;
    if (!json_parse(json_text, root) || !root.is_object()) return false;

    uint64_t sv = 0;
    if (!parse_u64_field(root.find("state_version"), sv) || sv == 0) return false;
    if (sv > kStateSchemaVersion) {
        out_unsupported_version = true;
        return false;
    }

    PersistedState st;
    st.state_version = static_cast<uint32_t>(sv);
    if (!parse_u64_field(root.find("disk_version"), st.disk_version)) return false;

    if (const auto* f = root.find("imported")) {
        if (!f->is_bool()) return false;
        st.imported = f->as_bool();
    }
    if (const auto* f = root.find("imported_source")) {
        if (!f->is_string()) return false;
        st.imported_source = f->as_string();
    }
    int64_t tmp = 0;
    if (const auto* f = root.find("trigger_turns")) {
        if (!parse_i64_field(f, tmp) || tmp < 2 || tmp > (std::numeric_limits<int>::max)()) return false;
        st.trigger_turns = static_cast<int>(tmp);
    }
    if (const auto* f = root.find("keep_turns")) {
        if (!parse_i64_field(f, tmp) || tmp < 1 || tmp > (std::numeric_limits<int>::max)()) return false;
        st.keep_turns = static_cast<int>(tmp);
    }
    if (st.keep_turns >= st.trigger_turns) return false;
    if (const auto* f = root.find("refresh_interval_seconds")) {
        if (!parse_i64_field(f, tmp) || tmp <= 0 || tmp > (std::numeric_limits<int>::max)()) return false;
        st.refresh_interval_seconds = static_cast<int>(tmp);
    }
    if (const auto* f = root.find("auto_enroll_enabled")) {
        if (!f->is_bool()) return false;
        st.auto_enroll_enabled = f->as_bool();
    }
    if (const auto* f = root.find("gpt_client_compat")) {
        if (!f->is_bool()) return false;
        st.gpt_client_compat = f->as_bool();
    }
    if (const auto* f = root.find("gpt_identity_replacements")) {
        if (!f->is_array()) return false;
        std::unordered_set<std::string> originals;
        std::vector<GptIdentityReplacement> parsed;
        parsed.reserve(f->as_array().size());
        for (const auto& item : f->as_array()) {
            if (!item.is_object()) return false;
            const auto* original = item.find("original");
            const auto* replacement = item.find("replacement");
            if (!original || !original->is_string() || original->as_string().empty() ||
                !replacement || !replacement->is_string() || !originals.insert(original->as_string()).second)
                return false;
            parsed.push_back({original->as_string(), replacement->as_string()});
        }
        st.gpt_identity_replacements = std::move(parsed);
    }
    if (const auto* sites = root.find("gpt_compat_sites")) {
        if (!sites->is_array()) return false;
        std::unordered_set<std::string> seen_keys;
        std::vector<GptCompatSite> parsed;
        parsed.reserve(sites->as_array().size());
        for (const auto& item : sites->as_array()) {
            if (!item.is_object()) return false;
            const auto* key = item.find("provider_key");
            const auto* name = item.find("provider_name");
            const auto* base = item.find("base_url");
            if (!key || !key->is_string() || key->as_string().empty() ||
                !name || !name->is_string() || !base || !base->is_string() ||
                !seen_keys.insert(key->as_string()).second) return false;
            JsonValue identity;
            if (!json_parse(key->as_string(), identity) || !identity.is_array() ||
                identity.as_array().size() != size_t(4) ||
                !std::all_of(identity.as_array().begin(), identity.as_array().end(),
                    [](const JsonValue& field) { return field.is_string(); }) ||
                identity.as_array()[0].as_string() != "codex" ||
                identity.as_array()[2].as_string().empty() ||
                json_stringify(identity) != key->as_string()) return false;
            parsed.push_back({key->as_string(), name->as_string(), base->as_string()});
        }
        st.gpt_compat_sites = std::move(parsed);
    }
    if (root.find("entry_seq_high_water") && !parse_u64_field(root.find("entry_seq_high_water"), st.entry_seq_high_water)) return false;
    if (root.find("auto_reopen_seq") && !parse_u64_field(root.find("auto_reopen_seq"), st.auto_reopen_seq)) return false;
    if (root.find("records_clear_seq") && !parse_u64_field(root.find("records_clear_seq"), st.records_clear_seq)) return false;
    if (root.find("records_clear_wall_ns") && !parse_i64_field(root.find("records_clear_wall_ns"), st.records_clear_wall_ns)) return false;

    if (const auto* del = root.find("deleted_rule_seqs")) {
        if (!del->is_object()) return false;
        for (const auto& kv : del->as_object()) {
            uint64_t seq = 0;
            if (!parse_u64_field(&kv.second, seq)) return false;
            st.deleted_rule_seqs[kv.first] = seq;
        }
    }
    if (!read_string_array(root, "cancelled_legacy_auth_ids", st.cancelled_legacy_auth_ids) ||
        !read_string_array(root, "cancelled_legacy_prefixes", st.cancelled_legacy_prefixes) ||
        !read_string_array(root, "pending_legacy_prefixes", st.pending_legacy_prefixes)) return false;

    if (const auto* rules = root.find("rules")) {
        if (!rules->is_array()) return false;
        std::unordered_set<std::string> seen_ids;
        for (const auto& item : rules->as_array()) {
            FoldRule r;
            if (!parse_fold_rule(item, r) || !seen_ids.insert(r.id).second) return false;
            st.rules.push_back(std::move(r));
        }
    }
    if (const auto* recs = root.find("records")) {
        if (!recs->is_array()) return false;
        for (const auto& item : recs->as_array()) {
            TriggerRecord rec;
            if (!parse_trigger_record(item, rec)) return false;
            st.records.push_back(std::move(rec));
        }
        if (st.records.size() > kMaxTriggerRecords) {
            st.records.resize(kMaxTriggerRecords);
        }
    }

    out_state = std::move(st);
    return true;
}

StateLoadOutcome load_state_file(std::string_view path,
                                 PersistedState& out_state,
                                 std::string& out_err) {
    const std::string hash = state_path_hash(path);
    ScopedStatePathLock lk;
    bool abandoned = false;
    if (!lk.lock(hash, abandoned)) {
        out_err = "state_lock_busy";
        return StateLoadOutcome::ReadError;
    }
    if (abandoned) sweep_dead_tmp_files(utf8_to_wide(parent_dir_of(path)));
    return load_state_file_unlocked(path, out_state, out_err);
}

StateWriteOutcome save_state_cas(
    std::string_view path,
    uint64_t expected_disk_version,
    PersistedState& state_to_write,
    uint64_t& out_observed_disk_version,
    std::string& out_err,
    std::function<bool(std::string_view tmp_path)> inject_fault) {
    out_observed_disk_version = expected_disk_version;
    out_err.clear();
    if (path.empty()) {
        out_err = "empty_state_path";
        return StateWriteOutcome::WriteFailed;
    }

    const std::string hash = state_path_hash(path);
    ScopedStatePathLock lk;
    bool abandoned = false;
    if (!lk.lock(hash, abandoned)) {
        out_err = "state_lock_busy";
        return StateWriteOutcome::LockBusy;
    }
    std::string parent = parent_dir_of(path);
    std::wstring wparent = utf8_to_wide(parent);
    if (abandoned) sweep_dead_tmp_files(wparent);

    // 1. Read & verify current disk state under lock
    PersistedState disk_state;
    std::string load_err;
    StateLoadOutcome loaded = load_state_file_unlocked(path, disk_state, load_err);
    if (loaded == StateLoadOutcome::CorruptOrUnsupportedVersion) {
        out_err = load_err;
        return StateWriteOutcome::CorruptOrUnsupportedVersion;
    }
    if (loaded == StateLoadOutcome::ReadError) {
        out_err = load_err;
        return StateWriteOutcome::ReadError;
    }
    if (loaded == StateLoadOutcome::NotFound) {
        if (expected_disk_version != 0) {
            out_observed_disk_version = 0;
            out_err = "disk_state_missing_version_conflict";
            return StateWriteOutcome::DiskVersionConflict;
        }
    } else {
        if (disk_state.disk_version != expected_disk_version) {
            out_observed_disk_version = disk_state.disk_version;
            out_err = "disk_version_conflict";
            return StateWriteOutcome::DiskVersionConflict;
        }
    }

    // 2. Ensure parent directory exists
    if (!wparent.empty() && !ensure_directory_recursive(wparent)) {
        out_err = "create_dir_failed:" + std::to_string(GetLastError());
        return StateWriteOutcome::WriteFailed;
    }

    // 3. Prepare payload with next disk_version (do not mutate caller state until replace succeeds)
    PersistedState candidate = state_to_write;
    candidate.state_version = kStateSchemaVersion;
    candidate.disk_version = expected_disk_version + 1;
    std::string payload = serialize_persisted_state(candidate);

    // 4. Write unique temp file with CREATE_NEW -> FlushFileBuffers -> CloseHandle -> MoveFileExW
    const uint64_t seq = ++g_tmp_seq;
    std::string tmp_path = std::string(path) + ".tmp." + std::to_string(GetCurrentProcessId()) +
                           "." + std::to_string(GetCurrentThreadId()) + "." + std::to_string(seq);
    std::wstring wtmp = utf8_to_wide(tmp_path);
    std::wstring wdst = utf8_to_wide(path);

    HANDLE hf = CreateFileW(wtmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        out_err = "create_tmp_failed:" + std::to_string(GetLastError());
        return StateWriteOutcome::WriteFailed;
    }
    size_t written_total = 0;
    bool write_ok = true;
    while (written_total < payload.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(payload.size() - written_total, 65536));
        DWORD written = 0;
        if (!WriteFile(hf, payload.data() + written_total, chunk, &written, nullptr) || written != chunk) {
            write_ok = false;
            out_err = "write_tmp_failed:" + std::to_string(GetLastError());
            break;
        }
        written_total += written;
    }
    if (write_ok && !FlushFileBuffers(hf)) {
        write_ok = false;
        out_err = "flush_tmp_failed:" + std::to_string(GetLastError());
    }
    CloseHandle(hf);

    if (write_ok && inject_fault && !inject_fault(tmp_path)) {
        write_ok = false;
        out_err = "injected_write_fault";
    }
    if (!write_ok) {
        DeleteFileW(wtmp.c_str());
        return StateWriteOutcome::WriteFailed;
    }

    if (!MoveFileExW(wtmp.c_str(), wdst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD move_err = GetLastError();
        DeleteFileW(wtmp.c_str());
        out_err = "replace_state_failed:" + std::to_string(move_err);
        return StateWriteOutcome::WriteFailed;
    }

    state_to_write.disk_version = candidate.disk_version;
    out_observed_disk_version = candidate.disk_version;
    return StateWriteOutcome::Ok;
}

ConfigReadOutcome read_config_file(std::string_view path, const ConfigFileStamp* cached,
    ConfigFileStamp& stamp, std::string& out_text, std::string& out_sha256, std::string& out_err) {
    using Outcome = ConfigReadOutcome;
    secure_zero(out_text.data(), out_text.size());
    out_text.clear();
    out_sha256.clear();
    out_err.clear();
    std::wstring wpath = utf8_to_wide(path);
    if (wpath.empty()) {
        out_err = "missing_config_file";
        return Outcome::Failed;
    }
    constexpr DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        out_err = (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
                      ? "missing_config_file"
                      : ("config_open_failed:" + std::to_string(e));
        return Outcome::Failed;
    }
    const std::unique_ptr<void, decltype(&CloseHandle)> guard(h, &CloseHandle);
    const auto get_stamp = [](HANDLE file, ConfigFileStamp& value) {
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(file, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
        const auto u64 = [](DWORD high, DWORD low) { return (uint64_t{high} << 32) | low; };
        value = {u64(info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime),
                 u64(info.nFileSizeHigh, info.nFileSizeLow), info.dwVolumeSerialNumber,
                 u64(info.nFileIndexHigh, info.nFileIndexLow)};
        return true;
    };
    ConfigFileStamp before;
    if (!get_stamp(h, before)) {
        out_err = "config_metadata_failed";
        return Outcome::Failed;
    }
    if (cached && before == *cached) {
        stamp = before;
        return Outcome::Unchanged;
    }
    std::string text;
    ScopedStringZero text_guard(text);
    std::string buf(8192, '\0');
    ScopedStringZero buf_guard(buf);
    DWORD count = 0;
    for (;;) {
        if (!ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &count, nullptr)) {
            out_err = "config_read_failed:" + std::to_string(GetLastError());
            return Outcome::Failed;
        }
        if (count == 0) break;
        text.append(buf.data(), count);
        SecureZeroMemory(buf.data(), buf.size());
    }
    ConfigFileStamp after, current;
    const HANDLE named = CreateFileW(wpath.c_str(), FILE_READ_ATTRIBUTES, share, nullptr, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
    if (named == INVALID_HANDLE_VALUE) {
        out_err = "config_changed_during_read";
        return Outcome::Failed;
    }
    const std::unique_ptr<void, decltype(&CloseHandle)> named_guard(named, &CloseHandle);
    if (!get_stamp(h, after) || !get_stamp(named, current) || !(before == after) || !(after == current) ||
        after.size != text.size()) {
        out_err = "config_changed_during_read";
        return Outcome::Failed;
    }
    out_sha256 = sha256_hex(text);
    out_text = std::move(text);
    stamp = after;
    return Outcome::Read;
}

bool read_stable_disk_file(std::string_view path, std::string& text, std::string& sha, std::string& error) {
    ConfigFileStamp stamp;
    return read_config_file(path, nullptr, stamp, text, sha, error) == ConfigReadOutcome::Read;
}

namespace {

constexpr uint64_t kHandoverHeadMagic = 0x5843544648445231ULL; // "XCTFHDR1"
constexpr uint64_t kHandoverGenMagic = 0x5843544647454E31ULL;  // "XCTFGEN1"
constexpr DWORD kHandoverLockTimeoutMs = 5000;

struct HandoverSlot {
    uint64_t owner_id;
    uint64_t gen_id;
    uint64_t total_bytes;
};

struct HandoverHeadBlock {
    uint64_t magic;
    uint32_t version;
    volatile LONG active_slot; // 0 or 1; -1 means empty
    uint64_t pid;
    uint64_t created_at;
    uint64_t next_gen_id;
    uint64_t next_owner_id;
    HandoverSlot slots[2];
};

struct HandoverGenHeader {
    uint64_t magic;
    uint32_t version;
    uint32_t reserved;
    uint64_t pid;
    uint64_t created_at;
    uint64_t gen_id;
    uint64_t payload_len;
    char payload_sha256[64];
};

std::string serialize_handover_payload(const HandoverPayload& p) {
    JsonValue root = JsonValue::make_object();
    root.set("schema", JsonValue::make_uint(p.schema));
    root.set("lineage", JsonValue::make_string(p.lineage));
    root.set("ui_counter", JsonValue::make_uint(p.ui_counter));
    root.set("active_path_hash", JsonValue::make_string(p.active_path_hash));
    root.set("restart_required", JsonValue::make_bool(p.restart_required));
    JsonValue pending = JsonValue::make_object();
    for (const auto& kv : p.pending_by_path) {
        JsonValue entry = JsonValue::make_object();
        entry.set("expected_disk_version", JsonValue::make_uint(kv.second.expected_disk_version));
        entry.set("disk_conflict", JsonValue::make_bool(kv.second.disk_conflict));
        entry.set("has_observed_disk_version", JsonValue::make_bool(kv.second.has_observed_disk_version));
        entry.set("observed_disk_version", JsonValue::make_uint(kv.second.observed_disk_version));
        entry.set("save_warning", JsonValue::make_string(kv.second.save_warning));
        entry.set("state_json", JsonValue::make_string(serialize_persisted_state(kv.second.state)));
        pending.set(kv.first, std::move(entry));
    }
    root.set("pending_by_path", std::move(pending));
    return json_stringify(root);
}

bool deserialize_handover_payload(std::string_view text, HandoverPayload& out) {
    JsonValue root;
    if (!json_parse(text, root) || !root.is_object()) return false;
    uint64_t schema = 0;
    if (!parse_u64_field(root.find("schema"), schema) || schema != 1) return false;
    HandoverPayload p;
    p.schema = static_cast<uint32_t>(schema);
    if (const auto* v = root.find("lineage"); v && v->is_string()) p.lineage = v->as_string();
    else return false;
    if (!parse_u64_field(root.find("ui_counter"), p.ui_counter)) return false;
    if (const auto* v = root.find("active_path_hash"); v && v->is_string()) p.active_path_hash = v->as_string();
    if (const auto* v = root.find("restart_required"); v && v->is_bool()) p.restart_required = v->as_bool();
    if (const auto* pending = root.find("pending_by_path")) {
        if (!pending->is_object()) return false;
        for (const auto& kv : pending->as_object()) {
            if (!kv.second.is_object()) return false;
            HandoverPendingEntry e;
            if (!parse_u64_field(kv.second.find("expected_disk_version"), e.expected_disk_version)) return false;
            if (const auto* f = kv.second.find("disk_conflict"); f && f->is_bool()) e.disk_conflict = f->as_bool();
            if (const auto* f = kv.second.find("has_observed_disk_version"); f && f->is_bool()) e.has_observed_disk_version = f->as_bool();
            if (kv.second.find("observed_disk_version")) parse_u64_field(kv.second.find("observed_disk_version"), e.observed_disk_version);
            if (const auto* f = kv.second.find("save_warning"); f && f->is_string()) e.save_warning = f->as_string();
            const auto* sj = kv.second.find("state_json");
            if (!sj || !sj->is_string()) return false;
            bool unsup = false;
            if (!deserialize_persisted_state(sj->as_string(), e.state, unsup)) return false;
            p.pending_by_path[kv.first] = std::move(e);
        }
    }
    out = std::move(p);
    return true;
}

} // namespace

std::string new_lineage_uuid() {
    GUID g{};
    if (CoCreateGuid(&g) == S_OK) {
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                      g.Data1, g.Data2, g.Data3,
                      g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
                      g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
        return std::string(buf);
    }
    return "lin-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64());
}

HandoverManager::HandoverManager(uint64_t pid, uint64_t created_at)
    : pid_(pid), created_at_(created_at) {}

HandoverManager::~HandoverManager() { close(); }

std::wstring HandoverManager::mutex_name() const {
    return L"Local\\xctf-handover-mu-" + std::to_wstring(pid_) + L"-" + std::to_wstring(created_at_);
}

std::wstring HandoverManager::head_name() const {
    return L"Local\\xctf-handover-head-" + std::to_wstring(pid_) + L"-" + std::to_wstring(created_at_);
}

std::wstring HandoverManager::gen_name(uint64_t gen_id) const {
    return L"Local\\xctf-handover-" + std::to_wstring(pid_) + L"-" + std::to_wstring(created_at_) +
           L"-" + std::to_wstring(gen_id);
}

bool HandoverManager::ensure_head_locked(bool create_if_missing, bool& out_exists, std::string& out_err) {
    out_exists = false;
    if (head_view_) {
        out_exists = true;
        return true;
    }
    std::wstring hname = head_name();
    HANDLE h = nullptr;
    bool newly_created = false;
    if (create_if_missing) {
        h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                               static_cast<DWORD>(sizeof(HandoverHeadBlock)), hname.c_str());
        if (!h) {
            out_err = "handover_head_create_failed:" + std::to_string(GetLastError());
            return false;
        }
        newly_created = (GetLastError() != ERROR_ALREADY_EXISTS);
    } else {
        h = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, hname.c_str());
        if (!h) {
            DWORD e = GetLastError();
            if (e == ERROR_FILE_NOT_FOUND) {
                out_exists = false;
                return true;
            }
            out_err = "handover_head_open_failed:" + std::to_string(e);
            return false;
        }
    }
    void* view = MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(HandoverHeadBlock));
    if (!view) {
        CloseHandle(h);
        out_err = "handover_head_map_failed:" + std::to_string(GetLastError());
        return false;
    }
    auto* hdr = static_cast<HandoverHeadBlock*>(view);
    if (newly_created) {
        std::memset(hdr, 0, sizeof(HandoverHeadBlock));
        hdr->magic = kHandoverHeadMagic;
        hdr->version = 1;
        hdr->active_slot = -1;
        hdr->pid = pid_;
        hdr->created_at = created_at_;
        hdr->next_gen_id = 1;
        hdr->next_owner_id = 1;
    } else {
        if (hdr->magic != kHandoverHeadMagic || hdr->version != 1 ||
            hdr->pid != pid_ || hdr->created_at != created_at_) {
            UnmapViewOfFile(view);
            CloseHandle(h);
            out_err = "handover_head_corrupt";
            return false;
        }
    }
    head_handle_ = h;
    head_view_ = view;
    if (owner_id_ == 0) owner_id_ = hdr->next_owner_id++;
    out_exists = true;
    return true;
}

bool HandoverManager::publish(const HandoverPayload& payload, std::string& out_err) {
    out_err.clear();
    if (pid_ == 0 || created_at_ == 0) {
        out_err = "invalid_process_identity";
        return false;
    }
    if (!mutex_handle_) {
        mutex_handle_ = CreateMutexW(nullptr, FALSE, mutex_name().c_str());
        if (!mutex_handle_) {
            out_err = "handover_mutex_failed";
            return false;
        }
    }
    DWORD w = WaitForSingleObject(static_cast<HANDLE>(mutex_handle_), kHandoverLockTimeoutMs);
    if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
        out_err = "handover_mutex_timeout";
        return false;
    }
    struct UnlockGuard {
        HANDLE h;
        ~UnlockGuard() { ReleaseMutex(h); }
    } guard{static_cast<HANDLE>(mutex_handle_)};

    bool exists = false;
    if (!ensure_head_locked(true, exists, out_err)) return false;
    auto* head = static_cast<HandoverHeadBlock*>(head_view_);

    std::string encoded = serialize_handover_payload(payload);
    if (encoded.empty()) {
        out_err = "handover_empty_payload";
        return false;
    }
    const uint64_t payload_len = static_cast<uint64_t>(encoded.size());
    const uint64_t hdr_len = static_cast<uint64_t>(sizeof(HandoverGenHeader));
    if (payload_len > (std::numeric_limits<uint64_t>::max)() - hdr_len) {
        out_err = "handover_size_overflow";
        return false;
    }
    const uint64_t total_bytes = hdr_len + payload_len;
    const DWORD size_high = static_cast<DWORD>(total_bytes >> 32);
    const DWORD size_low = static_cast<DWORD>(total_bytes & 0xFFFFFFFFULL);

    const uint64_t gen_id = head->next_gen_id++;
    std::wstring gname = gen_name(gen_id);
    HANDLE hgen = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                     size_high, size_low, gname.c_str());
    if (!hgen) {
        out_err = "handover_gen_create_failed:" + std::to_string(GetLastError());
        return false;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hgen);
        out_err = "handover_gen_already_exists";
        return false;
    }
    void* gview = MapViewOfFile(hgen, FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(total_bytes));
    if (!gview) {
        CloseHandle(hgen);
        out_err = "handover_gen_map_failed:" + std::to_string(GetLastError());
        return false;
    }

    auto* ghdr = static_cast<HandoverGenHeader*>(gview);
    ghdr->magic = kHandoverGenMagic;
    ghdr->version = 1;
    ghdr->reserved = 0;
    ghdr->pid = pid_;
    ghdr->created_at = created_at_;
    ghdr->gen_id = gen_id;
    ghdr->payload_len = payload_len;
    std::string digest = sha256_hex(encoded);
    std::memcpy(ghdr->payload_sha256, digest.data(), 64);
    std::memcpy(static_cast<char*>(gview) + sizeof(HandoverGenHeader), encoded.data(), encoded.size());
    UnmapViewOfFile(gview);

    LONG next_slot = (head->active_slot == 0) ? 1 : 0;
    head->slots[next_slot].owner_id = owner_id_;
    head->slots[next_slot].gen_id = gen_id;
    head->slots[next_slot].total_bytes = total_bytes;
    InterlockedExchange(&head->active_slot, next_slot);

    if (gen_handle_) CloseHandle(static_cast<HANDLE>(gen_handle_));
    gen_handle_ = hgen;
    current_gen_id_ = gen_id;
    return true;
}

bool HandoverManager::open_and_takeover(HandoverPayload& out_payload, bool& out_found, std::string& out_err) {
    out_found = false;
    out_err.clear();
    if (pid_ == 0 || created_at_ == 0) return true;
    if (!mutex_handle_) {
        mutex_handle_ = CreateMutexW(nullptr, FALSE, mutex_name().c_str());
        if (!mutex_handle_) {
            out_err = "handover_mutex_failed";
            return false;
        }
    }
    DWORD w = WaitForSingleObject(static_cast<HANDLE>(mutex_handle_), kHandoverLockTimeoutMs);
    if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
        out_err = "handover_mutex_timeout";
        return false;
    }
    struct UnlockGuard {
        HANDLE h;
        ~UnlockGuard() { ReleaseMutex(h); }
    } guard{static_cast<HANDLE>(mutex_handle_)};

    bool exists = false;
    if (!ensure_head_locked(false, exists, out_err)) return false;
    if (!exists) {
        out_found = false;
        return true;
    }
    auto* head = static_cast<HandoverHeadBlock*>(head_view_);
    LONG slot_idx = head->active_slot;
    if (slot_idx != 0 && slot_idx != 1) {
        out_found = false;
        return true;
    }
    HandoverSlot slot = head->slots[slot_idx];
    if (slot.gen_id == 0 || slot.total_bytes < sizeof(HandoverGenHeader)) {
        out_err = "handover_slot_invalid";
        return false;
    }

    std::wstring gname = gen_name(slot.gen_id);
    HANDLE hgen = OpenFileMappingW(FILE_MAP_READ, FALSE, gname.c_str());
    if (!hgen) {
        out_err = "handover_gen_missing:" + std::to_string(GetLastError());
        return false;
    }
    void* gview = MapViewOfFile(hgen, FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(slot.total_bytes));
    if (!gview) {
        CloseHandle(hgen);
        out_err = "handover_gen_read_map_failed:" + std::to_string(GetLastError());
        return false;
    }

    const auto* ghdr = static_cast<const HandoverGenHeader*>(gview);
    bool valid = (ghdr->magic == kHandoverGenMagic &&
                  ghdr->version == 1 &&
                  ghdr->pid == pid_ &&
                  ghdr->created_at == created_at_ &&
                  ghdr->gen_id == slot.gen_id &&
                  ghdr->payload_len > 0 &&
                  sizeof(HandoverGenHeader) + ghdr->payload_len == slot.total_bytes);
    HandoverPayload parsed;
    if (valid) {
        std::string_view body(static_cast<const char*>(gview) + sizeof(HandoverGenHeader),
                              static_cast<size_t>(ghdr->payload_len));
        std::string expected_sha(ghdr->payload_sha256, 64);
        if (sha256_hex(body) != expected_sha || !deserialize_handover_payload(body, parsed)) {
            valid = false;
        }
    }
    UnmapViewOfFile(gview);
    if (!valid) {
        CloseHandle(hgen);
        out_err = "handover_gen_corrupt";
        return false;
    }

    if (gen_handle_) CloseHandle(static_cast<HANDLE>(gen_handle_));
    gen_handle_ = hgen;
    current_gen_id_ = slot.gen_id;
    head->slots[slot_idx].owner_id = owner_id_;
    out_payload = std::move(parsed);
    out_found = true;
    return true;
}

void HandoverManager::close() noexcept {
    if (gen_handle_) {
        CloseHandle(static_cast<HANDLE>(gen_handle_));
        gen_handle_ = nullptr;
    }
    if (head_view_) {
        UnmapViewOfFile(head_view_);
        head_view_ = nullptr;
    }
    if (head_handle_) {
        CloseHandle(static_cast<HANDLE>(head_handle_));
        head_handle_ = nullptr;
    }
    if (mutex_handle_) {
        CloseHandle(static_cast<HANDLE>(mutex_handle_));
        mutex_handle_ = nullptr;
    }
    current_gen_id_ = 0;
}

} // namespace xctf
