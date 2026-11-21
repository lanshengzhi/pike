#pragma once

#include "pike/session/ConversationRecord.hpp"
#include "pike/support/Result.hpp"

#include <absl/container/inlined_vector.h>

#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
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
  // Single-pass active branch from root to active cursor (non-owning pointers
  // into entries(), valid until the next Append or move/destruction).
  [[nodiscard]] std::vector<const HistoryEntry*> ActiveLineage() const;
  [[nodiscard]] std::vector<ConversationRecord> ActiveRecords() const;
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

  std::string session_id_{};
  std::string active_cursor_{};
  std::vector<HistoryEntry> entries_{};
  std::unordered_map<std::string, std::size_t, TransparentStringHash,
                     std::equal_to<>>
      index_by_id_{};
  JournalWriter* journal_{nullptr};
  std::string pending_title_{};
  bool session_committed_{false};
};

}  // namespace pike::session
