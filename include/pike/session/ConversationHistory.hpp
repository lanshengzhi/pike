#pragma once

#include "pike/session/ConversationRecord.hpp"
#include "pike/support/Result.hpp"

#include <absl/container/inlined_vector.h>

#include <string>
#include <string_view>
#include <vector>

namespace pike::session {

class JournalWriter;

// Ordered record ids from root to the active cursor.
using Lineage = absl::InlinedVector<RecordId, 1>;

// One node in the in-memory branched conversation tree.
struct HistoryEntry {
  std::string id{};
  std::string parent_id{};
  ConversationRecord record{};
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

  // Creates a new durable session and an empty history bound to it.
  static Result<ConversationHistory> Create(JournalWriter& journal,
                                            std::string_view title = {});
  // Reloads the persisted tree and active cursor for an existing session.
  static Result<ConversationHistory> Load(JournalWriter& journal,
                                          std::string_view session_id);

  // Commits the record to the bound journal (if any) before mutating the tree.
  [[nodiscard]] Result<std::string> Append(ConversationRecord record);
  [[nodiscard]] Status MoveCursor(std::string_view record_id);
  // Fork is MoveCursor by another name: the next Append branches from here.
  [[nodiscard]] Status Fork(std::string_view record_id);

  [[nodiscard]] std::string_view session_id() const noexcept {
    return session_id_;
  }
  [[nodiscard]] std::string_view active_cursor() const noexcept {
    return active_cursor_;
  }
  [[nodiscard]] Lineage LineageIds() const;
  [[nodiscard]] std::vector<ConversationRecord> ActiveRecords() const;
  [[nodiscard]] const std::vector<HistoryEntry>& entries() const noexcept {
    return entries_;
  }
  [[nodiscard]] const HistoryEntry* Find(std::string_view record_id) const;

 private:
  std::string session_id_{};
  std::string active_cursor_{};
  std::vector<HistoryEntry> entries_{};
  JournalWriter* journal_{nullptr};
  std::string pending_title_{};
  bool session_committed_{false};
};

}  // namespace pike::session
