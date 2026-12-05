#pragma once

#include "pike/session/ConversationRecord.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::session {

// Listing projection for session selectors, `pike session`, and `--session`
// resolution backed by append-only session JSONL files.
struct SessionSummary {
  std::string session_id{};
  // Canonical `.jsonl` file path for persisted sessions.
  std::string path{};
  // Workspace directory recorded in the session header.
  std::string cwd{};
  // Optional parent session file path when created via fork/clone.
  std::string parent_session_path{};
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
    kPath = 0,  // Explicit `.jsonl` file path.
    kLocal,     // Matched session in workspace/session_dir.
    kGlobal,    // Matched session across workspaces under sessions root.
    kNotFound,
  };
  Kind kind{Kind::kNotFound};
  std::string path{};
  std::string session_id{};
  std::string cwd{};
};

// Resolves PIKE_DATA_DIR, then `$XDG_DATA_HOME/pike`, then
// `$HOME/.local/share/pike`.
[[nodiscard]] Result<std::string> DefaultDataDir();

// Resolves `<data_dir>/sessions` without creating any directory.
[[nodiscard]] Result<std::string> DefaultSessionsRootDir();

// Encodes a workspace path into a `--<encoded-cwd>--` directory name
// (strips leading separator and replaces `/`, `\`, `:` with `-`).
[[nodiscard]] std::string EncodeSessionDirName(std::string_view cwd);

// Resolves explicit `session_dir`, else `PIKE_SESSION_DIR`, else
// `<data_dir>/sessions/--<encoded-cwd>--` without creating any directory.
[[nodiscard]] Result<std::string> ResolveSessionDir(
    std::string_view explicit_session_dir = {}, std::string_view cwd = {});

// Validates a caller-supplied session ID: non-empty, alphanumeric / `-` / `_` /
// `.`, starting and ending alphanumeric.
[[nodiscard]] bool IsValidSessionId(std::string_view id) noexcept;

// Lists persisted JSONL sessions for `cwd` (or inside an explicit
// `session_dir`). Never creates directories or files on disk.
[[nodiscard]] Result<std::vector<SessionSummary>> ListPersistedSessions(
    std::string_view session_dir = {}, std::string_view cwd = {});

// Lists persisted JSONL sessions across all workspaces under
// `<data_dir>/sessions/` (or inside an explicit `session_dir` without cwd
// filtering). Never creates directories or files on disk.
[[nodiscard]] Result<std::vector<SessionSummary>> ListAllPersistedSessions(
    std::string_view session_dir = {});

// Resolves a `--session` / `--fork` argument (`.jsonl` file path, exact ID, or
// literal ID prefix) against the local workspace first, then globally.
[[nodiscard]] Result<ResolvedSessionPath> ResolveSessionPath(
    std::string_view arg, std::string_view cwd = {},
    std::string_view session_dir = {});

// Finds the most recently updated persisted session `.jsonl` path for `cwd`
// (used by `-c`/`--continue`). Returns std::nullopt when no session exists.
[[nodiscard]] Result<std::optional<std::string>> FindMostRecentSession(
    std::string_view cwd = {}, std::string_view session_dir = {});

// Finds an exact session ID match (used by `--session-id <id>`).
[[nodiscard]] Result<std::optional<std::string>> FindSessionByExactId(
    std::string_view session_id, std::string_view cwd = {},
    std::string_view session_dir = {});

// Standalone session JSONL export for `pike session export`.
// Exports a session (by ID, prefix, or `.jsonl` path) to `output_path`
// (default `pike-session-<id>.jsonl` in `cwd`).
[[nodiscard]] Result<std::string> ExportSessionToJsonl(
    std::string_view session_arg, std::string_view output_path = {},
    std::string_view cwd = {}, std::string_view session_dir = {});

// Deletes a persisted session `.jsonl` file by path or session ID.
[[nodiscard]] Result<void> DeletePersistedSession(
    std::string_view session_path_or_id, std::string_view session_dir = {});

// Renames a persisted session by appending a `session_info` entry to its
// `.jsonl` file.
[[nodiscard]] Result<void> RenamePersistedSession(
    std::string_view session_path_or_id, std::string_view new_name,
    std::string_view session_dir = {});

// Searches persisted JSONL sessions (workspace-scoped or all workspaces).
[[nodiscard]] Result<std::vector<SessionSearchHit>> SearchPersistedSessions(
    std::string_view query, bool all_workspaces = false, std::size_t limit = 10,
    std::string_view cwd = {}, std::string_view session_dir = {});

// Imports a JSONL session file into the resolved session directory and returns
// the imported session's `.jsonl` file path.
[[nodiscard]] Result<std::string> ImportSessionFromJsonl(
    std::string_view input_path, std::string_view cwd = {},
    std::string_view session_dir = {});

// Writes a TokenUsage JSON object (`input`, `output`, `cacheRead`,
// `cacheWrite`, optional `cacheWrite1h`/`reasoning`, `totalTokens`, and
// `cost`) into `writer`. `cost.source` is `provider`, `estimated`, or
// `unknown`; the legacy `totalFromProvider` bit remains for compatibility.
// When `always_include_cost` is true, emits a zeroed `cost` object with
// `source: unknown` even when `usage.cost` is nullopt (matching `--mode json`
// / RPC wire events).
void WriteTokenUsageJson(pike::json::Writer& writer,
                         const pike::ai::TokenUsage& usage,
                         bool always_include_cost = false);

// Writes a JSON array of ContentBlock (`text` / `image`) objects into `writer`.
void WriteContentBlocksJson(pike::json::Writer& writer,
                            std::span<const pike::ai::ContentBlock> blocks,
                            bool include_text_signature = true);

// Writes one wire `toolCall` content block object into `writer`.
void WriteToolCallBlockJson(pike::json::Writer& writer, std::string_view id,
                            std::string_view name,
                            std::string_view arguments_json,
                            std::string_view thought_signature = {},
                            std::string_view tool_namespace = {});

// Writes one complete session entry JSON object directly into `writer`.
void WriteSessionEntryJson(pike::json::Writer& writer, std::string_view id,
                           std::string_view parent_id,
                           std::string_view timestamp,
                           const ConversationRecord& record);

// Writes a message-bearing ConversationRecord (`system`, `user`, `assistant`,
// `toolResult`, `bashExecution`) JSON object directly into `writer` and
// returns true; returns false without writing anything for bookkeeping records.
[[nodiscard]] bool WriteSessionMessageJson(pike::json::Writer& writer,
                                           const ConversationRecord& record,
                                           std::int64_t fallback_ts_ms = 0);

// Encodes a version-3 session header JSON object (without trailing newline).
[[nodiscard]] std::string EncodeSessionHeaderJson(
    std::string_view session_id, std::string_view timestamp,
    std::string_view cwd, std::string_view parent_session = {});

// Encodes one session entry JSON object (without trailing newline).
[[nodiscard]] std::string EncodeSessionEntryJson(
    std::string_view id, std::string_view parent_id, std::string_view timestamp,
    const ConversationRecord& record);

// Encodes a message-bearing ConversationRecord (`system`, `user`, `assistant`,
// `toolResult`, `bashExecution`) as its wire message JSON object, or nullopt
// for non-message bookkeeping records.
[[nodiscard]] std::optional<std::string> EncodeSessionMessageJson(
    const ConversationRecord& record, std::int64_t fallback_ts_ms = 0);

}  // namespace pike::session
