#pragma once

#include "pike/session/ConversationRecord.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::session {

struct SessionHeader {
  int version{1};
  std::string id{};
  std::string timestamp{};
  std::string cwd{};
  std::string parent_session{};
  std::string agent_role{"root"};
  std::string worktree_path{};
  std::string name{};
  bool operator==(const SessionHeader&) const = default;
};

struct StoredRecord {
  std::string id{};
  std::string parent_id{};
  std::int64_t seq{0};
  std::string timestamp{};
  std::int64_t created_at_ms{0};
  ConversationRecord record{};
};

struct SessionSnapshot {
  SessionHeader header{};
  SessionSummary summary{};
  std::vector<StoredRecord> records{};
};

namespace detail {

[[nodiscard]] std::string NormalizePath(std::string_view raw,
                                        std::string_view base_cwd = {});
[[nodiscard]] bool PathsEqual(std::string_view a, std::string_view b);
[[nodiscard]] std::string CurrentWorkingDirectory();
[[nodiscard]] std::string SanitizeSessionName(std::string_view name);
void SortSummaries(std::vector<SessionSummary>& summaries);

// Serializes one ConversationRecord entry as a compact `pike_session_v1` JSON
// object line (no trailing newline).
[[nodiscard]] std::string SerializeRecordJsonObject(
    std::string_view id, std::string_view parent_id, std::string_view timestamp,
    const ConversationRecord& record);

}  // namespace detail

// Embedded SQLite WAL + FTS5 session store (`<sqlite3.h>` strictly confined to
// `SqliteSessionStore.cpp`). Supports `:memory:`, `<data_dir>/pike.db`, and
// isolated `<session_dir>/pike.db` with lazy file creation on first write,
// branched DAG record trees, full-text search, and `pike_session_v1` JSONL
// export/import (ADR-0001).
class SqliteSessionStore {
 public:
  ~SqliteSessionStore();
  SqliteSessionStore(SqliteSessionStore&&) noexcept;
  SqliteSessionStore& operator=(SqliteSessionStore&&) noexcept;
  SqliteSessionStore(const SqliteSessionStore&) = delete;
  SqliteSessionStore& operator=(const SqliteSessionStore&) = delete;

  // Creates an ephemeral `:memory:` SQLite store (`is_persisted() == false`).
  [[nodiscard]] static SqliteSessionStore InMemory(std::string_view cwd = {});

  // Binds a persistent SQLite store at `db_path_or_dir` (`.../pike.db` if a
  // directory path is given). Lazy: creates no directory or file until the
  // first mutating call.
  [[nodiscard]] static Result<SqliteSessionStore> Open(
      std::string_view db_path_or_dir, std::string_view cwd = {});

  [[nodiscard]] bool is_persisted() const noexcept;
  [[nodiscard]] std::string_view db_path() const noexcept;
  [[nodiscard]] std::string_view session_dir() const noexcept;
  [[nodiscard]] std::string_view cwd() const noexcept;
  [[nodiscard]] std::string LocatorFor(std::string_view session_id) const;

  // Ensures a session row exists in `sessions` before any record is appended
  // (used by subagent orchestration so parent/role/worktree metadata is
  // immediately queryable while the child is streaming).
  [[nodiscard]] Status EnsureSessionRow(
      std::string_view session_id, std::string_view explicit_name = {},
      std::string_view parent_session = {},
      std::string_view workspace_override = {},
      std::string_view agent_role = "root",
      std::string_view worktree_path = {});

  // Commits a new session row and its initial record in a single transaction.
  [[nodiscard]] Result<std::string> CreateSessionWithRecord(
      std::string_view session_id, std::string_view explicit_name,
      const ConversationRecord& record, std::string_view parent_session = {},
      std::string_view record_id_override = {},
      std::string_view timestamp_iso = {},
      std::string_view workspace_override = {},
      std::string_view agent_role = "root",
      std::string_view worktree_path = {});

  // Appends a record to an existing session, updating `active_cursor_id`,
  // `updated_at_ms`, `title`/`name`, and `records_fts`.
  [[nodiscard]] Result<std::string> Append(
      std::string_view session_id, std::string_view parent_id,
      const ConversationRecord& record,
      std::string_view record_id_override = {},
      std::string_view timestamp_iso = {});

  // Commits a linear chain of records starting from `initial_parent_id` inside
  // a single `BEGIN IMMEDIATE ... COMMIT` transaction and returns the allocated
  // record IDs in order.
  [[nodiscard]] Result<std::vector<std::string>> AppendBatch(
      std::string_view session_id, std::string_view initial_parent_id,
      std::span<const ConversationRecord> records);

  // Updates `sessions.active_cursor_id` when switching branches or forking
  // within a session.
  [[nodiscard]] Status UpdateActiveCursor(std::string_view session_id,
                                          std::string_view active_cursor_id);

  // Loads a persisted session by exact ID, prefix, `<db>#<id>` locator, or
  // external `.jsonl` file (importing into this store if `.jsonl`).
  [[nodiscard]] Result<SessionSnapshot> LoadSession(
      std::string_view session_id_or_locator);

  // Lists sessions in this database (filtered by `workspace_filter` when
  // non-empty). Never creates the database file if absent.
  [[nodiscard]] Result<std::vector<SessionSummary>> ListSessions(
      std::string_view workspace_filter = {}) const;

  // Forks a persisted session's active lineage into a new session row linked
  // via `parent_session_id`. Returns the new session's locator.
  [[nodiscard]] Result<std::string> ForkSession(
      std::string_view source_id_or_locator, std::string_view new_cwd = {},
      std::string_view explicit_new_id = {});

  // Creates a branched session from an explicit ordered slice of entries +
  // resolved labels. Returns the new session's locator.
  [[nodiscard]] Result<std::string> CreateBranchedSession(
      const SessionHeader& source_header, std::string_view parent_locator,
      std::span<const std::pair<std::string, ConversationRecord>> entries,
      const std::unordered_map<std::string,
                               std::pair<std::string, std::string>>& labels,
      std::string_view explicit_new_id = {});

  // Clones all DAG entries of a session into a fresh session row preserving
  // record IDs and `parent_id` links. Returns the new session's locator.
  [[nodiscard]] Result<std::string> CloneSession(
      const SessionHeader& source_header, std::string_view parent_locator,
      std::span<const StoredRecord> all_records,
      std::string_view active_cursor_id);

  [[nodiscard]] Status DeleteSession(std::string_view session_id_or_locator);
  [[nodiscard]] Status RenameSession(std::string_view session_id_or_locator,
                                     std::string_view new_name);

  // Full-text BM25 search across `records_fts`.
  [[nodiscard]] Result<std::vector<SessionSearchHit>> SearchSessions(
      std::string_view query, std::string_view workspace_filter = {},
      std::size_t limit = 10) const;

  // Exports a session (or explicit branch slice) to a `pike_session_v1` JSONL
  // file and returns the written file path.
  [[nodiscard]] static Result<std::string> ExportToJsonlFile(
      const SessionHeader& header, std::span<const StoredRecord> records,
      std::string_view active_cursor_id, std::string_view default_cwd,
      std::string_view output_path = {});

  // Parses a `pike_session_v1` JSONL file without mutating any DB.
  [[nodiscard]] static Result<SessionSnapshot> ParseJsonlFile(
      std::string_view input_path, std::string_view fallback_cwd = {});

  // Imports a `pike_session_v1` JSONL file into this SQLite store (assigning a
  // fresh session_id if `header.id` already exists in the DB unless identical)
  // and returns the imported session's locator.
  [[nodiscard]] Result<std::string> ImportJsonlFile(
      std::string_view input_path);

 private:
  struct Impl;
  explicit SqliteSessionStore(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::session
