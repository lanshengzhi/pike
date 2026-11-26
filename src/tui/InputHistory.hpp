#pragma once

#include "pike/session/ReadModel.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

// Process-local prompt history for the interactive editor. There is no
// persistence: the history dies with the process.
class InputHistory {
 public:
  static constexpr std::size_t kMaxEntries = 100;
  static constexpr std::size_t kMaxEntryBytes = 8192;

  // Appends a trimmed prompt. Blank entries are ignored; an already-present
  // entry is moved to the newest position; the oldest entry is dropped past
  // kMaxEntries.
  void Add(std::string_view entry);

  // Seeds history with non-empty UserPromptRecord texts from the active session
  // lineage (or all chronological records when lineage is empty), keeping
  // existing process-local history and deduplicating via Add().
  void SeedFromRecords(const pike::session::ReadModelBase& base);

  [[nodiscard]] std::size_t size() const { return entries_.size(); }
  [[nodiscard]] const std::string& at(std::size_t index) const {
    return entries_[index];
  }
  [[nodiscard]] const std::vector<std::string>& entries() const {
    return entries_;
  }
  [[nodiscard]] bool empty() const { return entries_.empty(); }
  void Clear() { entries_.clear(); }

 private:
  std::vector<std::string> entries_{};
};

// Navigation cursor over an InputHistory plus the in-progress draft saved when
// browsing started. `position == history.size()` is the draft slot, so the
// state is fully described by (position, draft, browsing) and testable in
// isolation from the TUI.
struct HistoryCursor {
  std::size_t position{0};
  std::string draft{};
  bool browsing{false};
};

// Returns the cursor to the draft slot for the current history size.
void ResetHistoryCursor(HistoryCursor& cursor, const InputHistory& history);

// Moves one entry older/newer and returns the editor text to display, or
// nullopt when nothing changes. The first HistoryPrevious() saves the current
// editor text as the draft; walking past the newest entry restores it.
[[nodiscard]] std::optional<std::string> HistoryPrevious(
    const InputHistory& history, HistoryCursor& cursor,
    std::string_view current_text);
[[nodiscard]] std::optional<std::string> HistoryNext(
    const InputHistory& history, HistoryCursor& cursor,
    std::string_view current_text);

}  // namespace pike::tui
