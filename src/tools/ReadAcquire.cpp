#include "ReadAcquire.hpp"

#include <fcntl.h>
#include <limits.h>
#include <linux/openat2.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <optional>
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

std::string ResolveCanonicalPathFromFd(int fd,
                                       const std::string& fallback_path) {
  const std::string proc_path = "/proc/self/fd/" + std::to_string(fd);
  std::array<char, PATH_MAX> buf{};
  const ssize_t n = ::readlink(proc_path.c_str(), buf.data(), buf.size() - 1U);
  if (n > 0 && buf[0] == '/') {
    return std::string{buf.data(), static_cast<std::size_t>(n)};
  }
  return ResolveCanonicalPath(fallback_path);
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
  const std::string canonical =
      ResolveCanonicalPathFromFd(fd.Get(), path_for_canonical);
  return OsByteSource{
      std::move(fd),
      IdentityFromStat(st),
      canonical,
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

std::string JoinFallbackPath(const std::string& base,
                             const std::string& rel_path) {
  if (rel_path == ".") {
    return base;
  }
  if (base == "/") {
    return "/" + rel_path;
  }
  return base + "/" + rel_path;
}

std::optional<std::string> StripRootPrefix(std::string_view abs_path,
                                           std::string_view root_prefix) {
  while (root_prefix.size() > 1U && root_prefix.ends_with('/')) {
    root_prefix.remove_suffix(1U);
  }
  if (root_prefix.empty() || !root_prefix.starts_with('/')) {
    return std::nullopt;
  }
  if (root_prefix == "/") {
    std::string_view tail = abs_path;
    while (tail.starts_with('/')) {
      tail.remove_prefix(1U);
    }
    return tail.empty() ? std::string{"."} : std::string{tail};
  }
  if (abs_path == root_prefix) {
    return std::string{"."};
  }
  if (!abs_path.starts_with(root_prefix) ||
      abs_path[root_prefix.size()] != '/') {
    return std::nullopt;
  }
  std::string_view tail = abs_path.substr(root_prefix.size() + 1U);
  while (tail.starts_with('/')) {
    tail.remove_prefix(1U);
  }
  return tail.empty() ? std::string{"."} : std::string{tail};
}

std::expected<pike::UniqueFd, ReadError> OpenRootDirectory(
    std::string_view root_dir) {
  if (root_dir.empty() || root_dir.find('\0') != std::string_view::npos) {
    return std::unexpected(
        InvalidArgument{.detail = "confined root_dir must be a valid path"});
  }
  const std::string root_str{root_dir};
  for (;;) {
    const int raw_fd =
        ::open(root_str.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (raw_fd >= 0) {
      return pike::UniqueFd{raw_fd};
    }
    if (errno == EINTR) {
      continue;
    }
    const int saved = errno;
    if (saved == ENOENT) {
      return std::unexpected(NotFound{});
    }
    if (saved == ENOTDIR) {
      return std::unexpected(
          InvalidArgument{.detail = "confined root_dir is not a directory"});
    }
    if (saved == EACCES || saved == EPERM) {
      return std::unexpected(PermissionDenied{});
    }
    return std::unexpected(IoError{.err_no = saved});
  }
}

std::expected<pike::UniqueFd, int> OpenAt2Beneath(int root_fd,
                                                  const std::string& rel_path,
                                                  std::uint64_t flags) {
  struct open_how how{};
  how.flags = flags;
  how.mode = 0U;
  how.resolve = RESOLVE_BENEATH;

  for (;;) {
    const long raw_fd =
        ::syscall(SYS_openat2, root_fd, rel_path.c_str(), &how, sizeof(how));
    if (raw_fd >= 0) {
      return pike::UniqueFd{static_cast<int>(raw_fd)};
    }
    if (errno == EINTR) {
      continue;
    }
    return std::unexpected(errno);
  }
}

ReadError MapConfinedOpenErrno(int root_fd, const std::string& rel_path,
                               int saved_errno) {
  if (saved_errno == EXDEV) {
    return PathPolicyViolation{.detail = "path escapes confined root"};
  }
  if (saved_errno == ENOENT || saved_errno == ENOTDIR) {
    return NotFound{};
  }
  if (saved_errno == EACCES || saved_errno == EPERM) {
    return PermissionDenied{};
  }
  if (saved_errno == EISDIR) {
    return UnsupportedFileKind{.kind = FileKind::kDirectory};
  }
  if (saved_errno == ENXIO || saved_errno == EOPNOTSUPP) {
    // Classify special files such as Unix domain sockets without leaving the
    // RESOLVE_BENEATH confinement boundary or blocking.
    auto path_fd = OpenAt2Beneath(
        root_fd, rel_path, static_cast<std::uint64_t>(O_PATH | O_CLOEXEC));
    if (!path_fd.has_value()) {
      if (path_fd.error() == EXDEV) {
        return PathPolicyViolation{.detail = "path escapes confined root"};
      }
      return IoError{.err_no = saved_errno};
    }
    struct stat st{};
    if (::fstat(path_fd->Get(), &st) == 0) {
      const FileKind kind = ClassifyMode(st.st_mode);
      if (kind != FileKind::kRegular) {
        return UnsupportedFileKind{.kind = kind};
      }
    }
  }
  return IoError{.err_no = saved_errno};
}

std::expected<OsByteSource, ReadError> OpenConfinedToRoot(
    std::string_view resolved_path, std::string_view root_dir) {
  auto root_fd = OpenRootDirectory(root_dir);
  if (!root_fd.has_value()) {
    return std::unexpected(std::move(root_fd.error()));
  }
  const std::string root_str{root_dir};
  const std::string canonical_root =
      ResolveCanonicalPathFromFd(root_fd->Get(), root_str);

  std::string rel_path;
  if (resolved_path.starts_with('/')) {
    std::optional<std::string> stripped =
        StripRootPrefix(resolved_path, canonical_root);
    if (!stripped.has_value() && root_dir.starts_with('/')) {
      stripped = StripRootPrefix(resolved_path, root_dir);
    }
    if (!stripped.has_value()) {
      return std::unexpected(
          PathPolicyViolation{.detail = "path escapes confined root"});
    }
    rel_path = std::move(*stripped);
  } else {
    rel_path = std::string{resolved_path};
  }

  constexpr std::uint64_t kOpenFlags =
      static_cast<std::uint64_t>(O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
  auto opened = OpenAt2Beneath(root_fd->Get(), rel_path, kOpenFlags);
  if (!opened.has_value()) {
    return std::unexpected(
        MapConfinedOpenErrno(root_fd->Get(), rel_path, opened.error()));
  }

  return FinalizeOpenedFd(std::move(*opened),
                          JoinFallbackPath(canonical_root, rel_path));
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
  if (resolved_path.find('\0') != std::string_view::npos) {
    return std::unexpected(
        InvalidArgument{.detail = "path must not contain NUL bytes"});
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
