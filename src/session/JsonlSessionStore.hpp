#pragma once

#include "pike/session/ConversationRecord.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::session {

inline constexpr int kCurrentSessionVersion = 3;

struct SessionHeader {
  int version{kCurrentSessionVersion};
  std::string id{};
  std::string timestamp{};
  std::string cwd{};
  std::string parent_session{};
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
[[nodiscard]] std::string FormatFileTimestamp(std::string_view iso_timestamp);
void SortSummaries(std::vector<SessionSummary>& summaries);

}  // namespace detail

// Append-only session JSONL store. Supports in-memory mode (`--no-session` /
// unit tests) and lazy on-disk `<timestamp>_<id>.jsonl` persistence with
// branched DAG trees (`id`/`parentId`), fork/clone, rename, delete,
// export/import, and workspace-scoped search.
class JsonlSessionStore {
 public:
  ~JsonlSessionStore() = default;
  JsonlSessionStore(JsonlSessionStore&&) noexcept = default;
  JsonlSessionStore& operator=(JsonlSessionStore&&) noexcept = default;
  JsonlSessionStore(const JsonlSessionStore&) = delete;
  JsonlSessionStore& operator=(const JsonlSessionStore&) = delete;

  // Creates an ephemeral in-memory store (`is_persisted() == false`).
  [[nodiscard]] static JsonlSessionStore InMemory(std::string_view cwd = {});

  // Binds a persistent JSONL store rooted at `session_dir`. Lazy: creates no
  // directory or file until the first mutating write.
  [[nodiscard]] static Result<JsonlSessionStore> Open(
      std::string_view session_dir, std::string_view cwd = {});

  [[nodiscard]] bool is_persisted() const noexcept { return persisted_; }
  [[nodiscard]] std::string_view session_dir() const noexcept
      PIKE_LIFETIMEBOUND {
    return session_dir_;
  }
  [[nodiscard]] std::string_view cwd() const noexcept PIKE_LIFETIMEBOUND {
    return cwd_;
  }

  // Computes the `.jsonl` file path for a newly created session given its ISO
  // timestamp and session ID (`<session_dir>/<file_timestamp>_<id>.jsonl`).
  [[nodiscard]] std::string BuildSessionFilePath(
      std::string_view session_id, std::string_view iso_timestamp) const;

  // Materializes a new session file with header (and optional initial
  // `session_info` name entry). Returns the canonical file path (or empty when
  // in-memory).
  [[nodiscard]] Result<std::string> EnsureSessionFile(
      std::string_view session_id, std::string_view explicit_name = {},
      std::string_view parent_session = {},
      std::string_view workspace_override = {},
      std::string_view timestamp_iso = {},
      std::string_view file_path_override = {});

  // Commits a new session file (header + optional initial `session_info` +
  // initial record). Returns `{record_id, file_path}`? No — returns the
  // allocated record ID; callers obtain the file path via `FilePathFor(...)`.
  [[nodiscard]] Result<std::string> CreateSessionWithRecord(
      std::string_view session_id, std::string_view explicit_name,
      const ConversationRecord& record, std::string_view parent_session = {},
      std::string_view record_id_override = {},
      std::string_view timestamp_iso = {},
      std::string_view workspace_override = {},
      std::string_view file_path_override = {});

  // Appends one entry to an existing session.
  [[nodiscard]] Result<std::string> Append(
      std::string_view session_id, std::string_view parent_id,
      const ConversationRecord& record,
      std::string_view record_id_override = {},
      std::string_view timestamp_iso = {});

  // Appends a linear chain of records starting from `initial_parent_id` and
  // returns the allocated record IDs in order.
  [[nodiscard]] Result<std::vector<std::string>> AppendBatch(
      std::string_view session_id, std::string_view initial_parent_id,
      std::span<const ConversationRecord> records);

  // Resolves the canonical `.jsonl` path for a known session ID in this store.
  [[nodiscard]] std::optional<std::string> FindFileForSessionId(
      std::string_view session_id) const;

  // Loads a session by exact `.jsonl` file path, exact session ID, or literal
  // session ID prefix.
  [[nodiscard]] Result<SessionSnapshot> LoadSession(
      std::string_view session_id_or_path);

  // Lists sessions in this store directory (filtered by `workspace_filter` when
  // non-empty). Never creates the directory if absent.
  [[nodiscard]] Result<std::vector<SessionSummary>> ListSessions(
      std::string_view workspace_filter = {}) const;

  // Forks a persisted session's active lineage into a new JSONL file linked via
  // `parentSession`. Returns the new session's `.jsonl` file path.
  [[nodiscard]] Result<std::string> ForkSession(
      std::string_view source_id_or_path, std::string_view new_cwd = {},
      std::string_view explicit_new_id = {});

  // Creates a branched session file from an explicit ordered slice of entries +
  // resolved labels. Returns the new session's `.jsonl` file path.
  [[nodiscard]] Result<std::string> CreateBranchedSession(
      const SessionHeader& source_header, std::string_view parent_session_path,
      std::span<const std::pair<std::string, ConversationRecord>> entries,
      const std::unordered_map<std::string,
                               std::pair<std::string, std::string>>& labels,
      std::string_view explicit_new_id = {});

  // Clones all DAG entries of a session into a fresh JSONL file preserving
  // record IDs and `parentId` links. Returns the new session's `.jsonl` path.
  [[nodiscard]] Result<std::string> CloneSession(
      const SessionHeader& source_header, std::string_view parent_session_path,
      std::span<const StoredRecord> all_records,
      std::string_view active_cursor_id);

  [[nodiscard]] Status DeleteSession(std::string_view session_id_or_path);
  [[nodiscard]] Status RenameSession(std::string_view session_id_or_path,
                                     std::string_view new_name);

  // Case-insensitive tokenized search across sessions in this store.
  [[nodiscard]] Result<std::vector<SessionSearchHit>> SearchSessions(
      std::string_view query, std::string_view workspace_filter = {},
      std::size_t limit = 10) const;

  // Exports a session snapshot to a session JSONL file and returns the written
  // file path. Rejects overwriting `source_session_path` when non-empty.
  [[nodiscard]] static Result<std::string> ExportToJsonlFile(
      const SessionHeader& header, std::span<const StoredRecord> records,
      std::string_view default_cwd, std::string_view output_path = {},
      std::string_view source_session_path = {});

  // Parses a session JSONL file without mutating disk.
  [[nodiscard]] static Result<SessionSnapshot> ParseJsonlFile(
      std::string_view input_path, std::string_view fallback_cwd = {});

  // Imports a JSONL session file into this store directory (assigning a fresh
  // session ID if `header.id` already exists in this store) and returns the
  // imported session's `.jsonl` file path.
  [[nodiscard]] Result<std::string> ImportJsonlFile(
      std::string_view input_path);

 private:
  JsonlSessionStore(bool persisted, std::string session_dir, std::string cwd);

  [[nodiscard]] std::string MakeNewFilePath(
      std::string_view session_id, std::string_view iso_timestamp) const;
  [[nodiscard]] std::optional<std::string> ResolvePersistedFilePath(
      std::string_view session_id_or_path, bool allow_prefix) const;
  [[nodiscard]] std::unordered_set<std::string>& UsedIdsFor(
      std::string_view session_id) const;
  void SeedUsedIds(const SessionSnapshot& snap) const;
  [[nodiscard]] Result<std::string> CommitNewSnapshot(
      SessionSnapshot snap, std::string_view file_path_override = {});
  [[nodiscard]] Status AppendStoredRecords(
      std::string_view session_id, std::span<const StoredRecord> records);

  bool persisted_{false};
  std::string session_dir_{};
  std::string cwd_{};
  mutable std::unordered_map<std::string, std::string> file_by_session_id_{};
  mutable std::unordered_map<std::string, std::unordered_set<std::string>>
      used_ids_by_session_{};
  std::unordered_map<std::string, SessionSnapshot> memory_sessions_{};
};

}  // namespace pike::session
