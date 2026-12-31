#pragma once

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace xctf {

struct GptIdentityReplacement {
    std::string original;
    std::string replacement;
};

using GptToolAliases = std::unordered_map<std::string, std::string>;

struct GptCompatResult {
    std::string body;
    GptToolAliases tool_aliases; // 本次实际别名 → 客户端原名
    std::string error;
    bool changed = false;
};

std::vector<GptIdentityReplacement> default_gpt_identity_replacements();

GptCompatResult rewrite_gpt_compat_request(
    std::string_view raw_body,
    const std::vector<GptIdentityReplacement>& replacements,
    bool built_in_site);

GptCompatResult restore_gpt_compat_response(
    std::string_view raw_body,
    const GptToolAliases& aliases,
    bool stream_chunk);

} // namespace xctf
