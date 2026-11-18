#include "pike/session/ConversationRecord.hpp"

namespace pike::session {

std::string_view ConversationRecordKind(
    const ConversationRecord& record) noexcept {
  if (std::holds_alternative<UserPromptRecord>(record)) {
    return "user_prompt";
  }
  if (std::holds_alternative<AssistantTurnRecord>(record)) {
    return "assistant_turn";
  }
  if (std::holds_alternative<ToolExecutionRecord>(record)) {
    return "tool_execution";
  }
  if (std::holds_alternative<UserBashRecord>(record)) {
    return "user_bash";
  }
  if (std::holds_alternative<BranchSummaryRecord>(record)) {
    return "branch_summary";
  }
  if (std::holds_alternative<CompactionBoundaryRecord>(record)) {
    return "compaction_boundary";
  }
  return "run_outcome";
}

}  // namespace pike::session
