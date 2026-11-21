#pragma once

#include "pike/ai/StreamEvent.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <optional>
#include <string_view>

namespace pike::session {

// Terminal outcome of one Prompt Run, aligned to pi's turn-end activity
// outcome (completed | aborted | error; pi packages/coding-agent/src/core/
// extensions/types.ts:991). Aborted is the operator-interrupted ending, a
// peer of Error and not a failure. `pike::Result` stays two-channel and
// keeps kCancelled as its reserved layer-0 cancellation code; this enum is
// the contract-layer word for how the run ended (ADR-0007).
enum class RunOutcome : std::uint8_t {
  kCompleted = 0,
  kAborted,
  kError,
};

// External vocabulary for one outcome, byte-identical to pi's words.
[[nodiscard]] std::string_view RunOutcomeName(RunOutcome outcome) noexcept;

// Inverse of RunOutcomeName; nullopt for any other spelling.
[[nodiscard]] std::optional<RunOutcome> RunOutcomeFromName(
    std::string_view name) noexcept;

// Wire vocabulary for the structured stop reason of the final assistant
// turn, carried by RunFinished.finish_reason and mapped to pi's stopReason
// on assistant message entries via PiStopReason().
[[nodiscard]] std::string_view FinishReasonName(
    pike::ai::FinishReason reason) noexcept;

// Classifies one Prompt Run's terminal error into the run outcome.
// Cancellation wins over an in-flight real error (pi: anthropic-messages.ts:
// 1168-1169): when the operator interrupted, even a real provider failure
// ends the run aborted, with that error preserved as the outcome's detail.
// The reserved layer-0 code kCancelled is the cancellation encoding, so it
// classifies as aborted even when no interrupt flag was observed.
[[nodiscard]] RunOutcome ClassifyRunOutcome(const pike::Error& terminal_error,
                                            bool interrupt_requested) noexcept;

// Pure TOTAL mapping (finish_reason, outcome) -> pi StopReason (pi
// packages/ai/src/types.ts:497). Every pair resolves to a determined value:
//
//   outcome aborted   -> "aborted"  for every finish_reason (cancellation
//                                        wins; pi anthropic-messages.ts:1169)
//   outcome error     -> "error"    for every finish_reason
//   outcome completed -> the finish reason's own pi value:
//                          stop           -> "stop"
//                          length         -> "length"
//                          tool_calls     -> "toolUse"
//                          content_filter -> "error" (pi maps provider
//                              content-filter stops to the error stop reason,
//                              openai-completions.ts:1577)
//
// "pending" is pi's pre-terminal state and "deferred" a capability pike does
// not implement, so this mapping never produces either (subset premise). The
// full pair corpus is byte-frozen in tests/session/RunOutcomeTest.cpp.
[[nodiscard]] std::string_view PiStopReason(pike::ai::FinishReason reason,
                                            RunOutcome outcome) noexcept;

}  // namespace pike::session
