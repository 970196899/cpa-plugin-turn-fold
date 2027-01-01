#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "config.hpp"
#include "gpt_compat.hpp"

namespace xctf {

constexpr size_t kMaxTriggerRecords = 50;
constexpr uint32_t kStateSchemaVersion = 1;

enum class UpstreamErrorCategory { Unknown, TurnLimit, HistoryRewriteForbidden, AmbiguousTurnLimitCode, Other };

struct TriggerRecord {
    std::string id;
    std::string stable_key;
    std::string provider_key;
    std::string provider_name;
    std::string auth_id;
    std::string model;
    std::string entry_path;
    std::string kind;
    std::string status_label;
    std::string detail;
    UpstreamErrorCategory error_category = UpstreamErrorCategory::Unknown;
    int64_t created_at_ms = 0;
    uint64_t count = 1;
    uint64_t entry_seq = 0;
    uint64_t completed_seq = 0;
};

struct GptCompatSite {
    std::string provider_key;
    std::string provider_name;
    std::string base_url;
};

struct PersistedState {
    uint32_t state_version = kStateSchemaVersion;
    uint64_t disk_version = 0;
    bool imported = false;
    std::string imported_source;
    int trigger_turns = 95;
    int keep_turns = 40;
    int refresh_interval_seconds = 60;
    bool auto_enroll_enabled = true;
    bool gpt_client_compat = true;
    std::vector<GptIdentityReplacement> gpt_identity_replacements = default_gpt_identity_replacements();
    std::vector<GptCompatSite> gpt_compat_sites;
    uint64_t entry_seq_high_water = 0;
    uint64_t auto_reopen_seq = 0;
    uint64_t records_clear_seq = 0;
    int64_t records_clear_wall_ns = 0;
    std::unordered_map<std::string, uint64_t> deleted_rule_seqs;
    std::vector<std::string> cancelled_legacy_auth_ids;
    std::vector<std::string> cancelled_legacy_prefixes;
    std::vector<std::string> pending_legacy_prefixes;
    std::vector<FoldRule> rules;
    std::vector<TriggerRecord> records;
};

enum class StateLoadOutcome {
    NotFound,
    Ok,
    ReadError,
    CorruptOrUnsupportedVersion
};

enum class StateWriteOutcome {
    Ok,
    DiskVersionConflict,
    CorruptOrUnsupportedVersion,
    ReadError,
    LockBusy,
    WriteFailed,
    UnknownReplaceOutcome
};

struct ConfigLocateResult {
    bool is_non_file_mode = false;
    std::string non_file_mode_reason;
    std::string working_dir;
    std::string config_path;
    std::string config_dir;
    std::string config_error;
};

ConfigLocateResult locate_host_config(
    const std::vector<std::string>& argv,
    std::string_view working_dir,
    const std::unordered_map<std::string, std::string>& env_vars,
    std::string_view dotenv_text = {});

bool resolve_state_file_path(std::string_view data_dir,
                             std::string_view config_dir,
                             std::string& out_path,
                             std::string& out_err);

std::string canonicalize_state_path(std::string_view path);
std::string state_path_hash(std::string_view path);

std::string serialize_persisted_state(const PersistedState& state);
bool deserialize_persisted_state(std::string_view json_text,
                                 PersistedState& out_state,
                                 bool& out_unsupported_version);

StateLoadOutcome load_state_file(std::string_view path,
                                 PersistedState& out_state,
                                 std::string& out_err);

StateWriteOutcome save_state_cas(
    std::string_view path,
    uint64_t expected_disk_version,
    PersistedState& state_to_write,
    uint64_t& out_observed_disk_version,
    std::string& out_err,
    std::function<bool(std::string_view tmp_path)> inject_fault = nullptr);

struct ConfigFileStamp {
    uint64_t last_write_100ns = 0, size = 0, volume_serial = 0, file_index = 0;
    bool operator==(const ConfigFileStamp& other) const noexcept {
        return last_write_100ns == other.last_write_100ns && size == other.size &&
               volume_serial == other.volume_serial && file_index == other.file_index;
    }
};
enum class ConfigReadOutcome { Read, Unchanged, Failed };
ConfigReadOutcome read_config_file(std::string_view path, const ConfigFileStamp* cached,
    ConfigFileStamp& stamp, std::string& text, std::string& sha256, std::string& error);

bool read_stable_disk_file(std::string_view path,
                           std::string& out_text,
                           std::string& out_sha256,
                           std::string& out_err);

struct HandoverPendingEntry {
    uint64_t expected_disk_version = 0;
    bool disk_conflict = false;
    bool has_observed_disk_version = false;
    uint64_t observed_disk_version = 0;
    std::string save_warning;
    PersistedState state;
};

struct HandoverPayload {
    uint32_t schema = 1;
    std::string lineage;
    uint64_t ui_counter = 1;
    std::string active_path_hash;
    bool restart_required = false;
    std::unordered_map<std::string, HandoverPendingEntry> pending_by_path;
};

class HandoverManager {
public:
    HandoverManager(uint64_t pid, uint64_t created_at);
    ~HandoverManager();
    HandoverManager(const HandoverManager&) = delete;
    HandoverManager& operator=(const HandoverManager&) = delete;

    bool publish(const HandoverPayload& payload, std::string& out_err);
    bool open_and_takeover(HandoverPayload& out_payload, bool& out_found, std::string& out_err);
    void close() noexcept;

private:
    bool ensure_head_locked(bool create_if_missing, bool& out_exists, std::string& out_err);
    std::wstring mutex_name() const;
    std::wstring head_name() const;
    std::wstring gen_name(uint64_t gen_id) const;

    uint64_t pid_ = 0;
    uint64_t created_at_ = 0;
    uint64_t owner_id_ = 0;
    void* mutex_handle_ = nullptr;
    void* head_handle_ = nullptr;
    void* head_view_ = nullptr;
    void* gen_handle_ = nullptr;
    uint64_t current_gen_id_ = 0;
};

std::string new_lineage_uuid();

} // namespace xctf
