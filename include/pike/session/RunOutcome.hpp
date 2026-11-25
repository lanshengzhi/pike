#pragma once

#include "pike/ai/StreamEvent.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <optional>
#include <string_view>

namespace pike::session {

// Terminal outcome of one Prompt Run (`completed | aborted | error`). Aborted
// is the operator-interrupted ending, a peer of Error and not a failure.
// `pike::Result` stays two-channel and keeps kCancelled as its reserved layer-0
// cancellation code; this enum is the contract-layer word for how the run ended
// (ADR-0003).
enum class RunOutcome : std::uint8_t {
  kCompleted = 0,
  kAborted,
  kError,
};

// External wire vocabulary for one outcome (`completed`, `aborted`, `error`).
[[nodiscard]] std::string_view RunOutcomeName(RunOutcome outcome) noexcept;

// Inverse of RunOutcomeName; nullopt for any other spelling.
[[nodiscard]] std::optional<RunOutcome> RunOutcomeFromName(
    std::string_view name) noexcept;

// Wire vocabulary for the structured finish reason of the final assistant
// turn, carried by RunFinished.finish_reason and mapped to `stop_reason` on
// assistant turn records via FormatStopReason().
[[nodiscard]] std::string_view FinishReasonName(
    pike::ai::FinishReason reason) noexcept;

// Classifies one Prompt Run's terminal error into the run outcome.
// Cancellation wins over an in-flight real error: when the operator
// interrupted, even a real provider failure ends the run aborted, with that
// error preserved as the outcome's detail. The reserved layer-0 code
// kCancelled is the cancellation encoding, so it classifies as aborted even
// when no interrupt flag was observed.
[[nodiscard]] RunOutcome ClassifyRunOutcome(const pike::Error& terminal_error,
                                            bool interrupt_requested) noexcept;

// Pure TOTAL mapping (finish_reason, outcome) -> `stop_reason` on
// AssistantTurnRecord (`snake_case`). Every pair resolves to a determined
// value:
//
//   outcome aborted   -> "aborted"  for every finish_reason (cancellation wins)
//   outcome error     -> "error"    for every finish_reason
//   outcome completed -> the finish reason's wire value:
//                          stop           -> "stop"
//                          length         -> "length"
//                          tool_calls     -> "tool_calls"
//                          content_filter -> "error"
[[nodiscard]] std::string_view FormatStopReason(pike::ai::FinishReason reason,
                                                RunOutcome outcome) noexcept;

}  // namespace pike::session
