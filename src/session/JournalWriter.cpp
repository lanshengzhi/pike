#include "pike/session/JournalWriter.hpp"

#include "GeneratedId.hpp"
#include "JournalCodec.hpp"
#include "JournalInternal.hpp"
#include "SessionHtmlExport.hpp"
#include "pike/session/ConversationHistory.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

std::string FileTimestamp(std::string_view iso_timestamp) {
  std::string out;
  out.reserve(iso_timestamp.size());
  for (const char c : iso_timestamp) {
    out.push_back((c == ':' || c == '.') ? '-' : c);
  }
  return out;
}

// ---- Low-level file I/O helpers ------------------------------------------

Status EnsureDirectory(const std::filesystem::path& dir) {
  if (dir.empty()) {
    return Ok();
  }
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) {
    return Fail(ErrorCode::kIoError, "cannot create session directory '" +
                                         dir.string() + "': " + ec.message());
  }
  return Ok();
}

Status WriteAllFd(int fd, std::string_view data, std::string_view path) {
  std::size_t written = 0;
  while (written < data.size()) {
    const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return Fail(ErrorCode::kIoError, "failed writing session file '" +
                                           std::string{path} +
                                           "': " + std::strerror(errno));
    }
    written += static_cast<std::size_t>(n);
  }
  return Ok();
}

Status WriteNewFileExclusive(const std::string& path,
                             std::string_view content) {
  PIKE_TRY(EnsureDirectory(std::filesystem::path{path}.parent_path()));
  const int fd =
      ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd < 0) {
    if (errno == EEXIST) {
      return Fail(ErrorCode::kAlreadyExists,
                  "session file already exists: " + path);
    }
    return Fail(ErrorCode::kIoError, "cannot create session file '" + path +
                                         "': " + std::strerror(errno));
  }
  const Status st = WriteAllFd(fd, content, path);
  ::close(fd);
  return st;
}

Status WriteFileTruncate(const std::string& path, std::string_view content) {
  PIKE_TRY(EnsureDirectory(std::filesystem::path{path}.parent_path()));
  const int fd =
      ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    return Fail(ErrorCode::kIoError, "cannot write session file '" + path +
                                         "': " + std::strerror(errno));
  }
  const Status st = WriteAllFd(fd, content, path);
  ::close(fd);
  return st;
}

Status AppendLineToFile(const std::string& path, std::string_view line) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC, 0644);
  if (fd < 0) {
    return Fail(ErrorCode::kIoError, "cannot append to session file '" + path +
                                         "': " + std::strerror(errno));
  }
  std::string payload;
  payload.reserve(line.size() + 1);
  payload.append(line.data(), line.size());
  payload.push_back('\n');
  const Status st = WriteAllFd(fd, payload, path);
  ::close(fd);
  return st;
}

}  // namespace

namespace detail {

Result<std::string> ReadEntireFile(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ENOENT) {
      return Fail(ErrorCode::kNotFound, "session file does not exist: " + path);
    }
    return Fail(ErrorCode::kIoError, "cannot open session file '" + path +
                                         "': " + std::strerror(errno));
  }
  std::string content;
  char buf[65536];
  while (true) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      content.append(buf, static_cast<std::size_t>(n));
      continue;
    }
    if (n == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    const int err = errno;
    ::close(fd);
    return Fail(ErrorCode::kIoError, "cannot read session file '" + path +
                                         "': " + std::strerror(err));
  }
  ::close(fd);
  return content;
}

std::int64_t FileMtimeMs(const std::string& path) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) {
    return 0;
  }
  return static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000 +
         static_cast<std::int64_t>(st.st_mtim.tv_nsec) / 1'000'000;
}

std::string AllocateShortId(const std::unordered_set<std::string>& existing) {
  for (int attempt = 0; attempt < 100; ++attempt) {
    std::string candidate = GenerateShortHexId();
    if (!existing.contains(candidate)) {
      return candidate;
    }
  }
  return GenerateSessionId();
}

}  // namespace detail

// ---- JournalWriter implementation ----------------------------------------

struct JournalWriter::Impl {
  struct TrackedSession {
    SessionHeader header{};
    std::string file_path{};
    bool flushed{false};
    std::unordered_set<std::string> entry_ids{};
    std::vector<StoredRecord> memory_records{};
  };

  std::string session_dir{};
  std::string cwd{};
  bool persisted{true};
  std::unordered_map<std::string, TrackedSession> sessions{};

  TrackedSession* FindTracked(std::string_view session_id) {
    const auto it = sessions.find(std::string{session_id});
    return it == sessions.end() ? nullptr : &it->second;
  }

  const TrackedSession* FindTracked(std::string_view session_id) const {
    const auto it = sessions.find(std::string{session_id});
    return it == sessions.end() ? nullptr : &it->second;
  }

  std::string MakeSessionFilePath(std::string_view session_id,
                                  std::string_view iso_timestamp) const {
    if (!persisted || session_dir.empty()) {
      return {};
    }
    return (std::filesystem::path{session_dir} /
            (FileTimestamp(iso_timestamp) + "_" + std::string{session_id} +
             ".jsonl"))
        .string();
  }
};

JournalWriter::JournalWriter(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

JournalWriter::JournalWriter(JournalWriter&&) noexcept = default;
JournalWriter& JournalWriter::operator=(JournalWriter&&) noexcept = default;
JournalWriter::~JournalWriter() = default;

Result<JournalWriter> JournalWriter::Open(std::string_view session_dir,
                                          std::string_view cwd) {
  if (session_dir.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session directory path must not be empty");
  }
  auto impl = std::make_unique<Impl>();
  impl->session_dir = detail::NormalizePath(session_dir);
  impl->cwd = cwd.empty() ? detail::CurrentWorkingDirectory()
                          : detail::NormalizePath(cwd);
  impl->persisted = true;
  return JournalWriter{std::move(impl)};
}

JournalWriter JournalWriter::InMemory(std::string_view cwd) {
  auto impl = std::make_unique<Impl>();
  impl->cwd = cwd.empty() ? detail::CurrentWorkingDirectory()
                          : detail::NormalizePath(cwd);
  impl->persisted = false;
  return JournalWriter{std::move(impl)};
}

Result<std::string> JournalWriter::CreateSession(
    std::string_view title, std::string_view session_id,
    std::string_view parent_session) {
  std::string id;
  if (!session_id.empty()) {
    if (!IsValidSessionId(session_id)) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "Session id must be non-empty, contain only alphanumeric characters, "
          "'-', '_', and '.', and start and end with an alphanumeric "
          "character");
    }
    id = std::string{session_id};
  } else {
    id = detail::GenerateSessionId();
  }

  if (impl_->FindTracked(id) != nullptr) {
    return Fail(ErrorCode::kAlreadyExists,
                "session '" + id + "' already exists");
  }

  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());
  SessionHeader header{
      .version = 3,
      .id = id,
      .timestamp = ts,
      .cwd = impl_->cwd,
      .parent_session = std::string{parent_session},
  };

  Impl::TrackedSession tracked;
  tracked.header = header;
  tracked.file_path = impl_->MakeSessionFilePath(id, ts);
  tracked.flushed = false;

  const std::string sanitized_name = detail::SanitizeSessionName(title);
  std::string initial_payload = detail::SerializeHeaderLine(header) + "\n";

  if (!sanitized_name.empty()) {
    const std::string info_id = detail::AllocateShortId(tracked.entry_ids);
    tracked.entry_ids.insert(info_id);
    const ConversationRecord info_rec{
        SessionInfoRecord{.name = sanitized_name}};
    initial_payload += detail::SerializeEntryLine(info_id, "", ts, info_rec);
    initial_payload.push_back('\n');
    if (!impl_->persisted) {
      tracked.memory_records.push_back(StoredRecord{
          .id = info_id,
          .parent_id = {},
          .seq = 1,
          .created_ms = detail::ParseIsoTimestampMs(ts).value_or(0),
          .timestamp = ts,
          .record = info_rec,
      });
    }
  }

  if (impl_->persisted) {
    PIKE_TRY(WriteNewFileExclusive(tracked.file_path, initial_payload));
    tracked.flushed = true;
  }

  impl_->sessions.emplace(id, std::move(tracked));
  return id;
}

Result<std::string> JournalWriter::CreateSessionWithRecord(
    std::string_view session_id, std::string_view explicit_name,
    const ConversationRecord& record, std::string_view parent_session,
    std::string_view explicit_file_path) {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  if (!IsValidSessionId(session_id)) {
    return Fail(ErrorCode::kInvalidArgument,
                "invalid session id '" + std::string{session_id} + "'");
  }

  Impl::TrackedSession* existing = impl_->FindTracked(session_id);
  if (existing != nullptr && existing->flushed) {
    return Fail(ErrorCode::kAlreadyExists,
                "session '" + std::string{session_id} + "' already exists");
  }

  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = detail::FormatIsoTimestampMs(now_ms);
  SessionHeader header{
      .version = 3,
      .id = std::string{session_id},
      .timestamp = ts,
      .cwd = impl_->cwd,
      .parent_session = std::string{parent_session},
  };

  Impl::TrackedSession tracked;
  tracked.header = header;
  if (impl_->persisted) {
    tracked.file_path = explicit_file_path.empty()
                            ? impl_->MakeSessionFilePath(session_id, ts)
                            : detail::NormalizePath(explicit_file_path);
  }

  std::string payload = detail::SerializeHeaderLine(header) + "\n";
  std::string parent_id;
  std::int64_t seq = 0;

  const std::string sanitized_name = detail::SanitizeSessionName(explicit_name);
  if (!sanitized_name.empty()) {
    const std::string info_id = detail::AllocateShortId(tracked.entry_ids);
    tracked.entry_ids.insert(info_id);
    const ConversationRecord info_rec{
        SessionInfoRecord{.name = sanitized_name}};
    payload += detail::SerializeEntryLine(info_id, "", ts, info_rec);
    payload.push_back('\n');
    parent_id = info_id;
    ++seq;
    if (!impl_->persisted) {
      tracked.memory_records.push_back(StoredRecord{
          .id = info_id,
          .parent_id = {},
          .seq = seq,
          .created_ms = now_ms,
          .timestamp = ts,
          .record = info_rec,
      });
    }
  }

  const std::string record_id = detail::AllocateShortId(tracked.entry_ids);
  tracked.entry_ids.insert(record_id);
  payload += detail::SerializeEntryLine(record_id, parent_id, ts, record);
  payload.push_back('\n');
  ++seq;

  if (impl_->persisted) {
    // Explicit empty file path (e.g., --session /tmp/new.jsonl) may already
    // exist as 0 bytes; otherwise enforce O_EXCL.
    std::error_code ec;
    const bool empty_existing =
        !explicit_file_path.empty() &&
        std::filesystem::exists(tracked.file_path, ec) && !ec &&
        std::filesystem::file_size(tracked.file_path, ec) == 0 && !ec;
    if (empty_existing) {
      PIKE_TRY(WriteFileTruncate(tracked.file_path, payload));
    } else {
      PIKE_TRY(WriteNewFileExclusive(tracked.file_path, payload));
    }
    tracked.flushed = true;
  } else {
    tracked.memory_records.push_back(StoredRecord{
        .id = record_id,
        .parent_id = parent_id,
        .seq = seq,
        .created_ms = now_ms,
        .timestamp = ts,
        .record = record,
    });
  }

  impl_->sessions.insert_or_assign(std::string{session_id}, std::move(tracked));
  return record_id;
}

Result<std::string> JournalWriter::Append(std::string_view session_id,
                                          std::string_view parent_record_id,
                                          const ConversationRecord& record,
                                          std::string_view explicit_id,
                                          std::string_view timestamp_override) {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }

  Impl::TrackedSession* tracked = impl_->FindTracked(session_id);
  if (tracked == nullptr && impl_->persisted) {
    // Allow appending to an existing session on disk opened in another writer.
    auto found = FindSessionByExactId(session_id, {}, impl_->session_dir);
    if (found.has_value()) {
      if (const auto& found_path = *found; found_path.has_value()) {
        PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap,
                              LoadSessionFile(*found_path));
        PIKE_TRY(RegisterLoadedSession(snap.header, *found_path, snap.records,
                                       true));
        tracked = impl_->FindTracked(session_id);
      }
    }
  }
  if (tracked == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "session '" + std::string{session_id} + "' does not exist");
  }

  if (!parent_record_id.empty() &&
      !tracked->entry_ids.contains(std::string{parent_record_id})) {
    return Fail(ErrorCode::kNotFound, "parent record '" +
                                          std::string{parent_record_id} +
                                          "' is not part of session '" +
                                          std::string{session_id} + "'");
  }

  const std::string id = explicit_id.empty()
                             ? detail::AllocateShortId(tracked->entry_ids)
                             : std::string{explicit_id};
  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = timestamp_override.empty()
                             ? detail::FormatIsoTimestampMs(now_ms)
                             : std::string{timestamp_override};
  const std::string line =
      detail::SerializeEntryLine(id, parent_record_id, ts, record);

  if (impl_->persisted) {
    if (!tracked->flushed) {
      std::string initial = detail::SerializeHeaderLine(tracked->header) + "\n";
      initial += line;
      initial.push_back('\n');
      PIKE_TRY(WriteNewFileExclusive(tracked->file_path, initial));
      tracked->flushed = true;
    } else {
      PIKE_TRY(AppendLineToFile(tracked->file_path, line));
    }
  } else {
    tracked->memory_records.push_back(StoredRecord{
        .id = id,
        .parent_id = std::string{parent_record_id},
        .seq = static_cast<std::int64_t>(tracked->memory_records.size() + 1),
        .created_ms = detail::ParseIsoTimestampMs(ts).value_or(now_ms),
        .timestamp = ts,
        .record = record,
    });
  }

  tracked->entry_ids.insert(id);
  return id;
}

Status JournalWriter::SetActiveCursor(std::string_view session_id,
                                      std::string_view record_id) {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  Impl::TrackedSession* tracked = impl_->FindTracked(session_id);
  if (tracked == nullptr && impl_->persisted) {
    auto found = FindSessionByExactId(session_id, {}, impl_->session_dir);
    if (found.has_value()) {
      if (const auto& found_path = *found; found_path.has_value()) {
        PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap,
                              LoadSessionFile(*found_path));
        PIKE_TRY(RegisterLoadedSession(snap.header, *found_path, snap.records,
                                       true));
        tracked = impl_->FindTracked(session_id);
      }
    }
  }
  if (tracked == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "session '" + std::string{session_id} + "' does not exist");
  }
  if (!record_id.empty() &&
      !tracked->entry_ids.contains(std::string{record_id})) {
    return Fail(ErrorCode::kNotFound, "record '" + std::string{record_id} +
                                          "' is not part of session '" +
                                          std::string{session_id} + "'");
  }
  return Ok();
}

Result<std::vector<SessionSummary>> JournalWriter::ListSessions() const {
  if (!impl_->persisted) {
    std::vector<SessionSummary> out;
    for (const auto& [id, tracked] : impl_->sessions) {
      SessionSummary s;
      s.session_id = id;
      s.cwd = tracked.header.cwd;
      s.parent_session_path = tracked.header.parent_session;
      s.created_ms =
          detail::ParseIsoTimestampMs(tracked.header.timestamp).value_or(0);
      s.updated_ms = s.created_ms;
      s.record_count = tracked.memory_records.size();
      if (!tracked.memory_records.empty()) {
        s.active_record_id = tracked.memory_records.back().id;
      }
      out.push_back(std::move(s));
    }
    detail::SortSummaries(out);
    return out;
  }
  return detail::ScanSessionDirectory(impl_->session_dir);
}

Result<SessionSnapshot> JournalWriter::LoadSessionFile(
    std::string_view file_path) const {
  const std::string resolved = detail::NormalizePath(file_path, impl_->cwd);
  PIKE_ASSIGN_OR_RETURN(std::string content, detail::ReadEntireFile(resolved));
  return detail::ParseSessionFileContent(resolved, content);
}

Result<SessionSnapshot> JournalWriter::LoadSession(
    std::string_view session_id_or_path) const {
  if (session_id_or_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  // If it looks like a file path, load directly from disk (supported even in
  // read-only / InMemory mode so fixtures and imports load without writing).
  if (session_id_or_path.find('/') != std::string_view::npos ||
      session_id_or_path.find('\\') != std::string_view::npos ||
      session_id_or_path.ends_with(".jsonl")) {
    return LoadSessionFile(session_id_or_path);
  }

  if (!impl_->persisted) {
    const auto* tracked = impl_->FindTracked(session_id_or_path);
    if (tracked == nullptr) {
      return Fail(
          ErrorCode::kNotFound,
          "session '" + std::string{session_id_or_path} + "' does not exist");
    }
    SessionSnapshot snap;
    snap.header = tracked->header;
    snap.records = tracked->memory_records;
    snap.summary.session_id = tracked->header.id;
    snap.summary.cwd = tracked->header.cwd;
    snap.summary.record_count = snap.records.size();
    if (!snap.records.empty()) {
      snap.summary.active_record_id = snap.records.back().id;
    }
    return snap;
  }

  if (const auto* tracked = impl_->FindTracked(session_id_or_path);
      tracked != nullptr && !tracked->file_path.empty()) {
    return LoadSessionFile(tracked->file_path);
  }

  auto found = FindSessionByExactId(session_id_or_path, {}, impl_->session_dir);
  if (found.has_value()) {
    if (const auto& found_path = *found; found_path.has_value()) {
      return LoadSessionFile(*found_path);
    }
  }

  // Prefix match fallback inside session_dir.
  for (const SessionSummary& s :
       detail::ScanSessionDirectory(impl_->session_dir)) {
    if (s.session_id.starts_with(session_id_or_path)) {
      return LoadSessionFile(s.path);
    }
  }

  return Fail(
      ErrorCode::kNotFound,
      "session '" + std::string{session_id_or_path} + "' does not exist");
}

Result<std::string> JournalWriter::ForkSessionFile(
    std::string_view source_file, std::string_view target_cwd,
    std::string_view new_session_id) const {
  if (!impl_->persisted) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot fork a session file in --no-session mode");
  }
  const std::string resolved_source =
      detail::NormalizePath(source_file, impl_->cwd);
  PIKE_ASSIGN_OR_RETURN(std::string raw,
                        detail::ReadEntireFile(resolved_source));
  // Validate source file cleanly first.
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot parsed,
                        detail::ParseSessionFileContent(resolved_source, raw));

  std::string id;
  if (!new_session_id.empty()) {
    if (!IsValidSessionId(new_session_id)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "invalid session id '" + std::string{new_session_id} + "'");
    }
    id = std::string{new_session_id};
  } else {
    id = detail::GenerateSessionId();
  }

  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());
  const std::string effective_cwd =
      target_cwd.empty() ? impl_->cwd : detail::NormalizePath(target_cwd);
  SessionHeader new_header{
      .version = 3,
      .id = id,
      .timestamp = ts,
      .cwd = effective_cwd,
      .parent_session = resolved_source,
  };
  const std::string dest_path = impl_->MakeSessionFilePath(id, ts);

  std::string out = detail::SerializeHeaderLine(new_header) + "\n";
  for (const StoredRecord& rec : parsed.records) {
    out += detail::SerializeEntryLine(rec.id, rec.parent_id, rec.timestamp,
                                      rec.record);
    out.push_back('\n');
  }
  PIKE_TRY(WriteNewFileExclusive(dest_path, out));
  return dest_path;
}

Result<std::string> JournalWriter::CreateBranchedSessionFile(
    const SessionHeader& source_header, std::string_view source_file,
    const std::vector<HistoryEntry>& branch_entries,
    const std::unordered_map<std::string, std::pair<std::string, std::string>>&
        resolved_labels,
    std::string_view new_session_id) const {
  std::string id;
  if (!new_session_id.empty()) {
    if (!IsValidSessionId(new_session_id)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "invalid session id '" + std::string{new_session_id} + "'");
    }
    id = std::string{new_session_id};
  } else {
    id = detail::GenerateSessionId();
  }
  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());

  // Strip inline LabelRecords from the path and re-chain parentIds (matching
  // pi's createBranchedSession).
  std::vector<HistoryEntry> re_chained;
  std::unordered_map<std::string, std::string> replacement_by_label_id;
  std::vector<std::string> pending_label_ids;
  std::string path_parent_id;
  std::unordered_set<std::string> path_ids;

  for (const HistoryEntry& entry : branch_entries) {
    if (std::holds_alternative<LabelRecord>(entry.record)) {
      pending_label_ids.push_back(entry.id);
      continue;
    }
    for (const std::string& label_id : pending_label_ids) {
      replacement_by_label_id.emplace(label_id, entry.id);
    }
    pending_label_ids.clear();

    HistoryEntry copy = entry;
    copy.parent_id = path_parent_id;
    if (auto* comp = std::get_if<CompactionBoundaryRecord>(&copy.record)) {
      if (comp->first_kept_record_id != copy.id) {
        if (const auto it =
                replacement_by_label_id.find(comp->first_kept_record_id);
            it != replacement_by_label_id.end()) {
          comp->first_kept_record_id = it->second;
        }
      }
    }
    path_parent_id = copy.id;
    path_ids.insert(copy.id);
    re_chained.push_back(std::move(copy));
  }

  // Re-emit resolved labels for retained entries at the end of the branch.
  std::string tail_parent =
      re_chained.empty() ? std::string{} : re_chained.back().id;
  for (const auto& [target_id, label_pair] : resolved_labels) {
    if (!path_ids.contains(target_id)) {
      continue;
    }
    const std::string label_id = detail::AllocateShortId(path_ids);
    path_ids.insert(label_id);
    re_chained.push_back(HistoryEntry{
        .id = label_id,
        .parent_id = tail_parent,
        .timestamp = label_pair.second.empty() ? ts : label_pair.second,
        .record =
            LabelRecord{.target_id = target_id, .label = label_pair.first},
    });
    tail_parent = label_id;
  }

  SessionHeader new_header{
      .version = 3,
      .id = id,
      .timestamp = ts,
      .cwd = source_header.cwd.empty() ? impl_->cwd : source_header.cwd,
      .parent_session =
          impl_->persisted ? std::string{source_file} : std::string{},
  };

  if (!impl_->persisted) {
    return std::string{};
  }

  const std::string dest_path = impl_->MakeSessionFilePath(id, ts);
  std::string out = detail::SerializeHeaderLine(new_header) + "\n";
  for (const HistoryEntry& entry : re_chained) {
    out += detail::SerializeEntryLine(entry.id, entry.parent_id,
                                      entry.timestamp, entry.record);
    out.push_back('\n');
  }
  PIKE_TRY(WriteNewFileExclusive(dest_path, out));
  return dest_path;
}

Result<std::string> JournalWriter::CloneSessionFile(
    const SessionHeader& source_header, std::string_view source_file,
    const std::vector<HistoryEntry>& all_entries,
    std::string_view new_session_id) const {
  if (!impl_->persisted) {
    return std::string{};
  }
  std::string id;
  if (!new_session_id.empty()) {
    if (!IsValidSessionId(new_session_id)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "invalid session id '" + std::string{new_session_id} + "'");
    }
    id = std::string{new_session_id};
  } else {
    id = detail::GenerateSessionId();
  }
  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());
  SessionHeader new_header{
      .version = 3,
      .id = id,
      .timestamp = ts,
      .cwd = source_header.cwd.empty() ? impl_->cwd : source_header.cwd,
      .parent_session = std::string{source_file},
  };
  const std::string dest_path = impl_->MakeSessionFilePath(id, ts);
  std::string out = detail::SerializeHeaderLine(new_header) + "\n";
  for (const HistoryEntry& entry : all_entries) {
    out += detail::SerializeEntryLine(entry.id, entry.parent_id,
                                      entry.timestamp, entry.record);
    out.push_back('\n');
  }
  PIKE_TRY(WriteNewFileExclusive(dest_path, out));
  return dest_path;
}

Result<std::string> JournalWriter::ImportSessionFile(
    std::string_view input_path) const {
  const std::string resolved_input =
      detail::NormalizePath(input_path, impl_->cwd);
  PIKE_ASSIGN_OR_RETURN(std::string content,
                        detail::ReadEntireFile(resolved_input));
  // Validate that the input file is a valid pi JSONL session before importing.
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot parsed, detail::ParseSessionFileContent(
                                                    resolved_input, content));
  (void)parsed;

  if (!impl_->persisted) {
    return resolved_input;
  }

  PIKE_TRY(EnsureDirectory(impl_->session_dir));
  const std::filesystem::path src_p{resolved_input};
  std::filesystem::path dest =
      std::filesystem::path{impl_->session_dir} / src_p.filename();
  if (detail::PathsEqual(dest.string(), resolved_input)) {
    return resolved_input;
  }

  const std::string stem = src_p.stem().string();
  const std::string ext = src_p.extension().string();
  std::error_code ec;
  int suffix = 1;
  while (std::filesystem::exists(dest, ec) && !ec) {
    dest = std::filesystem::path{impl_->session_dir} /
           (stem + "-" + std::to_string(suffix++) + ext);
  }
  PIKE_TRY(WriteNewFileExclusive(dest.string(), content));
  return dest.string();
}

Result<std::string> JournalWriter::ExportBranchToJsonl(
    const SessionHeader& header,
    const std::vector<HistoryEntry>& branch_entries,
    std::string_view output_path) const {
  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());
  SessionHeader export_header = header;
  export_header.version = 3;
  if (export_header.timestamp.empty()) {
    export_header.timestamp = ts;
  }
  export_header.parent_session.clear();

  std::string out = detail::SerializeHeaderLine(export_header) + "\n";
  std::string parent_id;
  for (const HistoryEntry& entry : branch_entries) {
    out += detail::SerializeEntryLine(
        entry.id, parent_id, entry.timestamp.empty() ? ts : entry.timestamp,
        entry.record);
    out.push_back('\n');
    parent_id = entry.id;
  }

  std::string dest =
      output_path.empty()
          ? detail::NormalizePath("session-" + FileTimestamp(ts) + ".jsonl",
                                  impl_->cwd)
          : detail::NormalizePath(output_path, impl_->cwd);
  PIKE_TRY(WriteFileTruncate(dest, out));
  return dest;
}

Result<std::string> JournalWriter::ExportToHtml(
    const SessionHeader& header, const std::vector<HistoryEntry>& all_entries,
    std::string_view leaf_id, std::string_view system_prompt,
    std::string_view output_path) const {
  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());
  const std::string html =
      detail::RenderHtmlDocument(header, all_entries, leaf_id, system_prompt);
  std::string dest;
  if (!output_path.empty()) {
    dest = detail::NormalizePath(output_path, impl_->cwd);
  } else {
    const std::string base = header.id.empty() ? FileTimestamp(ts) : header.id;
    dest = detail::NormalizePath("pike-session-" + base + ".html", impl_->cwd);
  }
  PIKE_TRY(WriteFileTruncate(dest, html));
  return dest;
}

Status JournalWriter::RegisterLoadedSession(
    const SessionHeader& header, std::string_view file_path,
    const std::vector<StoredRecord>& records, bool flushed) {
  if (header.id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  Impl::TrackedSession tracked;
  tracked.header = header;
  tracked.file_path = file_path.empty()
                          ? std::string{}
                          : detail::NormalizePath(file_path, impl_->cwd);
  tracked.flushed = flushed;
  for (const StoredRecord& rec : records) {
    tracked.entry_ids.insert(rec.id);
    if (!impl_->persisted) {
      tracked.memory_records.push_back(rec);
    }
  }
  impl_->sessions.insert_or_assign(header.id, std::move(tracked));
  return Ok();
}

std::string_view JournalWriter::session_dir() const noexcept {
  return impl_ ? std::string_view{impl_->session_dir} : std::string_view{};
}

std::string_view JournalWriter::path() const noexcept { return session_dir(); }

std::string_view JournalWriter::cwd() const noexcept {
  return impl_ ? std::string_view{impl_->cwd} : std::string_view{};
}

bool JournalWriter::is_persisted() const noexcept {
  return impl_ != nullptr && impl_->persisted;
}

std::string JournalWriter::SessionFileFor(std::string_view session_id) const {
  if (!impl_) {
    return {};
  }
  if (const auto* tracked = impl_->FindTracked(session_id);
      tracked != nullptr) {
    return tracked->file_path;
  }
  return {};
}

std::string JournalWriter::PlannedSessionFile(
    std::string_view session_id, std::string_view timestamp) const {
  if (!impl_) {
    return {};
  }
  return impl_->MakeSessionFilePath(session_id, timestamp);
}

}  // namespace pike::session
