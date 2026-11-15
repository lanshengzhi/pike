#include "InputHistory.hpp"

#include <algorithm>
#include <utility>

namespace pike::tui {
namespace {

bool IsBlank(std::string_view text) {
  for (const char c : text) {
    if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
      return false;
    }
  }
  return true;
}

// Truncates at a UTF-8 code point boundary so a capped entry stays valid.
std::string TruncateEntry(std::string_view entry) {
  if (entry.size() <= InputHistory::kMaxEntryBytes) {
    return std::string{entry};
  }
  std::size_t end = InputHistory::kMaxEntryBytes;
  while (end > 0 &&
         (static_cast<unsigned char>(entry[end]) & 0xC0) == 0x80) {
    --end;
  }
  return std::string{entry.substr(0, end)};
}

}  // namespace

void InputHistory::Add(std::string_view entry) {
  if (entry.empty() || IsBlank(entry)) {
    return;
  }
  std::string value = TruncateEntry(entry);
  if (!entries_.empty() && entries_.back() == value) {
    return;
  }
  if (entries_.size() >= kMaxEntries) {
    entries_.erase(entries_.begin());
  }
  entries_.push_back(std::move(value));
}

void ResetHistoryCursor(HistoryCursor& cursor, const InputHistory& history) {
  cursor.position = history.size();
  cursor.draft.clear();
  cursor.browsing = false;
}

std::optional<std::string> HistoryPrevious(const InputHistory& history,
                                           HistoryCursor& cursor,
                                           std::string_view current_text) {
  if (history.empty()) {
    return std::nullopt;
  }
  if (!cursor.browsing) {
    ResetHistoryCursor(cursor, history);
    cursor.draft = std::string{current_text};
    cursor.browsing = true;
  }
  if (cursor.position == 0) {
    return std::nullopt;
  }
  --cursor.position;
  return history.at(cursor.position);
}

std::optional<std::string> HistoryNext(const InputHistory& history,
                                       HistoryCursor& cursor,
                                       std::string_view /*current_text*/) {
  if (!cursor.browsing) {
    return std::nullopt;
  }
  if (cursor.position + 1 < history.size()) {
    ++cursor.position;
    return history.at(cursor.position);
  }
  if (cursor.position + 1 == history.size()) {
    cursor.position = history.size();
    cursor.browsing = false;
    return cursor.draft;
  }
  return std::nullopt;
}

}  // namespace pike::tui
