#pragma once

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace xctf {

// Exact Go 1.25 unicode.IsSpace trimming (preserves NUL bytes).
std::string go_trim_space(std::string_view utf8);

// Exact Go 1.25 unicode.ToLower / strings.ToLower 1-to-1 simple lowercase mapping.
std::string go_to_lower_utf8(std::string_view utf8);

// Parse CPA config.yaml (v8 mapping api-keys: and legacy top-level codex-api-key /
// claude-api-key / openai-compatibility), compute exact CPA StableIDGenerator auth_ids
// for providers whose name starts with target_name_prefix, and zero all sensitive buffers.
// Returns false on any parse/validation/unsupported-YAML error (Fail-Closed).
bool extract_matching_auth_ids(std::string_view config_yaml,
                               std::string_view target_name_prefix,
                               std::vector<std::string>& out_auth_ids,
                               std::string* err = nullptr);

struct OrderedModel {
    std::string name;
    std::string alias;
};

struct ProviderModelEntry {
    std::string name;
    std::vector<std::string> aliases;
};

struct ProviderCredential {
    std::string auth_id;
    std::string identity_digest;
    std::string prefix;
    std::vector<OrderedModel> routing_models;
    std::vector<std::string> excluded_models;
    bool from_api_keys_codex = false;
};

bool model_is_excluded(const ProviderCredential& credential, const OrderedModel& model);

struct ProviderEntry {
    std::string provider_key;
    std::string provider_type;
    std::string provider_name;
    std::string base_url;
    std::string prefix;
    std::vector<ProviderCredential> credentials;
    std::vector<ProviderModelEntry> models;
    bool from_api_keys_codex = false;
    bool ambiguous = false;
};

struct ProviderCatalog {
    std::vector<ProviderEntry> providers;
    std::unordered_map<std::string, size_t> by_key;
    std::unordered_map<std::string, std::vector<size_t>> by_auth_id;
};

struct JsonValue;

// 共用 YAML 解析器；配置读回可能含口令，由调用方以 ScopedJsonZero 清零。
bool parse_yaml_to_json(std::string_view yaml, JsonValue& out, std::string* err = nullptr);
bool parse_catalog_document(std::string_view yaml, JsonValue& doc, ProviderCatalog& catalog,
                            std::string* err = nullptr);
void clear_sensitive_json(JsonValue& value) noexcept;
struct ScopedJsonZero {
    JsonValue& value;
    explicit ScopedJsonZero(JsonValue& item) : value(item) {}
    ~ScopedJsonZero() { clear_sensitive_json(value); }
    ScopedJsonZero(const ScopedJsonZero&) = delete;
    ScopedJsonZero& operator=(const ScopedJsonZero&) = delete;
};

// 只返回显示信息、无密钥凭据摘要和保序模型，失败不发布部分目录。
bool extract_provider_catalog(std::string_view config_yaml,
                              ProviderCatalog& out_catalog,
                              std::string* err = nullptr);

} // namespace xctf
