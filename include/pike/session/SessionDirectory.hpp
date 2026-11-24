#pragma once

#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::session {

// Listing projection for session selectors, `pike sessions`, and `--session`
// resolution backed by `SqliteSessionStore` (ADR-0004, ADR-0014).
struct SessionSummary {
  std::string session_id{};
  // Unique session locator (`<db_path>#<session_id>`).
  std::string path{};
  // Workspace directory recorded for this session.
  std::string cwd{};
  // Optional parent session locator (`<db_path>#<parent_id>` or ID) when
  // created via fork/clone or subagent delegation.
  std::string parent_session_path{};
  // Session role: "root", "explore", "worker", or "reviewer" (ADR-0014).
  std::string agent_role{"root"};
  // Isolated git worktree path when provisioned for a worker subagent.
  std::string worktree_path{};
  std::int64_t created_ms{0};
  std::int64_t updated_ms{0};
  std::size_t record_count{0};
  std::size_t message_count{0};
  std::string active_record_id{};
  std::string name{};
  std::string first_message{};
  // Display title: `name` when non-empty, otherwise `first_message`.
  std::string title{};
};

struct SessionSearchHit {
  std::string session_id{};
  std::string record_id{};
  std::string title{};
  std::string workspace_root{};
  std::string kind{};
  std::string snippet{};
  std::int64_t created_at_ms{0};
  double score{0.0};
};

// Resolution result for `--session <path|id>` and `--fork <path|id>`.
struct ResolvedSessionPath {
  enum class Kind : std::uint8_t {
    kPath = 0,  // External `.jsonl` file path to import.
    kLocal,     // Matched session in workspace/session_dir SQLite DB.
    kGlobal,    // Matched session across workspaces in SQLite DB.
    kNotFound,
  };
  Kind kind{Kind::kNotFound};
  std::string path{};
  std::string session_id{};
  std::string db_path{};
  std::string cwd{};
};

// Resolves PIKE_DATA_DIR, then `$XDG_DATA_HOME/pike`, then
// `$HOME/.local/share/pike`.
[[nodiscard]] Result<std::string> DefaultDataDir();

// Resolves the SQLite database file path (`<session_dir>/pike.db` when an
// explicit `session_dir` or `PIKE_SESSION_DIR` is set, otherwise
// `<data_dir>/pike.db`) without creating any directory or file.
[[nodiscard]] Result<std::string> ResolveSessionDatabasePath(
    std::string_view explicit_session_dir = {});

// Resolves explicit `session_dir`, else `PIKE_SESSION_DIR`, else
// `<data_dir>` without creating any directory.
[[nodiscard]] Result<std::string> ResolveSessionDir(
    std::string_view explicit_session_dir = {}, std::string_view cwd = {});

// Splits `<db_path>#<session_id>` into `{db_path, session_id}` when `locator`
// is a SQLite session locator; returns std::nullopt otherwise.
[[nodiscard]] std::optional<std::pair<std::string, std::string>>
SplitSessionLocator(std::string_view locator);

// Validates a caller-supplied session ID: non-empty, alphanumeric / `-` / `_` /
// `.`, starting and ending alphanumeric.
[[nodiscard]] bool IsValidSessionId(std::string_view id) noexcept;

// Lists persisted SQLite sessions for `cwd` (or inside an explicit
// `session_dir`). Never creates directories or database files on disk.
[[nodiscard]] Result<std::vector<SessionSummary>> ListPersistedSessions(
    std::string_view session_dir = {}, std::string_view cwd = {});

// Lists persisted SQLite sessions across all workspaces in `<data_dir>/pike.db`
// (or inside an explicit `session_dir` without cwd filtering). Never creates
// directories or database files on disk.
[[nodiscard]] Result<std::vector<SessionSummary>> ListAllPersistedSessions(
    std::string_view session_dir = {});

// Resolves a `--session` / `--fork` argument (`.jsonl` file path, locator,
// exact ID, or ID prefix) against the local workspace first, then globally.
[[nodiscard]] Result<ResolvedSessionPath> ResolveSessionPath(
    std::string_view arg, std::string_view cwd = {},
    std::string_view session_dir = {});

// Finds the most recently updated persisted session locator for `cwd` (used by
// `-c`/`--continue`). Returns std::nullopt when no session exists.
[[nodiscard]] Result<std::optional<std::string>> FindMostRecentSession(
    std::string_view cwd = {}, std::string_view session_dir = {});

// Finds an exact session ID match (used by `--session-id <id>`).
[[nodiscard]] Result<std::optional<std::string>> FindSessionByExactId(
    std::string_view session_id, std::string_view cwd = {},
    std::string_view session_dir = {});

// Standalone `pike_session_v1` JSONL export for CLI `--export <session> [out]`.
// Exports a session (by ID, prefix, `<db>#<id>` locator, or `.jsonl` file) to
// `output_path` (default `pike-session-<id>.jsonl` in `cwd`).
[[nodiscard]] Result<std::string> ExportSessionToJsonl(
    std::string_view session_arg, std::string_view output_path = {},
    std::string_view cwd = {}, std::string_view session_dir = {});

// Deletes a persisted session from SQLite by `<db>#<id>` locator or session ID.
[[nodiscard]] Result<void> DeletePersistedSession(
    std::string_view session_locator_or_id, std::string_view session_dir = {});

// Renames a persisted session in SQLite by `<db>#<id>` locator or session ID.
[[nodiscard]] Result<void> RenamePersistedSession(
    std::string_view session_locator_or_id, std::string_view new_name,
    std::string_view session_dir = {});

// Searches persisted sessions in SQLite FTS5 (`records_fts`).
[[nodiscard]] Result<std::vector<SessionSearchHit>> SearchPersistedSessions(
    std::string_view query, bool all_workspaces = false, std::size_t limit = 10,
    std::string_view cwd = {}, std::string_view session_dir = {});

// Imports a `pike_session_v1` JSONL file into the SQLite session store and
// returns the imported session's locator (`<db_path>#<session_id>`).
[[nodiscard]] Result<std::string> ImportSessionFromJsonl(
    std::string_view input_path, std::string_view cwd = {},
    std::string_view session_dir = {});

}  // namespace pike::session
