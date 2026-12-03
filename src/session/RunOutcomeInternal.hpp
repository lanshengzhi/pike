#pragma once

#include "pike/ai/StreamEvent.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/support/Result.hpp"

#include <string_view>

namespace pike::session {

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
