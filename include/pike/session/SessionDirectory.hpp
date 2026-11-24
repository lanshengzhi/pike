#pragma once

#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::session {

// Listing projection for session selectors, `pike sessions`, and `--session`
// resolution. Lives in its own header so frontends can discover sessions
// without including the session-internal JournalWriter.hpp (ADR-0004,
// ADR-0009).
struct SessionSummary {
  std::string session_id{};
  // Full path to the persisted `.jsonl` file on disk.
  std::string path{};
  // Working directory recorded in the session header.
  std::string cwd{};
  // Optional parent session `.jsonl` path when created via fork/clone.
  std::string parent_session_path{};
  std::int64_t created_ms{0};
  std::int64_t updated_ms{0};
  // Total persisted session entries (excluding header).
  std::size_t record_count{0};
  // Count of `type: "message"` entries (matches pi SessionInfo.messageCount).
  std::size_t message_count{0};
  std::string active_record_id{};
  // User-defined display name from the latest `session_info` entry, if any.
  std::string name{};
  // First user message text (empty if no user messages yet).
  std::string first_message{};
  // Display title: `name` when non-empty, otherwise `first_message`.
  std::string title{};
};

// Resolution result for `--session <path|id>` and `--fork <path|id>`, matching
// pi's resolveSessionPath() precedence (file path -> local exact/prefix ID ->
// global exact/prefix ID).
struct ResolvedSessionPath {
  enum class Kind : std::uint8_t {
    kPath = 0,
    kLocal,
    kGlobal,
    kNotFound,
  };
  Kind kind{Kind::kNotFound};
  std::string path{};
  std::string cwd{};
};

// Resolves PIKE_DATA_DIR, then `$XDG_DATA_HOME/pike`, then
// `$HOME/.local/share/pike`.
[[nodiscard]] Result<std::string> DefaultDataDir();

// Encodes `cwd` into a safe session directory name:
// strips leading `/` or `\` and replaces `/`, `\`, and `:` with `-`, wrapped
// in `--...--`.
[[nodiscard]] std::string EncodeSessionCwd(std::string_view cwd);

// Computes `<data-dir>/sessions` without creating it.
[[nodiscard]] Result<std::string> DefaultSessionsRootDir(
    std::string_view data_dir = {});

// Computes `<data-dir>/sessions/--<encoded-cwd>--` without creating it.
// Empty `cwd` uses the current process working directory.
[[nodiscard]] Result<std::string> DefaultSessionDirForCwd(
    std::string_view cwd = {}, std::string_view data_dir = {});

// Resolves explicit `session_dir`, else `PIKE_SESSION_DIR`, else
// `DefaultSessionDirForCwd(cwd)` without creating any directory.
[[nodiscard]] Result<std::string> ResolveSessionDir(
    std::string_view explicit_session_dir = {}, std::string_view cwd = {});

// Validates a caller-supplied session ID matching pi's assertValidSessionId:
// non-empty, alphanumeric / `-` / `_` / `.`, starting and ending alphanumeric.
[[nodiscard]] bool IsValidSessionId(std::string_view id) noexcept;

// Lists persisted JSONL v3 sessions for `cwd` (or inside an explicit
// `session_dir`) by scanning `.jsonl` files directly from disk with no external
// index database. Never creates directories or files; a missing directory
// yields an empty list.
[[nodiscard]] Result<std::vector<SessionSummary>> ListPersistedSessions(
    std::string_view session_dir = {}, std::string_view cwd = {});

// Lists persisted JSONL v3 sessions across all project directories under
// `<data-dir>/sessions/` (or all sessions inside an explicit `session_dir`
// without cwd filtering). Never creates directories or files.
[[nodiscard]] Result<std::vector<SessionSummary>> ListAllPersistedSessions(
    std::string_view session_dir = {});

// Resolves a `--session` / `--fork` argument (file path, full ID, or ID
// prefix) against the local session directory first, then globally across all
// project session directories.
[[nodiscard]] Result<ResolvedSessionPath> ResolveSessionPath(
    std::string_view arg, std::string_view cwd = {},
    std::string_view session_dir = {});

// Finds the most recently modified valid JSONL session for `cwd` (used by
// `-c`/`--continue`). Returns std::nullopt when no session exists.
[[nodiscard]] Result<std::optional<std::string>> FindMostRecentSession(
    std::string_view cwd = {}, std::string_view session_dir = {});

// Finds an exact session ID match in the local session directory (used by
// `--session-id <id>`). Returns std::nullopt when not found.
[[nodiscard]] Result<std::optional<std::string>> FindSessionByExactId(
    std::string_view session_id, std::string_view cwd = {},
    std::string_view session_dir = {});

// Standalone session HTML export for CLI `--export <input> [output]`. Loads
// the JSONL v3 session file at `input_path`, renders a self-contained HTML
// file at `output_path` (or default `pike-session-<id>.html` in `cwd`), and
// returns the written path.
[[nodiscard]] Result<std::string> ExportSessionFileToHtml(
    std::string_view input_path, std::string_view output_path = {},
    std::string_view cwd = {});

// Deletes a persisted `.jsonl` session file on disk (used by `/resume` Ctrl+D).
[[nodiscard]] Result<void> DeletePersistedSession(
    std::string_view session_path);

// Appends a JSONL v3 `session_info` record to rename a persisted `.jsonl`
// session file on disk (used by `/resume` Ctrl+R).
[[nodiscard]] Result<void> RenamePersistedSession(std::string_view session_path,
                                                  std::string_view new_name);

}  // namespace pike::session
