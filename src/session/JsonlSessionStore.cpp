#include "JsonlSessionStore.hpp"

#include "GeneratedId.hpp"
#include "JsonlSessionCodec.hpp"
#include "SessionSearch.hpp"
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
#include <memory>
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
  std::size_t written = 0;
  while (written < data.size()) {
    const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
    if (n > 0) {
      written += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return Fail(ErrorCode::kIoError, "Failed to write session file '" +
                                         std::string{path} +
                                         "': " + std::strerror(errno))
        .WithSysOrHttpCode(errno);
  }
  return Ok();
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

struct JsonlSessionStore::Impl {
  bool persisted{false};
  std::string session_dir{};
  std::string cwd{};

  // Persisted mode caches: session_id -> canonical `.jsonl` path, and known
  // entry IDs per session to prevent 8-hex collisions.
  mutable std::unordered_map<std::string, std::string> file_by_session_id{};
  mutable std::unordered_map<std::string, std::unordered_set<std::string>>
      used_ids_by_session{};

  // In-memory mode storage.
  std::unordered_map<std::string, SessionSnapshot> memory_sessions{};

  std::string MakeNewFilePath(std::string_view session_id,
                              std::string_view iso_timestamp) const {
    if (!persisted || session_dir.empty()) {
      return {};
    }
    const std::string ts = iso_timestamp.empty()
                               ? detail::FormatIsoTimestampMs(detail::NowMs())
                               : std::string{iso_timestamp};
    const std::string file_ts = detail::FormatFileTimestamp(ts);
    return (fs::path{session_dir} /
            (file_ts + "_" + std::string{session_id} + ".jsonl"))
        .string();
  }

  std::optional<std::string> ResolvePersistedFilePath(
      std::string_view session_id_or_path, bool allow_prefix) const {
    if (session_id_or_path.empty()) {
      return std::nullopt;
    }
    if (session_id_or_path.ends_with(".jsonl") ||
        session_id_or_path.find('/') != std::string_view::npos ||
        session_id_or_path.find('\\') != std::string_view::npos) {
      const std::string norm = detail::NormalizePath(session_id_or_path, cwd);
      std::error_code ec;
      if (fs::is_regular_file(norm, ec) && !ec) {
        return norm;
      }
      return std::nullopt;
    }

    if (const auto it =
            file_by_session_id.find(std::string{session_id_or_path});
        it != file_by_session_id.end()) {
      std::error_code ec;
      if (fs::is_regular_file(it->second, ec) && !ec) {
        return it->second;
      }
      file_by_session_id.erase(it);
    }

    const std::vector<std::string> files = ListJsonlFilesInDir(session_dir);
    std::optional<std::string> prefix_match;
    for (const std::string& path : files) {
      auto hdr = detail::ReadSessionHeaderOnly(path);
      if (!hdr.has_value()) {
        continue;
      }
      file_by_session_id[hdr->id] = path;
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

  std::unordered_set<std::string>& UsedIdsFor(
      std::string_view session_id) const {
    return used_ids_by_session[std::string{session_id}];
  }

  void SeedUsedIds(const SessionSnapshot& snap) const {
    auto& ids = used_ids_by_session[snap.header.id];
    for (const StoredRecord& rec : snap.records) {
      ids.insert(rec.id);
    }
  }
};

JsonlSessionStore::JsonlSessionStore(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

JsonlSessionStore::~JsonlSessionStore() = default;
JsonlSessionStore::JsonlSessionStore(JsonlSessionStore&&) noexcept = default;
JsonlSessionStore& JsonlSessionStore::operator=(JsonlSessionStore&&) noexcept =
    default;

JsonlSessionStore JsonlSessionStore::InMemory(std::string_view cwd) {
  auto impl = std::make_unique<Impl>();
  impl->persisted = false;
  impl->cwd = cwd.empty() ? detail::CurrentWorkingDirectory()
                          : detail::NormalizePath(cwd);
  return JsonlSessionStore{std::move(impl)};
}

Result<JsonlSessionStore> JsonlSessionStore::Open(std::string_view session_dir,
                                                  std::string_view cwd) {
  if (session_dir.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session directory must not be empty");
  }
  auto impl = std::make_unique<Impl>();
  impl->persisted = true;
  impl->session_dir = detail::NormalizePath(session_dir);
  impl->cwd = cwd.empty() ? detail::CurrentWorkingDirectory()
                          : detail::NormalizePath(cwd);
  return JsonlSessionStore{std::move(impl)};
}

bool JsonlSessionStore::is_persisted() const noexcept {
  return impl_ != nullptr && impl_->persisted;
}

std::string_view JsonlSessionStore::session_dir() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->session_dir}
                          : std::string_view{};
}

std::string_view JsonlSessionStore::cwd() const noexcept {
  return impl_ != nullptr ? std::string_view{impl_->cwd} : std::string_view{};
}

std::string JsonlSessionStore::BuildSessionFilePath(
    std::string_view session_id, std::string_view iso_timestamp) const {
  if (impl_ == nullptr) {
    return {};
  }
  return impl_->MakeNewFilePath(session_id, iso_timestamp);
}

std::optional<std::string> JsonlSessionStore::FindFileForSessionId(
    std::string_view session_id) const {
  if (impl_ == nullptr || !impl_->persisted) {
    return std::nullopt;
  }
  return impl_->ResolvePersistedFilePath(session_id, /*allow_prefix=*/false);
}

Result<std::string> JsonlSessionStore::EnsureSessionFile(
    std::string_view session_id, std::string_view explicit_name,
    std::string_view parent_session, std::string_view workspace_override,
    std::string_view timestamp_iso, std::string_view file_path_override) {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = timestamp_iso.empty()
                             ? detail::FormatIsoTimestampMs(now_ms)
                             : std::string{timestamp_iso};
  const std::int64_t ts_ms = detail::ParseIsoTimestampMs(ts).value_or(now_ms);
  const std::string ws = workspace_override.empty()
                             ? impl_->cwd
                             : detail::NormalizePath(workspace_override);
  const std::string sanitized_name = detail::SanitizeSessionName(explicit_name);

  if (!impl_->persisted) {
    auto it = impl_->memory_sessions.find(std::string{session_id});
    if (it == impl_->memory_sessions.end()) {
      SessionSnapshot snap;
      snap.header = SessionHeader{
          .version = kCurrentSessionVersion,
          .id = std::string{session_id},
          .timestamp = ts,
          .cwd = ws,
          .parent_session = std::string{parent_session},
      };
      snap.summary.session_id = snap.header.id;
      snap.summary.cwd = ws;
      snap.summary.parent_session_path = std::string{parent_session};
      snap.summary.created_ms = ts_ms;
      snap.summary.updated_ms = ts_ms;
      if (!sanitized_name.empty()) {
        const std::string info_id =
            AllocateUniqueEntryId(impl_->UsedIdsFor(session_id));
        StoredRecord info_rec{
            .id = info_id,
            .parent_id = {},
            .seq = 1,
            .timestamp = ts,
            .created_at_ms = ts_ms,
            .record = SessionInfoRecord{.name = sanitized_name},
        };
        UpdateSummaryForRecord(snap.summary, info_rec);
        snap.records.push_back(std::move(info_rec));
      }
      impl_->memory_sessions.emplace(std::string{session_id}, std::move(snap));
    }
    return std::string{};
  }

  if (auto existing =
          impl_->ResolvePersistedFilePath(session_id, /*allow_prefix=*/false);
      existing.has_value()) {
    return *existing;
  }

  const std::string file_path =
      file_path_override.empty()
          ? impl_->MakeNewFilePath(session_id, ts)
          : detail::NormalizePath(file_path_override, impl_->cwd);
  SessionHeader hdr{
      .version = kCurrentSessionVersion,
      .id = std::string{session_id},
      .timestamp = ts,
      .cwd = ws,
      .parent_session = std::string{parent_session},
  };
  std::string body = detail::EncodeSessionHeaderLine(hdr);
  body.push_back('\n');
  if (!sanitized_name.empty()) {
    const std::string info_id =
        AllocateUniqueEntryId(impl_->UsedIdsFor(session_id));
    body += detail::EncodeSessionEntryLine(
        info_id, "", ts, SessionInfoRecord{.name = sanitized_name});
    body.push_back('\n');
  }
  PIKE_TRY(WriteNewFileExclusive(file_path, body));
  impl_->file_by_session_id[std::string{session_id}] = file_path;
  return file_path;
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
                             ? impl_->cwd
                             : detail::NormalizePath(workspace_override);
  const std::string sanitized_name =
      std::holds_alternative<SessionInfoRecord>(record)
          ? std::string{}
          : detail::SanitizeSessionName(explicit_name);

  auto& used_ids = impl_->UsedIdsFor(session_id);
  std::string info_id;
  if (!sanitized_name.empty()) {
    info_id = AllocateUniqueEntryId(used_ids);
  }
  const std::string rec_id =
      AllocateUniqueEntryId(used_ids, record_id_override);

  if (!impl_->persisted) {
    SessionSnapshot snap;
    snap.header = SessionHeader{
        .version = kCurrentSessionVersion,
        .id = std::string{session_id},
        .timestamp = ts,
        .cwd = ws,
        .parent_session = std::string{parent_session},
    };
    snap.summary.session_id = snap.header.id;
    snap.summary.cwd = ws;
    snap.summary.parent_session_path = std::string{parent_session};
    snap.summary.created_ms = ts_ms;
    snap.summary.updated_ms = ts_ms;

    std::int64_t seq = 1;
    if (!info_id.empty()) {
      StoredRecord info_rec{
          .id = info_id,
          .parent_id = {},
          .seq = seq++,
          .timestamp = ts,
          .created_at_ms = ts_ms,
          .record = SessionInfoRecord{.name = sanitized_name},
      };
      UpdateSummaryForRecord(snap.summary, info_rec);
      snap.records.push_back(std::move(info_rec));
    }
    StoredRecord first_rec{
        .id = rec_id,
        .parent_id = info_id,
        .seq = seq,
        .timestamp = ts,
        .created_at_ms = ts_ms,
        .record = record,
    };
    UpdateSummaryForRecord(snap.summary, first_rec);
    snap.records.push_back(std::move(first_rec));
    impl_->memory_sessions.insert_or_assign(std::string{session_id},
                                            std::move(snap));
    return rec_id;
  }

  const std::string file_path =
      file_path_override.empty()
          ? impl_->MakeNewFilePath(session_id, ts)
          : detail::NormalizePath(file_path_override, impl_->cwd);
  SessionHeader hdr{
      .version = kCurrentSessionVersion,
      .id = std::string{session_id},
      .timestamp = ts,
      .cwd = ws,
      .parent_session = std::string{parent_session},
  };
  std::string body = detail::EncodeSessionHeaderLine(hdr);
  body.push_back('\n');
  if (!info_id.empty()) {
    body += detail::EncodeSessionEntryLine(
        info_id, "", ts, SessionInfoRecord{.name = sanitized_name});
    body.push_back('\n');
  }
  body += detail::EncodeSessionEntryLine(rec_id, info_id, ts, record);
  body.push_back('\n');

  PIKE_TRY(WriteNewFileExclusive(file_path, body));
  impl_->file_by_session_id[std::string{session_id}] = file_path;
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
      AllocateUniqueEntryId(impl_->UsedIdsFor(session_id), record_id_override);

  if (!impl_->persisted) {
    const auto it = impl_->memory_sessions.find(std::string{session_id});
    if (it == impl_->memory_sessions.end()) {
      return Fail(ErrorCode::kNotFound,
                  "session '" + std::string{session_id} + "' does not exist");
    }
    SessionSnapshot& snap = it->second;
    StoredRecord stored{
        .id = rec_id,
        .parent_id = std::string{parent_id},
        .seq = static_cast<std::int64_t>(snap.records.size()) + 1,
        .timestamp = ts,
        .created_at_ms = ts_ms,
        .record = record,
    };
    UpdateSummaryForRecord(snap.summary, stored);
    snap.records.push_back(std::move(stored));
    return rec_id;
  }

  const auto file_path =
      impl_->ResolvePersistedFilePath(session_id, /*allow_prefix=*/false);
  if (!file_path.has_value()) {
    return Fail(ErrorCode::kNotFound,
                "session '" + std::string{session_id} + "' does not exist");
  }
  std::string line =
      detail::EncodeSessionEntryLine(rec_id, parent_id, ts, record);
  line.push_back('\n');
  PIKE_TRY(AppendToExistingFile(*file_path, line));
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

  if (!impl_->persisted) {
    const auto it = impl_->memory_sessions.find(std::string{session_id});
    if (it == impl_->memory_sessions.end()) {
      return Fail(ErrorCode::kNotFound,
                  "session '" + std::string{session_id} + "' does not exist");
    }
    SessionSnapshot& snap = it->second;
    auto& used_ids = impl_->UsedIdsFor(session_id);
    ids.reserve(records.size());
    std::string parent{initial_parent_id};
    for (const ConversationRecord& rec : records) {
      std::string id = AllocateUniqueEntryId(used_ids);
      StoredRecord stored{
          .id = id,
          .parent_id = parent,
          .seq = static_cast<std::int64_t>(snap.records.size()) + 1,
          .timestamp = ts,
          .created_at_ms = now_ms,
          .record = rec,
      };
      UpdateSummaryForRecord(snap.summary, stored);
      snap.records.push_back(std::move(stored));
      parent = id;
      ids.push_back(std::move(id));
    }
    return ids;
  }

  const auto file_path =
      impl_->ResolvePersistedFilePath(session_id, /*allow_prefix=*/false);
  if (!file_path.has_value()) {
    return Fail(ErrorCode::kNotFound,
                "session '" + std::string{session_id} + "' does not exist");
  }

  auto& used_ids = impl_->UsedIdsFor(session_id);
  ids.reserve(records.size());
  std::string batch_payload;
  std::string parent{initial_parent_id};
  for (const ConversationRecord& rec : records) {
    std::string id = AllocateUniqueEntryId(used_ids);
    batch_payload += detail::EncodeSessionEntryLine(id, parent, ts, rec);
    batch_payload.push_back('\n');
    parent = id;
    ids.push_back(std::move(id));
  }
  PIKE_TRY(AppendToExistingFile(*file_path, batch_payload));
  return ids;
}

Result<SessionSnapshot> JsonlSessionStore::LoadSession(
    std::string_view session_id_or_path) {
  if (session_id_or_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session id or path must not be empty");
  }

  if (!impl_->persisted) {
    if (const auto it =
            impl_->memory_sessions.find(std::string{session_id_or_path});
        it != impl_->memory_sessions.end()) {
      return it->second;
    }
    for (const auto& [id, snap] : impl_->memory_sessions) {
      if (id.starts_with(session_id_or_path)) {
        return snap;
      }
    }
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_id_or_path} + "' does not exist");
  }

  const auto file_path = impl_->ResolvePersistedFilePath(session_id_or_path,
                                                         /*allow_prefix=*/true);
  if (!file_path.has_value()) {
    return Fail(
        ErrorCode::kNotFound,
        "session '" + std::string{session_id_or_path} + "' does not exist");
  }
  PIKE_ASSIGN_OR_RETURN(
      SessionSnapshot snap,
      detail::ParseSnapshotFromJsonlFile(*file_path, impl_->cwd));
  impl_->file_by_session_id[snap.header.id] = *file_path;
  impl_->SeedUsedIds(snap);
  return snap;
}

Result<std::vector<SessionSummary>> JsonlSessionStore::ListSessions(
    std::string_view workspace_filter) const {
  std::vector<SessionSummary> out;
  if (!impl_->persisted) {
    out.reserve(impl_->memory_sessions.size());
    for (const auto& [_, snap] : impl_->memory_sessions) {
      if (WorkspaceMatches(snap.header.cwd, workspace_filter)) {
        out.push_back(snap.summary);
      }
    }
    detail::SortSummaries(out);
    return out;
  }

  const std::vector<std::string> files =
      ListJsonlFilesInDir(impl_->session_dir);
  out.reserve(files.size());
  for (const std::string& path : files) {
    auto snap = detail::ParseSnapshotFromJsonlFile(path, impl_->cwd);
    if (!snap.has_value()) {
      continue;
    }
    impl_->file_by_session_id[snap->header.id] = path;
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
  std::string new_id;
  if (!explicit_new_id.empty()) {
    if (!IsValidSessionId(explicit_new_id)) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "Session id must be non-empty, contain only alphanumeric characters, "
          "'-', '_', and '.', and start and end with an alphanumeric "
          "character");
    }
    new_id = std::string{explicit_new_id};
  } else {
    new_id = detail::GenerateSessionId();
  }

  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = detail::FormatIsoTimestampMs(now_ms);
  const std::string target_cwd =
      new_cwd.empty() ? (src.header.cwd.empty() ? impl_->cwd : src.header.cwd)
                      : detail::NormalizePath(new_cwd);
  const std::vector<StoredRecord> lineage = ActiveLineageRecords(src);

  SessionHeader hdr{
      .version = kCurrentSessionVersion,
      .id = new_id,
      .timestamp = ts,
      .cwd = target_cwd,
      .parent_session =
          src.summary.path.empty() ? src.header.id : src.summary.path,
  };

  if (!impl_->persisted) {
    SessionSnapshot forked;
    forked.header = hdr;
    forked.summary.session_id = new_id;
    forked.summary.cwd = target_cwd;
    forked.summary.parent_session_path = hdr.parent_session;
    forked.summary.created_ms = now_ms;
    forked.summary.updated_ms = now_ms;
    std::int64_t seq = 1;
    for (StoredRecord rec : lineage) {
      rec.seq = seq++;
      UpdateSummaryForRecord(forked.summary, rec);
      forked.records.push_back(std::move(rec));
    }
    impl_->SeedUsedIds(forked);
    impl_->memory_sessions.insert_or_assign(new_id, std::move(forked));
    return new_id;
  }

  const std::string new_path = impl_->MakeNewFilePath(new_id, ts);
  std::string body = detail::EncodeSessionHeaderLine(hdr);
  body.push_back('\n');
  for (const StoredRecord& rec : lineage) {
    const std::string rec_ts =
        rec.timestamp.empty() ? detail::FormatIsoTimestampMs(rec.created_at_ms)
                              : rec.timestamp;
    body += detail::EncodeSessionEntryLine(rec.id, rec.parent_id, rec_ts,
                                           rec.record);
    body.push_back('\n');
  }
  PIKE_TRY(WriteNewFileExclusive(new_path, body));
  impl_->file_by_session_id[new_id] = new_path;
  auto& used = impl_->UsedIdsFor(new_id);
  for (const StoredRecord& rec : lineage) {
    used.insert(rec.id);
  }
  return new_path;
}

Result<std::string> JsonlSessionStore::CreateBranchedSession(
    const SessionHeader& source_header, std::string_view parent_session_path,
    std::span<const std::pair<std::string, ConversationRecord>> entries,
    const std::unordered_map<std::string, std::pair<std::string, std::string>>&
        labels,
    std::string_view explicit_new_id) {
  std::string new_id;
  if (!explicit_new_id.empty()) {
    if (!IsValidSessionId(explicit_new_id)) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "Session id must be non-empty, contain only alphanumeric characters, "
          "'-', '_', and '.', and start and end with an alphanumeric "
          "character");
    }
    new_id = std::string{explicit_new_id};
  } else {
    new_id = detail::GenerateSessionId();
  }

  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = detail::FormatIsoTimestampMs(now_ms);
  const std::string target_cwd =
      source_header.cwd.empty() ? impl_->cwd : source_header.cwd;

  // Filter out raw LabelRecord entries from the path and re-chain parent IDs
  // cleanly, fixing any CompactionBoundaryRecord::first_kept_record_id that
  // pointed at a removed label entry.
  std::vector<StoredRecord> out_records;
  std::unordered_set<std::string> path_ids;
  std::unordered_map<std::string, std::string> replacement_by_label_id;
  std::vector<std::string> pending_label_ids;
  std::string parent_id;
  std::int64_t seq = 1;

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
        .seq = seq++,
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
        .seq = seq++,
        .timestamp = effective_ts,
        .created_at_ms =
            detail::ParseIsoTimestampMs(effective_ts).value_or(now_ms),
        .record = LabelRecord{.target_id = target_id, .label = lbl_text},
    });
    parent_id = lbl_entry_id;
  }

  SessionHeader hdr{
      .version = kCurrentSessionVersion,
      .id = new_id,
      .timestamp = ts,
      .cwd = target_cwd,
      .parent_session = std::string{parent_session_path},
  };

  if (!impl_->persisted) {
    SessionSnapshot branched;
    branched.header = hdr;
    branched.summary.session_id = new_id;
    branched.summary.cwd = target_cwd;
    branched.summary.parent_session_path = hdr.parent_session;
    branched.summary.created_ms = now_ms;
    branched.summary.updated_ms = now_ms;
    for (const StoredRecord& rec : out_records) {
      UpdateSummaryForRecord(branched.summary, rec);
    }
    branched.records = std::move(out_records);
    impl_->SeedUsedIds(branched);
    impl_->memory_sessions.insert_or_assign(new_id, std::move(branched));
    return new_id;
  }

  const std::string new_path = impl_->MakeNewFilePath(new_id, ts);
  std::string body = detail::EncodeSessionHeaderLine(hdr);
  body.push_back('\n');
  for (const StoredRecord& rec : out_records) {
    body += detail::EncodeSessionEntryLine(rec.id, rec.parent_id, rec.timestamp,
                                           rec.record);
    body.push_back('\n');
  }
  PIKE_TRY(WriteNewFileExclusive(new_path, body));
  impl_->file_by_session_id[new_id] = new_path;
  impl_->used_ids_by_session[new_id] = std::move(path_ids);
  return new_path;
}

Result<std::string> JsonlSessionStore::CloneSession(
    const SessionHeader& source_header, std::string_view parent_session_path,
    std::span<const StoredRecord> all_records,
    std::string_view active_cursor_id) {
  const std::string new_id = detail::GenerateSessionId();
  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = detail::FormatIsoTimestampMs(now_ms);
  const std::string target_cwd =
      source_header.cwd.empty() ? impl_->cwd : source_header.cwd;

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

  if (!impl_->persisted) {
    SessionSnapshot cloned;
    cloned.header = hdr;
    cloned.summary.session_id = new_id;
    cloned.summary.cwd = target_cwd;
    cloned.summary.parent_session_path = hdr.parent_session;
    cloned.summary.created_ms = now_ms;
    cloned.summary.updated_ms = now_ms;
    std::int64_t seq = 1;
    for (StoredRecord& rec : ordered) {
      rec.seq = seq++;
      UpdateSummaryForRecord(cloned.summary, rec);
    }
    cloned.records = std::move(ordered);
    impl_->SeedUsedIds(cloned);
    impl_->memory_sessions.insert_or_assign(new_id, std::move(cloned));
    return new_id;
  }

  const std::string new_path = impl_->MakeNewFilePath(new_id, ts);
  std::string body = detail::EncodeSessionHeaderLine(hdr);
  body.push_back('\n');
  auto& used = impl_->UsedIdsFor(new_id);
  for (const StoredRecord& rec : ordered) {
    used.insert(rec.id);
    const std::string rec_ts =
        rec.timestamp.empty() ? detail::FormatIsoTimestampMs(rec.created_at_ms)
                              : rec.timestamp;
    body += detail::EncodeSessionEntryLine(rec.id, rec.parent_id, rec_ts,
                                           rec.record);
    body.push_back('\n');
  }
  PIKE_TRY(WriteNewFileExclusive(new_path, body));
  impl_->file_by_session_id[new_id] = new_path;
  return new_path;
}

Status JsonlSessionStore::DeleteSession(std::string_view session_id_or_path) {
  if (session_id_or_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session id or path must not be empty");
  }

  if (!impl_->persisted) {
    const auto erased =
        impl_->memory_sessions.erase(std::string{session_id_or_path});
    if (erased == 0) {
      return Fail(
          ErrorCode::kNotFound,
          "session '" + std::string{session_id_or_path} + "' does not exist");
    }
    impl_->used_ids_by_session.erase(std::string{session_id_or_path});
    return Ok();
  }

  const auto file_path = impl_->ResolvePersistedFilePath(session_id_or_path,
                                                         /*allow_prefix=*/true);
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
    impl_->file_by_session_id.erase(cached_id);
    impl_->used_ids_by_session.erase(cached_id);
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
  if (!impl_->persisted) {
    for (const auto& [_, snap] : impl_->memory_sessions) {
      if (WorkspaceMatches(snap.header.cwd, workspace_filter)) {
        candidates.push_back(snap);
      }
    }
    return detail::SearchSessionSnapshots(candidates, query, limit);
  }

  const std::vector<std::string> files =
      ListJsonlFilesInDir(impl_->session_dir);
  for (const std::string& path : files) {
    auto snap = detail::ParseSnapshotFromJsonlFile(path, impl_->cwd);
    if (!snap.has_value()) {
      continue;
    }
    if (!WorkspaceMatches(snap->header.cwd, workspace_filter)) {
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
  PIKE_ASSIGN_OR_RETURN(
      SessionSnapshot parsed,
      detail::ParseSnapshotFromJsonlFile(input_path, impl_->cwd));

  std::string sid =
      parsed.header.id.empty() ? detail::GenerateSessionId() : parsed.header.id;
  if (!IsValidSessionId(sid)) {
    sid = detail::GenerateSessionId();
  }

  const bool collision =
      impl_->persisted
          ? impl_->ResolvePersistedFilePath(sid, /*allow_prefix=*/false)
                .has_value()
          : impl_->memory_sessions.contains(sid);
  if (collision) {
    sid = detail::GenerateSessionId();
  }

  parsed.header.id = sid;
  parsed.header.version = kCurrentSessionVersion;
  if (parsed.header.cwd.empty()) {
    parsed.header.cwd = impl_->cwd;
  }
  if (parsed.header.timestamp.empty()) {
    parsed.header.timestamp = detail::FormatIsoTimestampMs(detail::NowMs());
  }
  parsed.summary.session_id = sid;

  if (!impl_->persisted) {
    parsed.summary.path.clear();
    impl_->SeedUsedIds(parsed);
    impl_->memory_sessions.insert_or_assign(sid, std::move(parsed));
    return sid;
  }

  const std::string new_path =
      impl_->MakeNewFilePath(sid, parsed.header.timestamp);
  std::string body = detail::EncodeSessionHeaderLine(parsed.header);
  body.push_back('\n');
  auto& used = impl_->UsedIdsFor(sid);
  for (const StoredRecord& rec : parsed.records) {
    used.insert(rec.id);
    const std::string rec_ts =
        rec.timestamp.empty() ? detail::FormatIsoTimestampMs(rec.created_at_ms)
                              : rec.timestamp;
    body += detail::EncodeSessionEntryLine(rec.id, rec.parent_id, rec_ts,
                                           rec.record);
    body.push_back('\n');
  }
  PIKE_TRY(WriteNewFileExclusive(new_path, body));
  impl_->file_by_session_id[sid] = new_path;
  return new_path;
}

}  // namespace pike::session
