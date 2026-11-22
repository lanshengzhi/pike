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
        if constexpr (std::is_same_v<T, SystemMessageRecord>) {
          return "system";
        } else if constexpr (std::is_same_v<T, UserPromptRecord>) {
          return "user";
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          return "assistant";
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          return "toolResult";
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          return "bashExecution";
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
        } else if constexpr (std::is_same_v<T, ContextEditRecord>) {
          return "context_edit";
        } else if constexpr (std::is_same_v<T, LabelRecord>) {
          return "label";
        } else if constexpr (std::is_same_v<T, SessionInfoRecord>) {
          return "session_info";
        } else if constexpr (std::is_same_v<T, CustomEntryRecord>) {
          return "custom";
        } else if constexpr (std::is_same_v<T, CustomMessageRecord>) {
          return "custom_message";
        } else if constexpr (std::is_same_v<T, UnknownEntryRecord>) {
          return value.entry_type.empty() ? std::string_view{"unknown"}
                                          : std::string_view{value.entry_type};
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
}

}  // namespace pike::session
