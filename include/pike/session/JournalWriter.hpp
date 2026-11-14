#pragma once

#include "pike/session/ConversationRecord.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace pike::session {

// Listing projection for `pike sessions`.
struct SessionSummary {
  std::string session_id{};
  std::int64_t created_ms{0};
  std::int64_t updated_ms{0};
  std::size_t record_count{0};
  std::string active_record_id{};
  std::string title{};
};

// One durable Conversation Record as committed to the journal.
struct StoredRecord {
  std::string id{};
  std::string parent_id{};
  std::int64_t seq{0};
  std::int64_t created_ms{0};
  ConversationRecord record{};
};

struct SessionSnapshot {
  SessionSummary summary{};
  std::vector<StoredRecord> records{};
};

// Resolves PIKE_SESSION_DB, then $XDG_DATA_HOME/pike/sessions.db, then
// $HOME/.local/share/pike/sessions.db. Fails when none is available.
[[nodiscard]] Result<std::string> DefaultSessionDatabasePath();

// Single-ordered SQLite WAL persistence sink (see GLOSSARY.md "Journal
// Writer"). All writes use BEGIN IMMEDIATE so a single writer retains strict
// record ordering while concurrent readers keep their WAL snapshots.
//
// <sqlite3.h> is confined to the .cpp (AGENTS.md rule 2).
class JournalWriter {
 public:
  static Result<JournalWriter> Open(std::string_view db_path);

  JournalWriter(JournalWriter&&) noexcept;
  JournalWriter& operator=(JournalWriter&&) noexcept;
  ~JournalWriter();
  JournalWriter(const JournalWriter&) = delete;
  JournalWriter& operator=(const JournalWriter&) = delete;

  [[nodiscard]] Result<std::string> CreateSession(std::string_view title = {});
  // Commits one record in strict sequence and advances the session's active
  // cursor atomically. Empty parent_record_id marks a root record.
  [[nodiscard]] Result<std::string> Append(
      std::string_view session_id, std::string_view parent_record_id,
      const ConversationRecord& record);
  [[nodiscard]] Status SetActiveCursor(std::string_view session_id,
                                       std::string_view record_id);

  [[nodiscard]] Result<std::vector<SessionSummary>> ListSessions() const;
  [[nodiscard]] Result<SessionSnapshot> LoadSession(
      std::string_view session_id) const;
  [[nodiscard]] Result<std::string> JournalMode() const;

  [[nodiscard]] std::string_view path() const noexcept;

 private:
  struct Impl;
  explicit JournalWriter(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::session
