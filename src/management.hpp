#pragma once

#include "config.hpp"
#include "json.hpp"
#include "provider_autodetect.hpp"
#include "local_http.hpp"
#include <mutex>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace xctf {

struct RuntimeCredentialMatch {
    ProviderCredential credential;
    std::unordered_set<std::string> selected_models;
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

std::shared_ptr<const RuntimeMatchSnapshot> build_runtime_match_snapshot(const PluginConfig& config,
                                                                          const ProviderCatalog& catalog);

std::string new_rule_id();
PluginConfig migrate_legacy_config(const PluginConfig& legacy, const ProviderCatalog& catalog);
JsonValue plugin_config_write_fields(const PluginConfig& config, std::string_view commit_id);
bool resolve_selected_model(const ProviderCredential& credential,
                            std::string_view routed_model,
                            std::string_view actual_model,
                            std::string& configured_name);

bool provider_model_available(const ProviderEntry& provider, std::string_view model);
std::string public_provider_key(std::string_view key);
std::string display_base_url(std::string_view url);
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
