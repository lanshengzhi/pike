#include "SessionInternal.hpp"

#include "pike/support/FileUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

namespace pike::session {

Status detail::WriteExclusiveFile(const std::string& file_path,
                                  std::string_view data,
                                  std::string_view label) {
  if (const std::filesystem::path parent =
          std::filesystem::path{file_path}.parent_path();
      !parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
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
                "Failed to create " + std::string{label} + " '" + file_path +
                    "': " + std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  const Status wrote = pike::WriteAllFd(
      fd.Get(), data, std::string{label} + " '" + file_path + "'");
  const int closed = fd.Close();
  if (!wrote.has_value() || closed != 0) {
    std::error_code rm_ec;
    std::filesystem::remove(std::filesystem::path{file_path}, rm_ec);
    if (!wrote.has_value()) {
      return wrote;
    }
    return Fail(ErrorCode::kIoError, "Failed to close " + std::string{label} +
                                         " '" + file_path + "'");
  }
  return Ok();
}

Status SessionWriter::Publish(const std::string& path, std::string_view bytes) {
  if (!reservation.Held())
    return Fail(ErrorCode::kBusy, "Session ID reservation was released");
  // Readers can discover the history only after its lock and complete body
  // are ready. A hard link publishes the locked inode without replacing an
  // existing destination. The staging name is private to this writer.
  const auto staged =
      (std::filesystem::path{path}.parent_path() /
       (".pike-session-" + detail::GenerateSessionId() + ".tmp"))
          .string();
  PIKE_TRY(detail::WriteExclusiveFile(staged, bytes, "session file"));
  auto status = LockFile(staged);
  if (status && ::link(staged.c_str(), path.c_str()) != 0) {
    const int err = errno;
    status = Fail(
        err == EEXIST ? ErrorCode::kAlreadyExists : ErrorCode::kIoError,
        "Cannot publish session file '" + path + "': " + std::strerror(err));
  }
  if (!status) file.Release();
  (void)::unlink(staged.c_str());
  return status;
}

Result<SessionWriter> SessionWriter::Reserve(std::string_view dir,
                                             std::string_view id) {
  if (!IsValidSessionId(id)) {
    return Fail(ErrorCode::kInvalidArgument, "Invalid session ID");
  }
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) {
    return Fail(ErrorCode::kIoError, "Failed to create session directory '" +
                                         std::string{dir} +
                                         "': " + ec.message());
  }
  // Keep the inode after release. Unlinking a lock would let another writer
  // acquire a different inode for the same ID.
  const auto storage = std::filesystem::path{dir};
  auto scope = storage;
  const auto root = DefaultSessionsRootDir();
  if (root && detail::PathsEqual(storage.parent_path().string(), *root) &&
      storage.filename().string().starts_with("--") &&
      storage.filename().string().ends_with("--")) {
    scope = storage.parent_path();
  }
  const auto path = scope / ("." + std::string{id} + ".lock");
  SessionWriter writer;
  PIKE_ASSIGN_OR_RETURN(
      writer.reservation,
      AdvisoryFileLock::Acquire(path.string(), {.exclusive = true,
                                                .no_follow = true,
                                                .enforce_mode_0600 = true,
                                                .label = "session ID"}));
  return writer;
}

Status SessionWriter::LockFile(std::string_view path) {
  PIKE_ASSIGN_OR_RETURN(
      file,
      AdvisoryFileLock::Acquire(std::string{path}, {.exclusive = true,
                                                    .create_if_missing = false,
                                                    .label = "session file"}));
  return Ok();
}

Result<SessionWriter> SessionWriter::Open(std::string_view path,
                                          std::string_view id) {
  PIKE_ASSIGN_OR_RETURN(
      auto writer,
      Reserve(std::filesystem::path{path}.parent_path().string(), id));
  PIKE_TRY(writer.LockFile(path));
  PIKE_ASSIGN_OR_RETURN(auto header, detail::ReadSessionHeaderOnly(path));
  if (header.id != id) {
    return Fail(
        ErrorCode::kIoError,
        "Session identity changed while opening '" + std::string{path} + "'");
  }
  return writer;
}

Status SessionWriter::TrimIncompleteTail(const SessionSnapshot& snap) const {
  if (!snap.incomplete_tail_offset) return Ok();
  if (!reservation.Held() || !file.Held()) {
    return Fail(ErrorCode::kBusy,
                "Cannot trim without exclusive session ownership");
  }
  const std::string& path = snap.summary.path;
  UniqueFd fd{::open(path.c_str(), O_WRONLY | O_CLOEXEC)};
  if (!fd ||
      ::ftruncate(fd.Get(), static_cast<off_t>(*snap.incomplete_tail_offset)) !=
          0 ||
      fd.Close() != 0) {
    return Fail(ErrorCode::kIoError, "Cannot trim " + snap.tail_diagnostic);
  }
  return Ok();
}

}  // namespace pike::session
