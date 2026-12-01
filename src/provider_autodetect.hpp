#pragma once

#include <string>
#include <string_view>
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

} // namespace xctf
