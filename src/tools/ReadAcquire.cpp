#include "ReadAcquire.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace pike::tools::read_kernel {

namespace {

constexpr std::int64_t kNanosPerSecond = 1'000'000'000LL;

struct DirCloser {
  void operator()(DIR* dir) const noexcept {
    if (dir != nullptr) {
      (void)::closedir(dir);
    }
  }
};
using UniqueDir = std::unique_ptr<DIR, DirCloser>;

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
  // On Linux, open(..., O_RDONLY | O_NONBLOCK) on a Unix domain socket fails
  // with ENXIO. Classify the special file kind cleanly without blocking.
  if (saved_errno == ENXIO || saved_errno == EOPNOTSUPP) {
    struct stat st{};
    if (::stat(path.c_str(), &st) == 0) {
      const FileKind kind = ClassifyMode(st.st_mode);
      if (kind != FileKind::kRegular && kind != FileKind::kDirectory) {
        return UnsupportedFileKind{.kind = kind};
      }
    }
  }
  return IoError{.err_no = saved_errno};
}

std::expected<AcquiredTarget, ReadError> FinalizeOpenedFd(
    pike::UniqueFd fd, const std::string& path_for_canonical) {
  struct stat st{};
  if (::fstat(fd.Get(), &st) != 0) {
    return std::unexpected(IoError{.err_no = errno});
  }
  const FileKind kind = ClassifyMode(st.st_mode);
  if (kind == FileKind::kRegular) {
    const std::string canonical =
        ResolveCanonicalPathFromFd(fd.Get(), path_for_canonical);
    return AcquiredTarget{OsByteSource{
        std::move(fd),
        IdentityFromStat(st),
        canonical,
    }};
  }
  if (kind == FileKind::kDirectory) {
    const std::string canonical =
        ResolveCanonicalPathFromFd(fd.Get(), path_for_canonical);
    return AcquiredTarget{OsDirectorySource{
        std::move(fd),
        IdentityFromStat(st),
        canonical,
    }};
  }
  return std::unexpected(UnsupportedFileKind{.kind = kind});
}

std::expected<AcquiredTarget, ReadError> OpenLocalPath(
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

bool DirEntryLess(const DirectoryEntry& lhs,
                  const DirectoryEntry& rhs) noexcept {
  const bool lhs_dir = (lhs.kind == FileKind::kDirectory);
  const bool rhs_dir = (rhs.kind == FileKind::kDirectory);
  if (lhs_dir != rhs_dir) {
    return lhs_dir;  // Directories sort before files.
  }
  const std::size_t n = std::min(lhs.name.size(), rhs.name.size());
  for (std::size_t i = 0U; i < n; ++i) {
    const unsigned char lc = static_cast<unsigned char>(
        std::tolower(static_cast<unsigned char>(lhs.name[i])));
    const unsigned char rc = static_cast<unsigned char>(
        std::tolower(static_cast<unsigned char>(rhs.name[i])));
    if (lc != rc) {
      return lc < rc;
    }
  }
  if (lhs.name.size() != rhs.name.size()) {
    return lhs.name.size() < rhs.name.size();
  }
  return lhs.name < rhs.name;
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

OsDirectorySource::OsDirectorySource(pike::UniqueFd fd,
                                     FileIdentity initial_identity,
                                     std::string canonical_path) noexcept
    : fd_(std::move(fd)),
      initial_identity_(initial_identity),
      canonical_path_(std::move(canonical_path)) {}

std::expected<std::vector<DirectoryEntry>, ReadError>
OsDirectorySource::ListEntries(const StopCheck& stop, std::size_t max_entries,
                               bool sort_entries) const {
  if (!fd_) {
    return std::unexpected(IoError{.err_no = EBADF});
  }
  if (IsStopped(stop)) {
    return std::unexpected(Cancelled{});
  }

  // Duplicate the directory descriptor so fdopendir owns its own fd while
  // OsDirectorySource remains reusable and const-safe.
  const int raw_dup = ::fcntl(fd_.Get(), F_DUPFD_CLOEXEC, 0);
  if (raw_dup < 0) {
    return std::unexpected(IoError{.err_no = errno});
  }
  pike::UniqueFd dup_fd{raw_dup};
  if (::lseek(dup_fd.Get(), 0, SEEK_SET) < 0 && errno != ESPIPE) {
    return std::unexpected(IoError{.err_no = errno});
  }
  UniqueDir dir{::fdopendir(dup_fd.Get())};
  if (!dir) {
    return std::unexpected(IoError{.err_no = errno});
  }
  (void)dup_fd.Release();

  auto classify_symlink = [&](const char* entry_name) -> FileKind {
    struct stat st{};
    return ::fstatat(fd_.Get(), entry_name, &st, 0) == 0
               ? ClassifyMode(st.st_mode)
               : FileKind::kUnknown;
  };

  std::vector<DirectoryEntry> entries;
  std::size_t seen = 0U;
  for (;;) {
    if ((seen & 255U) == 0U && IsStopped(stop)) {
      return std::unexpected(Cancelled{});
    }
    if (max_entries > 0U && entries.size() >= max_entries) {
      break;
    }
    errno = 0;
    const struct dirent* ent = ::readdir(dir.get());
    if (ent == nullptr) {
      if (errno != 0) {
        return std::unexpected(IoError{.err_no = errno});
      }
      break;
    }
    ++seen;
    const std::string_view name{ent->d_name};
    if (name == "." || name == "..") {
      continue;
    }

    FileKind kind = FileKind::kUnknown;
    switch (ent->d_type) {
      case DT_REG:
        kind = FileKind::kRegular;
        break;
      case DT_DIR:
        kind = FileKind::kDirectory;
        break;
      case DT_FIFO:
        kind = FileKind::kFifo;
        break;
      case DT_SOCK:
        kind = FileKind::kSocket;
        break;
      case DT_CHR:
        kind = FileKind::kCharDevice;
        break;
      case DT_BLK:
        kind = FileKind::kBlockDevice;
        break;
      case DT_LNK:
        kind = classify_symlink(ent->d_name);
        break;
      default: {
        // Never follow symlinks directly with fstatat; classify links under the
        // active PathPolicy instead.
        struct stat st{};
        if (::fstatat(fd_.Get(), ent->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
          if (S_ISLNK(st.st_mode)) {
            kind = classify_symlink(ent->d_name);
          } else {
            kind = ClassifyMode(st.st_mode);
          }
        }
        break;
      }
    }
    entries.push_back(DirectoryEntry{.name = std::string{name}, .kind = kind});
  }

  if (sort_entries) {
    std::sort(entries.begin(), entries.end(), DirEntryLess);
  }
  return entries;
}

std::expected<AcquiredTarget, ReadError> AcquireTarget(
    std::string_view resolved_path) {
  if (resolved_path.empty()) {
    return std::unexpected(
        InvalidArgument{.detail = "path must be a non-empty string"});
  }
  if (resolved_path.find('\0') != std::string_view::npos) {
    return std::unexpected(
        InvalidArgument{.detail = "path must not contain NUL bytes"});
  }
  return OpenLocalPath(resolved_path);
}

}  // namespace pike::tools::read_kernel
