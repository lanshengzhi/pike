#include "SessionInternal.hpp"

#include "pike/support/UniqueFd.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

namespace pike::session {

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
  const auto path =
      std::filesystem::path{dir} / ("." + std::string{id} + ".lock");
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
    return Fail(ErrorCode::kIoError, "Cannot trim " + snap.recovery_notice);
  }
  return Ok();
}

}  // namespace pike::session
