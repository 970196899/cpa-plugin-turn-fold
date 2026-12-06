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

enum class TurnScanState { BelowThreshold, AtOrAboveThreshold, Indeterminate };
struct TurnScanResult {
    TurnScanState state = TurnScanState::Indeterminate;
    int turns = -1;
};
bool supports_fold_source(std::string_view source_format);
TurnScanResult scan_request_turns(std::string_view source_format, std::string_view raw_body, int trigger_turns);
bool body_cannot_reach_turn_threshold(std::string_view base64_body, int trigger_turns) noexcept;

#ifdef XCTF_TESTING
struct BodyProbe { int decodes = 0, trees = 0; };
extern thread_local BodyProbe test_body_probe;
#endif

FoldResult fold_request_body(std::string_view source_format,
                             std::string_view raw_body,
                             const PluginConfig& cfg);

} // namespace xctf
