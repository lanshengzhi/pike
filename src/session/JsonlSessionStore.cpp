#include "JsonlSessionStore.hpp"

#include "GeneratedId.hpp"
#include "JsonlSessionCodec.hpp"
#include "SessionSearch.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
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

namespace fs = std::filesystem;

Status WriteAllFd(int fd, std::string_view data, std::string_view path) {
  return pike::WriteAllFd(fd, data, "session file '" + std::string{path} + "'");
}

Status EnsureParentDirectories(const std::string& file_path) {
  const fs::path parent = fs::path{file_path}.parent_path();
  if (parent.empty()) {
    return Ok();
  }
  std::error_code ec;
  fs::create_directories(parent, ec);
  if (ec) {
    return Fail(ErrorCode::kIoError, "Failed to create session directory '" +
                                         parent.string() +
                                         "': " + ec.message());
  }
  return Ok();
}

Status WriteNewFileExclusive(const std::string& file_path,
                             std::string_view data) {
  PIKE_TRY(EnsureParentDirectories(file_path));
  pike::UniqueFd fd{
      ::open(file_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)};
  if (!fd) {
    const int err = errno;
    return Fail(err == EEXIST ? ErrorCode::kAlreadyExists : ErrorCode::kIoError,
                "Failed to create session file '" + file_path +
                    "': " + std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  const Status wrote = WriteAllFd(fd.Get(), data, file_path);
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

Status AppendToExistingFile(const std::string& file_path,
                            std::string_view data) {
  if (data.empty()) {
    return Ok();
  }
  pike::UniqueFd fd{::open(file_path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC)};
  if (!fd) {
    const int err = errno;
    return Fail(err == ENOENT ? ErrorCode::kNotFound : ErrorCode::kIoError,
                "Failed to open session file '" + file_path +
                    "' for append: " + std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  const off_t initial_size = ::lseek(fd.Get(), 0, SEEK_END);
  const Status wrote = WriteAllFd(fd.Get(), data, file_path);
  if (!wrote.has_value()) {
    if (initial_size >= 0) {
      if (::ftruncate(fd.Get(), initial_size) != 0) {
        // Best-effort rollback on already-failing append.
      }
    }
    return wrote;
  }
  if (fd.Close() != 0) {
    return Fail(ErrorCode::kIoError,
                "Failed to close session file '" + file_path + "'");
  }
  return Ok();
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
  fs::directory_iterator it(fs::path{dir}, ec);
  if (ec) {
    return files;
  }
  for (; it != fs::directory_iterator{}; it.increment(ec)) {
    if (ec) {
      break;
    }
    const fs::path p = it->path();
    const std::string fname = p.filename().string();
    if (!fname.ends_with(".jsonl")) {
      continue;
    }
    std::error_code st_ec;
    if (it->is_regular_file(st_ec) && !st_ec) {
      files.push_back(detail::NormalizePath(p.string()));
    }
  }
  // Sort reverse lexicographically (newest timestamp filenames first).
  std::sort(files.begin(), files.end(), std::greater<>{});
  return files;
}

bool WorkspaceMatches(std::string_view session_cwd,
                      std::string_view workspace_filter) {
  if (workspace_filter.empty()) {
    return true;
  }
  if (session_cwd.empty()) {
    return false;
  }
  return detail::PathsEqual(session_cwd, workspace_filter);
}

std::string AllocateUniqueEntryId(std::unordered_set<std::string>& used_ids,
                                  std::string_view override_id = {}) {
  if (!override_id.empty()) {
    std::string id{override_id};
    used_ids.insert(id);
    return id;
  }
  for (int attempt = 0; attempt < 100; ++attempt) {
    std::string candidate = detail::GenerateShortHexId();
    if (used_ids.insert(candidate).second) {
      return candidate;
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
    return Fail(
        ErrorCode::kInvalidArgument,
        "Session id must be non-empty, contain only alphanumeric characters, "
        "'-', '_', and '.', and start and end with an alphanumeric character");
  }
  return std::string{explicit_new_id};
}

void UpdateSummaryForRecord(SessionSummary& summary,
                            const StoredRecord& stored) {
  summary.record_count += 1;
  summary.updated_ms = std::max(summary.updated_ms, stored.created_at_ms);
  summary.active_record_id = stored.id;
  if (detail::IsCountedMessageRecord(stored.record)) {
    summary.message_count += 1;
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

// Single authoritative constructor for both persisted and in-memory session
// snapshots: populates summary fields and assigns sequential `seq` numbers.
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
    body += detail::EncodeSessionEntryLine(rec.id, rec.parent_id, rec_ts,
                                           rec.record);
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
  if (cur.empty() && !src.records.empty()) {
    cur = src.records.back().id;
  }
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

}  // namespace

namespace detail {

std::string FormatFileTimestamp(std::string_view iso_timestamp) {
  // Canonicalize through ParseIsoTimestampMs so untrusted timestamps can never
  // inject path separators or traversal segments into session filenames.
  const std::int64_t ms = ParseIsoTimestampMs(iso_timestamp).value_or(NowMs());
  std::string out = FormatIsoTimestampMs(ms);
  for (char& ch : out) {
    if (ch == ':' || ch == '.') {
      ch = '-';
    }
  }
  return out;
}

}  // namespace detail

JsonlSessionStore::JsonlSessionStore(bool persisted, std::string session_dir,
                                     std::string cwd)
    : persisted_(persisted),
      session_dir_(std::move(session_dir)),
      cwd_(std::move(cwd)) {}

JsonlSessionStore JsonlSessionStore::InMemory(std::string_view cwd) {
  return JsonlSessionStore{
      /*persisted=*/false,
      /*session_dir=*/{},
      cwd.empty() ? detail::CurrentWorkingDirectory()
                  : detail::NormalizePath(cwd),
  };
}

Result<JsonlSessionStore> JsonlSessionStore::Open(std::string_view session_dir,
                                                  std::string_view cwd) {
  if (session_dir.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session directory must not be empty");
  }
  return JsonlSessionStore{
      /*persisted=*/true,
      detail::NormalizePath(session_dir),
      cwd.empty() ? detail::CurrentWorkingDirectory()
                  : detail::NormalizePath(cwd),
  };
}

std::string JsonlSessionStore::MakeNewFilePath(
    std::string_view session_id, std::string_view iso_timestamp) const {
  if (!persisted_ || session_dir_.empty()) {
    return {};
  }
  const std::string ts = iso_timestamp.empty()
                             ? detail::FormatIsoTimestampMs(detail::NowMs())
                             : std::string{iso_timestamp};
  const std::string file_ts = detail::FormatFileTimestamp(ts);
  return (fs::path{session_dir_} /
          (file_ts + "_" + std::string{session_id} + ".jsonl"))
      .string();
}

std::optional<std::string> JsonlSessionStore::ResolvePersistedFilePath(
    std::string_view session_id_or_path, bool allow_prefix) const {
  if (session_id_or_path.empty()) {
    return std::nullopt;
  }
  if (session_id_or_path.ends_with(".jsonl") ||
      session_id_or_path.find('/') != std::string_view::npos ||
      session_id_or_path.find('\\') != std::string_view::npos) {
    const std::string norm = detail::NormalizePath(session_id_or_path, cwd_);
    std::error_code ec;
    if (fs::is_regular_file(norm, ec) && !ec) {
      return norm;
    }
    return std::nullopt;
  }

  if (const auto it = file_by_session_id_.find(std::string{session_id_or_path});
      it != file_by_session_id_.end()) {
    std::error_code ec;
    if (fs::is_regular_file(it->second, ec) && !ec) {
      return it->second;
    }
    file_by_session_id_.erase(it);
  }

  const std::vector<std::string> files = ListJsonlFilesInDir(session_dir_);
  std::optional<std::string> prefix_match;
  for (const std::string& path : files) {
    auto hdr = detail::ReadSessionHeaderOnly(path);
    if (!hdr.has_value()) {
      continue;
    }
    file_by_session_id_[hdr->id] = path;
    if (hdr->id == session_id_or_path) {
      return path;
    }
    if (allow_prefix && !prefix_match.has_value() &&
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
  for (const StoredRecord& rec : snap.records) {
    ids.insert(rec.id);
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
  const std::string body = SerializeSnapshotBody(snap.header, snap.records);
  PIKE_TRY(WriteNewFileExclusive(file_path, body));
  file_by_session_id_[sid] = file_path;
  SeedUsedIds(snap);
  return file_path;
}

Status JsonlSessionStore::AppendStoredRecords(
    std::string_view session_id, std::span<const StoredRecord> records) {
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
      UpdateSummaryForRecord(snap.summary, stored);
      snap.records.push_back(std::move(stored));
    }
    return Ok();
  }

  const auto file_path =
      ResolvePersistedFilePath(session_id, /*allow_prefix=*/false);
  if (!file_path.has_value()) {
    return Fail(ErrorCode::kNotFound,
                "session '" + std::string{session_id} + "' does not exist");
  }
  std::string payload;
  for (const StoredRecord& rec : records) {
    payload += detail::EncodeSessionEntryLine(rec.id, rec.parent_id,
                                              rec.timestamp, rec.record);
    payload.push_back('\n');
  }
  return AppendToExistingFile(*file_path, payload);
}

std::string JsonlSessionStore::BuildSessionFilePath(
    std::string_view session_id, std::string_view iso_timestamp) const {
  return MakeNewFilePath(session_id, iso_timestamp);
}

std::optional<std::string> JsonlSessionStore::FindFileForSessionId(
    std::string_view session_id) const {
  if (!persisted_) {
    return std::nullopt;
  }
  return ResolvePersistedFilePath(session_id, /*allow_prefix=*/false);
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
  } else if (auto existing =
                 ResolvePersistedFilePath(session_id, /*allow_prefix=*/false);
             existing.has_value()) {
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
  const std::string sanitized_name = detail::SanitizeSessionName(explicit_name);

  std::vector<StoredRecord> records;
  if (!sanitized_name.empty()) {
    records.push_back(StoredRecord{
        .id = AllocateUniqueEntryId(UsedIdsFor(session_id)),
        .parent_id = {},
        .timestamp = ts,
        .created_at_ms = ts_ms,
        .record = SessionInfoRecord{.name = sanitized_name},
    });
  }
  SessionHeader hdr{
      .version = kCurrentSessionVersion,
      .id = std::string{session_id},
      .timestamp = ts,
      .cwd = ws,
      .parent_session = std::string{parent_session},
  };
  PIKE_ASSIGN_OR_RETURN(
      std::string committed,
      CommitNewSnapshot(
          BuildSessionSnapshot(std::move(hdr), std::move(records), ts_ms),
          file_path_override));
  return persisted_ ? committed : std::string{};
}

Result<std::string> JsonlSessionStore::CreateSessionWithRecord(
    std::string_view session_id, std::string_view explicit_name,
    const ConversationRecord& record, std::string_view parent_session,
    std::string_view record_id_override, std::string_view timestamp_iso,
    std::string_view workspace_override, std::string_view file_path_override) {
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
  const std::string sanitized_name =
      std::holds_alternative<SessionInfoRecord>(record)
          ? std::string{}
          : detail::SanitizeSessionName(explicit_name);

  auto& used_ids = UsedIdsFor(session_id);
  std::vector<StoredRecord> records;
  std::string info_id;
  if (!sanitized_name.empty()) {
    info_id = AllocateUniqueEntryId(used_ids);
    records.push_back(StoredRecord{
        .id = info_id,
        .parent_id = {},
        .timestamp = ts,
        .created_at_ms = ts_ms,
        .record = SessionInfoRecord{.name = sanitized_name},
    });
  }
  const std::string rec_id =
      AllocateUniqueEntryId(used_ids, record_id_override);
  records.push_back(StoredRecord{
      .id = rec_id,
      .parent_id = info_id,
      .timestamp = ts,
      .created_at_ms = ts_ms,
      .record = record,
  });

  SessionHeader hdr{
      .version = kCurrentSessionVersion,
      .id = std::string{session_id},
      .timestamp = ts,
      .cwd = ws,
      .parent_session = std::string{parent_session},
  };
  PIKE_TRY(CommitNewSnapshot(
      BuildSessionSnapshot(std::move(hdr), std::move(records), ts_ms),
      file_path_override));
  return rec_id;
}

Result<std::string> JsonlSessionStore::Append(
    std::string_view session_id, std::string_view parent_id,
    const ConversationRecord& record, std::string_view record_id_override,
    std::string_view timestamp_iso) {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = timestamp_iso.empty()
                             ? detail::FormatIsoTimestampMs(now_ms)
                             : std::string{timestamp_iso};
  const std::int64_t ts_ms = detail::ParseIsoTimestampMs(ts).value_or(now_ms);
  const std::string rec_id =
      AllocateUniqueEntryId(UsedIdsFor(session_id), record_id_override);
  const StoredRecord stored{
      .id = rec_id,
      .parent_id = std::string{parent_id},
      .timestamp = ts,
      .created_at_ms = ts_ms,
      .record = record,
  };
  PIKE_TRY(AppendStoredRecords(session_id,
                               std::span<const StoredRecord>{&stored, 1}));
  return rec_id;
}

Result<std::vector<std::string>> JsonlSessionStore::AppendBatch(
    std::string_view session_id, std::string_view initial_parent_id,
    std::span<const ConversationRecord> records) {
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
    std::string id = AllocateUniqueEntryId(used_ids);
    batch.push_back(StoredRecord{
        .id = id,
        .parent_id = parent,
        .timestamp = ts,
        .created_at_ms = now_ms,
        .record = rec,
    });
    parent = id;
    ids.push_back(std::move(id));
  }
  PIKE_TRY(AppendStoredRecords(session_id, batch));
  return ids;
}

Result<SessionSnapshot> JsonlSessionStore::LoadSession(
    std::string_view session_id_or_path) {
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

  const auto file_path =
      ResolvePersistedFilePath(session_id_or_path, /*allow_prefix=*/true);
  if (!file_path.has_value()) {
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_id_or_path} + "' does not exist");
  }
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap,
                        detail::ParseSnapshotFromJsonlFile(*file_path, cwd_));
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
      if (WorkspaceMatches(snap.header.cwd, workspace_filter)) {
        out.push_back(snap.summary);
      }
    }
    detail::SortSummaries(out);
    return out;
  }

  const std::vector<std::string> files = ListJsonlFilesInDir(session_dir_);
  out.reserve(files.size());
  for (const std::string& path : files) {
    auto snap = detail::ParseSnapshotFromJsonlFile(path, cwd_);
    if (!snap.has_value()) {
      continue;
    }
    file_by_session_id_[snap->header.id] = path;
    if (!WorkspaceMatches(snap->header.cwd, workspace_filter)) {
      continue;
    }
    out.push_back(std::move(snap->summary));
  }
  detail::SortSummaries(out);
  return out;
}

Result<std::string> JsonlSessionStore::ForkSession(
    std::string_view source_id_or_path, std::string_view new_cwd,
    std::string_view explicit_new_id) {
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot src, LoadSession(source_id_or_path));
  PIKE_ASSIGN_OR_RETURN(std::string new_id,
                        ResolveNewSessionId(explicit_new_id));

  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = detail::FormatIsoTimestampMs(now_ms);
  const std::string target_cwd =
      new_cwd.empty() ? (src.header.cwd.empty() ? cwd_ : src.header.cwd)
                      : detail::NormalizePath(new_cwd);
  std::vector<StoredRecord> lineage = ActiveLineageRecords(src);

  SessionHeader hdr{
      .version = kCurrentSessionVersion,
      .id = std::move(new_id),
      .timestamp = ts,
      .cwd = target_cwd,
      .parent_session =
          src.summary.path.empty() ? src.header.id : src.summary.path,
  };
  return CommitNewSnapshot(
      BuildSessionSnapshot(std::move(hdr), std::move(lineage), now_ms));
}

Result<std::string> JsonlSessionStore::CreateBranchedSession(
    const SessionHeader& source_header, std::string_view parent_session_path,
    std::span<const std::pair<std::string, ConversationRecord>> entries,
    const std::unordered_map<std::string, std::pair<std::string, std::string>>&
        labels,
    std::string_view explicit_new_id) {
  PIKE_ASSIGN_OR_RETURN(std::string new_id,
                        ResolveNewSessionId(explicit_new_id));

  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = detail::FormatIsoTimestampMs(now_ms);
  const std::string target_cwd =
      source_header.cwd.empty() ? cwd_ : source_header.cwd;

  // Filter out raw LabelRecord entries from the path and re-chain parent IDs
  // cleanly, fixing any CompactionBoundaryRecord::first_kept_record_id that
  // pointed at a removed label entry.
  std::vector<StoredRecord> out_records;
  std::unordered_set<std::string> path_ids;
  std::unordered_map<std::string, std::string> replacement_by_label_id;
  std::vector<std::string> pending_label_ids;
  std::string parent_id;

  for (const auto& [entry_id, rec] : entries) {
    if (std::holds_alternative<LabelRecord>(rec)) {
      pending_label_ids.push_back(entry_id);
      continue;
    }
    for (const std::string& lbl_id : pending_label_ids) {
      replacement_by_label_id.emplace(lbl_id, entry_id);
    }
    pending_label_ids.clear();

    ConversationRecord adjusted = rec;
    if (auto* comp = std::get_if<CompactionBoundaryRecord>(&adjusted)) {
      if (comp->first_kept_record_id != entry_id) {
        if (const auto it =
                replacement_by_label_id.find(comp->first_kept_record_id);
            it != replacement_by_label_id.end()) {
          comp->first_kept_record_id = it->second;
        }
      }
    }
    path_ids.insert(entry_id);
    out_records.push_back(StoredRecord{
        .id = entry_id,
        .parent_id = parent_id,
        .timestamp = ts,
        .created_at_ms = now_ms,
        .record = std::move(adjusted),
    });
    parent_id = entry_id;
  }

  // Append resolved labels for retained entries in deterministic order.
  std::vector<std::string> label_targets;
  label_targets.reserve(labels.size());
  for (const auto& [target_id, _] : labels) {
    if (path_ids.contains(target_id)) {
      label_targets.push_back(target_id);
    }
  }
  std::sort(label_targets.begin(), label_targets.end());
  for (const std::string& target_id : label_targets) {
    const auto& [lbl_text, lbl_ts] = labels.at(target_id);
    const std::string lbl_entry_id = AllocateUniqueEntryId(path_ids);
    const std::string effective_ts = lbl_ts.empty() ? ts : lbl_ts;
    out_records.push_back(StoredRecord{
        .id = lbl_entry_id,
        .parent_id = parent_id,
        .timestamp = effective_ts,
        .created_at_ms =
            detail::ParseIsoTimestampMs(effective_ts).value_or(now_ms),
        .record = LabelRecord{.target_id = target_id, .label = lbl_text},
    });
    parent_id = lbl_entry_id;
  }

  SessionHeader hdr{
      .version = kCurrentSessionVersion,
      .id = std::move(new_id),
      .timestamp = ts,
      .cwd = target_cwd,
      .parent_session = std::string{parent_session_path},
  };
  return CommitNewSnapshot(
      BuildSessionSnapshot(std::move(hdr), std::move(out_records), now_ms));
}

Result<std::string> JsonlSessionStore::CloneSession(
    const SessionHeader& source_header, std::string_view parent_session_path,
    std::span<const StoredRecord> all_records,
    std::string_view active_cursor_id) {
  const std::string new_id = detail::GenerateSessionId();
  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = detail::FormatIsoTimestampMs(now_ms);
  const std::string target_cwd =
      source_header.cwd.empty() ? cwd_ : source_header.cwd;

  // Order records so the active cursor (if present) is last, ensuring reload
  // restores the exact active leaf in the append-only session journal.
  std::vector<StoredRecord> ordered(all_records.begin(), all_records.end());
  if (!active_cursor_id.empty() && !ordered.empty() &&
      ordered.back().id != active_cursor_id) {
    const auto it = std::find_if(
        ordered.begin(), ordered.end(),
        [&](const StoredRecord& r) { return r.id == active_cursor_id; });
    if (it != ordered.end()) {
      StoredRecord active = std::move(*it);
      ordered.erase(it);
      ordered.push_back(std::move(active));
    }
  }

  SessionHeader hdr{
      .version = kCurrentSessionVersion,
      .id = new_id,
      .timestamp = ts,
      .cwd = target_cwd,
      .parent_session = std::string{parent_session_path},
  };
  return CommitNewSnapshot(
      BuildSessionSnapshot(std::move(hdr), std::move(ordered), now_ms));
}

Status JsonlSessionStore::DeleteSession(std::string_view session_id_or_path) {
  if (session_id_or_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session id or path must not be empty");
  }

  if (!persisted_) {
    const auto erased = memory_sessions_.erase(std::string{session_id_or_path});
    if (erased == 0) {
      return Fail(
          ErrorCode::kNotFound,
          "session '" + std::string{session_id_or_path} + "' does not exist");
    }
    used_ids_by_session_.erase(std::string{session_id_or_path});
    return Ok();
  }

  const auto file_path =
      ResolvePersistedFilePath(session_id_or_path, /*allow_prefix=*/true);
  if (!file_path.has_value()) {
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_id_or_path} + "' does not exist");
  }

  const auto hdr = detail::ReadSessionHeaderOnly(*file_path);
  if (!hdr.has_value()) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "Refusing to delete '" + *file_path + "': not a valid session file");
  }
  const std::string cached_id = hdr->id;

  std::error_code ec;
  const bool removed = fs::remove(fs::path{*file_path}, ec);
  if (ec) {
    return Fail(ErrorCode::kIoError, "Failed to delete session file '" +
                                         *file_path + "': " + ec.message());
  }
  if (!removed) {
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_id_or_path} + "' does not exist");
  }
  if (!cached_id.empty()) {
    file_by_session_id_.erase(cached_id);
    used_ids_by_session_.erase(cached_id);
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
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap, LoadSession(session_id_or_path));
  const std::string parent_id =
      snap.records.empty() ? std::string{} : snap.records.back().id;
  PIKE_TRY(
      Append(snap.header.id, parent_id, SessionInfoRecord{.name = sanitized}));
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
      if (WorkspaceMatches(snap.header.cwd, workspace_filter)) {
        candidates.push_back(snap);
      }
    }
    return detail::SearchSessionSnapshots(candidates, query, limit);
  }

  for (const std::string& path : ListJsonlFilesInDir(session_dir_)) {
    auto snap = detail::ParseSnapshotFromJsonlFile(path, cwd_);
    if (!snap.has_value() ||
        !WorkspaceMatches(snap->header.cwd, workspace_filter)) {
      continue;
    }
    candidates.push_back(std::move(*snap));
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

  std::string sid =
      parsed.header.id.empty() ? detail::GenerateSessionId() : parsed.header.id;
  if (!IsValidSessionId(sid)) {
    sid = detail::GenerateSessionId();
  }

  const bool collision =
      persisted_
          ? ResolvePersistedFilePath(sid, /*allow_prefix=*/false).has_value()
          : memory_sessions_.contains(sid);
  if (collision) {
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

}  // namespace pike::session
