#include "RunOutcomeInternal.hpp"

namespace pike::session {

// Every switch below is exhaustive over its enum and carries no default arm,
// so adding an enum value fails this translation unit under -Werror=switch:
// the mapping must be extended consciously alongside Session Coordinator
// outcome contract tests.

RunOutcome ClassifyRunOutcome(const pike::Error& terminal_error,
                              bool interrupt_requested) noexcept {
  if (interrupt_requested ||
      terminal_error.code == pike::ErrorCode::kCancelled) {
    return RunOutcome::kAborted;
  }
  return RunOutcome::kError;
}

std::string_view FormatStopReason(pike::ai::FinishReason reason,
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
  // A completed run reports the final turn's stop reason; content-filter stops
  // classify as "error".
  switch (reason) {
    case pike::ai::FinishReason::kStop:
      return "stop";
    case pike::ai::FinishReason::kLength:
      return "length";
    case pike::ai::FinishReason::kToolCalls:
      return "tool_calls";
    case pike::ai::FinishReason::kContentFilter:
      return "error";
  }
  return "stop";
}

}  // namespace pike::session
