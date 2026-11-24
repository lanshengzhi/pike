#include "ContextWindow.hpp"

#include "ConversationHistory.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <type_traits>
#include <variant>
#include <vector>

namespace pike::session::detail {

bool IsCompactionBoundary(const ConversationRecord& record) noexcept {
  return std::holds_alternative<CompactionBoundaryRecord>(record);
}

bool IsAbortedOrErrorAssistant(const ConversationRecord& record) noexcept {
  if (const auto* asst = std::get_if<AssistantTurnRecord>(&record)) {
    return asst->stop_reason == "aborted" || asst->stop_reason == "error";
  }
  return false;
}

bool IsToolResult(const ConversationRecord& record) noexcept {
  return std::holds_alternative<ToolExecutionRecord>(record);
}

bool IsVisibleContent(const ConversationRecord& record) noexcept {
  return std::visit(
      [](const auto& value) -> bool {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, UserPromptRecord> ||
                      std::is_same_v<T, ToolExecutionRecord> ||
                      std::is_same_v<T, SubagentExecutionRecord>) {
          return true;
        } else if constexpr (std::is_same_v<T, RuntimeContextDeltaRecord>) {
          return !value.content.empty();
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          return value.stop_reason != "aborted" && value.stop_reason != "error";
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          return !value.exclude_from_context;
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          return !value.summary.empty();
        } else if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, CompactionBoundaryRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord> ||
                             std::is_same_v<T, CheckpointRecord>) {
          return false;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
}

ActiveWindow ResolveActiveWindow(
    std::span<const LineageEntry> entries) noexcept {
  const std::size_t count = entries.size();
  ActiveWindow window{.last_boundary = count, .span_start = 0};

  for (std::size_t i = count; i > 0; --i) {
    if (IsCompactionBoundary(*entries[i - 1].record)) {
      window.last_boundary = i - 1;
      break;
    }
  }

  if (window.last_boundary == count) {
    return window;
  }

  const auto& boundary =
      std::get<CompactionBoundaryRecord>(*entries[window.last_boundary].record);
  window.previous_summary = boundary.summary;

  std::size_t kept_start = window.last_boundary;
  bool resolved = false;
  if (!boundary.first_kept_record_id.empty()) {
    if (!entries[window.last_boundary].record_id.empty() &&
        boundary.first_kept_record_id ==
            entries[window.last_boundary].record_id) {
      kept_start = window.last_boundary;
      resolved = true;
    } else {
      for (std::size_t i = 0; i < window.last_boundary; ++i) {
        if (entries[i].record_id == boundary.first_kept_record_id) {
          kept_start = i;
          resolved = true;
          break;
        }
      }
    }
  }
  if (!resolved && boundary.kept_record_count > 0 &&
      boundary.kept_record_count <= window.last_boundary) {
    kept_start = window.last_boundary - boundary.kept_record_count;
  }

  std::size_t min_start = 0;
  for (std::size_t i = window.last_boundary; i > 0; --i) {
    if (IsCompactionBoundary(*entries[i - 1].record)) {
      min_start = i;
      if (kept_start < min_start) {
        kept_start = min_start;
      }
      break;
    }
  }

  // Never begin a retained suffix with an orphan tool result.
  while (kept_start > min_start && kept_start < window.last_boundary &&
         IsToolResult(*entries[kept_start].record)) {
    --kept_start;
  }

  window.span_start = kept_start;
  return window;
}

std::vector<LineageEntry> CollectLineageEntries(
    const ConversationHistory& history) {
  const std::vector<const HistoryEntry*> active = history.ActiveLineage();
  std::vector<LineageEntry> entries;
  entries.reserve(active.size());
  for (const HistoryEntry* entry : active) {
    entries.push_back(LineageEntry{
        .record_id = entry->id,
        .record = &entry->record,
    });
  }
  return entries;
}

}  // namespace pike::session::detail
