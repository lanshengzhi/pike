#pragma once

#include "pike/session/ConversationRecord.hpp"

#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

namespace pike::session {

class ConversationHistory;

namespace detail {

// Non-owning view of one Conversation Record along the active branch plus its
// optional stable journal identity.
struct LineageEntry {
  std::string_view record_id{};
  const ConversationRecord* record{nullptr};
};

// Resolved model-visible window of one branch lineage (GLOSSARY.md "Context
// Compiler", "Compaction Boundary", ADR-0007). Shared by ContextCompiler and
// ContextCompaction so boundary resolution, orphan tool-result protection, and
// bookkeeping filtering cannot drift.
struct ActiveWindow {
  // Index of the newest CompactionBoundaryRecord, or entries.size() if none.
  std::size_t last_boundary{0};
  // First index of the model-visible span: 0 when there is no boundary, or the
  // start of the retained suffix before `last_boundary` (clamped past any
  // earlier boundary and backed up past any leading orphan tool result).
  std::size_t span_start{0};
  // Summary carried by entries[last_boundary], empty when no boundary exists.
  std::string_view previous_summary{};
};

[[nodiscard]] bool IsCompactionBoundary(
    const ConversationRecord& record) noexcept;
[[nodiscard]] bool IsRunOutcome(const ConversationRecord& record) noexcept;
[[nodiscard]] bool IsToolResult(const ConversationRecord& record) noexcept;

// True for records that represent model-visible conversation content: neither
// CompactionBoundaryRecord summaries nor RunOutcomeRecord bookkeeping.
[[nodiscard]] bool IsVisibleContent(const ConversationRecord& record) noexcept;

[[nodiscard]] ActiveWindow ResolveActiveWindow(
    std::span<const LineageEntry> entries) noexcept;

[[nodiscard]] std::vector<LineageEntry> CollectLineageEntries(
    const ConversationHistory& history);

}  // namespace detail
}  // namespace pike::session
