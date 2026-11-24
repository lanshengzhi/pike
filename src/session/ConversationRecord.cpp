#include "pike/session/ConversationRecord.hpp"

#include "pike/support/AlwaysFalse.hpp"

#include <type_traits>
#include <variant>

namespace pike::session {

std::string_view ConversationRecordKind(
    const ConversationRecord& record) noexcept {
  return std::visit(
      [](const auto& value) -> std::string_view {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, SessionGenesisRecord>) {
          return "session_genesis";
        } else if constexpr (std::is_same_v<T, RuntimeContextDeltaRecord>) {
          return "runtime_context_delta";
        } else if constexpr (std::is_same_v<T, UserPromptRecord>) {
          return "user";
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          return "assistant";
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          return "tool_result";
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          return "bash_execution";
        } else if constexpr (std::is_same_v<T, ModelChangeRecord>) {
          return "model_change";
        } else if constexpr (std::is_same_v<T, ThinkingLevelChangeRecord>) {
          return "thinking_level_change";
        } else if constexpr (std::is_same_v<T, UsageRecord>) {
          return "usage";
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          return "branch_summary";
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          return "compaction";
        } else if constexpr (std::is_same_v<T, LabelRecord>) {
          return "label";
        } else if constexpr (std::is_same_v<T, SessionInfoRecord>) {
          return "session_info";
        } else if constexpr (std::is_same_v<T, CheckpointRecord>) {
          return "checkpoint";
        } else if constexpr (std::is_same_v<T, SubagentExecutionRecord>) {
          return "subagent_execution";
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
}

}  // namespace pike::session
