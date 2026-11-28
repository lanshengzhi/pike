#include "ConversationHistory.hpp"

#include "GeneratedId.hpp"
#include "JsonlSessionStore.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::session {

ConversationHistory::ConversationHistory()
    : ConversationHistory(std::string{}) {}

ConversationHistory::ConversationHistory(std::string session_id)
    : session_id_(std::move(session_id)) {
  header_.version = kCurrentSessionVersion;
  header_.id = session_id_;
  header_.timestamp = detail::FormatIsoTimestampMs(detail::NowMs());
}

ConversationHistory::ConversationHistory(ConversationHistory&& other) noexcept
    : session_id_(std::move(other.session_id_)),
      session_locator_(std::move(other.session_locator_)),
      header_(std::move(other.header_)),
      active_cursor_(std::move(other.active_cursor_)),
      entries_(std::move(other.entries_)),
      index_by_id_(std::move(other.index_by_id_)),
      labels_by_id_(std::move(other.labels_by_id_)),
      store_(std::exchange(other.store_, nullptr)),
      pending_name_(std::move(other.pending_name_)),
      session_committed_(std::exchange(other.session_committed_, false)) {
  other.session_id_.clear();
  other.session_locator_.clear();
  other.header_ = SessionHeader{};
  other.active_cursor_.clear();
  other.entries_.clear();
  other.index_by_id_.clear();
  other.labels_by_id_.clear();
  other.pending_name_.clear();
}

ConversationHistory& ConversationHistory::operator=(
    ConversationHistory&& other) noexcept {
  if (this != &other) {
    session_id_ = std::move(other.session_id_);
    session_locator_ = std::move(other.session_locator_);
    header_ = std::move(other.header_);
    active_cursor_ = std::move(other.active_cursor_);
    entries_ = std::move(other.entries_);
    index_by_id_ = std::move(other.index_by_id_);
    labels_by_id_ = std::move(other.labels_by_id_);
    store_ = std::exchange(other.store_, nullptr);
    pending_name_ = std::move(other.pending_name_);
    session_committed_ = std::exchange(other.session_committed_, false);
    other.session_id_.clear();
    other.session_locator_.clear();
    other.header_ = SessionHeader{};
    other.active_cursor_.clear();
    other.entries_.clear();
    other.index_by_id_.clear();
    other.labels_by_id_.clear();
    other.pending_name_.clear();
  }
  return *this;
}

Result<ConversationHistory> ConversationHistory::Create(
    JsonlSessionStore& store, std::string_view explicit_name,
    std::string_view session_id, std::string_view parent_session,
    std::string_view cwd_override) {
  std::string id;
  if (!session_id.empty()) {
    if (!IsValidSessionId(session_id)) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "Session id must be non-empty, contain only alphanumeric characters, "
          "'-', '_', and '.', and start and end with an alphanumeric "
          "character");
    }
    id = std::string{session_id};
  } else {
    id = detail::GenerateSessionId();
  }

  // Lazy creation: nothing is written to disk until the first Append() or
  // EnsurePersistedFile().
  ConversationHistory history{id};
  history.store_ = &store;
  history.header_.version = kCurrentSessionVersion;
  history.header_.id = id;
  history.header_.timestamp = detail::FormatIsoTimestampMs(detail::NowMs());
  history.header_.cwd = cwd_override.empty()
                            ? std::string{store.cwd()}
                            : detail::NormalizePath(cwd_override);
  history.header_.parent_session = std::string{parent_session};
  history.pending_name_ = detail::SanitizeSessionName(explicit_name);
  if (store.is_persisted()) {
    history.session_locator_ =
        store.BuildSessionFilePath(id, history.header_.timestamp);
  }
  return history;
}

Status ConversationHistory::EnsurePersistedFile() {
  if (store_ == nullptr || session_committed_) {
    return Ok();
  }
  PIKE_ASSIGN_OR_RETURN(std::string path,
                        store_->EnsureSessionFile(
                            session_id_, {}, header_.parent_session,
                            header_.cwd, header_.timestamp, session_locator_));
  session_committed_ = true;
  if (store_->is_persisted() && !path.empty()) {
    session_locator_ = std::move(path);
  }
  return Ok();
}

Result<ConversationHistory> ConversationHistory::Load(
    JsonlSessionStore& store, std::string_view session_id_or_path) {
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snapshot,
                        store.LoadSession(session_id_or_path));

  ConversationHistory history{snapshot.header.id};
  history.store_ = &store;
  history.session_locator_ =
      store.is_persisted() ? snapshot.summary.path : std::string{};
  history.header_ = std::move(snapshot.header);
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
        .timestamp = std::move(stored.timestamp),
        .record = std::move(stored.record),
    });
    history.UpdateMetadataForEntry(history.entries_.back());
  }
  return history;
}

void ConversationHistory::UpdateMetadataForEntry(const HistoryEntry& entry) {
  if (const auto* lbl = std::get_if<LabelRecord>(&entry.record)) {
    if (lbl->label.has_value() && !lbl->label->empty()) {
      labels_by_id_.insert_or_assign(
          lbl->target_id, std::make_pair(*lbl->label, entry.timestamp));
    } else {
      labels_by_id_.erase(lbl->target_id);
    }
  } else if (std::holds_alternative<SessionInfoRecord>(entry.record)) {
    pending_name_.clear();
  }
}

Result<std::string> ConversationHistory::Append(ConversationRecord record) {
  const std::array<ConversationRecord, 1> single{std::move(record)};
  PIKE_ASSIGN_OR_RETURN(std::vector<std::string> ids, AppendBatch(single));
  return ids.empty() ? std::string{} : std::move(ids.back());
}

Result<std::vector<std::string>> ConversationHistory::AppendBatch(
    std::span<const ConversationRecord> records) {
  if (records.empty()) {
    return std::vector<std::string>{};
  }

  std::vector<ConversationRecord> with_name;
  std::span<const ConversationRecord> effective = records;
  bool prepended_name = false;
  if (!session_committed_ && !pending_name_.empty() &&
      !std::holds_alternative<SessionInfoRecord>(records.front())) {
    with_name.reserve(records.size() + 1);
    with_name.emplace_back(SessionInfoRecord{.name = pending_name_});
    with_name.insert(with_name.end(), records.begin(), records.end());
    effective = with_name;
    pending_name_.clear();
    prepended_name = true;
  }

  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());
  std::vector<std::string> ids;
  ids.reserve(effective.size());

  if (store_ != nullptr) {
    if (!session_committed_) {
      if (std::holds_alternative<SessionInfoRecord>(effective.front())) {
        pending_name_.clear();
      }
      if (effective.size() == 1) {
        PIKE_ASSIGN_OR_RETURN(
            std::string single_id,
            store_->CreateSessionWithRecord(session_id_, {}, effective.front(),
                                            header_.parent_session, {}, ts,
                                            header_.cwd, session_locator_));
        session_committed_ = true;
        if (store_->is_persisted()) {
          if (auto p = store_->FindFileForSessionId(session_id_);
              p.has_value()) {
            session_locator_ = std::move(*p);
          }
        }
        ids.push_back(std::move(single_id));
      } else {
        PIKE_TRY(EnsurePersistedFile());
        PIKE_ASSIGN_OR_RETURN(
            ids, store_->AppendBatch(session_id_, active_cursor_, effective));
      }
    } else if (effective.size() == 1) {
      PIKE_ASSIGN_OR_RETURN(std::string single_id,
                            store_->Append(session_id_, active_cursor_,
                                           effective.front(), {}, ts));
      ids.push_back(std::move(single_id));
    } else {
      PIKE_ASSIGN_OR_RETURN(
          ids, store_->AppendBatch(session_id_, active_cursor_, effective));
    }
  } else {
    for (std::size_t r = 0; r < effective.size(); ++r) {
      std::string id;
      for (int i = 0; i < 100; ++i) {
        std::string candidate = detail::GenerateShortHexId();
        if (!index_by_id_.contains(candidate) &&
            std::find(ids.begin(), ids.end(), candidate) == ids.end()) {
          id = std::move(candidate);
          break;
        }
      }
      if (id.empty()) {
        id = detail::GenerateSessionId();
      }
      ids.push_back(std::move(id));
    }
  }

  entries_.reserve(entries_.size() + effective.size());
  index_by_id_.reserve(index_by_id_.size() + effective.size());
  std::string parent = active_cursor_;
  for (std::size_t i = 0; i < effective.size(); ++i) {
    const std::size_t index = entries_.size();
    entries_.push_back(HistoryEntry{
        .id = ids[i],
        .parent_id = parent,
        .timestamp = ts,
        .record = effective[i],
    });
    index_by_id_.emplace(ids[i], index);
    UpdateMetadataForEntry(entries_.back());
    parent = ids[i];
  }
  active_cursor_ = std::move(parent);

  if (prepended_name && ids.size() == records.size() + 1) {
    ids.erase(ids.begin());
  }
  return ids;
}

Status ConversationHistory::MoveCursor(std::string_view record_id) {
  if (record_id.empty()) {
    ResetCursor();
    return Ok();
  }
  if (Find(record_id) == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "record '" + std::string{record_id} +
                    "' is not part of this conversation history");
  }
  active_cursor_ = std::string{record_id};
  return Ok();
}

void ConversationHistory::ResetCursor() noexcept { active_cursor_.clear(); }

Status ConversationHistory::Fork(std::string_view record_id) {
  return MoveCursor(record_id);
}

std::string ConversationHistory::SessionName() const {
  for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
    if (const auto* info = std::get_if<SessionInfoRecord>(&it->record)) {
      return detail::SanitizeSessionName(info->name.value_or(""));
    }
  }
  return pending_name_;
}

std::optional<std::string> ConversationHistory::LabelFor(
    std::string_view record_id) const {
  const auto it = labels_by_id_.find(std::string{record_id});
  if (it == labels_by_id_.end()) {
    return std::nullopt;
  }
  return it->second.first;
}

const HistoryEntry* ConversationHistory::Find(
    std::string_view record_id) const {
  const auto it = index_by_id_.find(record_id);
  if (it == index_by_id_.end() || it->second >= entries_.size()) {
    return nullptr;
  }
  return &entries_[it->second];
}

std::vector<const HistoryEntry*> ConversationHistory::BranchLineage(
    std::string_view from_id) const {
  std::vector<const HistoryEntry*> active;
  std::string_view cursor = from_id;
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

std::vector<const HistoryEntry*> ConversationHistory::ActiveLineage() const {
  return BranchLineage(active_cursor_);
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

std::vector<SessionTreeNode> ConversationHistory::BuildTree() const {
  std::unordered_map<std::string_view, std::vector<std::size_t>> children_by_id;
  std::vector<std::size_t> root_indices;
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    const HistoryEntry& entry = entries_[i];
    if (entry.parent_id.empty() || entry.parent_id == entry.id ||
        Find(entry.parent_id) == nullptr) {
      root_indices.push_back(i);
    } else {
      children_by_id[entry.parent_id].push_back(i);
    }
  }

  auto build_node = [&](auto&& self, std::size_t idx) -> SessionTreeNode {
    const HistoryEntry& entry = entries_[idx];
    SessionTreeNode node;
    node.id = entry.id;
    node.parent_id = entry.parent_id;
    node.timestamp = entry.timestamp;
    node.record = entry.record;
    if (const auto it = labels_by_id_.find(entry.id);
        it != labels_by_id_.end()) {
      node.label = it->second.first;
      node.label_timestamp = it->second.second;
    }
    if (const auto it = children_by_id.find(entry.id);
        it != children_by_id.end()) {
      std::vector<std::size_t> kids = it->second;
      std::stable_sort(kids.begin(), kids.end(),
                       [&](std::size_t a, std::size_t b) {
                         return entries_[a].timestamp < entries_[b].timestamp;
                       });
      node.children.reserve(kids.size());
      for (const std::size_t kid : kids) {
        node.children.push_back(self(self, kid));
      }
    }
    return node;
  };

  std::vector<SessionTreeNode> roots;
  roots.reserve(root_indices.size());
  for (const std::size_t root_idx : root_indices) {
    roots.push_back(build_node(build_node, root_idx));
  }
  return roots;
}

SessionContextSettings ConversationHistory::ContextSettings() const {
  SessionContextSettings settings;
  for (const HistoryEntry* entry : ActiveLineage()) {
    if (const auto* thinking =
            std::get_if<ThinkingLevelChangeRecord>(&entry->record)) {
      settings.thinking_level = thinking->thinking_level;
    } else if (const auto* mc =
                   std::get_if<ModelChangeRecord>(&entry->record)) {
      if (!mc->provider.empty()) {
        settings.provider = mc->provider;
      }
      if (!mc->model_id.empty()) {
        settings.model_id = mc->model_id;
      }
    } else if (const auto* asst =
                   std::get_if<AssistantTurnRecord>(&entry->record)) {
      if (!asst->provider.empty()) {
        settings.provider = asst->provider;
      }
      if (!asst->model.empty()) {
        settings.model_id = asst->model;
      }
      if (!asst->thinking_level.empty()) {
        settings.thinking_level = asst->thinking_level;
      }
    }
  }
  return settings;
}

}  // namespace pike::session
