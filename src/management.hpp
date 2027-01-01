#pragma once

#include "config.hpp"
#include "json.hpp"
#include "provider_autodetect.hpp"
#include "local_http.hpp"
#include "state_store.hpp"
#include <mutex>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace xctf {

struct RuntimeCredentialMatch {
    ProviderCredential credential;
    std::unordered_set<std::string> selected_models;
    std::unordered_set<std::string> fallback_models;
};

struct RuntimeMatchSnapshot {
    bool ready = false;
    RequestConfigSnapshot request;
    std::unordered_map<std::string, RuntimeCredentialMatch> credentials;
};

std::string configuration_fingerprint(const JsonValue& value);
std::string plugin_node_fingerprint(const JsonValue& value);
std::string non_plugin_config_fingerprint(const JsonValue& root);
std::string plugin_settings_fingerprint(const JsonValue& node);
bool runtime_catalog_matches(const ProviderCatalog& catalog, const JsonValue& host_models);
struct CatalogReadiness {
    bool valid = false;
    std::unordered_set<std::string> ready_auth_ids, pending_auth_ids;
};
CatalogReadiness reconcile_runtime_catalog(const ProviderCatalog& catalog,
    const std::unordered_set<std::string>& previous_ready, const JsonValue& host_models);

bool is_closed_static_provider_type(std::string_view provider_type);
bool is_closed_static_auth_id(std::string_view auth_id);

bool is_positive_auto_enroll_entry(std::string_view entry_path, std::string_view source_format);
bool is_turn_limit_error_text(std::string_view err_text);
UpstreamErrorCategory classify_upstream_error(std::string_view text) noexcept;
std::string_view error_category_name(UpstreamErrorCategory category) noexcept;
UpstreamErrorCategory parse_error_category(std::string_view name) noexcept;
std::string_view safe_error_detail(UpstreamErrorCategory category) noexcept;
std::string_view trigger_record_status_label(const TriggerRecord& record) noexcept;
bool has_ws_upgrade_headers(const JsonValue* headers, const JsonValue* metadata);
bool parse_rfc3339_utc_ns(std::string_view ts, int64_t& out_ns);
void append_trigger_record(std::vector<TriggerRecord>& records, TriggerRecord rec);

enum class AutoEnrollDecision {
    Ignore,
    RecordOnly,
    RecordSuspected,
    AutoEnroll
};

struct TerminalRequestEvidence {
    std::string entry_path;
    std::string source_format;
    std::string outcome;
    int status_code = 0;
    std::string error_message;
    int after_auth_count = 0;
    bool multi_auth_or_model_retry = false;
    bool has_ws_upgrade_header = false;
    bool observed_websocket_event = false;
    bool has_emitted_stream_chunk = false;
    std::string provider_type;
    std::string auth_id;
    std::string provider_key;
    std::string resolved_model;
    bool resolved_model_is_fallback = false;
    bool credential_in_scope = false;
    bool directory_epoch_matches = false;
    int observed_turns = -1;
    int entry_trigger_turns = 95;
};

AutoEnrollDecision evaluate_terminal_auto_enroll(const TerminalRequestEvidence& ev,
                                                 std::string& out_status_label,
                                                 std::string& out_reason);

enum class CatalogRefreshVerdict {
    AutoRecover,
    PendingVerify,
    RequireRestart
};

CatalogRefreshVerdict evaluate_catalog_hot_refresh(const ProviderCatalog& prev,
                                                   const ProviderCatalog& next,
                                                   const JsonValue& runtime_models);

PersistedState migrate_legacy_config_to_state(const PluginConfig& legacy,
                                              const ProviderCatalog* catalog);
bool backfill_pending_legacy_state(PersistedState& state,
                                   const ProviderCatalog& catalog);

std::shared_ptr<const RuntimeMatchSnapshot> build_runtime_match_snapshot(const PluginConfig& config,
                                                                          const ProviderCatalog& catalog);
std::shared_ptr<const RuntimeMatchSnapshot> build_runtime_match_snapshot(const PersistedState& state,
                                                                          const ProviderCatalog& catalog);
std::shared_ptr<const RuntimeMatchSnapshot> build_zero_config_snapshot(
    const PersistedState& state, const ProviderCatalog& catalog,
    const std::unordered_set<std::string>* ready_auth_ids = nullptr);

std::string new_rule_id();
PluginConfig migrate_legacy_config(const PluginConfig& legacy, const ProviderCatalog& catalog);
JsonValue plugin_config_write_fields(const PluginConfig& config, std::string_view commit_id);
bool resolve_selected_model(const ProviderCredential& credential,
                            std::string_view routed_model,
                            std::string_view actual_model,
                            std::string& configured_name);
bool execution_model_allowed(const ProviderCredential& credential, std::string_view routed,
                             std::string_view executed);
bool matches_execution_model(const RuntimeCredentialMatch& match, std::string_view routed,
                             std::string_view executed);
bool resolve_enrollment_model(const ProviderCredential& credential, std::string_view routed,
                              std::string_view executed, std::string& stored_name,
                              bool& is_fallback);

bool provider_model_available(const ProviderEntry& provider, std::string_view model);
std::string public_provider_key(std::string_view key);
std::string display_base_url(std::string_view url);
bool manual_gpt_compat_site_matches(const ProviderCatalog& catalog,
                                    const std::string& provider_key,
                                    const std::string& auth_id);
JsonValue management_registration();

enum class SaveOutcome { NotWritten, Conflict, WrittenPending, Unknown, Applied };
struct SaveResult {
    SaveOutcome outcome = SaveOutcome::NotWritten;
    std::string commit_id;
    std::string message;
};
JsonValue management_state(const PluginConfig& config, const ProviderCatalog& catalog,
                           std::string_view revision, std::string_view directory_status,
                           const SaveResult& saved);

struct HostConfigSnapshot {
    PluginConfig config; // 已移除口令。
    ProviderCatalog catalog;
    std::string revision;
    std::string plugin_fingerprint;
    std::string catalog_fingerprint;
    std::string settings_fingerprint;
};
struct HostConfigRead {
    bool ok = false;
    HostConfigSnapshot snapshot;
    std::string error;
};

// 所有配置网络 I/O 串行；configure 只改本地状态，不等待网络回调。
class HostConfigClient {
public:
    explicit HostConfigClient(LocalHttpRequestFn transfer);
    ~HostConfigClient();
    void configure(const PluginConfig& config);
    HostConfigRead read(std::shared_ptr<HttpCancelState> cancel);
    SaveResult persist(const PluginConfig& config, std::string_view expected_revision,
                       std::shared_ptr<HttpCancelState> cancel);
    SaveResult save_state() const;
    bool confirm_applied(std::string_view commit_id, std::string_view catalog_fingerprint,
                         const PluginConfig* applied_config = nullptr);
    bool pending_matches(const PluginConfig& config) const;
    void set_invalidated(std::function<void()> callback);
    void inherit_identity_lock(std::string digest, std::function<bool(std::string_view)> save,
                               std::function<std::string()> read = nullptr);
    void drain();
    void resume();
    bool persist_identity_lock_locked(std::string_view digest);
    void stop();
    bool enabled() const;
    std::string connection_status() const;
private:
    void halt(bool final_stop);
    struct Connection {
        std::string url, key, server_id;
        uint64_t generation = 0;
    };
    bool connect(Connection& connection, std::shared_ptr<HttpCancelState> cancel, std::string& error);
    LocalHttpResult exchange(const Connection& connection, std::string_view method,
                             std::string_view path, std::string_view body, std::string_view revision,
                             std::shared_ptr<HttpCancelState> cancel);
    HostConfigRead read_current(const Connection& connection, std::shared_ptr<HttpCancelState> cancel);
    void reconcile(const HostConfigSnapshot& snapshot);
    LocalHttpRequestFn transfer_;
    mutable std::mutex mu_;
    std::mutex io_mu_;
    std::string url_, key_, server_id_;
    uint64_t generation_ = 0;
    bool configured_ = false, trusted_ = false, blocked_ = false, valid_ = false;
    SaveResult save_;
    std::string pending_fields_, pending_catalog_;
    std::function<void()> invalidated_;
    std::string connection_digest_, inherited_identity_lock_;
    std::function<bool(std::string_view)> save_identity_lock_;
    std::function<std::string()> read_identity_lock_;
    std::shared_ptr<HttpCancelState> active_transfer_cancel_;
    std::shared_ptr<HttpCancelState> recovery_cancel_;
    bool stopping_ = false;
    bool final_stop_ = false, drained_ = false;
};

} // namespace xctf
