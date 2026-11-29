#include "ReadAcquire.hpp"

#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>

namespace pike::tools::read_kernel {

namespace {

constexpr std::int64_t kNanosPerSecond = 1'000'000'000LL;

FileKind ClassifyMode(mode_t mode) noexcept {
  if (S_ISREG(mode)) {
    return FileKind::kRegular;
  }
  if (S_ISDIR(mode)) {
    return FileKind::kDirectory;
  }
  if (S_ISFIFO(mode)) {
    return FileKind::kFifo;
  }
  if (S_ISSOCK(mode)) {
    return FileKind::kSocket;
  }
  if (S_ISCHR(mode)) {
    return FileKind::kCharDevice;
  }
  if (S_ISBLK(mode)) {
    return FileKind::kBlockDevice;
  }
  return FileKind::kUnknown;
}

FileIdentity IdentityFromStat(const struct stat& st) noexcept {
  const std::uint64_t size =
      st.st_size > 0 ? static_cast<std::uint64_t>(st.st_size) : 0U;
  const std::int64_t mtime_ns =
      static_cast<std::int64_t>(st.st_mtim.tv_sec) * kNanosPerSecond +
      static_cast<std::int64_t>(st.st_mtim.tv_nsec);
  return FileIdentity{
      .dev = static_cast<std::uint64_t>(st.st_dev),
      .ino = static_cast<std::uint64_t>(st.st_ino),
      .size = size,
      .mtime_ns = mtime_ns,
  };
}

std::string ResolveCanonicalPath(const std::string& path) {
  std::array<char, PATH_MAX> resolved{};
  if (::realpath(path.c_str(), resolved.data()) != nullptr) {
    return std::string{resolved.data()};
  }
  return path;
}

ReadError MapOpenErrno(const std::string& path, int saved_errno) {
  if (saved_errno == ENOENT || saved_errno == ENOTDIR) {
    return NotFound{};
  }
  if (saved_errno == EACCES || saved_errno == EPERM) {
    return PermissionDenied{};
  }
  if (saved_errno == EISDIR) {
    return UnsupportedFileKind{.kind = FileKind::kDirectory};
  }
  // On Linux, open(..., O_RDONLY | O_NONBLOCK) on a Unix domain socket fails
  // with ENXIO. Classify the special file kind cleanly without blocking.
  if (saved_errno == ENXIO || saved_errno == EOPNOTSUPP) {
    struct stat st{};
    if (::stat(path.c_str(), &st) == 0) {
      const FileKind kind = ClassifyMode(st.st_mode);
      if (kind != FileKind::kRegular) {
        return UnsupportedFileKind{.kind = kind};
      }
    }
  }
  return IoError{.err_no = saved_errno};
}

std::expected<OsByteSource, ReadError> FinalizeOpenedFd(
    pike::UniqueFd fd, const std::string& path_for_canonical) {
  struct stat st{};
  if (::fstat(fd.Get(), &st) != 0) {
    return std::unexpected(IoError{.err_no = errno});
  }
  const FileKind kind = ClassifyMode(st.st_mode);
  if (kind != FileKind::kRegular) {
    return std::unexpected(UnsupportedFileKind{.kind = kind});
  }
  return OsByteSource{
      std::move(fd),
      IdentityFromStat(st),
      ResolveCanonicalPath(path_for_canonical),
  };
}

std::expected<OsByteSource, ReadError> OpenUnrestricted(
    std::string_view resolved_path) {
  const std::string path_str{resolved_path};
  int raw_fd = -1;
  for (;;) {
    raw_fd =
        ::open(path_str.c_str(), O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (raw_fd >= 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    return std::unexpected(MapOpenErrno(path_str, errno));
  }
  return FinalizeOpenedFd(pike::UniqueFd{raw_fd}, path_str);
}

std::expected<OsByteSource, ReadError> OpenConfinedToRoot(
    std::string_view /*resolved_path*/, std::string_view /*root_dir*/) {
  return std::unexpected(PathPolicyViolation{
      .detail = "PathPolicy::ConfinedToRoot requires sandboxed openat2 support",
  });
}

}  // namespace

OsByteSource::OsByteSource(pike::UniqueFd fd, FileIdentity initial_identity,
                           std::string canonical_path) noexcept
    : fd_(std::move(fd)),
      initial_identity_(initial_identity),
      canonical_path_(std::move(canonical_path)) {}

std::expected<FileIdentity, ReadError> OsByteSource::Stat() const {
  if (!fd_) {
    return std::unexpected(IoError{.err_no = EBADF});
  }
  struct stat st{};
  if (::fstat(fd_.Get(), &st) != 0) {
    return std::unexpected(IoError{.err_no = errno});
  }
  return IdentityFromStat(st);
}

std::expected<std::size_t, ReadError> OsByteSource::ReadAt(
    std::uint64_t offset, std::span<std::byte> buf) const {
  if (!fd_) {
    return std::unexpected(IoError{.err_no = EBADF});
  }
  if (buf.empty()) {
    return std::size_t{0};
  }
  if (offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
    return std::unexpected(IoError{.err_no = EINVAL});
  }
  for (;;) {
    const ssize_t n =
        ::pread(fd_.Get(), buf.data(), buf.size(), static_cast<off_t>(offset));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return std::unexpected(IoError{.err_no = errno});
    }
    return static_cast<std::size_t>(n);
  }
}

std::expected<OsByteSource, ReadError> AcquireFile(
    std::string_view resolved_path, const PathPolicy& policy) {
  if (resolved_path.empty()) {
    return std::unexpected(
        InvalidArgument{.detail = "path must be a non-empty string"});
  }
  switch (policy.kind) {
    case PathPolicyKind::kUnrestricted:
      return OpenUnrestricted(resolved_path);
    case PathPolicyKind::kConfinedToRoot:
      return OpenConfinedToRoot(resolved_path, policy.root_dir);
  }
  return std::unexpected(InvalidArgument{.detail = "unknown path policy kind"});
}

}  // namespace pike::tools::read_kernel
