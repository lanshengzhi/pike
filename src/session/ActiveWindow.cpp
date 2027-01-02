#include "ActiveWindow.hpp"

#include "SessionInternal.hpp"

#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

namespace pike::session {

namespace detail {

std::optional<std::string_view> FirstKeptId(
    const ConversationRecord& record) noexcept {
  const auto* boundary = std::get_if<CompactionBoundaryRecord>(&record);
  if (boundary == nullptr) return std::nullopt;
  return boundary->first_kept_record_id;
}

}  // namespace detail

ActiveWindow ConversationHistory::ResolveActiveWindow(
    std::span<const ConversationRecord> staged) const {
  std::vector<const HistoryEntry*> branch = ActiveLineage();
  std::erase_if(branch, [](const HistoryEntry* e) { return !e->record; });
  const detail::ActiveWindowSpan span = detail::LocateActiveWindow(
      branch.size(),
      [&](std::size_t i) { return std::string_view{branch[i]->id}; },
      [&](std::size_t i) { return detail::FirstKeptId(*branch[i]->record); });

  ActiveWindow window;
  window.before.reserve(span.start);
  for (std::size_t i = 0; i < span.start; ++i) {
    window.before.push_back(branch[i]->record.get());
  }
  window.records.reserve(branch.size() - span.start + staged.size());
  for (std::size_t i = span.start; i < branch.size(); ++i) {
    if (i == span.boundary) {
      window.boundary =
          std::get_if<CompactionBoundaryRecord>(branch[i]->record.get());
      window.kept_count = window.records.size();
      continue;
    }
    window.records.push_back(
        {.id = branch[i]->id,
         .record = branch[i]->record.get(),
         .turn_id = branch[i]->turn_id ? std::string_view{*branch[i]->turn_id}
                                       : std::string_view{}});
  }
  for (const ConversationRecord& record : staged) {
    window.records.push_back({.id = {}, .record = &record});
  }
  return window;
}

}  // namespace pike::session
