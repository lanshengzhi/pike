#include "ContextWindow.hpp"

#include "pike/session/ConversationHistory.hpp"

#include <variant>

namespace pike::session::detail {

bool IsCompactionBoundary(const ConversationRecord& record) noexcept {
  return std::holds_alternative<CompactionBoundaryRecord>(record);
}

bool IsRunOutcome(const ConversationRecord& record) noexcept {
  return std::holds_alternative<RunOutcomeRecord>(record);
}

bool IsToolResult(const ConversationRecord& record) noexcept {
  return std::holds_alternative<ToolExecutionRecord>(record);
}

bool IsVisibleContent(const ConversationRecord& record) noexcept {
  return !IsCompactionBoundary(record) && !IsRunOutcome(record);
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

  // Resolve the retained suffix. A stable id wins; the durable record count is
  // the fallback for detached in-memory runs, legacy boundaries, or a fork
  // that removed the identified record. Without either, only the summary and
  // records after it stay visible.
  std::size_t kept_start = window.last_boundary;
  bool resolved = false;
  if (!boundary.first_kept_record_id.empty()) {
    for (std::size_t i = 0; i < window.last_boundary; ++i) {
      if (entries[i].record_id == boundary.first_kept_record_id) {
        kept_start = i;
        resolved = true;
        break;
      }
    }
  }
  if (!resolved && boundary.kept_record_count > 0 &&
      boundary.kept_record_count <= window.last_boundary) {
    kept_start = window.last_boundary - boundary.kept_record_count;
  }

  // Never reopen an older boundary summary inside the retained suffix: the
  // model-visible chain is always one summary followed by retained records.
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

  // A retained suffix must not start with an orphan tool result; walking back
  // includes the assistant tool call that produced it without crossing an
  // earlier boundary.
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
