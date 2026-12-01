#pragma once

#include <string>
#include <string_view>

#include "config.hpp"

namespace xctf {

enum class FoldStatus {
    Unchanged,
    Folded,
    ParseError
};

struct FoldResult {
    FoldStatus status = FoldStatus::Unchanged;
    std::string body;
    std::string error;
    int total_turns = 0;
    int folded_turns = 0;
};

FoldResult fold_request_body(std::string_view source_format,
                             std::string_view raw_body,
                             const PluginConfig& cfg);

} // namespace xctf
