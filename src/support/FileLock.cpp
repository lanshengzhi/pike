#include "pike/support/FileLock.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

namespace pike {

AdvisoryFileLock& AdvisoryFileLock::operator=(
    AdvisoryFileLock&& other) noexcept {
  if (this != &other) {
    Release();
    fd_ = std::move(other.fd_);
  }
  return *this;
}

Result<AdvisoryFileLock> AdvisoryFileLock::Acquire(const std::string& lock_path,
                                                   Options options) {
  int flags = O_RDWR | O_CLOEXEC;
  if (options.create_if_missing) flags |= O_CREAT;
  if (options.no_follow) {
    flags |= O_NOFOLLOW;
  }

  UniqueFd fd{::open(lock_path.c_str(), flags, 0600)};
  if (!fd) {
    const int err = errno;
    auto code = ErrorCode::kIoError;
    if (err == ENOENT && !options.create_if_missing)
      code = ErrorCode::kNotFound;
    if (options.no_follow && err == ELOOP) code = ErrorCode::kPermissionDenied;
    return Fail(code, "cannot open " + std::string{options.label} + " '" +
                          lock_path + "': " + std::strerror(err));
  }

  if (options.enforce_mode_0600 && ::fchmod(fd.Get(), 0600) != 0) {
    const int err = errno;
    const auto code = (err == EPERM || err == EACCES)
                          ? ErrorCode::kPermissionDenied
                          : ErrorCode::kIoError;
    return Fail(code, "cannot enforce 0600 permissions on " +
                          std::string{options.label} + " '" + lock_path +
                          "': " + std::strerror(err))
        .WithSysOrHttpCode(err);
  }

  const int op = (options.exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB;
  if (::flock(fd.Get(), op) != 0) {
    const int err = errno;
    if (err == EWOULDBLOCK || err == EAGAIN) {
      return Fail(ErrorCode::kBusy,
                  std::string{options.label} + " '" + lock_path + "' is busy");
    }
    return Fail(ErrorCode::kIoError,
                "cannot acquire " + std::string{options.label} + " '" +
                    lock_path + "': " + std::strerror(err));
  }

  return AdvisoryFileLock{std::move(fd)};
}

void AdvisoryFileLock::Release() noexcept {
  if (fd_.Valid()) {
    (void)::flock(fd_.Get(), LOCK_UN);
    (void)fd_.Close();
  }
}

}  // namespace pike
