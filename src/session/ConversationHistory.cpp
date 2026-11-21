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

ConversationHistory::ConversationHistory(ConversationHistory&& other) noexcept
    : session_id_(std::move(other.session_id_)),
      active_cursor_(std::move(other.active_cursor_)),
      entries_(std::move(other.entries_)),
      index_by_id_(std::move(other.index_by_id_)),
      journal_(std::exchange(other.journal_, nullptr)),
      pending_title_(std::move(other.pending_title_)),
      session_committed_(std::exchange(other.session_committed_, false)) {
  other.session_id_.clear();
  other.active_cursor_.clear();
  other.entries_.clear();
  other.index_by_id_.clear();
  other.pending_title_.clear();
}

ConversationHistory& ConversationHistory::operator=(
    ConversationHistory&& other) noexcept {
  if (this != &other) {
    session_id_ = std::move(other.session_id_);
    active_cursor_ = std::move(other.active_cursor_);
    entries_ = std::move(other.entries_);
    index_by_id_ = std::move(other.index_by_id_);
    journal_ = std::exchange(other.journal_, nullptr);
    pending_title_ = std::move(other.pending_title_);
    session_committed_ = std::exchange(other.session_committed_, false);
    other.session_id_.clear();
    other.active_cursor_.clear();
    other.entries_.clear();
    other.index_by_id_.clear();
    other.pending_title_.clear();
  }
  return *this;
}

Result<ConversationHistory> ConversationHistory::Create(
    JournalWriter& journal, std::string_view title) {
  // Defer the durable session row until the first record commits so a run
  // that aborts early never leaves an empty, listable session behind.
  ConversationHistory history{detail::GenerateId("s-")};
  history.journal_ = &journal;
  history.pending_title_ = std::string{title};
  return history;
}

Result<ConversationHistory> ConversationHistory::Load(
    JournalWriter& journal, std::string_view session_id) {
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snapshot,
                        journal.LoadSession(session_id));
  ConversationHistory history{snapshot.summary.session_id};
  history.journal_ = &journal;
  history.session_committed_ = true;
  history.active_cursor_ = snapshot.summary.active_record_id;
  history.entries_.reserve(snapshot.records.size());
  history.index_by_id_.reserve(snapshot.records.size());
  for (StoredRecord& stored : snapshot.records) {
    const std::size_t index = history.entries_.size();
    history.index_by_id_.emplace(stored.id, index);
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
    if (!session_committed_) {
      PIKE_ASSIGN_OR_RETURN(id, journal_->CreateSessionWithRecord(
                                    session_id_, pending_title_, record));
      session_committed_ = true;
      pending_title_.clear();
    } else {
      PIKE_ASSIGN_OR_RETURN(
          id, journal_->Append(session_id_, active_cursor_, record));
    }
  } else {
    id = detail::GenerateId("r-");
  }

  const std::string parent = active_cursor_;
  const std::size_t index = entries_.size();
  entries_.push_back(HistoryEntry{
      .id = id,
      .parent_id = parent,
      .record = std::move(record),
  });
  index_by_id_.emplace(id, index);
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
  const auto it = index_by_id_.find(record_id);
  if (it == index_by_id_.end() || it->second >= entries_.size()) {
    return nullptr;
  }
  return &entries_[it->second];
}

std::vector<const HistoryEntry*> ConversationHistory::ActiveLineage() const {
  std::vector<const HistoryEntry*> active;
  std::string_view cursor = active_cursor_;
  while (!cursor.empty() && active.size() < entries_.size()) {
    const HistoryEntry* entry = Find(cursor);
    if (entry == nullptr) {
      break;
    }
    active.push_back(entry);
    cursor = entry->parent_id;
  }
  std::reverse(active.begin(), active.end());
  return active;
}

Lineage ConversationHistory::LineageIds() const {
  const std::vector<const HistoryEntry*> active = ActiveLineage();
  Lineage ids;
  ids.reserve(active.size());
  for (const HistoryEntry* entry : active) {
    ids.push_back(entry->id);
  }
  return ids;
}

std::vector<ConversationRecord> ConversationHistory::ActiveRecords() const {
  const std::vector<const HistoryEntry*> active = ActiveLineage();
  std::vector<ConversationRecord> records;
  records.reserve(active.size());
  for (const HistoryEntry* entry : active) {
    records.push_back(entry->record);
  }
  return records;
}

}  // namespace pike::session
