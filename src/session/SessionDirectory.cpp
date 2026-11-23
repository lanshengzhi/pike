#include "pike/session/SessionDirectory.hpp"

#include "GeneratedId.hpp"
#include "JournalCodec.hpp"
#include "JournalInternal.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Settings.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::session {
namespace {

std::string ExpandTilde(std::string_view path) {
  if (path.empty() || path.front() != '~') {
    return std::string{path};
  }
  if (path.size() == 1 || path[1] == '/') {
    if (const char* home = std::getenv("HOME");
        home != nullptr && home[0] != '\0') {
      return std::string{home} + std::string{path.substr(1)};
    }
  }
  return std::string{path};
}

bool IsAsciiAlnum(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9');
}

std::string ResolveCwdFilter(std::string_view dir, std::string_view cwd) {
  if (cwd.empty()) {
    return {};
  }
  const auto default_dir = DefaultSessionDirForCwd(cwd);
  if (!default_dir.has_value() || !detail::PathsEqual(dir, *default_dir)) {
    return detail::NormalizePath(cwd);
  }
  return {};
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
  std::filesystem::path p{ExpandTilde(raw)};
  if (p.is_relative()) {
    if (!base_cwd.empty()) {
      p = std::filesystem::path{ExpandTilde(base_cwd)} / p;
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

std::string TrimWhitespace(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t' ||
                         text[begin] == '\r' || text[begin] == '\n')) {
    ++begin;
  }
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                         text[end - 1] == '\r' || text[end - 1] == '\n')) {
    --end;
  }
  return std::string{text.substr(begin, end - begin)};
}

std::string SanitizeSessionName(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  bool prev_newline = false;
  for (const char c : name) {
    if (c == '\r' || c == '\n') {
      if (!prev_newline) {
        out.push_back(' ');
        prev_newline = true;
      }
    } else {
      out.push_back(c);
      prev_newline = false;
    }
  }
  return TrimWhitespace(out);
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

std::vector<SessionSummary> ScanSessionDirectory(const std::string& dir,
                                                 std::string_view filter_cwd) {
  std::vector<SessionSummary> summaries;
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec) || ec) {
    return summaries;
  }
  const std::string norm_filter =
      filter_cwd.empty() ? std::string{} : NormalizePath(filter_cwd);
  std::filesystem::directory_iterator it{
      dir, std::filesystem::directory_options::skip_permission_denied, ec};
  if (ec) {
    return summaries;
  }
  const std::filesystem::directory_iterator end{};
  for (; it != end; it.increment(ec)) {
    if (ec) {
      ec.clear();
      break;
    }
    const std::filesystem::path p = it->path();
    if (p.extension() != ".jsonl") {
      continue;
    }
    if (auto summary = SummarizeSessionFile(p.string()); summary.has_value()) {
      if (!norm_filter.empty() && !summary->cwd.empty() &&
          !PathsEqual(summary->cwd, norm_filter)) {
        continue;
      }
      summaries.push_back(std::move(*summary));
    }
  }
  SortSummaries(summaries);
  return summaries;
}

}  // namespace detail

// ---- SessionDirectory public API -----------------------------------------

Result<std::string> DefaultAgentDir() {
  return pike::config::DefaultAgentDir();
}

std::string EncodeSessionCwd(std::string_view cwd) {
  std::string normalized;
  std::string_view stripped = cwd;
  if (cwd.find('\\') == std::string_view::npos &&
      cwd.find(':') == std::string_view::npos) {
    normalized = detail::NormalizePath(cwd);
    stripped = normalized;
  }
  while (!stripped.empty() &&
         (stripped.front() == '/' || stripped.front() == '\\')) {
    stripped.remove_prefix(1);
  }
  while (!stripped.empty() &&
         (stripped.back() == '/' || stripped.back() == '\\')) {
    stripped.remove_suffix(1);
  }
  std::string encoded = "--";
  encoded.reserve(stripped.size() + 4);
  for (const char c : stripped) {
    encoded.push_back((c == '/' || c == '\\' || c == ':') ? '-' : c);
  }
  encoded += "--";
  return encoded;
}

Result<std::string> DefaultSessionsRootDir(std::string_view agent_dir) {
  std::string base;
  if (!agent_dir.empty()) {
    base = detail::NormalizePath(agent_dir);
  } else {
    PIKE_ASSIGN_OR_RETURN(base, DefaultAgentDir());
  }
  return (std::filesystem::path{base} / "sessions").string();
}

Result<std::string> DefaultSessionDirForCwd(std::string_view cwd,
                                            std::string_view agent_dir) {
  const std::string resolved_cwd = cwd.empty()
                                       ? detail::CurrentWorkingDirectory()
                                       : detail::NormalizePath(cwd);
  if (resolved_cwd.empty()) {
    return Fail(ErrorCode::kIoError,
                "cannot resolve current working directory");
  }
  PIKE_ASSIGN_OR_RETURN(std::string sessions_root,
                        DefaultSessionsRootDir(agent_dir));
  return (std::filesystem::path{sessions_root} / EncodeSessionCwd(resolved_cwd))
      .string();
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
  if (const auto agent_dir = pike::config::DefaultAgentDir();
      agent_dir.has_value()) {
    const std::string resolved_cwd = cwd.empty()
                                         ? detail::CurrentWorkingDirectory()
                                         : detail::NormalizePath(cwd);
    if (const auto pre_dir =
            pike::config::ReadPreTrustSessionDir(resolved_cwd, *agent_dir);
        pre_dir.has_value() && !pre_dir->empty()) {
      return detail::NormalizePath(*pre_dir);
    }
  }
  return DefaultSessionDirForCwd(cwd);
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
  PIKE_ASSIGN_OR_RETURN(std::string dir, ResolveSessionDir(session_dir, cwd));
  return detail::ScanSessionDirectory(dir, ResolveCwdFilter(dir, cwd));
}

Result<std::vector<SessionSummary>> ListAllPersistedSessions(
    std::string_view session_dir) {
  if (!session_dir.empty()) {
    return detail::ScanSessionDirectory(detail::NormalizePath(session_dir));
  }
  if (const char* env = std::getenv("PIKE_SESSION_DIR");
      env != nullptr && env[0] != '\0') {
    return detail::ScanSessionDirectory(detail::NormalizePath(env));
  }
  PIKE_ASSIGN_OR_RETURN(std::string root, DefaultSessionsRootDir());
  std::vector<SessionSummary> all;
  std::error_code ec;
  if (!std::filesystem::is_directory(root, ec) || ec) {
    return all;
  }
  std::filesystem::directory_iterator it{
      root, std::filesystem::directory_options::skip_permission_denied, ec};
  if (ec) {
    return all;
  }
  const std::filesystem::directory_iterator end{};
  for (; it != end; it.increment(ec)) {
    if (ec) {
      ec.clear();
      break;
    }
    std::error_code type_ec;
    if (it->is_directory(type_ec) || it->is_symlink(type_ec)) {
      auto sub = detail::ScanSessionDirectory(it->path().string());
      all.insert(all.end(), std::make_move_iterator(sub.begin()),
                 std::make_move_iterator(sub.end()));
    }
  }
  detail::SortSummaries(all);
  return all;
}

Result<std::optional<std::string>> FindSessionByExactId(
    std::string_view session_id, std::string_view cwd,
    std::string_view session_dir) {
  PIKE_ASSIGN_OR_RETURN(std::string dir, ResolveSessionDir(session_dir, cwd));
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec) || ec) {
    return std::optional<std::string>{std::nullopt};
  }
  const std::string filter_cwd = ResolveCwdFilter(dir, cwd);
  std::filesystem::directory_iterator it{
      dir, std::filesystem::directory_options::skip_permission_denied, ec};
  if (ec) {
    return std::optional<std::string>{std::nullopt};
  }
  const std::filesystem::directory_iterator end{};
  for (; it != end; it.increment(ec)) {
    if (ec) {
      ec.clear();
      break;
    }
    if (it->path().extension() != ".jsonl") {
      continue;
    }
    const std::string candidate = it->path().string();
    const auto header = detail::ReadSessionHeaderFast(candidate);
    if (!header.has_value() || header->id != session_id) {
      continue;
    }
    if (!filter_cwd.empty() && !header->cwd.empty() &&
        !detail::PathsEqual(header->cwd, filter_cwd)) {
      continue;
    }
    return std::optional<std::string>{candidate};
  }
  return std::optional<std::string>{std::nullopt};
}

Result<std::optional<std::string>> FindMostRecentSession(
    std::string_view cwd, std::string_view session_dir) {
  PIKE_ASSIGN_OR_RETURN(std::string dir, ResolveSessionDir(session_dir, cwd));
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec) || ec) {
    return std::optional<std::string>{std::nullopt};
  }
  const std::string filter_cwd = ResolveCwdFilter(dir, cwd);
  struct Candidate {
    std::string path;
    std::int64_t mtime_ms;
  };
  std::vector<Candidate> candidates;
  std::filesystem::directory_iterator it{
      dir, std::filesystem::directory_options::skip_permission_denied, ec};
  if (ec) {
    return std::optional<std::string>{std::nullopt};
  }
  const std::filesystem::directory_iterator end{};
  for (; it != end; it.increment(ec)) {
    if (ec) {
      ec.clear();
      break;
    }
    if (it->path().extension() != ".jsonl") {
      continue;
    }
    const std::string p = it->path().string();
    candidates.push_back(
        Candidate{.path = p, .mtime_ms = detail::FileMtimeMs(p)});
  }
  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate& a, const Candidate& b) {
              if (a.mtime_ms != b.mtime_ms) {
                return a.mtime_ms > b.mtime_ms;
              }
              return a.path > b.path;
            });
  for (const Candidate& cand : candidates) {
    const auto header = detail::ReadSessionHeaderFast(cand.path);
    if (!header.has_value()) {
      continue;
    }
    if (!filter_cwd.empty() && !header->cwd.empty() &&
        !detail::PathsEqual(header->cwd, filter_cwd)) {
      continue;
    }
    return std::optional<std::string>{cand.path};
  }
  return std::optional<std::string>{std::nullopt};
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

  if (arg.find('/') != std::string_view::npos ||
      arg.find('\\') != std::string_view::npos || arg.ends_with(".jsonl")) {
    return ResolvedSessionPath{
        .kind = ResolvedSessionPath::Kind::kPath,
        .path = detail::NormalizePath(arg, effective_cwd),
    };
  }

  // Exact local match (header scan only).
  if (auto exact = FindSessionByExactId(arg, effective_cwd, session_dir);
      exact.has_value()) {
    if (const auto& exact_path = *exact; exact_path.has_value()) {
      return ResolvedSessionPath{
          .kind = ResolvedSessionPath::Kind::kLocal,
          .path = *exact_path,
          .cwd = effective_cwd,
      };
    }
  }

  // Prefix match in local directory.
  if (auto local_sessions = ListPersistedSessions(session_dir, effective_cwd);
      local_sessions.has_value()) {
    for (const SessionSummary& s : *local_sessions) {
      if (s.session_id.starts_with(arg)) {
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kLocal,
            .path = s.path,
            .cwd = s.cwd,
        };
      }
    }
  }

  // Global search across all project session directories.
  if (auto all_sessions = ListAllPersistedSessions(session_dir);
      all_sessions.has_value()) {
    for (const SessionSummary& s : *all_sessions) {
      if (s.session_id == arg) {
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kGlobal,
            .path = s.path,
            .cwd = s.cwd,
        };
      }
    }
    for (const SessionSummary& s : *all_sessions) {
      if (s.session_id.starts_with(arg)) {
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kGlobal,
            .path = s.path,
            .cwd = s.cwd,
        };
      }
    }
  }

  return ResolvedSessionPath{.kind = ResolvedSessionPath::Kind::kNotFound};
}

Result<void> DeletePersistedSession(std::string_view session_path) {
  if (session_path.empty() || !session_path.ends_with(".jsonl")) {
    return Fail(ErrorCode::kInvalidArgument,
                "session path must refer to a .jsonl session file");
  }
  std::error_code ec;
  const std::filesystem::path target{session_path};
  if (!std::filesystem::exists(target, ec) || ec) {
    return Fail(ErrorCode::kNotFound,
                "session file not found: " + std::string{session_path});
  }
  if (!std::filesystem::is_regular_file(target, ec) || ec) {
    return Fail(ErrorCode::kInvalidArgument,
                "session path is not a regular file");
  }
  if (!std::filesystem::remove(target, ec) || ec) {
    return Fail(ErrorCode::kIoError,
                "failed to delete session file: " + ec.message());
  }
  return Ok();
}

Result<void> RenamePersistedSession(std::string_view session_path,
                                    std::string_view new_name) {
  if (session_path.empty() || !session_path.ends_with(".jsonl")) {
    return Fail(ErrorCode::kInvalidArgument,
                "session path must refer to a .jsonl session file");
  }
  const std::string sanitized = detail::SanitizeSessionName(new_name);
  if (sanitized.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session name must not be empty");
  }

  std::error_code ec;
  const std::filesystem::path target{session_path};
  if (!std::filesystem::exists(target, ec) || ec) {
    return Fail(ErrorCode::kNotFound,
                "session file not found: " + std::string{session_path});
  }
  if (!std::filesystem::is_regular_file(target, ec) || ec) {
    return Fail(ErrorCode::kInvalidArgument,
                "session path is not a regular file");
  }

  const std::string owned_path{session_path};
  PIKE_ASSIGN_OR_RETURN(std::string content,
                        detail::ReadEntireFile(owned_path));
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snapshot,
                        detail::ParseSessionFileContent(owned_path, content));

  std::unordered_set<std::string> existing_ids;
  existing_ids.reserve(snapshot.records.size());
  for (const StoredRecord& rec : snapshot.records) {
    existing_ids.insert(rec.id);
  }
  const std::string parent_id =
      snapshot.records.empty() ? std::string{} : snapshot.records.back().id;
  const std::string id = detail::AllocateShortId(existing_ids);
  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());
  const std::string line = detail::SerializeEntryLine(
      id, parent_id, ts,
      ConversationRecord{SessionInfoRecord{.name = sanitized}});

  std::string payload;
  payload.reserve(line.size() + 2);
  if (!content.empty() && content.back() != '\n') {
    payload.push_back('\n');
  }
  payload.append(line);
  payload.push_back('\n');

  const int fd =
      ::open(owned_path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC, 0644);
  if (fd < 0) {
    return Fail(ErrorCode::kIoError, "cannot append to session file '" +
                                         owned_path +
                                         "': " + std::strerror(errno));
  }
  std::size_t written = 0;
  while (written < payload.size()) {
    const ssize_t n =
        ::write(fd, payload.data() + written, payload.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int err = errno;
      ::close(fd);
      return Fail(ErrorCode::kIoError, "failed writing session rename '" +
                                           owned_path +
                                           "': " + std::strerror(err));
    }
    written += static_cast<std::size_t>(n);
  }
  ::close(fd);
  return Ok();
}

}  // namespace pike::session
