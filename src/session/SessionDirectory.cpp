#include "pike/session/SessionDirectory.hpp"

#include "SqliteSessionStore.hpp"
#include "pike/config/AgentPaths.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pike::session {
namespace {

bool IsAsciiAlnum(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9');
}

bool HasExplicitSessionDirOverride(std::string_view explicit_session_dir) {
  if (!explicit_session_dir.empty()) {
    return true;
  }
  const char* env = std::getenv("PIKE_SESSION_DIR");
  return env != nullptr && env[0] != '\0';
}

}  // namespace

namespace detail {

std::string CurrentWorkingDirectory() {
  std::error_code ec;
  const std::filesystem::path cwd = std::filesystem::current_path(ec);
  return ec ? std::string{} : cwd.string();
}

std::string NormalizePath(std::string_view raw, std::string_view base_cwd) {
  if (raw.empty()) {
    return {};
  }
  std::filesystem::path p{pike::config::ExpandTilde(raw)};
  if (p.is_relative()) {
    if (!base_cwd.empty()) {
      p = std::filesystem::path{pike::config::ExpandTilde(base_cwd)} / p;
    } else {
      std::error_code ec;
      const auto abs = std::filesystem::absolute(p, ec);
      if (!ec) {
        p = abs;
      }
    }
  }
  p = p.lexically_normal();
  std::string out = p.string();
  while (out.size() > 1 && out.back() == '/') {
    out.pop_back();
  }
  return out;
}

bool PathsEqual(std::string_view a, std::string_view b) {
  return NormalizePath(a) == NormalizePath(b);
}

std::string SanitizeSessionName(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  bool prev_nl = false;
  for (const char c : name) {
    if (c == '\r' || c == '\n') {
      if (!prev_nl) {
        out.push_back(' ');
        prev_nl = true;
      }
    } else {
      out.push_back(c);
      prev_nl = false;
    }
  }
  const std::size_t first = out.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) {
    return {};
  }
  const std::size_t last = out.find_last_not_of(" \t\r\n");
  return out.substr(first, last - first + 1);
}

void SortSummaries(std::vector<SessionSummary>& summaries) {
  std::sort(summaries.begin(), summaries.end(),
            [](const SessionSummary& a, const SessionSummary& b) {
              if (a.updated_ms != b.updated_ms) {
                return a.updated_ms > b.updated_ms;
              }
              if (a.created_ms != b.created_ms) {
                return a.created_ms > b.created_ms;
              }
              return a.session_id < b.session_id;
            });
}

}  // namespace detail

Result<std::string> DefaultDataDir() { return pike::config::DefaultDataDir(); }

Result<std::string> ResolveSessionDir(std::string_view explicit_session_dir,
                                      std::string_view /*cwd*/) {
  if (!explicit_session_dir.empty()) {
    return detail::NormalizePath(
        pike::config::ExpandTilde(explicit_session_dir));
  }
  if (const char* env = std::getenv("PIKE_SESSION_DIR");
      env != nullptr && env[0] != '\0') {
    return detail::NormalizePath(pike::config::ExpandTilde(env));
  }
  return DefaultDataDir();
}

Result<std::string> ResolveSessionDatabasePath(
    std::string_view explicit_session_dir) {
  PIKE_ASSIGN_OR_RETURN(std::string dir,
                        ResolveSessionDir(explicit_session_dir));
  if (dir.ends_with(".db") || dir.ends_with(".sqlite") ||
      dir.ends_with(".sqlite3")) {
    return dir;
  }
  return pike::config::DatabasePath(dir);
}

std::optional<std::pair<std::string, std::string>> SplitSessionLocator(
    std::string_view locator) {
  const std::size_t hash = locator.rfind('#');
  if (hash == std::string_view::npos || hash == 0 ||
      hash + 1 >= locator.size()) {
    return std::nullopt;
  }
  const std::string_view left = locator.substr(0, hash);
  const std::string_view right = locator.substr(hash + 1);
  if (left.ends_with(".db") || left.ends_with(".sqlite") ||
      left.ends_with(".sqlite3")) {
    return std::make_pair(std::string{left}, std::string{right});
  }
  return std::nullopt;
}

bool IsValidSessionId(std::string_view id) noexcept {
  if (id.empty()) {
    return false;
  }
  if (!IsAsciiAlnum(id.front()) || !IsAsciiAlnum(id.back())) {
    return false;
  }
  for (const char c : id) {
    if (!IsAsciiAlnum(c) && c != '-' && c != '_' && c != '.') {
      return false;
    }
  }
  return true;
}

Result<std::vector<SessionSummary>> ListPersistedSessions(
    std::string_view session_dir, std::string_view cwd) {
  PIKE_ASSIGN_OR_RETURN(std::string db_path,
                        ResolveSessionDatabasePath(session_dir));
  PIKE_ASSIGN_OR_RETURN(SqliteSessionStore store,
                        SqliteSessionStore::Open(db_path, cwd));
  // When using the shared default XDG `<data_dir>/pike.db`, scope to `cwd`
  // (defaulting to process cwd when omitted). When an isolated `session_dir`
  // (or `PIKE_SESSION_DIR`) is explicitly provided, only filter by `cwd` if the
  // caller explicitly passed a non-empty `cwd`.
  std::string ws_filter;
  if (HasExplicitSessionDirOverride(session_dir)) {
    if (!cwd.empty()) {
      ws_filter = detail::NormalizePath(cwd);
    }
  } else {
    ws_filter = cwd.empty() ? detail::CurrentWorkingDirectory()
                            : detail::NormalizePath(cwd);
  }
  return store.ListSessions(ws_filter);
}

Result<std::vector<SessionSummary>> ListAllPersistedSessions(
    std::string_view session_dir) {
  PIKE_ASSIGN_OR_RETURN(std::string db_path,
                        ResolveSessionDatabasePath(session_dir));
  PIKE_ASSIGN_OR_RETURN(SqliteSessionStore store,
                        SqliteSessionStore::Open(db_path));
  return store.ListSessions({});
}

Result<std::optional<std::string>> FindSessionByExactId(
    std::string_view session_id, std::string_view cwd,
    std::string_view session_dir) {
  PIKE_ASSIGN_OR_RETURN(auto sessions, ListPersistedSessions(session_dir, cwd));
  for (const SessionSummary& s : sessions) {
    if (s.session_id == session_id) {
      return std::optional<std::string>{s.path};
    }
  }
  // Also check global DB if shared DB has it under another workspace.
  PIKE_ASSIGN_OR_RETURN(auto all, ListAllPersistedSessions(session_dir));
  for (const SessionSummary& s : all) {
    if (s.session_id == session_id) {
      return std::optional<std::string>{s.path};
    }
  }
  return std::optional<std::string>{std::nullopt};
}

Result<std::optional<std::string>> FindMostRecentSession(
    std::string_view cwd, std::string_view session_dir) {
  PIKE_ASSIGN_OR_RETURN(auto sessions, ListPersistedSessions(session_dir, cwd));
  if (sessions.empty()) {
    return std::optional<std::string>{std::nullopt};
  }
  for (const SessionSummary& s : sessions) {
    if (s.agent_role.empty() || s.agent_role == "root") {
      return std::optional<std::string>{s.path};
    }
  }
  return std::optional<std::string>{sessions.front().path};
}

Result<ResolvedSessionPath> ResolveSessionPath(std::string_view arg,
                                               std::string_view cwd,
                                               std::string_view session_dir) {
  if (arg.empty()) {
    return ResolvedSessionPath{.kind = ResolvedSessionPath::Kind::kNotFound};
  }
  const std::string effective_cwd = cwd.empty()
                                        ? detail::CurrentWorkingDirectory()
                                        : detail::NormalizePath(cwd);

  // 1. Explicit `<db_path>#<session_id>` locator.
  if (const auto split = SplitSessionLocator(arg); split.has_value()) {
    const std::string norm_db =
        detail::NormalizePath(split->first, effective_cwd);
    PIKE_ASSIGN_OR_RETURN(SqliteSessionStore store,
                          SqliteSessionStore::Open(norm_db, effective_cwd));
    auto loaded = store.LoadSession(split->second);
    if (!loaded.has_value()) {
      return ResolvedSessionPath{.kind = ResolvedSessionPath::Kind::kNotFound};
    }
    return ResolvedSessionPath{
        .kind = ResolvedSessionPath::Kind::kLocal,
        .path = loaded->summary.path,
        .session_id = loaded->summary.session_id,
        .db_path = norm_db,
        .cwd = loaded->summary.cwd,
    };
  }

  // 2. External `.jsonl` path for import/open.
  if (arg.ends_with(".jsonl") || arg.find('/') != std::string_view::npos ||
      arg.find('\\') != std::string_view::npos) {
    const std::string norm_path = detail::NormalizePath(arg, effective_cwd);
    std::error_code ec;
    if (arg.ends_with(".jsonl") &&
        std::filesystem::is_regular_file(norm_path, ec) && !ec) {
      return ResolvedSessionPath{
          .kind = ResolvedSessionPath::Kind::kPath,
          .path = norm_path,
          .cwd = effective_cwd,
      };
    }
    return ResolvedSessionPath{.kind = ResolvedSessionPath::Kind::kNotFound};
  }

  // 3. Exact & prefix match in local workspace sessions.
  if (auto local = ListPersistedSessions(session_dir, effective_cwd);
      local.has_value()) {
    for (const SessionSummary& s : *local) {
      if (s.session_id == arg) {
        const auto sp = SplitSessionLocator(s.path);
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kLocal,
            .path = s.path,
            .session_id = s.session_id,
            .db_path = sp.has_value() ? sp->first : std::string{},
            .cwd = s.cwd,
        };
      }
    }
    for (const SessionSummary& s : *local) {
      if (s.session_id.starts_with(arg)) {
        const auto sp = SplitSessionLocator(s.path);
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kLocal,
            .path = s.path,
            .session_id = s.session_id,
            .db_path = sp.has_value() ? sp->first : std::string{},
            .cwd = s.cwd,
        };
      }
    }
  }

  // 4. Global search across all workspaces in the database.
  if (auto all = ListAllPersistedSessions(session_dir); all.has_value()) {
    for (const SessionSummary& s : *all) {
      if (s.session_id == arg) {
        const auto sp = SplitSessionLocator(s.path);
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kGlobal,
            .path = s.path,
            .session_id = s.session_id,
            .db_path = sp.has_value() ? sp->first : std::string{},
            .cwd = s.cwd,
        };
      }
    }
    for (const SessionSummary& s : *all) {
      if (s.session_id.starts_with(arg)) {
        const auto sp = SplitSessionLocator(s.path);
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kGlobal,
            .path = s.path,
            .session_id = s.session_id,
            .db_path = sp.has_value() ? sp->first : std::string{},
            .cwd = s.cwd,
        };
      }
    }
  }

  return ResolvedSessionPath{.kind = ResolvedSessionPath::Kind::kNotFound};
}

Result<std::string> ExportSessionToJsonl(std::string_view session_arg,
                                         std::string_view output_path,
                                         std::string_view cwd,
                                         std::string_view session_dir) {
  if (session_arg.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session export requires a session id or path");
  }
  const std::string effective_cwd = cwd.empty()
                                        ? detail::CurrentWorkingDirectory()
                                        : detail::NormalizePath(cwd);

  if (session_arg.ends_with(".jsonl")) {
    PIKE_ASSIGN_OR_RETURN(
        SessionSnapshot snap,
        SqliteSessionStore::ParseJsonlFile(session_arg, effective_cwd));
    return SqliteSessionStore::ExportToJsonlFile(snap.header, snap.records,
                                                 snap.summary.active_record_id,
                                                 effective_cwd, output_path);
  }

  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(session_arg, effective_cwd, session_dir));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
    return Fail(ErrorCode::kNotFound,
                "session '" + std::string{session_arg} + "' does not exist");
  }
  PIKE_ASSIGN_OR_RETURN(std::string db_path,
                        resolved.db_path.empty()
                            ? ResolveSessionDatabasePath(session_dir)
                            : Result<std::string>{resolved.db_path});
  PIKE_ASSIGN_OR_RETURN(SqliteSessionStore store,
                        SqliteSessionStore::Open(db_path, effective_cwd));
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap,
                        store.LoadSession(resolved.session_id));
  return SqliteSessionStore::ExportToJsonlFile(snap.header, snap.records,
                                               snap.summary.active_record_id,
                                               effective_cwd, output_path);
}

Result<void> DeletePersistedSession(std::string_view session_locator_or_id,
                                    std::string_view session_dir) {
  if (session_locator_or_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  if (const auto split = SplitSessionLocator(session_locator_or_id);
      split.has_value()) {
    PIKE_ASSIGN_OR_RETURN(SqliteSessionStore store,
                          SqliteSessionStore::Open(split->first));
    return store.DeleteSession(split->second);
  }
  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(session_locator_or_id, {}, session_dir));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound ||
      resolved.db_path.empty()) {
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_locator_or_id} + "' does not exist");
  }
  PIKE_ASSIGN_OR_RETURN(SqliteSessionStore store,
                        SqliteSessionStore::Open(resolved.db_path));
  return store.DeleteSession(resolved.session_id);
}

Result<void> RenamePersistedSession(std::string_view session_locator_or_id,
                                    std::string_view new_name,
                                    std::string_view session_dir) {
  if (session_locator_or_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  if (detail::SanitizeSessionName(new_name).empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session name must not be empty or whitespace");
  }
  if (const auto split = SplitSessionLocator(session_locator_or_id);
      split.has_value()) {
    PIKE_ASSIGN_OR_RETURN(SqliteSessionStore store,
                          SqliteSessionStore::Open(split->first));
    return store.RenameSession(split->second, new_name);
  }
  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(session_locator_or_id, {}, session_dir));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound ||
      resolved.db_path.empty()) {
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_locator_or_id} + "' does not exist");
  }
  PIKE_ASSIGN_OR_RETURN(SqliteSessionStore store,
                        SqliteSessionStore::Open(resolved.db_path));
  return store.RenameSession(resolved.session_id, new_name);
}

Result<std::vector<SessionSearchHit>> SearchPersistedSessions(
    std::string_view query, bool all_workspaces, std::size_t limit,
    std::string_view cwd, std::string_view session_dir) {
  if (query.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "search query must not be empty");
  }
  PIKE_ASSIGN_OR_RETURN(std::string db_path,
                        ResolveSessionDatabasePath(session_dir));
  PIKE_ASSIGN_OR_RETURN(SqliteSessionStore store,
                        SqliteSessionStore::Open(db_path, cwd));
  std::string ws_filter;
  if (!all_workspaces) {
    if (HasExplicitSessionDirOverride(session_dir)) {
      if (!cwd.empty()) {
        ws_filter = detail::NormalizePath(cwd);
      }
    } else {
      ws_filter = cwd.empty() ? detail::CurrentWorkingDirectory()
                              : detail::NormalizePath(cwd);
    }
  }
  return store.SearchSessions(query, ws_filter, limit);
}

Result<std::string> ImportSessionFromJsonl(std::string_view input_path,
                                           std::string_view cwd,
                                           std::string_view session_dir) {
  if (input_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "import path must not be empty");
  }
  const std::string effective_cwd = cwd.empty()
                                        ? detail::CurrentWorkingDirectory()
                                        : detail::NormalizePath(cwd);
  PIKE_ASSIGN_OR_RETURN(std::string db_path,
                        ResolveSessionDatabasePath(session_dir));
  PIKE_ASSIGN_OR_RETURN(SqliteSessionStore store,
                        SqliteSessionStore::Open(db_path, effective_cwd));
  return store.ImportJsonlFile(
      detail::NormalizePath(input_path, effective_cwd));
}

}  // namespace pike::session
