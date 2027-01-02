#include "pike/support/FileUtils.hpp"

#include "pike/support/Random.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <linux/openat2.h>
#include <sys/syscall.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace pike {
namespace {

std::string FormatOctalMode(mode_t mode) {
  std::array<char, 16> buf{};
  std::snprintf(buf.data(), buf.size(), "%04o",
                static_cast<unsigned>(mode & 0777));
  return std::string{buf.data()};
}

Status CheckStatSecurity(const std::string& path, const struct stat& st,
                         std::string_view label) {
  if (S_ISLNK(st.st_mode)) {
    return Fail(ErrorCode::kPermissionDenied,
                "refusing to load " + std::string{label} + " '" + path +
                    "' because it is a symlink; replace it with a regular file "
                    "and run: chmod 600 " +
                    path);
  }
  if (!S_ISREG(st.st_mode)) {
    return Fail(ErrorCode::kPermissionDenied,
                "refusing to load " + std::string{label} + " '" + path +
                    "' because it is not a regular file");
  }
  if ((st.st_mode & 077) != 0) {
    return Fail(ErrorCode::kPermissionDenied,
                "refusing to load " + std::string{label} + " '" + path +
                    "' with unsafe permissions " + FormatOctalMode(st.st_mode) +
                    " (group/world access prohibited). Run: chmod 600 " + path);
  }
  return Ok();
}

Result<UniqueFd> OpenVerifiedPrivateDir(const std::string& path,
                                        std::string_view label) {
  PIKE_TRY(MakeDirectories(path, 0700, true, label));
  const int raw =
      ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (raw < 0) {
    const int saved = errno;
    return Fail(saved == ELOOP ? ErrorCode::kPermissionDenied
                               : ErrorCode::kIoError,
                "cannot open " + std::string{label} + " directory '" + path +
                    "' safely: " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }
  UniqueFd dir_fd{raw};

  struct stat st{};
  if (::fstat(dir_fd.Get(), &st) != 0) {
    const int saved = errno;
    return Fail(ErrorCode::kIoError, "cannot stat " + std::string{label} +
                                         " directory '" + path +
                                         "': " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }
  if (!S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) {
    return Fail(ErrorCode::kPermissionDenied,
                std::string{label} + " directory '" + path +
                    "' is not a private directory owned by the current user");
  }
  if ((st.st_mode & 07777) != 0700 && ::fchmod(dir_fd.Get(), 0700) != 0) {
    const int saved = errno;
    return Fail(ErrorCode::kIoError,
                "cannot set mode 0700 on " + std::string{label} +
                    " directory " + "'" + path + "': " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }
  return dir_fd;
}

// 64-bit random component; O_EXCL creation and fresh-draw retries own
// uniqueness (names never substitute for exclusive creation), while 64 bits
// keep the filename unguessable and compact enough for small preview budgets.
Result<std::string> RandomHexToken() {
  constexpr std::string_view kHex = "0123456789abcdef";
  std::array<std::uint8_t, 8> bytes{};
  if (const Status filled = pike::FillRandomBytes(bytes); !filled.has_value()) {
    return std::unexpected(filled.error());
  }
  std::string token(16U, '0');
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    token[i * 2U] = kHex[static_cast<std::size_t>((bytes[i] >> 4U) & 0x0FU)];
    token[i * 2U + 1U] = kHex[static_cast<std::size_t>(bytes[i] & 0x0FU)];
  }
  return token;
}

std::string SanitizeStemPrefix(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (const char ch : raw) {
    if (out.size() >= 64U) break;
    const auto uc = static_cast<unsigned char>(ch);
    out.push_back((std::isalnum(uc) != 0 || ch == '-' || ch == '_' || ch == '.')
                      ? ch
                      : '_');
  }
  return (out.empty() || out == "." || out == "..") ? std::string{} : out;
}

}  // namespace

void ExclusivePrivateFile::Unlink() noexcept {
  if (!path.empty()) {
    (void)::unlink(path.c_str());
    path.clear();
  }
  (void)fd.Close();
}

Result<ExclusivePrivateFile> CreateExclusivePrivateFile(
    const std::string& dir, std::string_view extension, std::string_view label,
    std::string_view stem_prefix) {
  if (dir.empty() || extension.find('/') != std::string_view::npos ||
      extension.find('\0') != std::string_view::npos) {
    return Fail(ErrorCode::kInvalidArgument,
                std::string{label} + " path or extension is invalid");
  }
  PIKE_ASSIGN_OR_RETURN(UniqueFd dir_fd, OpenVerifiedPrivateDir(dir, label));

  std::string base = dir;
  while (base.size() > 1U && base.back() == '/') base.pop_back();
  const std::string prefix = SanitizeStemPrefix(stem_prefix);

  constexpr int kMaxCreateAttempts = 32;
  for (int attempt = 0; attempt < kMaxCreateAttempts; ++attempt) {
    PIKE_ASSIGN_OR_RETURN(std::string token, RandomHexToken());
    std::string name = prefix.empty() ? std::string{} : prefix + "-";
    name.append(token);
    name.append(extension);
    const int raw =
        ::openat(dir_fd.Get(), name.c_str(),
                 O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (raw < 0) {
      if (errno == EEXIST) continue;
      const int saved = errno;
      return Fail(ErrorCode::kIoError, "cannot create " + std::string{label} +
                                           " in '" + dir +
                                           "': " + std::strerror(saved))
          .WithSysOrHttpCode(saved);
    }
    UniqueFd fd{raw};

    struct stat st{};
    if (::fstat(fd.Get(), &st) != 0) {
      const int saved = errno;
      (void)::unlinkat(dir_fd.Get(), name.c_str(), 0);
      return Fail(ErrorCode::kIoError, "cannot fstat " + std::string{label} +
                                           ": " + std::strerror(saved))
          .WithSysOrHttpCode(saved);
    }
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid != ::geteuid()) {
      (void)::unlinkat(dir_fd.Get(), name.c_str(), 0);
      return Fail(ErrorCode::kPermissionDenied,
                  "created " + std::string{label} +
                      " is not a single-link regular file owned by user");
    }
    if (::fchmod(fd.Get(), 0600) != 0) {
      const int saved = errno;
      (void)::unlinkat(dir_fd.Get(), name.c_str(), 0);
      return Fail(ErrorCode::kIoError, "cannot set mode 0600 on " +
                                           std::string{label} + ": " +
                                           std::strerror(saved))
          .WithSysOrHttpCode(saved);
    }

    ExclusivePrivateFile out{};
    out.path = base + "/" + name;
    out.fd = std::move(fd);
    return out;
  }

  return Fail(ErrorCode::kBusy, "could not create unique private " +
                                    std::string{label} + " in '" + dir +
                                    "' after 32 attempts");
}

Result<std::string> WriteExclusivePrivateFile(const std::string& dir,
                                              std::string_view extension,
                                              std::string_view bytes,
                                              std::string_view label,
                                              std::string_view stem_prefix) {
  auto created = CreateExclusivePrivateFile(dir, extension, label, stem_prefix);
  if (!created.has_value()) return std::unexpected(created.error());

  const pike::Status written = WriteAllFd(created->fd.Get(), bytes, label);
  const int close_rc = created->fd.Close();
  if (!written.has_value()) {
    created->Unlink();
    return std::unexpected(written.error());
  }
  if (close_rc != 0) {
    const int saved = errno;
    created->Unlink();
    return Fail(ErrorCode::kIoError, "cannot close " + std::string{label} +
                                         ": " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }
  return created->path;
}

std::string DirectoryOfPath(std::string_view path) {
  const std::size_t slash = path.find_last_of('/');
  if (slash == std::string_view::npos) {
    return ".";
  }
  if (slash == 0U) {
    return "/";
  }
  return std::string{path.substr(0U, slash)};
}

Status WriteAllFd(int fd, std::string_view bytes, std::string_view label) {
  std::size_t offset = 0U;
  while (offset < bytes.size()) {
    const ssize_t n = ::write(fd, bytes.data() + offset, bytes.size() - offset);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    const int saved = errno;
    return Fail(ErrorCode::kIoError, "cannot write " + std::string{label} +
                                         ": " +
                                         std::string{std::strerror(saved)})
        .WithSysOrHttpCode(saved);
  }
  return Ok();
}

Status MakeDirectories(const std::string& path, mode_t mode, bool enforce_mode,
                       std::string_view label) {
  if (path.empty() || path == ".") {
    return Ok();
  }
  std::string prefix;
  std::size_t start = 0U;
  if (path.front() == '/') {
    prefix = "/";
    start = 1U;
  }
  while (start <= path.size()) {
    const std::size_t slash = path.find('/', start);
    const std::string component = path.substr(
        start, slash == std::string::npos ? std::string::npos : slash - start);
    if (!component.empty()) {
      if (!prefix.empty() && prefix.back() != '/') {
        prefix.push_back('/');
      }
      prefix += component;
      if (::mkdir(prefix.c_str(), mode) == 0) {
        if (enforce_mode && ::chmod(prefix.c_str(), mode) != 0) {
          const int saved = errno;
          return Fail(ErrorCode::kIoError,
                      "cannot set mode " + FormatOctalMode(mode) + " on " +
                          std::string{label} + " '" + prefix +
                          "': " + std::strerror(saved))
              .WithSysOrHttpCode(saved);
        }
      } else if (errno != EEXIST) {
        const int saved = errno;
        return Fail(ErrorCode::kIoError, "cannot create " + std::string{label} +
                                             " '" + prefix +
                                             "': " + std::strerror(saved))
            .WithSysOrHttpCode(saved);
      }
      struct stat info{};
      if (::stat(prefix.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
        return Fail(ErrorCode::kIoError, std::string{label} + " component '" +
                                             prefix + "' is not a directory");
      }
    }
    if (slash == std::string::npos) {
      break;
    }
    start = slash + 1U;
  }
  return Ok();
}

Status WriteFileAtomically(const std::string& path, std::string_view bytes,
                           const AtomicWriteOptions& opts) {
  if (opts.create_parent_dirs) {
    PIKE_TRY(MakeDirectories(DirectoryOfPath(path), opts.parent_dir_mode,
                             opts.enforce_parent_dir_mode,
                             std::string{opts.label} + " directory"));
  }

  static std::atomic<std::uint64_t> next_tmp_seq{0};
  std::string temp_path;
  int raw_fd = -1;
  int last_err = 0;
  for (int attempt = 0; attempt < 32; ++attempt) {
    temp_path = path + ".tmp." + std::to_string(::getpid()) + "." +
                std::to_string(
                    next_tmp_seq.fetch_add(1, std::memory_order_relaxed) + 1);
    raw_fd =
        ::open(temp_path.c_str(),
               O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, opts.mode);
    if (raw_fd >= 0) {
      break;
    }
    last_err = errno;
    if (last_err != EEXIST) {
      break;
    }
  }
  if (raw_fd < 0) {
    return Fail(ErrorCode::kIoError, "cannot create temp file for " +
                                         std::string{opts.label} + " '" + path +
                                         "': " + std::strerror(last_err))
        .WithSysOrHttpCode(last_err);
  }

  UniqueFd fd{raw_fd};
  if (opts.enforce_mode && ::fchmod(fd.Get(), opts.mode) != 0) {
    const int saved = errno;
    (void)fd.Close();
    (void)::unlink(temp_path.c_str());
    return Fail(ErrorCode::kIoError,
                "cannot set mode " + FormatOctalMode(opts.mode) + " on " +
                    std::string{opts.label} + ": " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }

  if (const Status written = WriteAllFd(fd.Get(), bytes, opts.label);
      !written.has_value()) {
    (void)fd.Close();
    (void)::unlink(temp_path.c_str());
    return written;
  }

  if (opts.fsync && ::fsync(fd.Get()) != 0) {
    const int saved = errno;
    (void)fd.Close();
    (void)::unlink(temp_path.c_str());
    return Fail(ErrorCode::kIoError, "cannot flush " + std::string{opts.label} +
                                         ": " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }

  if (fd.Close() != 0) {
    const int saved = errno;
    (void)::unlink(temp_path.c_str());
    return Fail(ErrorCode::kIoError, "cannot close " + std::string{opts.label} +
                                         " temp file: " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }

  if (::rename(temp_path.c_str(), path.c_str()) != 0) {
    const int saved = errno;
    (void)::unlink(temp_path.c_str());
    return Fail(ErrorCode::kIoError, "cannot publish " +
                                         std::string{opts.label} + " '" + path +
                                         "': " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }

  return Ok();
}

Status VerifySecureRegularFile(const std::string& path,
                               std::string_view label) {
  struct stat lst{};
  if (::lstat(path.c_str(), &lst) != 0) {
    const int saved = errno;
    if (saved == ENOENT) {
      return Fail(ErrorCode::kNotFound, std::strerror(saved))
          .WithSysOrHttpCode(saved);
    }
    return Fail(ErrorCode::kIoError, "cannot stat " + std::string{label} +
                                         " '" + path +
                                         "': " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }
  return CheckStatSecurity(path, lst, label);
}

namespace {
namespace fs = std::filesystem;

Result<std::string> ReadError(const std::string& path, int error) {
  const auto code =
      error == ENOENT ? ErrorCode::kNotFound
      : (error == ELOOP || error == EXDEV || error == EACCES || error == EPERM)
          ? ErrorCode::kPermissionDenied
          : ErrorCode::kIoError;
  return Fail(code, "cannot read '" + path +
                        "': " + std::generic_category().message(error));
}

}  // namespace

Result<std::string> ReadFileWithin(const std::string& root,
                                   const std::string& path, std::size_t limit,
                                   bool allow_alias,
                                   const DirectoryIdentity* expected) {
  // Root itself may be reached through ordinary directory symlinks (such as a
  // symlinked config or workspace directory); its opened inode is pinned by
  // `dir` and verified below. Symlinks beneath root are never followed.
  const open_how root_how{.flags = O_PATH | O_DIRECTORY | O_CLOEXEC,
                          .mode = 0,
                          .resolve = RESOLVE_NO_MAGICLINKS};
  const UniqueFd dir{static_cast<int>(::syscall(
      SYS_openat2, AT_FDCWD, root.c_str(), &root_how, sizeof(root_how)))};
  if (!dir) return ReadError(root, errno);
  if (expected != nullptr) {
    struct stat identity{};
    if (::fstat(dir.Get(), &identity) != 0) return ReadError(root, errno);
    if (identity.st_dev != expected->device ||
        identity.st_ino != expected->inode) {
      return Fail(ErrorCode::kPermissionDenied,
                  "authorized directory changed: " + root);
    }
  }
  fs::path relative;
  if (allow_alias) {
    std::error_code ec;
    const auto base = fs::canonical(root, ec);
    if (ec) return ReadError(root, ec.value());
    const auto target = fs::canonical(path, ec);
    if (ec) return ReadError(path, ec.value());
    relative = target.lexically_relative(base);
  } else {
    auto base = fs::path{root}.lexically_normal();
    if (base.has_relative_path() && base.filename().empty())
      base = base.parent_path();
    relative = fs::path{path}.lexically_normal().lexically_relative(base);
  }
  const std::string rel_str = relative.generic_string();
  if (relative.empty() || relative.is_absolute() || relative == ".." ||
      rel_str.starts_with("../"))
    return Fail(ErrorCode::kPermissionDenied,
                "outside resource scope: " + path);
  const open_how how{.flags = O_PATH | O_CLOEXEC,
                     .mode = 0,
                     .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS};
  const UniqueFd target{static_cast<int>(
      ::syscall(SYS_openat2, dir.Get(), relative.c_str(), &how, sizeof(how)))};
  if (!target) return ReadError(path, errno);
  struct stat info{};
  if (::fstat(target.Get(), &info) != 0) return ReadError(path, errno);
  if (!S_ISREG(info.st_mode) || info.st_nlink != 1) {
    return Fail(ErrorCode::kPermissionDenied,
                "expected a singly linked regular file: " + path);
  }
  // Reopen the checked inode, even if the original name was replaced.
  const auto descriptor = "/proc/self/fd/" + std::to_string(target.Get());
  const UniqueFd file{
      ::open(descriptor.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
  if (!file) return ReadError(path, errno);
  std::string content;
  std::array<char, 8192> buffer{};
  while (true) {
    const auto size = ::read(file.Get(), buffer.data(), buffer.size());
    if (size == 0) return content;
    if (size < 0) {
      if (errno == EINTR) continue;
      return ReadError(path, errno);
    }
    if (static_cast<std::size_t>(size) > limit - content.size()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "resource exceeds size limit: " + path);
    }
    content.append(buffer.data(), static_cast<std::size_t>(size));
  }
}

Result<std::string> ReadSecureRegularFile(const std::string& path,
                                          std::string_view label,
                                          std::size_t max_bytes) {
  PIKE_TRY(VerifySecureRegularFile(path, label));

  const int raw_fd =
      ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (raw_fd < 0) {
    const int saved = errno;
    if (saved == ENOENT) {
      return Fail(ErrorCode::kNotFound, std::strerror(saved))
          .WithSysOrHttpCode(saved);
    }
    if (saved == ELOOP) {
      return Fail(ErrorCode::kPermissionDenied,
                  "refusing to load " + std::string{label} + " '" + path +
                      "' because it is a symlink; replace it with a regular "
                      "file and run: chmod 600 " +
                      path);
    }
    return Fail(ErrorCode::kIoError, "cannot open " + std::string{label} +
                                         " '" + path +
                                         "': " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }
  UniqueFd fd{raw_fd};

  struct stat fst{};
  if (::fstat(fd.Get(), &fst) != 0) {
    const int saved = errno;
    return Fail(ErrorCode::kIoError, "cannot fstat " + std::string{label} +
                                         " '" + path +
                                         "': " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }
  PIKE_TRY(CheckStatSecurity(path, fst, label));

  const auto too_large = [&] {
    return Fail(ErrorCode::kInvalidArgument,
                std::string{label} + " '" + path + "' exceeds " +
                    std::to_string(max_bytes) + " bytes");
  };
  if (fst.st_size > 0 && static_cast<std::uint64_t>(fst.st_size) > max_bytes) {
    return too_large();
  }
  std::string content;
  std::array<char, 4096> buffer{};
  while (true) {
    const ssize_t n = ::read(fd.Get(), buffer.data(), buffer.size());
    if (n > 0) {
      if (static_cast<std::size_t>(n) > max_bytes - content.size()) {
        return too_large();
      }
      content.append(buffer.data(), static_cast<std::size_t>(n));
      continue;
    }
    if (n == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    const int saved = errno;
    return Fail(ErrorCode::kIoError, "cannot read " + std::string{label} +
                                         " '" + path +
                                         "': " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }
  (void)fd.Close();
  return content;
}

WorkspaceSnapshot InspectWorkspaceSnapshot(std::string_view cwd,
                                           std::size_t max_entries) {
  WorkspaceSnapshot snap{};
  if (cwd.empty()) {
    return snap;
  }
  const std::string root{cwd};

  std::string cur = root;
  for (int depth = 0; depth < 32 && !cur.empty(); ++depth) {
    struct stat st{};
    const std::string git_path = cur == "/" ? "/.git" : (cur + "/.git");
    if (::stat(git_path.c_str(), &st) == 0) {
      snap.is_git_repo = true;
      break;
    }
    if (cur == "/") break;
    const std::size_t slash = cur.rfind('/');
    if (slash == std::string::npos) break;
    cur = slash == 0U ? std::string{"/"} : cur.substr(0, slash);
  }

  DIR* dir = ::opendir(root.c_str());
  if (dir == nullptr) {
    return snap;
  }
  snap.readable = true;
  std::vector<std::string> entries;
  while (struct dirent* ent = ::readdir(dir)) {
    const std::string_view name{ent->d_name};
    if (name == "." || name == "..") continue;
    bool is_dir = (ent->d_type == DT_DIR);
    if (ent->d_type == DT_UNKNOWN) {
      struct stat st{};
      const std::string full = root == "/" ? ("/" + std::string{name})
                                           : (root + "/" + std::string{name});
      if (::stat(full.c_str(), &st) == 0) {
        is_dir = S_ISDIR(st.st_mode);
      }
    }
    entries.push_back(is_dir ? (std::string{name} + "/") : std::string{name});
  }
  ::closedir(dir);

  std::sort(entries.begin(), entries.end());
  if (entries.size() > max_entries) {
    snap.entries_truncated = true;
    entries.resize(max_entries);
  }
  snap.top_entries = std::move(entries);
  return snap;
}

}  // namespace pike
