#pragma once

#include "pike/session/ConversationRecord.hpp"
#include "pike/session/JournalWriter.hpp"
#include "pike/support/Result.hpp"

#include <absl/container/inlined_vector.h>

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::session {

// Ordered record ids from root to the active cursor.
using Lineage = absl::InlinedVector<RecordId, 1>;

// One node in the in-memory branched conversation tree.
struct HistoryEntry {
  std::string id{};
  std::string parent_id{};
  std::string timestamp{};
  ConversationRecord record{};
};

// Defensive tree projection returned by ConversationHistory::BuildTree(),
// matching pi's SessionTreeNode.
struct SessionTreeNode {
  std::string id{};
  std::string parent_id{};
  std::string timestamp{};
  ConversationRecord record{};
  std::optional<std::string> label{};
  std::string label_timestamp{};
  std::vector<SessionTreeNode> children{};
};

// Model/thinking state reconstructed along the active branch (matching pi's
// getSessionContextSettings).
struct SessionContextSettings {
  std::string provider{};
  std::string model_id{};
  std::string thinking_level{"off"};
};

// In-memory branched tree of Conversation Records plus the active cursor (see
// GLOSSARY.md "Conversation History"). Appending follows the active cursor;
// Fork/MoveCursor re-point it at an earlier record so later appends create a
// sibling branch. ActiveRecords() returns only the selected branch lineage,
// which is exactly what the Context Compiler consumes.
class ConversationHistory {
 public:
  // Not explicit: value members (e.g. SessionCoordinator's Impl::Owned)
  // initialize this via omitted-field copy-initialization, which Clang
  // rejects for explicit constructors.
  ConversationHistory(std::string session_id = {});
  ConversationHistory(ConversationHistory&& other) noexcept;
  ConversationHistory& operator=(ConversationHistory&& other) noexcept;
  ConversationHistory(const ConversationHistory&) = delete;
  ConversationHistory& operator=(const ConversationHistory&) = delete;

  // Creates a new durable session (lazily flushed on first committed record)
  // and an empty history bound to `journal`.
  static Result<ConversationHistory> Create(
      JournalWriter& journal, std::string_view explicit_name = {},
      std::string_view session_id = {}, std::string_view parent_session = {},
      std::string_view explicit_file_path = {});
  // Reloads the persisted tree and active cursor for an existing session id or
  // explicit `.jsonl` file path.
  static Result<ConversationHistory> Load(JournalWriter& journal,
                                          std::string_view session_id_or_path);

  // Commits the record to the bound journal (if any) before mutating the tree.
  [[nodiscard]] Result<std::string> Append(ConversationRecord record);
  [[nodiscard]] Status MoveCursor(std::string_view record_id);
  // Resets the active cursor to empty (before root) so the next Append creates
  // a new root entry (`parentId: null`).
  void ResetCursor() noexcept;
  // Fork is MoveCursor by another name: the next Append branches from here.
  [[nodiscard]] Status Fork(std::string_view record_id);

  [[nodiscard]] std::string_view session_id() const noexcept {
    return session_id_;
  }
  [[nodiscard]] std::string_view session_file() const noexcept {
    return session_file_;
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
    return journal_ != nullptr && journal_->is_persisted();
  }
  [[nodiscard]] bool is_flushed() const noexcept { return session_committed_; }

  // Latest user-defined display name from `session_info` entries (or pending
  // explicit name before first commit).
  [[nodiscard]] std::string SessionName() const;
  // Resolved label for `record_id` from `label` entries, if any.
  [[nodiscard]] std::optional<std::string> LabelFor(
      std::string_view record_id) const;
  // Resolved labels map: target_id -> (label, timestamp).
  [[nodiscard]] const std::unordered_map<std::string,
                                         std::pair<std::string, std::string>>&
  ResolvedLabels() const noexcept {
    return labels_by_id_;
  }

  [[nodiscard]] Lineage LineageIds() const;
  // Single-pass active branch from root to active cursor (non-owning pointers
  // into entries(), valid until the next Append or move/destruction).
  [[nodiscard]] std::vector<const HistoryEntry*> ActiveLineage() const;
  // Walks from `from_id` (or active_cursor if empty) to root, returning entries
  // in root-to-leaf order.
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
  std::string session_file_{};
  SessionHeader header_{};
  std::string active_cursor_{};
  std::vector<HistoryEntry> entries_{};
  std::unordered_map<std::string, std::size_t, TransparentStringHash,
                     std::equal_to<>>
      index_by_id_{};
  std::unordered_map<std::string, std::pair<std::string, std::string>>
      labels_by_id_{};
  JournalWriter* journal_{nullptr};
  std::string pending_name_{};
  bool session_committed_{false};
};

}  // namespace pike::session
