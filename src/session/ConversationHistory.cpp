#include "pike/session/ConversationHistory.hpp"

#include "GeneratedId.hpp"
#include "pike/session/JournalWriter.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::session {

ConversationHistory::ConversationHistory(std::string session_id)
    : session_id_(std::move(session_id)) {}

Result<ConversationHistory> ConversationHistory::Create(
    JournalWriter& journal, std::string_view title) {
  PIKE_ASSIGN_OR_RETURN(std::string session_id,
                        journal.CreateSession(title));
  ConversationHistory history{std::move(session_id)};
  history.journal_ = &journal;
  return history;
}

Result<ConversationHistory> ConversationHistory::Load(
    JournalWriter& journal, std::string_view session_id) {
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snapshot,
                        journal.LoadSession(session_id));
  ConversationHistory history{snapshot.summary.session_id};
  history.journal_ = &journal;
  history.active_cursor_ = snapshot.summary.active_record_id;
  history.entries_.reserve(snapshot.records.size());
  for (StoredRecord& stored : snapshot.records) {
    history.entries_.push_back(HistoryEntry{
        .id = std::move(stored.id),
        .parent_id = std::move(stored.parent_id),
        .record = std::move(stored.record),
    });
  }
  return history;
}

Result<std::string> ConversationHistory::Append(ConversationRecord record) {
  std::string id;
  if (journal_ != nullptr) {
    PIKE_ASSIGN_OR_RETURN(
        id, journal_->Append(session_id_, active_cursor_, record));
  } else {
    id = detail::GenerateId("r-");
  }

  const std::string parent = active_cursor_;
  entries_.push_back(HistoryEntry{
      .id = id,
      .parent_id = parent,
      .record = std::move(record),
  });
  active_cursor_ = id;
  return id;
}

Status ConversationHistory::MoveCursor(std::string_view record_id) {
  if (Find(record_id) == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "record '" + std::string{record_id} +
                    "' is not part of this conversation history");
  }
  if (journal_ != nullptr) {
    PIKE_TRY(journal_->SetActiveCursor(session_id_, record_id));
  }
  active_cursor_ = std::string{record_id};
  return Ok();
}

Status ConversationHistory::Fork(std::string_view record_id) {
  return MoveCursor(record_id);
}

const HistoryEntry* ConversationHistory::Find(
    std::string_view record_id) const {
  for (const HistoryEntry& entry : entries_) {
    if (entry.id == record_id) {
      return &entry;
    }
  }
  return nullptr;
}

std::vector<std::string> ConversationHistory::LineageIds() const {
  std::vector<std::string> ids;
  std::string cursor = active_cursor_;
  while (!cursor.empty() && ids.size() <= entries_.size()) {
    const HistoryEntry* entry = Find(cursor);
    if (entry == nullptr) {
      break;
    }
    ids.push_back(entry->id);
    cursor = entry->parent_id;
  }
  std::reverse(ids.begin(), ids.end());
  return ids;
}

std::vector<ConversationRecord> ConversationHistory::ActiveRecords() const {
  std::vector<ConversationRecord> records;
  for (const std::string& id : LineageIds()) {
    const HistoryEntry* entry = Find(id);
    if (entry != nullptr) {
      records.push_back(entry->record);
    }
  }
  return records;
}

}  // namespace pike::session
