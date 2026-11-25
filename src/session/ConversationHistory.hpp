#pragma once

#include "SqliteSessionStore.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/support/Result.hpp"

#include <absl/container/inlined_vector.h>

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::session {

using Lineage = absl::InlinedVector<RecordId, 1>;

struct HistoryEntry {
  std::string id{};
  std::string parent_id{};
  std::string timestamp{};
  ConversationRecord record{};
};

struct SessionTreeNode {
  std::string id{};
  std::string parent_id{};
  std::string timestamp{};
  ConversationRecord record{};
  std::optional<std::string> label{};
  std::string label_timestamp{};
  std::vector<SessionTreeNode> children{};
};

struct SessionContextSettings {
  std::string provider{};
  std::string model_id{};
  std::string thinking_level{"off"};
};

// In-memory branched tree of Conversation Records plus the active cursor bound
// to `SqliteSessionStore` (or detached for pure unit tests).
class ConversationHistory {
 public:
  ConversationHistory();
  explicit ConversationHistory(std::string session_id);
  ~ConversationHistory() = default;
  ConversationHistory(ConversationHistory&& other) noexcept;
  ConversationHistory& operator=(ConversationHistory&& other) noexcept;
  ConversationHistory(const ConversationHistory&) = delete;
  ConversationHistory& operator=(const ConversationHistory&) = delete;

  static Result<ConversationHistory> Create(
      SqliteSessionStore& store, std::string_view explicit_name = {},
      std::string_view session_id = {}, std::string_view parent_session = {},
      std::string_view cwd_override = {}, std::string_view agent_role = "root",
      std::string_view worktree_path = {});

  static Result<ConversationHistory> Load(
      SqliteSessionStore& store, std::string_view session_id_or_locator);

  [[nodiscard]] Status EnsurePersistedRow();
  [[nodiscard]] Result<std::string> Append(ConversationRecord record);
  [[nodiscard]] Result<std::vector<std::string>> AppendBatch(
      std::span<const ConversationRecord> records);
  [[nodiscard]] Status MoveCursor(std::string_view record_id);
  void ResetCursor() noexcept;
  [[nodiscard]] Status Fork(std::string_view record_id);

  [[nodiscard]] std::string_view session_id() const noexcept {
    return session_id_;
  }
  [[nodiscard]] std::string_view session_locator() const noexcept {
    return session_locator_;
  }
  [[nodiscard]] std::string_view cwd() const noexcept { return header_.cwd; }
  [[nodiscard]] std::string_view parent_session() const noexcept {
    return header_.parent_session;
  }
  [[nodiscard]] const SessionHeader& header() const noexcept { return header_; }
  [[nodiscard]] std::string_view active_cursor() const noexcept {
    return active_cursor_;
  }
  [[nodiscard]] bool is_persisted() const noexcept {
    return store_ != nullptr && store_->is_persisted();
  }
  [[nodiscard]] bool is_flushed() const noexcept { return session_committed_; }

  [[nodiscard]] std::string SessionName() const;
  [[nodiscard]] std::optional<std::string> LabelFor(
      std::string_view record_id) const;
  [[nodiscard]] const std::unordered_map<std::string,
                                         std::pair<std::string, std::string>>&
  ResolvedLabels() const noexcept {
    return labels_by_id_;
  }

  [[nodiscard]] Lineage LineageIds() const;
  [[nodiscard]] std::vector<const HistoryEntry*> ActiveLineage() const;
  [[nodiscard]] std::vector<const HistoryEntry*> BranchLineage(
      std::string_view from_id) const;
  [[nodiscard]] std::vector<ConversationRecord> ActiveRecords() const;
  [[nodiscard]] std::vector<SessionTreeNode> BuildTree() const;
  [[nodiscard]] SessionContextSettings ContextSettings() const;
  [[nodiscard]] const std::vector<HistoryEntry>& entries() const noexcept {
    return entries_;
  }
  [[nodiscard]] const HistoryEntry* Find(std::string_view record_id) const;

 private:
  struct TransparentStringHash {
    using is_transparent = void;  // NOLINT(readability-identifier-naming)
    std::size_t operator()(std::string_view value) const noexcept {
      return std::hash<std::string_view>{}(value);
    }
  };

  void UpdateMetadataForEntry(const HistoryEntry& entry);

  std::string session_id_{};
  std::string session_locator_{};
  SessionHeader header_{};
  std::string active_cursor_{};
  std::vector<HistoryEntry> entries_{};
  std::unordered_map<std::string, std::size_t, TransparentStringHash,
                     std::equal_to<>>
      index_by_id_{};
  std::unordered_map<std::string, std::pair<std::string, std::string>>
      labels_by_id_{};
  SqliteSessionStore* store_{nullptr};
  std::string pending_name_{};
  bool session_committed_{false};
};

}  // namespace pike::session
