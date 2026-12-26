#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace xctf {

struct GptIdentityReplacement {
    std::string original;
    std::string replacement;
};

struct GptCompatResult {
    std::string body;
    std::string tool_alias;
    std::string error;
    bool changed = false;
};

std::vector<GptIdentityReplacement> default_gpt_identity_replacements();

GptCompatResult rewrite_gpt_compat_request(
    std::string_view raw_body,
    const std::vector<GptIdentityReplacement>& replacements);

GptCompatResult restore_gpt_compat_response(
    std::string_view raw_body,
    std::string_view tool_alias,
    bool stream_chunk);

} // namespace xctf
