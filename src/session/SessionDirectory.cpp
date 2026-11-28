#include "pike/session/SessionDirectory.hpp"

#include "JsonlSessionCodec.hpp"
#include "JsonlSessionStore.hpp"
#include "SessionSearch.hpp"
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

namespace fs = std::filesystem;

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

bool IsDefaultEncodedSessionSubdir(std::string_view dir) {
  if (dir.empty()) {
    return false;
  }
  const auto root = DefaultSessionsRootDir();
  if (!root.has_value()) {
    return false;
  }
  const fs::path p{detail::NormalizePath(dir)};
  const std::string fname = p.filename().string();
  if (fname.size() < 4 || !fname.starts_with("--") || !fname.ends_with("--")) {
    return false;
  }
  return detail::PathsEqual(p.parent_path().string(), *root);
}

std::vector<std::string> ListSessionSubdirs(std::string_view sessions_root) {
  std::vector<std::string> dirs;
  std::error_code ec;
  if (!fs::is_directory(fs::path{sessions_root}, ec) || ec) {
    return dirs;
  }
  fs::directory_iterator it(fs::path{sessions_root}, ec);
  if (ec) {
    return dirs;
  }
  for (; it != fs::directory_iterator{}; it.increment(ec)) {
    if (ec) {
      break;
    }
    std::error_code st_ec;
    if (it->is_directory(st_ec) && !st_ec) {
      dirs.push_back(detail::NormalizePath(it->path().string()));
    }
  }
  std::sort(dirs.begin(), dirs.end());
  return dirs;
}

}  // namespace

namespace detail {

std::string CurrentWorkingDirectory() {
  std::error_code ec;
  const fs::path cwd = fs::current_path(ec);
  return ec ? std::string{} : cwd.string();
}

std::string NormalizePath(std::string_view raw, std::string_view base_cwd) {
  if (raw.empty()) {
    return {};
  }
  fs::path p{pike::config::ExpandTilde(raw)};
  if (p.is_relative()) {
    if (!base_cwd.empty()) {
      p = fs::path{pike::config::ExpandTilde(base_cwd)} / p;
    } else {
      std::error_code ec;
      const auto abs = fs::absolute(p, ec);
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

Result<std::string> DefaultSessionsRootDir() {
  PIKE_ASSIGN_OR_RETURN(std::string data_dir, DefaultDataDir());
  return pike::config::SessionsDir(data_dir);
}

std::string EncodeSessionDirName(std::string_view cwd) {
  const std::string resolved = cwd.empty() ? detail::CurrentWorkingDirectory()
                                           : detail::NormalizePath(cwd);
  std::string_view trimmed = resolved;
  if (!trimmed.empty() && (trimmed.front() == '/' || trimmed.front() == '\\')) {
    trimmed.remove_prefix(1);
  }
  std::string encoded;
  encoded.reserve(trimmed.size() + 4);
  encoded += "--";
  for (const char ch : trimmed) {
    if (ch == '/' || ch == '\\' || ch == ':') {
      encoded.push_back('-');
    } else {
      encoded.push_back(ch);
    }
  }
  encoded += "--";
  return encoded;
}

Result<std::string> ResolveSessionDir(std::string_view explicit_session_dir,
                                      std::string_view cwd) {
  if (!explicit_session_dir.empty()) {
    return detail::NormalizePath(
        pike::config::ExpandTilde(explicit_session_dir));
  }
  if (const char* env = std::getenv("PIKE_SESSION_DIR");
      env != nullptr && env[0] != '\0') {
    return detail::NormalizePath(pike::config::ExpandTilde(env));
  }
  PIKE_ASSIGN_OR_RETURN(std::string root, DefaultSessionsRootDir());
  const std::string effective_cwd = cwd.empty()
                                        ? detail::CurrentWorkingDirectory()
                                        : detail::NormalizePath(cwd);
  return detail::NormalizePath(
      (fs::path{root} / EncodeSessionDirName(effective_cwd)).string());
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
  const bool explicit_dir = HasExplicitSessionDirOverride(session_dir);
  const std::string effective_cwd = cwd.empty()
                                        ? detail::CurrentWorkingDirectory()
                                        : detail::NormalizePath(cwd);
  PIKE_ASSIGN_OR_RETURN(std::string resolved_dir,
                        ResolveSessionDir(session_dir, effective_cwd));
  PIKE_ASSIGN_OR_RETURN(JsonlSessionStore store,
                        JsonlSessionStore::Open(resolved_dir, effective_cwd));
  // Filter by `cwd` whenever using the default `--<encoded-cwd>--` directory
  // (since distinct paths such as `/a/b` and `/a-b` encode to the same folder
  // name), or when an explicit session_dir caller passes a non-empty `cwd`.
  std::string ws_filter;
  if (!explicit_dir || !cwd.empty()) {
    ws_filter = effective_cwd;
  }
  return store.ListSessions(ws_filter);
}

Result<std::vector<SessionSummary>> ListAllPersistedSessions(
    std::string_view session_dir) {
  if (HasExplicitSessionDirOverride(session_dir)) {
    PIKE_ASSIGN_OR_RETURN(std::string resolved_dir,
                          ResolveSessionDir(session_dir));
    if (!IsDefaultEncodedSessionSubdir(resolved_dir)) {
      PIKE_ASSIGN_OR_RETURN(JsonlSessionStore store,
                            JsonlSessionStore::Open(resolved_dir));
      return store.ListSessions({});
    }
  }

  PIKE_ASSIGN_OR_RETURN(std::string root, DefaultSessionsRootDir());
  std::vector<SessionSummary> all;
  for (const std::string& subdir : ListSessionSubdirs(root)) {
    auto store = JsonlSessionStore::Open(subdir);
    if (!store.has_value()) {
      continue;
    }
    auto listed = store->ListSessions({});
    if (!listed.has_value()) {
      continue;
    }
    all.insert(all.end(), std::make_move_iterator(listed->begin()),
               std::make_move_iterator(listed->end()));
  }
  detail::SortSummaries(all);
  return all;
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

  // 1. Explicit `.jsonl` file path (must carry a valid session header).
  if (arg.ends_with(".jsonl") || arg.find('/') != std::string_view::npos ||
      arg.find('\\') != std::string_view::npos) {
    const std::string norm_path = detail::NormalizePath(arg, effective_cwd);
    std::error_code ec;
    if (arg.ends_with(".jsonl") && fs::is_regular_file(norm_path, ec) && !ec) {
      auto hdr = detail::ReadSessionHeaderOnly(norm_path);
      if (!hdr.has_value()) {
        return ResolvedSessionPath{.kind =
                                       ResolvedSessionPath::Kind::kNotFound};
      }
      return ResolvedSessionPath{
          .kind = ResolvedSessionPath::Kind::kPath,
          .path = norm_path,
          .session_id = hdr->id,
          .cwd = hdr->cwd.empty() ? effective_cwd : hdr->cwd,
      };
    }
    return ResolvedSessionPath{.kind = ResolvedSessionPath::Kind::kNotFound};
  }

  // 2. Exact & literal prefix match in local workspace sessions.
  if (auto local = ListPersistedSessions(session_dir, effective_cwd);
      local.has_value()) {
    for (const SessionSummary& s : *local) {
      if (s.session_id == arg) {
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kLocal,
            .path = s.path,
            .session_id = s.session_id,
            .cwd = s.cwd,
        };
      }
    }
    for (const SessionSummary& s : *local) {
      if (s.session_id.starts_with(arg)) {
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kLocal,
            .path = s.path,
            .session_id = s.session_id,
            .cwd = s.cwd,
        };
      }
    }
  }

  // 3. Global search across all workspaces.
  if (auto all = ListAllPersistedSessions(session_dir); all.has_value()) {
    for (const SessionSummary& s : *all) {
      if (s.session_id == arg) {
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kGlobal,
            .path = s.path,
            .session_id = s.session_id,
            .cwd = s.cwd,
        };
      }
    }
    for (const SessionSummary& s : *all) {
      if (s.session_id.starts_with(arg)) {
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kGlobal,
            .path = s.path,
            .session_id = s.session_id,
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
    const std::string source_path =
        detail::NormalizePath(session_arg, effective_cwd);
    PIKE_ASSIGN_OR_RETURN(
        SessionSnapshot snap,
        JsonlSessionStore::ParseJsonlFile(source_path, effective_cwd));
    return JsonlSessionStore::ExportToJsonlFile(
        snap.header, snap.records, effective_cwd, output_path, source_path);
  }

  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(session_arg, effective_cwd, session_dir));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
    return Fail(ErrorCode::kNotFound,
                "session '" + std::string{session_arg} + "' does not exist");
  }
  PIKE_ASSIGN_OR_RETURN(
      SessionSnapshot snap,
      JsonlSessionStore::ParseJsonlFile(resolved.path, effective_cwd));
  return JsonlSessionStore::ExportToJsonlFile(
      snap.header, snap.records, effective_cwd, output_path, resolved.path);
}

Result<void> DeletePersistedSession(std::string_view session_path_or_id,
                                    std::string_view session_dir) {
  if (session_path_or_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(session_path_or_id, {}, session_dir));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound ||
      resolved.path.empty()) {
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_path_or_id} + "' does not exist");
  }
  const std::string parent_dir = fs::path{resolved.path}.parent_path().string();
  PIKE_ASSIGN_OR_RETURN(JsonlSessionStore store,
                        JsonlSessionStore::Open(parent_dir));
  return store.DeleteSession(resolved.path);
}

Result<void> RenamePersistedSession(std::string_view session_path_or_id,
                                    std::string_view new_name,
                                    std::string_view session_dir) {
  if (session_path_or_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  if (detail::SanitizeSessionName(new_name).empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session name must not be empty or whitespace");
  }
  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(session_path_or_id, {}, session_dir));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound ||
      resolved.path.empty()) {
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_path_or_id} + "' does not exist");
  }
  const std::string parent_dir = fs::path{resolved.path}.parent_path().string();
  PIKE_ASSIGN_OR_RETURN(JsonlSessionStore store,
                        JsonlSessionStore::Open(parent_dir));
  return store.RenameSession(resolved.path, new_name);
}

Result<std::vector<SessionSearchHit>> SearchPersistedSessions(
    std::string_view query, bool all_workspaces, std::size_t limit,
    std::string_view cwd, std::string_view session_dir) {
  if (query.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "search query must not be empty");
  }
  const bool explicit_dir = HasExplicitSessionDirOverride(session_dir);
  const std::string effective_cwd = cwd.empty()
                                        ? detail::CurrentWorkingDirectory()
                                        : detail::NormalizePath(cwd);

  if (explicit_dir || !all_workspaces) {
    PIKE_ASSIGN_OR_RETURN(std::string resolved_dir,
                          ResolveSessionDir(session_dir, effective_cwd));
    if (!all_workspaces || !IsDefaultEncodedSessionSubdir(resolved_dir)) {
      PIKE_ASSIGN_OR_RETURN(
          JsonlSessionStore store,
          JsonlSessionStore::Open(resolved_dir, effective_cwd));
      std::string ws_filter;
      if (!all_workspaces && (!explicit_dir || !cwd.empty())) {
        ws_filter = effective_cwd;
      }
      return store.SearchSessions(query, ws_filter, limit);
    }
  }

  PIKE_ASSIGN_OR_RETURN(std::string root, DefaultSessionsRootDir());
  std::vector<SessionSnapshot> snapshots;
  for (const std::string& subdir : ListSessionSubdirs(root)) {
    std::error_code ec;
    fs::directory_iterator it(fs::path{subdir}, ec);
    if (ec) {
      continue;
    }
    for (; it != fs::directory_iterator{}; it.increment(ec)) {
      if (ec) {
        break;
      }
      const fs::path p = it->path();
      if (!p.filename().string().ends_with(".jsonl")) {
        continue;
      }
      if (auto snap = detail::ParseSnapshotFromJsonlFile(p.string(), {});
          snap.has_value()) {
        snapshots.push_back(std::move(*snap));
      }
    }
  }
  return detail::SearchSessionSnapshots(snapshots, query, limit);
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
  PIKE_ASSIGN_OR_RETURN(std::string resolved_dir,
                        ResolveSessionDir(session_dir, effective_cwd));
  PIKE_ASSIGN_OR_RETURN(JsonlSessionStore store,
                        JsonlSessionStore::Open(resolved_dir, effective_cwd));
  return store.ImportJsonlFile(
      detail::NormalizePath(input_path, effective_cwd));
}

}  // namespace pike::session
