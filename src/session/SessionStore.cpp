#include "SessionInternal.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/session/internal/SessionAppendFault.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {
bool& LoseAppendAcknowledgement() {
  static thread_local bool lose = false;
  return lose;
}
}  // namespace

internal::ScopedLostAppendAcknowledgement::ScopedLostAppendAcknowledgement()
    : previous_(std::exchange(LoseAppendAcknowledgement(), true)) {}

internal::ScopedLostAppendAcknowledgement::~ScopedLostAppendAcknowledgement() {
  LoseAppendAcknowledgement() = previous_;
}

namespace store_detail {

namespace fs = std::filesystem;

constexpr std::string_view kInvalidSessionIdMessage =
    "Session id must be non-empty, contain only alphanumeric characters, "
    "'-', '_', and '.', and start and end with an alphanumeric character";

bool IsAsciiAlnum(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9');
}

bool LooksLikeSessionPath(std::string_view s) noexcept {
  return s.ends_with(".jsonl") || s.find('/') != std::string_view::npos ||
         s.find('\\') != std::string_view::npos;
}

std::string EffectiveCwd(std::string_view cwd) {
  return cwd.empty() ? detail::CurrentWorkingDirectory()
                     : detail::NormalizePath(cwd);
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
  return fname.size() >= 4 && fname.starts_with("--") &&
         fname.ends_with("--") &&
         detail::PathsEqual(p.parent_path().string(), *root);
}

std::vector<std::string> ListSessionSubdirs(std::string_view sessions_root) {
  std::vector<std::string> dirs;
  std::error_code ec;
  if (!fs::is_directory(fs::path{sessions_root}, ec) || ec) {
    return dirs;
  }
  for (fs::directory_iterator it(fs::path{sessions_root}, ec);
       !ec && it != fs::directory_iterator{}; it.increment(ec)) {
    std::error_code st_ec;
    if (it->is_directory(st_ec) && !st_ec) {
      dirs.push_back(detail::NormalizePath(it->path().string()));
    }
  }
  std::sort(dirs.begin(), dirs.end());
  return dirs;
}

std::vector<std::string> ListJsonlFilesInDir(std::string_view dir) {
  std::vector<std::string> files;
  if (dir.empty()) {
    return files;
  }
  std::error_code ec;
  if (!fs::is_directory(fs::path{dir}, ec) || ec) {
    return files;
  }
  for (fs::directory_iterator it(fs::path{dir}, ec);
       !ec && it != fs::directory_iterator{}; it.increment(ec)) {
    const fs::path p = it->path();
    if (!p.filename().string().ends_with(".jsonl")) {
      continue;
    }
    std::error_code st_ec;
    if (it->is_regular_file(st_ec) && !st_ec) {
      files.push_back(detail::NormalizePath(p.string()));
    }
  }
  std::sort(files.begin(), files.end(), std::greater<>{});
  return files;
}

Status WriteNewFileExclusive(const std::string& file_path,
                             std::string_view data) {
  if (const fs::path parent = fs::path{file_path}.parent_path();
      !parent.empty()) {
    std::error_code ec;
    fs::create_directories(parent, ec);
    if (ec) {
      return Fail(ErrorCode::kIoError, "Failed to create session directory '" +
                                           parent.string() +
                                           "': " + ec.message());
    }
  }
  pike::UniqueFd fd{
      ::open(file_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)};
  if (!fd) {
    const int err = errno;
    return Fail(err == EEXIST ? ErrorCode::kAlreadyExists : ErrorCode::kIoError,
                "Failed to create session file '" + file_path +
                    "': " + std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  const Status wrote =
      pike::WriteAllFd(fd.Get(), data, "session file '" + file_path + "'");
  const int closed = fd.Close();
  if (!wrote.has_value() || closed != 0) {
    std::error_code rm_ec;
    fs::remove(fs::path{file_path}, rm_ec);
    if (!wrote.has_value()) {
      return wrote;
    }
    return Fail(ErrorCode::kIoError,
                "Failed to close session file '" + file_path + "'");
  }
  return Ok();
}

struct AppendResult {
  Status status;
  bool uncertain{false};
};

AppendResult AppendToExistingFile(const std::string& file_path,
                                  std::string_view data) {
  pike::UniqueFd fd{::open(file_path.c_str(), O_RDWR | O_APPEND | O_CLOEXEC)};
  if (!fd) {
    const int err = errno;
    return {Fail(err == ENOENT ? ErrorCode::kNotFound : ErrorCode::kIoError,
                 "Failed to open session file '" + file_path +
                     "' for append: " + std::strerror(err))
                .WithSysOrHttpCode(err)};
  }
  const off_t initial_size = ::lseek(fd.Get(), 0, SEEK_END);
  if (initial_size < 0) {
    const int err = errno;
    return {Fail(ErrorCode::kIoError,
                 "Cannot determine session file size before append: " +
                     std::string{std::strerror(err)})
                .WithSysOrHttpCode(err)};
  }
  // A crash can leave the last line cut off. Appending to it would make the
  // next record unreadable too, and with it the way back to all earlier ones.
  std::string after_torn_line;
  if (char last = '\n'; initial_size > 0 &&
                        ::pread(fd.Get(), &last, 1, initial_size - 1) == 1 &&
                        last != '\n') {
    after_torn_line.append(1, '\n').append(data);
    data = after_torn_line;
  }
  Status wrote =
      pike::WriteAllFd(fd.Get(), data, "session file '" + file_path + "'");
  int rollback_error = 0;
  if (!wrote) {
    const off_t end = ::lseek(fd.Get(), 0, SEEK_END);
    if (end < 0 ||
        (end != initial_size && ::ftruncate(fd.Get(), initial_size) != 0)) {
      rollback_error = errno;
    }
  }
  const int closed = fd.Close();
  if (closed != 0 && rollback_error == 0) rollback_error = errno;
  if (closed == 0 && std::exchange(LoseAppendAcknowledgement(), false)) {
    rollback_error = EIO;
  }
  if (rollback_error == 0) return {std::move(wrote)};
  const std::string cause = wrote ? "" : wrote.error().message + ". ";
  return {.status = Fail(ErrorCode::kIoError,
                         cause + "Session append outcome is uncertain for '" +
                             file_path + "': " + std::strerror(rollback_error) +
                             ". Close and reopen the session")
                        .WithSysOrHttpCode(rollback_error),
          .uncertain = true};
}

bool WorkspaceMatches(std::string_view session_cwd,
                      std::string_view workspace_filter) {
  return workspace_filter.empty() ||
         (!session_cwd.empty() &&
          detail::PathsEqual(session_cwd, workspace_filter));
}

std::string AllocateUniqueEntryId(std::unordered_set<std::string>& used_ids,
                                  std::string_view override_id = {}) {
  if (!override_id.empty()) {
    std::string id{override_id};
    used_ids.insert(id);
    return id;
  }
  for (int attempt = 0; attempt < 100; ++attempt) {
    if (std::string cand = detail::GenerateShortHexId();
        used_ids.insert(cand).second) {
      return cand;
    }
  }
  std::string fallback = detail::GenerateSessionId();
  used_ids.insert(fallback);
  return fallback;
}

Result<std::string> ResolveNewSessionId(std::string_view explicit_new_id) {
  if (explicit_new_id.empty()) {
    return detail::GenerateSessionId();
  }
  if (!IsValidSessionId(explicit_new_id)) {
    return Fail(ErrorCode::kInvalidArgument,
                std::string{kInvalidSessionIdMessage});
  }
  return std::string{explicit_new_id};
}

void UpdateSummaryForRecord(SessionSummary& summary,
                            const StoredRecord& stored) {
  ++summary.record_count;
  summary.updated_ms = std::max(summary.updated_ms, stored.created_at_ms);
  if (const auto* bh = std::get_if<BranchHeadRecord>(&stored.record)) {
    summary.active_record_id = bh->target_id.value_or("");
  } else {
    summary.active_record_id = stored.id;
  }
  if (detail::IsCountedMessageRecord(stored.record)) {
    ++summary.message_count;
  }
  if (summary.first_message.empty()) {
    if (const auto* u = std::get_if<UserPromptRecord>(&stored.record)) {
      summary.first_message = detail::SanitizeSessionName(u->text);
    }
  }
  if (const auto* info = std::get_if<SessionInfoRecord>(&stored.record)) {
    summary.name = detail::SanitizeSessionName(info->name.value_or(""));
  }
  summary.title = !summary.name.empty() ? summary.name : summary.first_message;
}

SessionSnapshot BuildSessionSnapshot(SessionHeader header,
                                     std::vector<StoredRecord> records,
                                     std::int64_t created_ms) {
  SessionSnapshot snap;
  snap.header = std::move(header);
  snap.summary.session_id = snap.header.id;
  snap.summary.cwd = snap.header.cwd;
  snap.summary.parent_session_path = snap.header.parent_session;
  snap.summary.created_ms = created_ms;
  snap.summary.updated_ms = created_ms;
  std::int64_t seq = 1;
  for (StoredRecord& rec : records) {
    rec.seq = seq++;
    UpdateSummaryForRecord(snap.summary, rec);
  }
  snap.records = std::move(records);
  return snap;
}

std::string SerializeSnapshotBody(const SessionHeader& hdr,
                                  std::span<const StoredRecord> records) {
  std::string body = detail::EncodeSessionHeaderLine(hdr);
  body.push_back('\n');
  for (const StoredRecord& rec : records) {
    const std::string rec_ts =
        rec.timestamp.empty() ? detail::FormatIsoTimestampMs(rec.created_at_ms)
                              : rec.timestamp;
    body += detail::EncodeSessionEntryLine(
        rec.id, rec.parent_id, rec_ts, rec.record,
        rec.turn_id ? std::string_view{*rec.turn_id} : std::string_view{});
    body.push_back('\n');
  }
  return body;
}

std::vector<StoredRecord> ActiveLineageRecords(const SessionSnapshot& src) {
  std::unordered_map<std::string_view, const StoredRecord*> by_id;
  by_id.reserve(src.records.size());
  for (const StoredRecord& rec : src.records) {
    by_id.emplace(rec.id, &rec);
  }
  std::vector<StoredRecord> lineage;
  std::string_view cur = src.summary.active_record_id;
  while (!cur.empty() && lineage.size() < src.records.size()) {
    const auto it = by_id.find(cur);
    if (it == by_id.end()) {
      break;
    }
    lineage.push_back(*it->second);
    cur = it->second->parent_id;
  }
  std::reverse(lineage.begin(), lineage.end());
  return lineage;
}

std::optional<ResolvedSessionPath> MatchSummaryInList(
    std::span<const SessionSummary> list, std::string_view arg,
    ResolvedSessionPath::Kind kind) {
  const SessionSummary* prefix_match = nullptr;
  for (const SessionSummary& s : list) {
    if (s.session_id == arg) {
      return ResolvedSessionPath{.kind = kind,
                                 .path = s.path,
                                 .session_id = s.session_id,
                                 .cwd = s.cwd};
    }
    if (prefix_match == nullptr && s.session_id.starts_with(arg)) {
      prefix_match = &s;
    }
  }
  if (prefix_match != nullptr) {
    return ResolvedSessionPath{.kind = kind,
                               .path = prefix_match->path,
                               .session_id = prefix_match->session_id,
                               .cwd = prefix_match->cwd};
  }
  return std::nullopt;
}

Result<std::pair<JsonlSessionStore, std::string>> OpenStoreForResolvedSession(
    std::string_view session_path_or_id, std::string_view session_dir) {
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
  return std::make_pair(std::move(store), std::move(resolved.path));
}

std::string ExtractSearchableText(const ConversationRecord& record) {
  std::string out;
  auto append_line = [&out](std::string_view piece) {
    if (!piece.empty()) {
      if (!out.empty()) {
        out += '\n';
      }
      out += piece;
    }
  };
  std::visit(pike::Overloaded{
                 [&](const UserPromptRecord& r) { out = r.text; },
                 [&](const AssistantTurnRecord& r) {
                   out = r.text;
                   for (const auto& tc : r.tool_calls) {
                     append_line(tc.name + " " + tc.arguments);
                   }
                   if (out.empty() && !r.blocks.empty()) {
                     for (const pike::ai::AssistantBlock& blk : r.blocks) {
                       std::visit(
                           pike::Overloaded{
                               [&](const pike::ai::TextBlock& t) {
                                 append_line(t.text);
                               },
                               [&](const pike::ai::ToolUseBlock& u) {
                                 append_line(u.name + " " + u.input_json);
                               },
                               [](const pike::ai::ThinkingBlock&) {},
                           },
                           blk);
                     }
                   }
                 },
                 [&](const ToolExecutionRecord& r) {
                   out = r.tool_name + "\n" + r.content.substr(0, 16384);
                 },
                 [&](const UserBashRecord& r) {
                   out = r.command + "\n" + r.output.substr(0, 16384);
                 },
                 [&](const CustomMessageRecord& r) {
                   out = r.custom_type + "\n" + r.text;
                 },
                 [&](const BranchSummaryRecord& r) { out = r.summary; },
                 [](const BranchHeadRecord&) {},
                 [&](const CompactionBoundaryRecord& r) { out = r.summary; },
                 [&](const SessionInfoRecord& r) { out = r.name.value_or(""); },
                 [](const SessionGenesisRecord&) {},
                 [](const RuntimeContextDeltaRecord&) {},
                 [](const ModelChangeRecord&) {},
                 [](const ThinkingLevelChangeRecord&) {},
                 [](const UsageRecord&) {},
                 [](const LabelRecord&) {},
                 [](const CodemodeStoreRecord&) {},
                 [&](const ContextHandoffRecord& r) {
                   append_line(r.context);
                   for (const ContextHandoffMessage& m : r.messages) {
                     append_line(m.text);
                   }
                 },
             },
             record);
  return out;
}

std::vector<std::string> TokenizeQuery(std::string_view query) {
  std::vector<std::string> tokens;
  std::unordered_set<std::string> seen;
  std::string cur;
  auto flush = [&]() {
    if (!cur.empty()) {
      if (seen.insert(cur).second) {
        tokens.push_back(cur);
      }
      cur.clear();
    }
  };
  for (const char ch : query) {
    const auto c = static_cast<unsigned char>(ch);
    if (std::isalnum(c) != 0 || c == '_') {
      cur.push_back(static_cast<char>(std::tolower(c)));
    } else {
      flush();
    }
  }
  flush();
  return tokens;
}

std::string BuildHighlightedSnippet(std::string_view text,
                                    std::string_view lower_text,
                                    const std::vector<std::string>& terms) {
  std::size_t best_pos = std::string::npos;
  std::size_t best_len = 0;
  for (const std::string& term : terms) {
    if (const std::size_t pos = lower_text.find(term);
        pos != std::string::npos && pos < best_pos) {
      best_pos = pos;
      best_len = term.size();
    }
  }
  if (best_pos == std::string::npos) {
    return std::string{text.substr(0, std::min<std::size_t>(text.size(), 96))};
  }
  const std::size_t start = best_pos > 32 ? best_pos - 32 : 0;
  const std::size_t end =
      std::min<std::size_t>(text.size(), best_pos + best_len + 64);
  std::string snippet;
  if (start > 0) {
    snippet += "...";
  }
  snippet.append(text.substr(start, best_pos - start));
  snippet.push_back('[');
  snippet.append(text.substr(best_pos, best_len));
  snippet.push_back(']');
  snippet.append(text.substr(best_pos + best_len, end - (best_pos + best_len)));
  if (end < text.size()) {
    snippet += "...";
  }
  return snippet;
}

}  // namespace store_detail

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
      if (const auto abs = std::filesystem::absolute(p, ec); !ec) {
        p = abs;
      }
    }
  }
  std::string out = p.lexically_normal().string();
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
  return out.substr(first, out.find_last_not_of(" \t\r\n") - first + 1);
}

std::string FormatFileTimestamp(std::string_view iso_timestamp) {
  std::string out = FormatIsoTimestampMs(
      ParseIsoTimestampMs(iso_timestamp).value_or(NowMs()));
  for (char& ch : out) {
    if (ch == ':' || ch == '.') {
      ch = '-';
    }
  }
  return out;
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

std::vector<SessionSearchHit> SearchSessionSnapshots(
    std::span<const SessionSnapshot> snapshots, std::string_view query,
    std::size_t limit) {
  std::vector<SessionSearchHit> hits;
  if (limit == 0) {
    return hits;
  }
  const std::vector<std::string> terms = store_detail::TokenizeQuery(query);
  if (terms.empty()) {
    return hits;
  }
  for (const SessionSnapshot& snap : snapshots) {
    for (const StoredRecord& rec : snap.records) {
      const std::string text = store_detail::ExtractSearchableText(rec.record);
      if (text.empty()) {
        continue;
      }
      const std::string lower = pike::ToLowerAscii(text);
      std::size_t matched_terms = 0;
      std::size_t total_occurrences = 0;
      for (const std::string& term : terms) {
        std::size_t pos = lower.find(term);
        if (pos == std::string::npos) {
          continue;
        }
        ++matched_terms;
        while (pos != std::string::npos) {
          ++total_occurrences;
          pos = lower.find(term, pos + term.size());
        }
      }
      if (matched_terms == 0) {
        continue;
      }
      hits.push_back({
          .session_id = snap.header.id,
          .record_id = rec.id,
          .title = snap.summary.title,
          .workspace_root = snap.header.cwd,
          .kind = std::string{ConversationRecordKind(rec.record)},
          .snippet = store_detail::BuildHighlightedSnippet(text, lower, terms),
          .created_at_ms = rec.created_at_ms,
          .score =
              static_cast<double>(matched_terms * 100U + total_occurrences),
      });
    }
  }
  std::sort(hits.begin(), hits.end(),
            [](const SessionSearchHit& a, const SessionSearchHit& b) {
              if (a.score != b.score) {
                return a.score > b.score;
              }
              if (a.created_at_ms != b.created_at_ms) {
                return a.created_at_ms > b.created_at_ms;
              }
              return a.record_id < b.record_id;
            });
  if (hits.size() > limit) {
    hits.resize(limit);
  }
  return hits;
}

}  // namespace detail

// ---- JsonlSessionStore ------------------------------------------------------

JsonlSessionStore::JsonlSessionStore(bool persisted, std::string session_dir,
                                     std::string cwd)
    : persisted_(persisted),
      session_dir_(std::move(session_dir)),
      cwd_(std::move(cwd)) {}

JsonlSessionStore JsonlSessionStore::InMemory(std::string_view cwd) {
  return JsonlSessionStore{false, {}, store_detail::EffectiveCwd(cwd)};
}

Result<JsonlSessionStore> JsonlSessionStore::Open(std::string_view session_dir,
                                                  std::string_view cwd) {
  if (session_dir.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session directory must not be empty");
  }
  return JsonlSessionStore{true, detail::NormalizePath(session_dir),
                           store_detail::EffectiveCwd(cwd)};
}

std::string JsonlSessionStore::MakeNewFilePath(
    std::string_view session_id, std::string_view iso_timestamp) const {
  if (!persisted_ || session_dir_.empty()) {
    return {};
  }
  const std::string ts = iso_timestamp.empty()
                             ? detail::FormatIsoTimestampMs(detail::NowMs())
                             : std::string{iso_timestamp};
  return (std::filesystem::path{session_dir_} /
          (detail::FormatFileTimestamp(ts) + "_" + std::string{session_id} +
           ".jsonl"))
      .string();
}

std::optional<std::string> JsonlSessionStore::ResolvePersistedFilePath(
    std::string_view session_id_or_path, bool allow_prefix) const {
  if (session_id_or_path.empty()) {
    return std::nullopt;
  }
  std::error_code ec;
  if (store_detail::LooksLikeSessionPath(session_id_or_path)) {
    const std::string norm = detail::NormalizePath(session_id_or_path, cwd_);
    if (std::filesystem::is_regular_file(norm, ec) && !ec) {
      return norm;
    }
    return std::nullopt;
  }
  if (const auto it = file_by_session_id_.find(std::string{session_id_or_path});
      it != file_by_session_id_.end()) {
    if (std::filesystem::is_regular_file(it->second, ec) && !ec) {
      return it->second;
    }
    file_by_session_id_.erase(it);
  }
  std::optional<std::string> prefix_match;
  for (const std::string& path :
       store_detail::ListJsonlFilesInDir(session_dir_)) {
    auto hdr = detail::ReadSessionHeaderOnly(path);
    if (!hdr) {
      continue;
    }
    file_by_session_id_[hdr->id] = path;
    if (hdr->id == session_id_or_path) {
      return path;
    }
    if (allow_prefix && !prefix_match &&
        hdr->id.starts_with(session_id_or_path)) {
      prefix_match = path;
    }
  }
  return prefix_match;
}

std::unordered_set<std::string>& JsonlSessionStore::UsedIdsFor(
    std::string_view session_id) const {
  return used_ids_by_session_[std::string{session_id}];
}

void JsonlSessionStore::SeedUsedIds(const SessionSnapshot& snap) const {
  auto& ids = used_ids_by_session_[snap.header.id];
  ids.reserve(ids.size() + snap.records.size() +
              snap.deferred_index.entries.size());
  for (const StoredRecord& rec : snap.records) {
    ids.insert(rec.id);
  }
  for (const DeferredLineRef& ref : snap.deferred_index.entries) {
    ids.insert(ref.id);
  }
}

Result<std::string> JsonlSessionStore::CommitNewSnapshot(
    SessionSnapshot snap, std::string_view file_path_override) {
  const std::string sid = snap.header.id;
  if (!persisted_) {
    snap.summary.path.clear();
    SeedUsedIds(snap);
    memory_sessions_.insert_or_assign(sid, std::move(snap));
    return sid;
  }
  const std::string file_path =
      file_path_override.empty()
          ? MakeNewFilePath(sid, snap.header.timestamp)
          : detail::NormalizePath(file_path_override, cwd_);
  PIKE_TRY(store_detail::WriteNewFileExclusive(
      file_path,
      store_detail::SerializeSnapshotBody(snap.header, snap.records)));
  file_by_session_id_[sid] = file_path;
  SeedUsedIds(snap);
  return file_path;
}

Status JsonlSessionStore::CheckWritable(std::string_view session_id) const {
  if (!uncertain_sessions_.empty() &&
      uncertain_sessions_.contains(std::string{session_id})) {
    return Fail(
        ErrorCode::kIoError,
        "Session append outcome is uncertain. Close and reopen the session");
  }
  return Ok();
}

Status JsonlSessionStore::AppendStoredRecords(
    std::string_view session_id, std::span<const StoredRecord> records) {
  PIKE_TRY(CheckWritable(session_id));
  if (records.empty()) {
    return Ok();
  }
  if (!persisted_) {
    const auto it = memory_sessions_.find(std::string{session_id});
    if (it == memory_sessions_.end()) {
      return Fail(ErrorCode::kNotFound,
                  "session '" + std::string{session_id} + "' does not exist");
    }
    SessionSnapshot& snap = it->second;
    for (const StoredRecord& rec : records) {
      StoredRecord stored = rec;
      stored.seq = static_cast<std::int64_t>(snap.records.size()) + 1;
      store_detail::UpdateSummaryForRecord(snap.summary, stored);
      snap.records.push_back(std::move(stored));
    }
    return Ok();
  }
  const auto file_path = ResolvePersistedFilePath(session_id, false);
  if (!file_path) {
    return Fail(ErrorCode::kNotFound,
                "session '" + std::string{session_id} + "' does not exist");
  }
  std::string payload;
  for (const StoredRecord& rec : records) {
    payload += detail::EncodeSessionEntryLine(
        rec.id, rec.parent_id, rec.timestamp, rec.record,
        rec.turn_id ? std::string_view{*rec.turn_id} : std::string_view{});
    payload.push_back('\n');
  }
  auto result = store_detail::AppendToExistingFile(*file_path, payload);
  if (result.uncertain) uncertain_sessions_.emplace(session_id);
  return std::move(result.status);
}

std::string JsonlSessionStore::BuildSessionFilePath(
    std::string_view session_id, std::string_view iso_timestamp) const {
  return MakeNewFilePath(session_id, iso_timestamp);
}

std::optional<std::string> JsonlSessionStore::FindFileForSessionId(
    std::string_view session_id) const {
  return persisted_ ? ResolvePersistedFilePath(session_id, false)
                    : std::nullopt;
}

Result<std::string> JsonlSessionStore::ResolveExistingFilePath(
    std::string_view session_id_or_path) const {
  if (session_id_or_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session id or path must not be empty");
  }
  const auto file_path = ResolvePersistedFilePath(session_id_or_path, true);
  if (!file_path) {
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_id_or_path} + "' does not exist");
  }
  return *file_path;
}

Result<std::string> JsonlSessionStore::EnsureSessionFile(
    std::string_view session_id, std::string_view explicit_name,
    std::string_view parent_session, std::string_view workspace_override,
    std::string_view timestamp_iso, std::string_view file_path_override) {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  if (!persisted_) {
    if (memory_sessions_.contains(std::string{session_id})) {
      return std::string{};
    }
  } else if (auto existing = ResolvePersistedFilePath(session_id, false)) {
    return *existing;
  }

  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = timestamp_iso.empty()
                             ? detail::FormatIsoTimestampMs(now_ms)
                             : std::string{timestamp_iso};
  const std::int64_t ts_ms = detail::ParseIsoTimestampMs(ts).value_or(now_ms);
  const std::string ws = workspace_override.empty()
                             ? cwd_
                             : detail::NormalizePath(workspace_override);
  std::vector<StoredRecord> records;
  if (const std::string name = detail::SanitizeSessionName(explicit_name);
      !name.empty()) {
    records.push_back({
        .id = store_detail::AllocateUniqueEntryId(UsedIdsFor(session_id)),
        .timestamp = ts,
        .created_at_ms = ts_ms,
        .record = SessionInfoRecord{.name = name},
    });
  }
  PIKE_ASSIGN_OR_RETURN(
      std::string committed,
      CommitNewSnapshot(store_detail::BuildSessionSnapshot(
                            {.version = kCurrentSessionVersion,
                             .id = std::string{session_id},
                             .timestamp = ts,
                             .cwd = ws,
                             .parent_session = std::string{parent_session}},
                            std::move(records), ts_ms),
                        file_path_override));
  return persisted_ ? committed : std::string{};
}

Result<std::string> JsonlSessionStore::CreateSessionWithRecord(
    std::string_view session_id, std::string_view explicit_name,
    const ConversationRecord& record, std::string_view parent_session,
    std::string_view record_id_override, std::string_view timestamp_iso,
    std::string_view workspace_override, std::string_view file_path_override,
    std::string_view turn_id) {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = timestamp_iso.empty()
                             ? detail::FormatIsoTimestampMs(now_ms)
                             : std::string{timestamp_iso};
  const std::int64_t ts_ms = detail::ParseIsoTimestampMs(ts).value_or(now_ms);
  const std::string ws = workspace_override.empty()
                             ? cwd_
                             : detail::NormalizePath(workspace_override);
  auto& used_ids = UsedIdsFor(session_id);
  std::vector<StoredRecord> records;
  std::string info_id;
  if (!std::holds_alternative<SessionInfoRecord>(record)) {
    if (const std::string name = detail::SanitizeSessionName(explicit_name);
        !name.empty()) {
      info_id = store_detail::AllocateUniqueEntryId(used_ids);
      records.push_back({.id = info_id,
                         .timestamp = ts,
                         .created_at_ms = ts_ms,
                         .record = SessionInfoRecord{.name = name}});
    }
  }
  const std::string rec_id =
      store_detail::AllocateUniqueEntryId(used_ids, record_id_override);
  std::optional<std::string> opt_turn_id =
      turn_id.empty() ? std::nullopt : std::optional<std::string>{turn_id};
  records.push_back({.id = rec_id,
                     .parent_id = info_id,
                     .timestamp = ts,
                     .created_at_ms = ts_ms,
                     .turn_id = std::move(opt_turn_id),
                     .record = record});
  PIKE_TRY(
      CommitNewSnapshot(store_detail::BuildSessionSnapshot(
                            {.version = kCurrentSessionVersion,
                             .id = std::string{session_id},
                             .timestamp = ts,
                             .cwd = ws,
                             .parent_session = std::string{parent_session}},
                            std::move(records), ts_ms),
                        file_path_override));
  return rec_id;
}

Result<std::string> JsonlSessionStore::Append(
    std::string_view session_id, std::string_view parent_id,
    const ConversationRecord& record, std::string_view record_id_override,
    std::string_view timestamp_iso, std::string_view turn_id) {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = timestamp_iso.empty()
                             ? detail::FormatIsoTimestampMs(now_ms)
                             : std::string{timestamp_iso};
  const std::string rec_id = store_detail::AllocateUniqueEntryId(
      UsedIdsFor(session_id), record_id_override);
  std::optional<std::string> opt_turn_id =
      turn_id.empty() ? std::nullopt : std::optional<std::string>{turn_id};
  const StoredRecord stored{
      .id = rec_id,
      .parent_id = std::string{parent_id},
      .timestamp = ts,
      .created_at_ms = detail::ParseIsoTimestampMs(ts).value_or(now_ms),
      .turn_id = std::move(opt_turn_id),
      .record = record,
  };
  PIKE_TRY(AppendStoredRecords(session_id,
                               std::span<const StoredRecord>{&stored, 1}));
  return rec_id;
}

Result<std::vector<std::string>> JsonlSessionStore::AppendBatch(
    std::string_view session_id, std::string_view initial_parent_id,
    std::span<const ConversationRecord> records, std::string_view turn_id) {
  std::vector<std::string> ids;
  if (records.empty()) {
    return ids;
  }
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = detail::FormatIsoTimestampMs(now_ms);
  auto& used_ids = UsedIdsFor(session_id);
  std::vector<StoredRecord> batch;
  batch.reserve(records.size());
  ids.reserve(records.size());
  std::string parent{initial_parent_id};
  for (const ConversationRecord& rec : records) {
    std::string id = store_detail::AllocateUniqueEntryId(used_ids);
    const bool apply_turn = !turn_id.empty() &&
                            !std::holds_alternative<SessionInfoRecord>(rec) &&
                            !std::holds_alternative<BranchHeadRecord>(rec);
    batch.push_back({.id = id,
                     .parent_id = parent,
                     .timestamp = ts,
                     .created_at_ms = now_ms,
                     .turn_id = apply_turn ? std::optional<std::string>{turn_id}
                                           : std::nullopt,
                     .record = rec});
    if (const auto* bh = std::get_if<BranchHeadRecord>(&rec)) {
      parent = bh->target_id.value_or("");
    } else {
      parent = id;
    }
    ids.push_back(std::move(id));
  }
  PIKE_TRY(AppendStoredRecords(session_id, batch));
  return ids;
}

Result<SessionSnapshot> JsonlSessionStore::LoadSession(
    std::string_view session_id_or_path, bool lazy_pre_compaction) {
  if (session_id_or_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session id or path must not be empty");
  }
  if (!persisted_) {
    if (const auto it = memory_sessions_.find(std::string{session_id_or_path});
        it != memory_sessions_.end()) {
      return it->second;
    }
    for (const auto& [id, snap] : memory_sessions_) {
      if (id.starts_with(session_id_or_path)) {
        return snap;
      }
    }
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_id_or_path} + "' does not exist");
  }
  const auto file_path = ResolvePersistedFilePath(session_id_or_path, true);
  if (!file_path) {
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_id_or_path} + "' does not exist");
  }
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap,
                        detail::ParseSnapshotFromJsonlFile(
                            *file_path, cwd_, lazy_pre_compaction));
  file_by_session_id_[snap.header.id] = *file_path;
  SeedUsedIds(snap);
  return snap;
}

Result<std::vector<SessionSummary>> JsonlSessionStore::ListSessions(
    std::string_view workspace_filter) const {
  std::vector<SessionSummary> out;
  if (!persisted_) {
    out.reserve(memory_sessions_.size());
    for (const auto& [_, snap] : memory_sessions_) {
      if (store_detail::WorkspaceMatches(snap.header.cwd, workspace_filter)) {
        out.push_back(snap.summary);
      }
    }
    detail::SortSummaries(out);
    return out;
  }
  const auto files = store_detail::ListJsonlFilesInDir(session_dir_);
  out.reserve(files.size());
  for (const std::string& path : files) {
    auto summary = detail::ReadSessionSummaryFromJsonlFile(path, cwd_);
    if (!summary) {
      continue;
    }
    file_by_session_id_[summary->session_id] = path;
    if (store_detail::WorkspaceMatches(summary->cwd, workspace_filter)) {
      out.push_back(std::move(*summary));
    }
  }
  detail::SortSummaries(out);
  return out;
}

Result<std::string> JsonlSessionStore::ForkSession(
    std::string_view source_id_or_path, std::string_view new_cwd,
    std::string_view explicit_new_id) {
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot src, LoadSession(source_id_or_path));
  PIKE_ASSIGN_OR_RETURN(std::string new_id,
                        store_detail::ResolveNewSessionId(explicit_new_id));
  const std::int64_t now_ms = detail::NowMs();
  return CommitNewSnapshot(store_detail::BuildSessionSnapshot(
      {.version = kCurrentSessionVersion,
       .id = std::move(new_id),
       .timestamp = detail::FormatIsoTimestampMs(now_ms),
       .cwd = new_cwd.empty() ? (src.header.cwd.empty() ? cwd_ : src.header.cwd)
                              : detail::NormalizePath(new_cwd),
       .parent_session =
           src.summary.path.empty() ? src.header.id : src.summary.path},
      store_detail::ActiveLineageRecords(src), now_ms));
}

Result<std::string> JsonlSessionStore::CreateBranchedSession(
    const SessionHeader& source_header, std::string_view parent_session_path,
    std::span<const StoredRecord> entries,
    const std::unordered_map<std::string, std::pair<std::string, std::string>>&
        labels,
    std::string_view explicit_new_id) {
  PIKE_ASSIGN_OR_RETURN(std::string new_id,
                        store_detail::ResolveNewSessionId(explicit_new_id));
  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = detail::FormatIsoTimestampMs(now_ms);

  std::vector<StoredRecord> out_records;
  std::unordered_set<std::string> path_ids;
  std::unordered_map<std::string, std::string> replacement_by_label_id;
  std::vector<std::string> pending_label_ids;
  std::string parent_id;
  for (const StoredRecord& src_rec : entries) {
    if (std::holds_alternative<BranchHeadRecord>(src_rec.record)) {
      continue;
    }
    if (std::holds_alternative<LabelRecord>(src_rec.record)) {
      pending_label_ids.push_back(src_rec.id);
      continue;
    }
    for (const std::string& lbl_id : pending_label_ids) {
      replacement_by_label_id.emplace(lbl_id, src_rec.id);
    }
    pending_label_ids.clear();

    ConversationRecord adjusted = src_rec.record;
    if (auto* comp = std::get_if<CompactionBoundaryRecord>(&adjusted);
        comp && comp->first_kept_record_id != src_rec.id) {
      if (const auto it =
              replacement_by_label_id.find(comp->first_kept_record_id);
          it != replacement_by_label_id.end()) {
        comp->first_kept_record_id = it->second;
      }
    }
    path_ids.insert(src_rec.id);
    const std::string eff_ts =
        src_rec.timestamp.empty() ? ts : src_rec.timestamp;
    out_records.push_back(
        {.id = src_rec.id,
         .parent_id = parent_id,
         .timestamp = eff_ts,
         .created_at_ms = detail::ParseIsoTimestampMs(eff_ts).value_or(now_ms),
         .turn_id = src_rec.turn_id,
         .record = std::move(adjusted)});
    parent_id = src_rec.id;
  }

  std::vector<std::string> label_targets;
  for (const auto& [target_id, _] : labels) {
    if (path_ids.contains(target_id)) {
      label_targets.push_back(target_id);
    }
  }
  std::sort(label_targets.begin(), label_targets.end());
  for (const std::string& target_id : label_targets) {
    const auto& [lbl_text, lbl_ts] = labels.at(target_id);
    const std::string lbl_id = store_detail::AllocateUniqueEntryId(path_ids);
    const std::string eff_ts = lbl_ts.empty() ? ts : lbl_ts;
    out_records.push_back({
        .id = lbl_id,
        .parent_id = parent_id,
        .timestamp = eff_ts,
        .created_at_ms = detail::ParseIsoTimestampMs(eff_ts).value_or(now_ms),
        .record = LabelRecord{.target_id = target_id, .label = lbl_text},
    });
    parent_id = lbl_id;
  }

  return CommitNewSnapshot(store_detail::BuildSessionSnapshot(
      {.version = kCurrentSessionVersion,
       .id = std::move(new_id),
       .timestamp = ts,
       .cwd = source_header.cwd.empty() ? cwd_ : source_header.cwd,
       .parent_session = std::string{parent_session_path}},
      std::move(out_records), now_ms));
}

Result<std::string> JsonlSessionStore::CloneSession(
    const SessionHeader& source_header, std::string_view parent_session_path,
    std::span<const StoredRecord> all_records,
    std::string_view active_cursor_id) {
  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = detail::FormatIsoTimestampMs(now_ms);
  std::vector<StoredRecord> ordered(all_records.begin(), all_records.end());
  std::string effective_tail_cursor;
  if (!ordered.empty()) {
    if (const auto* bh =
            std::get_if<BranchHeadRecord>(&ordered.back().record)) {
      effective_tail_cursor = bh->target_id.value_or("");
    } else {
      effective_tail_cursor = ordered.back().id;
    }
  }
  if (effective_tail_cursor != active_cursor_id) {
    std::unordered_set<std::string> used;
    used.reserve(ordered.size() + 1U);
    for (const StoredRecord& rec : ordered) {
      used.insert(rec.id);
    }
    ordered.push_back({
        .id = store_detail::AllocateUniqueEntryId(used),
        .parent_id = std::string{active_cursor_id},
        .timestamp = ts,
        .created_at_ms = now_ms,
        .record =
            BranchHeadRecord{
                .target_id = active_cursor_id.empty()
                                 ? std::nullopt
                                 : std::optional<std::string>{active_cursor_id},
            },
    });
  }
  return CommitNewSnapshot(store_detail::BuildSessionSnapshot(
      {.version = kCurrentSessionVersion,
       .id = detail::GenerateSessionId(),
       .timestamp = ts,
       .cwd = source_header.cwd.empty() ? cwd_ : source_header.cwd,
       .parent_session = std::string{parent_session_path}},
      std::move(ordered), now_ms));
}

Status JsonlSessionStore::DeleteSession(std::string_view session_id_or_path) {
  if (session_id_or_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session id or path must not be empty");
  }
  if (!persisted_) {
    if (memory_sessions_.erase(std::string{session_id_or_path}) == 0) {
      return Fail(
          ErrorCode::kNotFound,
          "session '" + std::string{session_id_or_path} + "' does not exist");
    }
    used_ids_by_session_.erase(std::string{session_id_or_path});
    return Ok();
  }
  const auto file_path = ResolvePersistedFilePath(session_id_or_path, true);
  if (!file_path) {
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_id_or_path} + "' does not exist");
  }
  const auto hdr = detail::ReadSessionHeaderOnly(*file_path);
  if (!hdr) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "Refusing to delete '" + *file_path + "': not a valid session file");
  }
  PIKE_ASSIGN_OR_RETURN(
      pike::AdvisoryFileLock lock,
      pike::AdvisoryFileLock::Acquire(
          *file_path, {.exclusive = true, .label = "session file"}));
  std::error_code ec;
  const bool removed =
      std::filesystem::remove(std::filesystem::path{*file_path}, ec);
  lock.Release();
  if (ec) {
    return Fail(ErrorCode::kIoError, "Failed to delete session file '" +
                                         *file_path + "': " + ec.message());
  }
  if (!removed) {
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_id_or_path} + "' does not exist");
  }
  if (!hdr->id.empty()) {
    file_by_session_id_.erase(hdr->id);
    used_ids_by_session_.erase(hdr->id);
  }
  return Ok();
}

Status JsonlSessionStore::RenameSession(std::string_view session_id_or_path,
                                        std::string_view new_name) {
  const std::string sanitized = detail::SanitizeSessionName(new_name);
  if (sanitized.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session name must not be empty or whitespace");
  }
  std::optional<pike::AdvisoryFileLock> lock;
  if (persisted_) {
    PIKE_ASSIGN_OR_RETURN(std::string file_path,
                          ResolveExistingFilePath(session_id_or_path));
    PIKE_ASSIGN_OR_RETURN(
        lock, pike::AdvisoryFileLock::Acquire(
                  file_path, {.exclusive = true, .label = "session file"}));
  }
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap, LoadSession(session_id_or_path));
  PIKE_TRY(Append(snap.header.id, snap.summary.active_record_id,
                  SessionInfoRecord{.name = sanitized}));
  return Ok();
}

Result<std::vector<SessionSearchHit>> JsonlSessionStore::SearchSessions(
    std::string_view query, std::string_view workspace_filter,
    std::size_t limit) const {
  if (query.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "search query must not be empty");
  }
  std::vector<SessionSnapshot> candidates;
  if (!persisted_) {
    for (const auto& [_, snap] : memory_sessions_) {
      if (store_detail::WorkspaceMatches(snap.header.cwd, workspace_filter)) {
        candidates.push_back(snap);
      }
    }
  } else {
    for (const std::string& path :
         store_detail::ListJsonlFilesInDir(session_dir_)) {
      if (auto snap = detail::ParseSnapshotFromJsonlFile(path, cwd_);
          snap &&
          store_detail::WorkspaceMatches(snap->header.cwd, workspace_filter)) {
        candidates.push_back(std::move(*snap));
      }
    }
  }
  return detail::SearchSessionSnapshots(candidates, query, limit);
}

Result<std::string> JsonlSessionStore::ExportToJsonlFile(
    const SessionHeader& header, std::span<const StoredRecord> records,
    std::string_view default_cwd, std::string_view output_path,
    std::string_view source_session_path) {
  return detail::ExportSnapshotToJsonlFile(header, records, default_cwd,
                                           output_path, source_session_path);
}

Result<SessionSnapshot> JsonlSessionStore::ParseJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd) {
  return detail::ParseSnapshotFromJsonlFile(input_path, fallback_cwd);
}

Result<std::string> JsonlSessionStore::ImportJsonlFile(
    std::string_view input_path) {
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot parsed,
                        detail::ParseSnapshotFromJsonlFile(input_path, cwd_));
  std::string sid = parsed.header.id;
  if (sid.empty() || !IsValidSessionId(sid) ||
      (persisted_ ? ResolvePersistedFilePath(sid, false).has_value()
                  : memory_sessions_.contains(sid))) {
    sid = detail::GenerateSessionId();
  }
  parsed.header.id = sid;
  parsed.header.version = kCurrentSessionVersion;
  if (parsed.header.cwd.empty()) {
    parsed.header.cwd = cwd_;
  }
  if (parsed.header.timestamp.empty()) {
    parsed.header.timestamp = detail::FormatIsoTimestampMs(detail::NowMs());
  }
  parsed.summary.session_id = sid;
  return CommitNewSnapshot(std::move(parsed));
}

// ---- ConversationHistory ----------------------------------------------------

ConversationHistory::ConversationHistory()
    : ConversationHistory(std::string{}) {}

ConversationHistory::ConversationHistory(std::string session_id)
    : session_id_(std::move(session_id)) {
  header_.version = kCurrentSessionVersion;
  header_.id = session_id_;
  header_.timestamp = detail::FormatIsoTimestampMs(detail::NowMs());
}

ConversationHistory::ConversationHistory(ConversationHistory&& other) noexcept
    : session_id_(std::move(other.session_id_)),
      session_locator_(std::move(other.session_locator_)),
      header_(std::move(other.header_)),
      active_cursor_(std::move(other.active_cursor_)),
      entries_(std::move(other.entries_)),
      unsupported_record_count_(
          std::exchange(other.unsupported_record_count_, 0)),
      has_deferred_prefix_(std::exchange(other.has_deferred_prefix_, false)),
      deferred_index_(std::move(other.deferred_index_)),
      deferred_context_settings_(std::move(other.deferred_context_settings_)),
      deferred_compaction_count_(
          std::exchange(other.deferred_compaction_count_, 0)),
      index_by_id_(std::move(other.index_by_id_)),
      labels_by_id_(std::move(other.labels_by_id_)),
      store_(std::exchange(other.store_, nullptr)),
      pending_name_(std::move(other.pending_name_)),
      session_committed_(std::exchange(other.session_committed_, false)),
      file_lock_(std::move(other.file_lock_)) {
  other.session_id_.clear();
  other.session_locator_.clear();
  other.header_ = SessionHeader{};
  other.active_cursor_.clear();
  other.entries_.clear();
  other.index_by_id_.clear();
  other.labels_by_id_.clear();
  other.pending_name_.clear();
}

ConversationHistory& ConversationHistory::operator=(
    ConversationHistory&& other) noexcept {
  if (this != &other) {
    ConversationHistory tmp(std::move(other));
    std::swap(session_id_, tmp.session_id_);
    std::swap(session_locator_, tmp.session_locator_);
    std::swap(header_, tmp.header_);
    std::swap(active_cursor_, tmp.active_cursor_);
    std::swap(entries_, tmp.entries_);
    std::swap(unsupported_record_count_, tmp.unsupported_record_count_);
    std::swap(has_deferred_prefix_, tmp.has_deferred_prefix_);
    std::swap(deferred_index_, tmp.deferred_index_);
    std::swap(deferred_context_settings_, tmp.deferred_context_settings_);
    std::swap(deferred_compaction_count_, tmp.deferred_compaction_count_);
    std::swap(index_by_id_, tmp.index_by_id_);
    std::swap(labels_by_id_, tmp.labels_by_id_);
    std::swap(store_, tmp.store_);
    std::swap(pending_name_, tmp.pending_name_);
    std::swap(session_committed_, tmp.session_committed_);
    std::swap(file_lock_, tmp.file_lock_);
  }
  return *this;
}

Result<ConversationHistory> ConversationHistory::Create(
    JsonlSessionStore& store, std::string_view explicit_name,
    std::string_view session_id, std::string_view parent_session,
    std::string_view cwd_override) {
  PIKE_ASSIGN_OR_RETURN(std::string id,
                        store_detail::ResolveNewSessionId(session_id));
  ConversationHistory history{id};
  history.store_ = &store;
  history.header_.cwd = cwd_override.empty()
                            ? std::string{store.cwd()}
                            : detail::NormalizePath(cwd_override);
  history.header_.parent_session = std::string{parent_session};
  history.pending_name_ = detail::SanitizeSessionName(explicit_name);
  if (store.is_persisted()) {
    history.session_locator_ =
        store.BuildSessionFilePath(id, history.header_.timestamp);
  }
  return history;
}

Status ConversationHistory::EnsurePersistedFile() {
  if (store_ == nullptr || session_committed_) {
    return Ok();
  }
  PIKE_ASSIGN_OR_RETURN(std::string path,
                        store_->EnsureSessionFile(
                            session_id_, {}, header_.parent_session,
                            header_.cwd, header_.timestamp, session_locator_));
  session_committed_ = true;
  if (store_->is_persisted() && !path.empty()) {
    session_locator_ = std::move(path);
    if (!file_lock_.Held()) {
      PIKE_ASSIGN_OR_RETURN(
          file_lock_,
          pike::AdvisoryFileLock::Acquire(
              session_locator_, {.exclusive = true, .label = "session file"}));
    }
  }
  return Ok();
}

void ConversationHistory::PopulateFromSnapshot(SessionSnapshot snapshot) {
  header_ = std::move(snapshot.header);
  unsupported_record_count_ = snapshot.unsupported_record_count;
  has_deferred_prefix_ = snapshot.has_deferred_prefix;
  deferred_index_ = std::move(snapshot.deferred_index);
  deferred_context_settings_ = std::move(snapshot.deferred_context_settings);
  deferred_compaction_count_ = snapshot.deferred_compaction_count;
  entries_.clear();
  index_by_id_.clear();
  labels_by_id_.clear();
  entries_.reserve(snapshot.records.size());
  index_by_id_.reserve(snapshot.records.size());
  for (StoredRecord& stored : snapshot.records) {
    index_by_id_.emplace(stored.id, entries_.size());
    entries_.push_back({.id = std::move(stored.id),
                        .parent_id = std::move(stored.parent_id),
                        .timestamp = std::move(stored.timestamp),
                        .turn_id = std::move(stored.turn_id),
                        .record = std::make_shared<const ConversationRecord>(
                            std::move(stored.record))});
    UpdateMetadataForEntry(entries_.back());
  }
}

Result<ConversationHistory> ConversationHistory::Load(
    JsonlSessionStore& store, std::string_view session_id_or_path,
    pike::AdvisoryFileLock* existing_lock) {
  pike::AdvisoryFileLock acquired_lock;
  const bool reuse_existing = existing_lock != nullptr && existing_lock->Held();
  std::string load_target{session_id_or_path};
  if (store.is_persisted()) {
    PIKE_ASSIGN_OR_RETURN(load_target,
                          store.ResolveExistingFilePath(session_id_or_path));
    if (!reuse_existing) {
      PIKE_ASSIGN_OR_RETURN(
          acquired_lock,
          pike::AdvisoryFileLock::Acquire(
              load_target, {.exclusive = true, .label = "session file"}));
    }
  }
  PIKE_ASSIGN_OR_RETURN(
      SessionSnapshot snapshot,
      store.LoadSession(load_target, /*lazy_pre_compaction=*/true));
  ConversationHistory history{snapshot.header.id};
  history.store_ = &store;
  history.session_locator_ =
      store.is_persisted() ? snapshot.summary.path : std::string{};
  history.session_committed_ = true;
  history.active_cursor_ = snapshot.summary.active_record_id;
  if (store.is_persisted()) {
    history.file_lock_ =
        reuse_existing ? std::move(*existing_lock) : std::move(acquired_lock);
  }
  history.PopulateFromSnapshot(std::move(snapshot));
  return history;
}

Status ConversationHistory::HydrateFullHistory() {
  if (!has_deferred_prefix_) {
    return Ok();
  }
  if (store_ == nullptr || !store_->is_persisted()) {
    has_deferred_prefix_ = false;
    deferred_index_ = {};
    deferred_context_settings_.reset();
    deferred_compaction_count_ = 0;
    return Ok();
  }
  const std::string preserved_cursor = active_cursor_;
  if (!deferred_index_.entries.empty() && !session_locator_.empty()) {
    const std::int64_t fallback_ms =
        detail::ParseIsoTimestampMs(header_.timestamp)
            .value_or(detail::NowMs());
    if (auto hydrated = detail::HydrateDeferredEntriesFromJsonlFile(
            session_locator_, store_->cwd(), deferred_index_, fallback_ms,
            entries_);
        hydrated.has_value()) {
      has_deferred_prefix_ = false;
      deferred_index_ = {};
      deferred_context_settings_.reset();
      deferred_compaction_count_ = 0;
      entries_ = std::move(*hydrated);
      index_by_id_.clear();
      labels_by_id_.clear();
      index_by_id_.reserve(entries_.size());
      for (std::size_t i = 0; i < entries_.size(); ++i) {
        index_by_id_.emplace(entries_[i].id, i);
        UpdateMetadataForEntry(entries_[i]);
      }
      if (!preserved_cursor.empty() &&
          index_by_id_.contains(preserved_cursor)) {
        active_cursor_ = preserved_cursor;
      } else if (!entries_.empty()) {
        active_cursor_ = entries_.back().id;
      }
      return Ok();
    }
  }
  const std::string target =
      !session_locator_.empty() ? session_locator_ : session_id_;
  PIKE_ASSIGN_OR_RETURN(
      SessionSnapshot snapshot,
      store_->LoadSession(target, /*lazy_pre_compaction=*/false));
  const std::string fallback_cursor = snapshot.summary.active_record_id;
  PopulateFromSnapshot(std::move(snapshot));
  if (!preserved_cursor.empty() && index_by_id_.contains(preserved_cursor)) {
    active_cursor_ = preserved_cursor;
  } else {
    active_cursor_ = fallback_cursor;
  }
  return Ok();
}

void ConversationHistory::UpdateMetadataForEntry(const HistoryEntry& entry) {
  if (const auto* lbl = std::get_if<LabelRecord>(entry.record.get())) {
    if (lbl->label && !lbl->label->empty()) {
      labels_by_id_.insert_or_assign(
          lbl->target_id, std::make_pair(*lbl->label, entry.timestamp));
    } else {
      labels_by_id_.erase(lbl->target_id);
    }
  } else if (entry.record &&
             std::holds_alternative<SessionInfoRecord>(*entry.record)) {
    pending_name_.clear();
  }
}

Result<std::string> ConversationHistory::Append(ConversationRecord record,
                                                std::string_view turn_id) {
  const std::array<ConversationRecord, 1> single{std::move(record)};
  PIKE_ASSIGN_OR_RETURN(std::vector<std::string> ids,
                        AppendBatch(single, turn_id));
  return ids.empty() ? std::string{} : std::move(ids.back());
}

namespace {

[[nodiscard]] std::string_view EffectiveTurnIdForRecord(
    const ConversationRecord& rec, std::string_view turn_id) noexcept {
  if (turn_id.empty() || std::holds_alternative<SessionInfoRecord>(rec) ||
      std::holds_alternative<BranchHeadRecord>(rec)) {
    return {};
  }
  return turn_id;
}

template <typename ContainsFn>
std::vector<std::string> AllocateDetachedIds(std::size_t count,
                                             const ContainsFn& exists) {
  std::vector<std::string> ids;
  ids.reserve(count);
  for (std::size_t r = 0; r < count; ++r) {
    std::string id;
    for (int i = 0; i < 100; ++i) {
      std::string cand = detail::GenerateShortHexId();
      if (!exists(cand) &&
          std::find(ids.begin(), ids.end(), cand) == ids.end()) {
        id = std::move(cand);
        break;
      }
    }
    ids.push_back(id.empty() ? detail::GenerateSessionId() : std::move(id));
  }
  return ids;
}

}  // namespace

Status ConversationHistory::CheckWritable() const {
  return store_ ? store_->CheckWritable(session_id_) : Ok();
}

Result<std::vector<std::string>> ConversationHistory::AppendBatch(
    std::span<const ConversationRecord> records, std::string_view turn_id) {
  if (records.empty()) {
    return std::vector<std::string>{};
  }
  std::vector<ConversationRecord> with_name;
  std::span<const ConversationRecord> effective = records;
  bool prepended_name = false;
  if (!session_committed_ && !pending_name_.empty() &&
      !std::holds_alternative<SessionInfoRecord>(records.front())) {
    with_name.reserve(records.size() + 1);
    with_name.emplace_back(SessionInfoRecord{.name = pending_name_});
    with_name.insert(with_name.end(), records.begin(), records.end());
    effective = with_name;
    pending_name_.clear();
    prepended_name = true;
  }

  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());
  std::vector<std::string> ids;
  if (store_ == nullptr) {
    ids = AllocateDetachedIds(effective.size(), [this](std::string_view cand) {
      return index_by_id_.contains(cand);
    });
  } else if (!session_committed_ && effective.size() == 1) {
    if (std::holds_alternative<SessionInfoRecord>(effective.front())) {
      pending_name_.clear();
    }
    PIKE_ASSIGN_OR_RETURN(
        std::string single_id,
        store_->CreateSessionWithRecord(
            session_id_, {}, effective.front(), header_.parent_session, {}, ts,
            header_.cwd, session_locator_,
            EffectiveTurnIdForRecord(effective.front(), turn_id)));
    session_committed_ = true;
    if (store_->is_persisted()) {
      if (auto p = store_->FindFileForSessionId(session_id_)) {
        session_locator_ = std::move(*p);
      }
      if (!session_locator_.empty() && !file_lock_.Held()) {
        PIKE_ASSIGN_OR_RETURN(
            file_lock_, pike::AdvisoryFileLock::Acquire(
                            session_locator_,
                            {.exclusive = true, .label = "session file"}));
      }
    }
    ids.push_back(std::move(single_id));
  } else {
    if (!session_committed_) {
      if (std::holds_alternative<SessionInfoRecord>(effective.front())) {
        pending_name_.clear();
      }
      PIKE_TRY(EnsurePersistedFile());
    }
    if (effective.size() == 1) {
      PIKE_ASSIGN_OR_RETURN(
          std::string single_id,
          store_->Append(session_id_, active_cursor_, effective.front(), {}, ts,
                         EffectiveTurnIdForRecord(effective.front(), turn_id)));
      ids.push_back(std::move(single_id));
    } else {
      PIKE_ASSIGN_OR_RETURN(
          ids,
          store_->AppendBatch(session_id_, active_cursor_, effective, turn_id));
    }
  }

  entries_.reserve(entries_.size() + effective.size());
  index_by_id_.reserve(index_by_id_.size() + effective.size());
  std::string parent = active_cursor_;
  for (std::size_t i = 0; i < effective.size(); ++i) {
    const std::string_view eff_turn =
        EffectiveTurnIdForRecord(effective[i], turn_id);
    index_by_id_.emplace(ids[i], entries_.size());
    entries_.push_back(
        {.id = ids[i],
         .parent_id = parent,
         .timestamp = ts,
         .turn_id = eff_turn.empty() ? std::nullopt
                                     : std::optional<std::string>{eff_turn},
         .record = std::make_shared<const ConversationRecord>(effective[i])});
    UpdateMetadataForEntry(entries_.back());
    if (const auto* bh = std::get_if<BranchHeadRecord>(&effective[i])) {
      parent = bh->target_id.value_or("");
    } else {
      parent = ids[i];
    }
  }
  active_cursor_ = std::move(parent);

  if (prepended_name && ids.size() == records.size() + 1) {
    ids.erase(ids.begin());
  }
  return ids;
}

Status ConversationHistory::MoveCursor(std::string_view record_id) {
  if (record_id.empty()) {
    ResetCursor();
    return Ok();
  }
  if (Find(record_id) == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "record '" + std::string{record_id} +
                    "' is not part of this conversation history");
  }
  active_cursor_ = std::string{record_id};
  return Ok();
}

void ConversationHistory::ResetCursor() noexcept { active_cursor_.clear(); }

Status ConversationHistory::Fork(std::string_view record_id) {
  return MoveCursor(record_id);
}

std::string ConversationHistory::SessionName() const {
  // Renames apply in commit order across the whole tree, including at root.
  for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
    if (const auto* info = std::get_if<SessionInfoRecord>(it->record.get())) {
      return detail::SanitizeSessionName(info->name.value_or(""));
    }
  }
  return pending_name_;
}

const HistoryEntry* ConversationHistory::Find(
    std::string_view record_id) const {
  const auto it = index_by_id_.find(record_id);
  return (it != index_by_id_.end() && it->second < entries_.size())
             ? &entries_[it->second]
             : nullptr;
}

std::vector<const HistoryEntry*> ConversationHistory::BranchLineage(
    std::string_view from_id) const {
  std::vector<const HistoryEntry*> active;
  std::string_view cursor = from_id;
  while (!cursor.empty() && active.size() < entries_.size()) {
    const HistoryEntry* entry = Find(cursor);
    if (entry == nullptr) {
      break;
    }
    active.push_back(entry);
    cursor = entry->parent_id;
  }
  std::reverse(active.begin(), active.end());
  return active;
}

std::vector<const HistoryEntry*> ConversationHistory::ActiveLineage() const {
  return BranchLineage(active_cursor_);
}

std::map<std::string, std::string> ConversationHistory::CollectCodemodeStore()
    const {
  std::map<std::string, std::string> store;
  for (const HistoryEntry* entry : ActiveLineage()) {
    if (!entry || !entry->record) {
      continue;
    }
    const auto* rec = std::get_if<CodemodeStoreRecord>(entry->record.get());
    if (!rec) {
      continue;
    }
    for (const auto& [key, value] : rec->writes) {
      if (value.has_value()) {
        store.insert_or_assign(key, *value);
      } else {
        store.erase(key);
      }
    }
  }
  return store;
}

Lineage ConversationHistory::LineageIds() const {
  const auto active = ActiveLineage();
  Lineage ids;
  ids.reserve(active.size());
  for (const HistoryEntry* e : active) {
    ids.push_back(e->id);
  }
  return ids;
}

std::vector<const ConversationRecord*> ConversationHistory::ActiveRecordRefs()
    const {
  std::vector<const ConversationRecord*> records;
  for (const HistoryEntry* e : ActiveLineage()) {
    if (e->record) records.push_back(e->record.get());
  }
  return records;
}

BranchSettings ConversationHistory::RecordedSettings() const {
  BranchSettingsScan scan;
  for (const HistoryEntry* entry : ActiveLineage() | std::views::reverse) {
    if (scan.Done()) break;
    scan.Visit(*entry->record);
  }
  return has_deferred_prefix_ && deferred_context_settings_
             ? scan.Finish(*deferred_context_settings_)
             : scan.Finish();
}

void BranchSettingsScan::Visit(const ConversationRecord& record) {
  const auto fill = [](std::string& found, const std::string& recorded) {
    if (found.empty()) {
      found = recorded;
    }
  };
  if (const auto* change = std::get_if<ThinkingLevelChangeRecord>(&record)) {
    // A change record outranks the turns after it, which only report the level
    // they ran at: a turn can commit after the user already picked another.
    if (!found_thinking_change_) {
      found_.thinking_level = change->thinking_level;
      found_.chosen_thinking_level = !change->requested_level.empty()
                                         ? change->requested_level
                                         : change->thinking_level;
      found_thinking_change_ = true;
    }
  } else if (const auto* model = std::get_if<ModelChangeRecord>(&record)) {
    fill(found_.provider, model->provider);
    fill(found_.model, model->model_id);
  } else if (const auto* turn = std::get_if<AssistantTurnRecord>(&record)) {
    fill(found_.provider, turn->provider);
    fill(found_.model, turn->model);
    if (!found_thinking_change_) {
      fill(found_.thinking_level, turn->thinking_level);
    }
  }
}

BranchSettings BranchSettingsScan::Finish(const BranchSettings& older) const {
  BranchSettings out = found_;
  if (out.provider.empty()) {
    out.provider = older.provider;
  }
  if (out.model.empty()) {
    out.model = older.model;
  }
  const bool older_change_wins =
      !found_thinking_change_ && !older.chosen_thinking_level.empty();
  if (older_change_wins || out.thinking_level.empty()) {
    out.thinking_level = older.thinking_level;
    out.chosen_thinking_level = older.chosen_thinking_level;
  }
  return out;
}

std::uint64_t ConversationHistory::CompactionCount() const {
  std::uint64_t count = has_deferred_prefix_ ? deferred_compaction_count_ : 0U;
  for (const HistoryEntry* entry : ActiveLineage()) {
    if (entry != nullptr && entry->record != nullptr &&
        std::holds_alternative<CompactionBoundaryRecord>(*entry->record)) {
      ++count;
    }
  }
  return count;
}

// ---- SessionDirectory public API --------------------------------------------

Result<std::string> DefaultDataDir() { return pike::config::DefaultDataDir(); }

Result<std::string> DefaultSessionsRootDir() {
  PIKE_ASSIGN_OR_RETURN(std::string data_dir, DefaultDataDir());
  return pike::config::SessionsDir(data_dir);
}

std::string EncodeSessionDirName(std::string_view cwd) {
  const std::string resolved = store_detail::EffectiveCwd(cwd);
  std::string_view trimmed = resolved;
  if (!trimmed.empty() && (trimmed.front() == '/' || trimmed.front() == '\\')) {
    trimmed.remove_prefix(1);
  }
  std::string encoded = "--";
  encoded.reserve(trimmed.size() + 4);
  for (const char ch : trimmed) {
    encoded.push_back((ch == '/' || ch == '\\' || ch == ':') ? '-' : ch);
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
  return detail::NormalizePath(
      (std::filesystem::path{root} /
       EncodeSessionDirName(store_detail::EffectiveCwd(cwd)))
          .string());
}

bool IsValidSessionId(std::string_view id) noexcept {
  if (id.empty() || !store_detail::IsAsciiAlnum(id.front()) ||
      !store_detail::IsAsciiAlnum(id.back())) {
    return false;
  }
  for (const char c : id) {
    if (!store_detail::IsAsciiAlnum(c) && c != '-' && c != '_' && c != '.') {
      return false;
    }
  }
  return true;
}

Result<std::vector<SessionSummary>> ListPersistedSessions(
    std::string_view session_dir, std::string_view cwd) {
  const bool explicit_dir =
      store_detail::HasExplicitSessionDirOverride(session_dir);
  const std::string eff_cwd = store_detail::EffectiveCwd(cwd);
  PIKE_ASSIGN_OR_RETURN(std::string resolved_dir,
                        ResolveSessionDir(session_dir, eff_cwd));
  PIKE_ASSIGN_OR_RETURN(JsonlSessionStore store,
                        JsonlSessionStore::Open(resolved_dir, eff_cwd));
  return store.ListSessions((!explicit_dir || !cwd.empty()) ? eff_cwd
                                                            : std::string{});
}

Result<std::vector<SessionSummary>> ListAllPersistedSessions(
    std::string_view session_dir) {
  if (store_detail::HasExplicitSessionDirOverride(session_dir)) {
    PIKE_ASSIGN_OR_RETURN(std::string resolved_dir,
                          ResolveSessionDir(session_dir));
    if (!store_detail::IsDefaultEncodedSessionSubdir(resolved_dir)) {
      PIKE_ASSIGN_OR_RETURN(JsonlSessionStore store,
                            JsonlSessionStore::Open(resolved_dir));
      return store.ListSessions({});
    }
  }
  PIKE_ASSIGN_OR_RETURN(std::string root, DefaultSessionsRootDir());
  std::vector<SessionSummary> all;
  for (const std::string& subdir : store_detail::ListSessionSubdirs(root)) {
    auto store = JsonlSessionStore::Open(subdir);
    auto listed =
        store ? store->ListSessions({}) : Result<std::vector<SessionSummary>>{};
    if (store && listed) {
      all.insert(all.end(), std::make_move_iterator(listed->begin()),
                 std::make_move_iterator(listed->end()));
    }
  }
  detail::SortSummaries(all);
  return all;
}

Result<std::optional<std::string>> FindSessionByExactId(
    std::string_view session_id, std::string_view cwd,
    std::string_view session_dir) {
  auto scan =
      [&](std::span<const SessionSummary> list) -> std::optional<std::string> {
    for (const SessionSummary& s : list) {
      if (s.session_id == session_id) {
        return s.path;
      }
    }
    return std::nullopt;
  };
  PIKE_ASSIGN_OR_RETURN(auto local, ListPersistedSessions(session_dir, cwd));
  if (auto found = scan(local)) {
    return found;
  }
  PIKE_ASSIGN_OR_RETURN(auto all, ListAllPersistedSessions(session_dir));
  return scan(all);
}

Result<std::optional<std::string>> FindMostRecentSession(
    std::string_view cwd, std::string_view session_dir) {
  PIKE_ASSIGN_OR_RETURN(auto sessions, ListPersistedSessions(session_dir, cwd));
  return sessions.empty() ? std::optional<std::string>{std::nullopt}
                          : std::optional<std::string>{sessions.front().path};
}

Result<ResolvedSessionPath> ResolveSessionPath(std::string_view arg,
                                               std::string_view cwd,
                                               std::string_view session_dir) {
  if (arg.empty()) {
    return ResolvedSessionPath{.kind = ResolvedSessionPath::Kind::kNotFound};
  }
  const std::string eff_cwd = store_detail::EffectiveCwd(cwd);
  if (store_detail::LooksLikeSessionPath(arg)) {
    const std::string norm = detail::NormalizePath(arg, eff_cwd);
    std::error_code ec;
    if (arg.ends_with(".jsonl") && std::filesystem::is_regular_file(norm, ec) &&
        !ec) {
      if (auto hdr = detail::ReadSessionHeaderOnly(norm)) {
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kPath,
            .path = norm,
            .session_id = hdr->id,
            .cwd = hdr->cwd.empty() ? eff_cwd : hdr->cwd,
        };
      }
    }
    return ResolvedSessionPath{.kind = ResolvedSessionPath::Kind::kNotFound};
  }
  if (auto local = ListPersistedSessions(session_dir, eff_cwd)) {
    if (auto m = store_detail::MatchSummaryInList(
            *local, arg, ResolvedSessionPath::Kind::kLocal)) {
      return *m;
    }
  }
  if (auto all = ListAllPersistedSessions(session_dir)) {
    if (auto m = store_detail::MatchSummaryInList(
            *all, arg, ResolvedSessionPath::Kind::kGlobal)) {
      return *m;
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
  const std::string eff_cwd = store_detail::EffectiveCwd(cwd);
  std::string source_path;
  if (session_arg.ends_with(".jsonl")) {
    source_path = detail::NormalizePath(session_arg, eff_cwd);
  } else {
    PIKE_ASSIGN_OR_RETURN(
        ResolvedSessionPath resolved,
        ResolveSessionPath(session_arg, eff_cwd, session_dir));
    if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
      return Fail(ErrorCode::kNotFound,
                  "session '" + std::string{session_arg} + "' does not exist");
    }
    source_path = std::move(resolved.path);
  }
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap, JsonlSessionStore::ParseJsonlFile(
                                                  source_path, eff_cwd));
  return JsonlSessionStore::ExportToJsonlFile(
      snap.header, snap.records, eff_cwd, output_path, source_path);
}

Result<void> DeletePersistedSession(std::string_view session_path_or_id,
                                    std::string_view session_dir) {
  if (session_path_or_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  PIKE_ASSIGN_OR_RETURN(auto opened, store_detail::OpenStoreForResolvedSession(
                                         session_path_or_id, session_dir));
  return opened.first.DeleteSession(opened.second);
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
  PIKE_ASSIGN_OR_RETURN(auto opened, store_detail::OpenStoreForResolvedSession(
                                         session_path_or_id, session_dir));
  return opened.first.RenameSession(opened.second, new_name);
}

Result<std::vector<SessionSearchHit>> SearchPersistedSessions(
    std::string_view query, bool all_workspaces, std::size_t limit,
    std::string_view cwd, std::string_view session_dir) {
  if (query.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "search query must not be empty");
  }
  const bool explicit_dir =
      store_detail::HasExplicitSessionDirOverride(session_dir);
  const std::string eff_cwd = store_detail::EffectiveCwd(cwd);

  if (explicit_dir || !all_workspaces) {
    PIKE_ASSIGN_OR_RETURN(std::string resolved_dir,
                          ResolveSessionDir(session_dir, eff_cwd));
    if (!all_workspaces ||
        !store_detail::IsDefaultEncodedSessionSubdir(resolved_dir)) {
      PIKE_ASSIGN_OR_RETURN(JsonlSessionStore store,
                            JsonlSessionStore::Open(resolved_dir, eff_cwd));
      const std::string ws_filter =
          (!all_workspaces && (!explicit_dir || !cwd.empty())) ? eff_cwd
                                                               : std::string{};
      return store.SearchSessions(query, ws_filter, limit);
    }
  }

  PIKE_ASSIGN_OR_RETURN(std::string root, DefaultSessionsRootDir());
  std::vector<SessionSnapshot> snapshots;
  for (const std::string& subdir : store_detail::ListSessionSubdirs(root)) {
    for (const std::string& path : store_detail::ListJsonlFilesInDir(subdir)) {
      if (auto snap = detail::ParseSnapshotFromJsonlFile(path, {})) {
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
  const std::string eff_cwd = store_detail::EffectiveCwd(cwd);
  PIKE_ASSIGN_OR_RETURN(std::string resolved_dir,
                        ResolveSessionDir(session_dir, eff_cwd));
  PIKE_ASSIGN_OR_RETURN(JsonlSessionStore store,
                        JsonlSessionStore::Open(resolved_dir, eff_cwd));
  return store.ImportJsonlFile(detail::NormalizePath(input_path, eff_cwd));
}

namespace {

using ForkLabelMap =
    std::unordered_map<std::string, std::pair<std::string, std::string>>;

[[nodiscard]] std::vector<const HistoryEntry*> BuildLineageFromIndex(
    const std::unordered_map<std::string_view, const HistoryEntry*>& by_id,
    std::size_t max_entries, std::string_view leaf_id) {
  std::vector<const HistoryEntry*> lineage;
  std::string_view cursor = leaf_id;
  while (!cursor.empty() && lineage.size() < max_entries) {
    const auto it = by_id.find(cursor);
    if (it == by_id.end()) {
      break;
    }
    lineage.push_back(it->second);
    cursor = it->second->parent_id;
  }
  std::reverse(lineage.begin(), lineage.end());
  return lineage;
}

[[nodiscard]] Result<std::string> ResolveForkTargetLeafId(
    const std::unordered_map<std::string_view, const HistoryEntry*>& by_id,
    std::size_t max_entries, std::string_view active_cursor,
    const ForkSnapshotRequest& request) {
  if (request.up_to_turn_id.has_value() && request.up_to_entry_id.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot specify both 'up_to_turn_id' and 'up_to_entry_id'");
  }
  if (request.up_to_turn_id.has_value()) {
    if (request.up_to_turn_id->empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "'up_to_turn_id' must not be empty");
    }
    std::string found;
    for (const HistoryEntry* e :
         BuildLineageFromIndex(by_id, max_entries, active_cursor)) {
      if (e->turn_id.has_value() && *e->turn_id == *request.up_to_turn_id) {
        found = e->id;
      }
    }
    if (found.empty()) {
      return Fail(ErrorCode::kNotFound, "turn_id '" + *request.up_to_turn_id +
                                            "' not found on active lineage");
    }
    return found;
  }
  if (request.up_to_entry_id.has_value()) {
    if (request.up_to_entry_id->empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "'up_to_entry_id' must not be empty");
    }
    if (!by_id.contains(*request.up_to_entry_id)) {
      return Fail(ErrorCode::kNotFound, "entry '" + *request.up_to_entry_id +
                                            "' not found for forking");
    }
    return *request.up_to_entry_id;
  }
  return std::string{active_cursor};
}

[[nodiscard]] std::vector<StoredRecord> BuildForkedLineageRecords(
    std::span<const HistoryEntry* const> lineage, const ForkLabelMap& labels,
    std::string_view ts, std::int64_t now_ms) {
  std::vector<StoredRecord> out_records;
  std::unordered_set<std::string> path_ids;
  std::unordered_map<std::string, std::string> replacement_by_label_id;
  std::vector<std::string> pending_label_ids;
  std::string parent_id;

  for (const HistoryEntry* src : lineage) {
    if (!src || !src->record) {
      continue;
    }
    if (std::holds_alternative<BranchHeadRecord>(*src->record)) {
      continue;
    }
    if (std::holds_alternative<LabelRecord>(*src->record)) {
      pending_label_ids.push_back(src->id);
      continue;
    }
    for (const std::string& lbl_id : pending_label_ids) {
      replacement_by_label_id.emplace(lbl_id, src->id);
    }
    pending_label_ids.clear();

    ConversationRecord adjusted = *src->record;
    if (auto* comp = std::get_if<CompactionBoundaryRecord>(&adjusted);
        comp && comp->first_kept_record_id != src->id) {
      if (const auto it =
              replacement_by_label_id.find(comp->first_kept_record_id);
          it != replacement_by_label_id.end()) {
        comp->first_kept_record_id = it->second;
      }
    }
    path_ids.insert(src->id);
    const std::string eff_ts =
        src->timestamp.empty() ? std::string{ts} : src->timestamp;
    out_records.push_back(
        {.id = src->id,
         .parent_id = parent_id,
         .timestamp = eff_ts,
         .created_at_ms = detail::ParseIsoTimestampMs(eff_ts).value_or(now_ms),
         .turn_id = src->turn_id,
         .record = std::move(adjusted)});
    parent_id = src->id;
  }

  std::vector<std::string> label_targets;
  for (const auto& [target_id, _] : labels) {
    if (path_ids.contains(target_id)) {
      label_targets.push_back(target_id);
    }
  }
  std::sort(label_targets.begin(), label_targets.end());
  for (const std::string& target_id : label_targets) {
    const auto& [lbl_text, lbl_ts] = labels.at(target_id);
    const std::string lbl_id = store_detail::AllocateUniqueEntryId(path_ids);
    const std::string eff_ts = lbl_ts.empty() ? std::string{ts} : lbl_ts;
    out_records.push_back({
        .id = lbl_id,
        .parent_id = parent_id,
        .timestamp = eff_ts,
        .created_at_ms = detail::ParseIsoTimestampMs(eff_ts).value_or(now_ms),
        .record = LabelRecord{.target_id = target_id, .label = lbl_text},
    });
    parent_id = lbl_id;
  }
  return out_records;
}

[[nodiscard]] Result<std::string> ResolveForkTargetDir(
    const ForkSnapshotRequest& request, std::string_view src_cwd,
    std::string_view eff_target_cwd, std::string_view default_session_dir) {
  if (request.target_session_dir.has_value() &&
      !request.target_session_dir->empty()) {
    return detail::NormalizePath(
        pike::config::ExpandTilde(*request.target_session_dir));
  }
  if (!src_cwd.empty() && !detail::PathsEqual(eff_target_cwd, src_cwd)) {
    return ResolveSessionDir({}, eff_target_cwd);
  }
  if (!default_session_dir.empty()) {
    return std::string{default_session_dir};
  }
  return ResolveSessionDir({}, eff_target_cwd);
}

[[nodiscard]] Result<ForkSnapshotResult> ForkSnapshotFromEntries(
    const SessionHeader& source_header, std::string_view parent_session_ref,
    std::string_view fallback_cwd, std::string_view default_session_dir,
    std::span<const HistoryEntry> all_entries, std::string_view active_cursor,
    const ForkSnapshotRequest& request) {
  std::unordered_map<std::string_view, const HistoryEntry*> by_id;
  by_id.reserve(all_entries.size());
  ForkLabelMap labels;
  for (const HistoryEntry& e : all_entries) {
    by_id.emplace(e.id, &e);
    if (!e.record) continue;
    if (const auto* lbl = std::get_if<LabelRecord>(e.record.get())) {
      if (lbl->label && !lbl->label->empty()) {
        labels.insert_or_assign(lbl->target_id,
                                std::make_pair(*lbl->label, e.timestamp));
      } else {
        labels.erase(lbl->target_id);
      }
    }
  }

  PIKE_ASSIGN_OR_RETURN(std::string target_leaf_id,
                        ResolveForkTargetLeafId(by_id, all_entries.size(),
                                                active_cursor, request));
  PIKE_ASSIGN_OR_RETURN(std::string new_id,
                        store_detail::ResolveNewSessionId(
                            request.explicit_new_id.value_or(std::string{})));

  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = detail::FormatIsoTimestampMs(now_ms);
  std::vector<StoredRecord> out_records;
  if (!target_leaf_id.empty()) {
    const auto lineage =
        BuildLineageFromIndex(by_id, all_entries.size(), target_leaf_id);
    out_records = BuildForkedLineageRecords(lineage, labels, ts, now_ms);
  }

  const std::string src_cwd =
      source_header.cwd.empty() ? std::string{fallback_cwd} : source_header.cwd;
  const std::string eff_target_cwd =
      (request.target_cwd.has_value() && !request.target_cwd->empty())
          ? detail::NormalizePath(*request.target_cwd)
          : (src_cwd.empty() ? detail::CurrentWorkingDirectory()
                             : detail::NormalizePath(src_cwd));
  PIKE_ASSIGN_OR_RETURN(std::string target_dir,
                        ResolveForkTargetDir(request, src_cwd, eff_target_cwd,
                                             default_session_dir));
  PIKE_ASSIGN_OR_RETURN(JsonlSessionStore target_store,
                        JsonlSessionStore::Open(target_dir, eff_target_cwd));

  const std::optional<std::string> forked_cursor =
      out_records.empty() ? std::nullopt
                          : std::optional<std::string>{out_records.back().id};
  SessionHeader out_header{
      .version = kCurrentSessionVersion,
      .id = new_id,
      .timestamp = ts,
      .cwd = eff_target_cwd,
      .parent_session = std::string{parent_session_ref},
  };
  const std::string file_path =
      target_store.BuildSessionFilePath(out_header.id, out_header.timestamp);
  PIKE_TRY(store_detail::WriteNewFileExclusive(
      file_path, store_detail::SerializeSnapshotBody(out_header, out_records)));

  return ForkSnapshotResult{
      .session_id = std::move(new_id),
      .session_locator = file_path,
      .active_cursor = forked_cursor,
  };
}

std::vector<HistoryEntry> HydrateStoredRecords(
    std::vector<StoredRecord> records) {
  std::vector<HistoryEntry> entries;
  entries.reserve(records.size());
  for (StoredRecord& rec : records) {
    entries.push_back({
        .id = std::move(rec.id),
        .parent_id = std::move(rec.parent_id),
        .timestamp = std::move(rec.timestamp),
        .turn_id = std::move(rec.turn_id),
        .record =
            std::make_shared<const ConversationRecord>(std::move(rec.record)),
    });
  }
  return entries;
}

}  // namespace

Result<ForkSnapshotResult> ConversationHistory::ForkSnapshot(
    const ForkSnapshotRequest& request) const {
  const std::string parent_ref =
      session_locator_.empty() ? session_id_ : session_locator_;
  const std::string_view fallback_cwd =
      store_ != nullptr ? store_->cwd() : std::string_view{};
  const std::string_view default_dir =
      (store_ != nullptr && store_->is_persisted()) ? store_->session_dir()
                                                    : std::string_view{};

  if (has_deferred_prefix_ && store_ != nullptr && store_->is_persisted() &&
      !session_locator_.empty()) {
    const std::int64_t fallback_ms =
        detail::ParseIsoTimestampMs(header_.timestamp)
            .value_or(detail::NowMs());
    if (!deferred_index_.entries.empty()) {
      PIKE_ASSIGN_OR_RETURN(std::vector<HistoryEntry> hydrated,
                            detail::HydrateDeferredEntriesFromJsonlFile(
                                session_locator_, store_->cwd(),
                                deferred_index_, fallback_ms, entries_));
      return ForkSnapshotFromEntries(header_, parent_ref, fallback_cwd,
                                     default_dir, hydrated, active_cursor_,
                                     request);
    }
    PIKE_ASSIGN_OR_RETURN(
        SessionSnapshot full_snap,
        detail::ParseSnapshotFromJsonlFile(session_locator_, store_->cwd(),
                                           /*lazy_pre_compaction=*/false));
    const std::vector<HistoryEntry> hydrated =
        HydrateStoredRecords(std::move(full_snap.records));
    return ForkSnapshotFromEntries(header_, parent_ref, fallback_cwd,
                                   default_dir, hydrated, active_cursor_,
                                   request);
  }

  return ForkSnapshotFromEntries(header_, parent_ref, fallback_cwd, default_dir,
                                 entries_, active_cursor_, request);
}

Result<ForkSnapshotResult> ForkPersistedSessionSnapshot(
    std::string_view source_locator, const ForkSnapshotRequest& request,
    std::string_view cwd, std::string_view session_dir) {
  if (source_locator.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "source_locator must not be empty");
  }
  const std::string eff_cwd = store_detail::EffectiveCwd(cwd);
  std::string resolved_path;
  const std::string candidate = detail::NormalizePath(source_locator, eff_cwd);
  std::error_code ec;
  if (std::filesystem::is_regular_file(candidate, ec)) {
    resolved_path = candidate;
  } else {
    PIKE_ASSIGN_OR_RETURN(
        ResolvedSessionPath resolved,
        ResolveSessionPath(source_locator, eff_cwd, session_dir));
    if (resolved.kind == ResolvedSessionPath::Kind::kNotFound ||
        resolved.path.empty()) {
      return Fail(ErrorCode::kNotFound,
                  "session '" + std::string{source_locator} + "' not found");
    }
    resolved_path = std::move(resolved.path);
  }

  PIKE_ASSIGN_OR_RETURN(
      SessionSnapshot snap,
      detail::ParseSnapshotFromJsonlFile(resolved_path, eff_cwd,
                                         /*lazy_pre_compaction=*/false));
  const std::vector<HistoryEntry> entries =
      HydrateStoredRecords(std::move(snap.records));
  const std::string default_dir =
      std::filesystem::path{resolved_path}.parent_path().string();
  return ForkSnapshotFromEntries(snap.header, resolved_path, eff_cwd,
                                 default_dir, entries,
                                 snap.summary.active_record_id, request);
}

}  // namespace pike::session
