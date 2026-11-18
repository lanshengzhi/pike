#include "pike/session/RunOutcome.hpp"

namespace pike::session {

// Every switch below is exhaustive over its enum and carries no default arm,
// so adding an enum value fails this translation unit under -Werror=switch:
// the mapping must be extended consciously, and the byte-freeze corpus in
// tests/session/RunOutcomeTest.cpp with it.

std::string_view RunOutcomeName(RunOutcome outcome) noexcept {
  switch (outcome) {
    case RunOutcome::kCompleted:
      return "completed";
    case RunOutcome::kAborted:
      return "aborted";
    case RunOutcome::kError:
      return "error";
  }
  return "completed";
}

std::optional<RunOutcome> RunOutcomeFromName(std::string_view name) noexcept {
  if (name == "completed") {
    return RunOutcome::kCompleted;
  }
  if (name == "aborted") {
    return RunOutcome::kAborted;
  }
  if (name == "error") {
    return RunOutcome::kError;
  }
  return std::nullopt;
}

std::string_view FinishReasonName(pike::ai::FinishReason reason) noexcept {
  switch (reason) {
    case pike::ai::FinishReason::kStop:
      return "stop";
    case pike::ai::FinishReason::kLength:
      return "length";
    case pike::ai::FinishReason::kToolCalls:
      return "tool_calls";
    case pike::ai::FinishReason::kContentFilter:
      return "content_filter";
  }
  return "stop";
}

RunOutcome ClassifyRunOutcome(const pike::Error& terminal_error,
                              bool interrupt_requested) noexcept {
  if (interrupt_requested ||
      terminal_error.code == pike::ErrorCode::kCancelled) {
    return RunOutcome::kAborted;
  }
  return RunOutcome::kError;
}

std::string_view PiStopReason(pike::ai::FinishReason reason,
                              RunOutcome outcome) noexcept {
  // The outcome outranks the finish reason: a run the operator ended is
  // aborted and a failed run is an error, whatever the final turn reported.
  switch (outcome) {
    case RunOutcome::kAborted:
      return "aborted";
    case RunOutcome::kError:
      return "error";
    case RunOutcome::kCompleted:
      break;
  }
  // A completed run reports the final turn's own stop reason. A content
  // filter stop is an error-class ending in pi (openai-completions.ts:1577),
  // so a run that completed against a filtered stop still maps to "error".
  switch (reason) {
    case pike::ai::FinishReason::kStop:
      return "stop";
    case pike::ai::FinishReason::kLength:
      return "length";
    case pike::ai::FinishReason::kToolCalls:
      return "toolUse";
    case pike::ai::FinishReason::kContentFilter:
      return "error";
  }
  return "stop";
}

}  // namespace pike::session
