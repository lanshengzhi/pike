#pragma once

#include "pike/ai/StreamEvent.hpp"
#include "pike/session/ConversationRecord.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace pike::session {

class ConversationHistory;

namespace detail {

struct LineageEntry {
  std::string_view record_id{};
  const ConversationRecord* record{nullptr};
};

struct ActiveWindow {
  // Index of the newest CompactionBoundaryRecord, or entries.size() if none.
  std::size_t last_boundary{0};
  // First index of the model-visible span: 0 when there is no boundary, or the
  // start of the retained suffix before `last_boundary`.
  std::size_t span_start{0};
  // Summary carried by entries[last_boundary], empty when no boundary exists.
  std::string_view previous_summary{};
};

[[nodiscard]] bool IsCompactionBoundary(
    const ConversationRecord& record) noexcept;
[[nodiscard]] bool IsAbortedOrErrorAssistant(
    const ConversationRecord& record) noexcept;
[[nodiscard]] bool IsToolResult(const ConversationRecord& record) noexcept;
[[nodiscard]] bool IsVisibleContent(const ConversationRecord& record) noexcept;

[[nodiscard]] ActiveWindow ResolveActiveWindow(
    std::span<const LineageEntry> entries) noexcept;

[[nodiscard]] std::vector<LineageEntry> CollectLineageEntries(
    const ConversationHistory& history);

[[nodiscard]] inline std::int64_t CalculateContextTokens(
    const pike::ai::TokenUsage& u) noexcept {
  return u.total_tokens > 0
             ? u.total_tokens
             : (u.input + u.output + u.cache_read + u.cache_write);
}

}  // namespace detail
}  // namespace pike::session
