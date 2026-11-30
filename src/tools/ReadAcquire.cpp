#include "ReadAcquire.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/openat2.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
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
    pike::UniqueFd fd, const std::string& path_for_canonical,
    const PathPolicy& policy) {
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
        policy,
    }};
  }
  return std::unexpected(UnsupportedFileKind{.kind = kind});
}

std::expected<AcquiredTarget, ReadError> OpenUnrestricted(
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
  return FinalizeOpenedFd(pike::UniqueFd{raw_fd}, path_str,
                          PathPolicy::Unrestricted());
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
      if (kind != FileKind::kRegular && kind != FileKind::kDirectory) {
        return UnsupportedFileKind{.kind = kind};
      }
    }
  }
  return IoError{.err_no = saved_errno};
}

std::string JoinRelativePaths(std::string_view head, std::string_view tail) {
  if (head.empty() || head == ".") {
    return tail.empty() ? std::string{"."} : std::string{tail};
  }
  if (tail.empty() || tail == ".") {
    return std::string{head};
  }
  return std::string{head} + "/" + std::string{tail};
}

std::optional<std::string> RewriteFirstInRootSymlink(
    int root_fd, const std::string& canonical_root, std::string_view root_dir,
    std::string_view rel_path, int& out_errno) {
  std::string prefix;
  std::string parent;
  std::size_t pos = 0U;
  while (pos < rel_path.size()) {
    while (pos < rel_path.size() && rel_path[pos] == '/') {
      ++pos;
    }
    if (pos >= rel_path.size()) {
      break;
    }
    const std::size_t slash = rel_path.find('/', pos);
    const std::string_view seg = (slash == std::string_view::npos)
                                     ? rel_path.substr(pos)
                                     : rel_path.substr(pos, slash - pos);
    pos = (slash == std::string_view::npos) ? rel_path.size() : (slash + 1U);
    if (seg == ".") {
      continue;
    }
    parent = prefix;
    prefix =
        prefix.empty() ? std::string{seg} : (prefix + "/" + std::string{seg});

    constexpr std::uint64_t kNoFollowFlags =
        static_cast<std::uint64_t>(O_PATH | O_NOFOLLOW | O_CLOEXEC);
    auto comp_fd = OpenAt2Beneath(root_fd, prefix, kNoFollowFlags);
    if (!comp_fd.has_value()) {
      out_errno = comp_fd.error();
      return std::nullopt;
    }
    struct stat st{};
    if (::fstat(comp_fd->Get(), &st) != 0) {
      out_errno = errno;
      return std::nullopt;
    }
    if (!S_ISLNK(st.st_mode)) {
      continue;
    }

    std::array<char, PATH_MAX> target_buf{};
    const ssize_t n =
        ::readlinkat(comp_fd->Get(), "", target_buf.data(), target_buf.size());
    if (n < 0) {
      out_errno = errno;
      return std::nullopt;
    }
    if (static_cast<std::size_t>(n) >= target_buf.size()) {
      out_errno = ENAMETOOLONG;
      return std::nullopt;
    }
    const std::string_view target{target_buf.data(),
                                  static_cast<std::size_t>(n)};
    const std::string_view remaining =
        (pos < rel_path.size()) ? rel_path.substr(pos) : std::string_view{};

    if (target.starts_with('/')) {
      std::optional<std::string> stripped =
          StripRootPrefix(target, canonical_root);
      if (!stripped.has_value() && root_dir.starts_with('/')) {
        stripped = StripRootPrefix(target, root_dir);
      }
      if (!stripped.has_value()) {
        out_errno = EXDEV;
        return std::nullopt;
      }
      return JoinRelativePaths(*stripped, remaining);
    }

    const std::string resolved_rel = JoinRelativePaths(parent, target);
    return JoinRelativePaths(resolved_rel, remaining);
  }
  out_errno = EXDEV;
  return std::nullopt;
}

std::expected<AcquiredTarget, ReadError> OpenConfinedBeneathSingleRoot(
    const pike::UniqueFd& root_fd, std::string_view root_dir,
    const std::string& canonical_root, std::string rel_path,
    const PathPolicy& policy) {
  constexpr std::uint64_t kOpenFlags =
      static_cast<std::uint64_t>(O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
  constexpr int kMaxSymlinkHops = 40;
  for (int hop = 0; hop <= kMaxSymlinkHops; ++hop) {
    auto opened = OpenAt2Beneath(root_fd.Get(), rel_path, kOpenFlags);
    if (opened.has_value()) {
      return FinalizeOpenedFd(std::move(*opened),
                              JoinFallbackPath(canonical_root, rel_path),
                              policy);
    }
    if (opened.error() != EXDEV) {
      return std::unexpected(
          MapConfinedOpenErrno(root_fd.Get(), rel_path, opened.error()));
    }
    if (hop == kMaxSymlinkHops) {
      return std::unexpected(IoError{.err_no = ELOOP});
    }
    // Linux RESOLVE_BENEATH rejects even in-root absolute symlinks with EXDEV.
    // Walk components strictly within root_fd via O_PATH|O_NOFOLLOW to rewrite
    // absolute symlinks whose target remains inside the root without probing
    // outside root_fd.
    int rewrite_errno = EXDEV;
    auto rewritten = RewriteFirstInRootSymlink(
        root_fd.Get(), canonical_root, root_dir, rel_path, rewrite_errno);
    if (!rewritten.has_value()) {
      return std::unexpected(
          MapConfinedOpenErrno(root_fd.Get(), rel_path, rewrite_errno));
    }
    rel_path = std::move(*rewritten);
  }
  return std::unexpected(IoError{.err_no = ELOOP});
}

// Classifies a symlink strictly inside `root_fd` via openat2(RESOLVE_BENEATH).
// Any target escaping the confined root returns `FileKind::kUnknown` without
// probing outside `root_fd` or revealing external target type.
std::expected<AcquiredTarget, ReadError> OpenConfinedToRoot(
    std::string_view resolved_path, const PathPolicy& policy) {
  const std::string_view root_dir = policy.root_dir;
  auto root_fd = OpenRootDirectory(root_dir);
  if (!root_fd.has_value()) {
    return std::unexpected(std::move(root_fd.error()));
  }
  const std::string root_str{root_dir};
  const std::string canonical_root =
      ResolveCanonicalPathFromFd(root_fd->Get(), root_str);

  if (!resolved_path.starts_with('/')) {
    return OpenConfinedBeneathSingleRoot(*root_fd, root_dir, canonical_root,
                                         std::string{resolved_path}, policy);
  }

  std::optional<std::string> stripped =
      StripRootPrefix(resolved_path, canonical_root);
  if (!stripped.has_value() && root_dir.starts_with('/')) {
    stripped = StripRootPrefix(resolved_path, root_dir);
  }
  if (stripped.has_value()) {
    return OpenConfinedBeneathSingleRoot(*root_fd, root_dir, canonical_root,
                                         std::move(*stripped), policy);
  }

  for (const std::string& extra_root : policy.extra_read_roots) {
    if (extra_root.empty() || !extra_root.starts_with('/')) {
      continue;
    }
    auto extra_fd = OpenRootDirectory(extra_root);
    if (!extra_fd.has_value()) {
      continue;
    }
    const std::string extra_canonical =
        ResolveCanonicalPathFromFd(extra_fd->Get(), extra_root);
    std::optional<std::string> extra_stripped =
        StripRootPrefix(resolved_path, extra_canonical);
    if (!extra_stripped.has_value()) {
      extra_stripped = StripRootPrefix(resolved_path, extra_root);
    }
    if (extra_stripped.has_value()) {
      return OpenConfinedBeneathSingleRoot(*extra_fd, extra_root,
                                           extra_canonical,
                                           std::move(*extra_stripped), policy);
    }
  }

  return std::unexpected(
      PathPolicyViolation{.detail = "path escapes confined root"});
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
                                     std::string canonical_path,
                                     PathPolicy policy) noexcept
    : fd_(std::move(fd)),
      initial_identity_(initial_identity),
      canonical_path_(std::move(canonical_path)),
      policy_(std::move(policy)) {}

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

  // Under ConfinedToRoot, never follow symlinks during directory listing so no
  // external target metadata can leak and no extra syscalls are issued.
  auto classify_symlink = [&](const char* entry_name) -> FileKind {
    if (policy_.kind == PathPolicyKind::kConfinedToRoot) {
      return FileKind::kUnknown;
    }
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
      return OpenConfinedToRoot(resolved_path, policy);
  }
  return std::unexpected(InvalidArgument{.detail = "unknown path policy kind"});
}

}  // namespace pike::tools::read_kernel
