#include "InputHistory.hpp"

#include <algorithm>
#include <utility>
#include <variant>

namespace pike::tui {
namespace {

bool IsAsciiSpace(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string_view TrimAscii(std::string_view text) {
  while (!text.empty() && IsAsciiSpace(text.front())) {
    text.remove_prefix(1);
  }
  while (!text.empty() && IsAsciiSpace(text.back())) {
    text.remove_suffix(1);
  }
  return text;
}

// Truncates at a UTF-8 code point boundary so a capped entry stays valid.
std::string TruncateEntry(std::string_view entry) {
  if (entry.size() <= InputHistory::kMaxEntryBytes) {
    return std::string{entry};
  }
  std::size_t end = InputHistory::kMaxEntryBytes;
  while (end > 0 && (static_cast<unsigned char>(entry[end]) & 0xC0) == 0x80) {
    --end;
  }
  return std::string{entry.substr(0, end)};
}

}  // namespace

void InputHistory::Add(std::string_view entry) {
  const std::string_view trimmed = TrimAscii(entry);
  if (trimmed.empty()) {
    return;
  }
  std::string value = TruncateEntry(trimmed);
  if (const auto it = std::find(entries_.begin(), entries_.end(), value);
      it != entries_.end()) {
    entries_.erase(it);
  }
  while (entries_.size() >= kMaxEntries) {
    entries_.erase(entries_.begin());
  }
  entries_.push_back(std::move(value));
}

void InputHistory::SeedFromRecords(const pike::session::ReadModelBase& base) {
  if (!base.lineage.empty()) {
    for (const pike::session::ReadRecord* rec :
         pike::session::ActiveLineageRecords(base)) {
      if (const auto* prompt =
              std::get_if<pike::session::UserPromptRecord>(&rec->record)) {
        Add(prompt->text);
      }
    }
    return;
  }
  for (const pike::session::ReadRecord& rec : base.records) {
    if (const auto* prompt =
            std::get_if<pike::session::UserPromptRecord>(&rec.record)) {
      Add(prompt->text);
    }
  }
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
