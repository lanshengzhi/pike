#pragma once

#include "pike/support/Result.hpp"
#include "pike/support/UniqueFd.hpp"

#include <cstddef>
#include <limits>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

namespace pike {

struct AtomicWriteOptions {
  mode_t mode{0644};
  bool enforce_mode{false};
  bool create_parent_dirs{false};
  mode_t parent_dir_mode{0755};
  bool enforce_parent_dir_mode{false};
  bool fsync{true};
  std::string_view label{"file"};
};

// Returns the parent directory portion of a POSIX path ("." if no slash, "/"
// if the only slash is at index 0).
[[nodiscard]] std::string DirectoryOfPath(std::string_view path);

// Writes all `bytes` to `fd`, retrying on EINTR.
[[nodiscard]] Status WriteAllFd(int fd, std::string_view bytes,
                                std::string_view label = "file");

// Creates `path` and any missing parent directories with `mode`. When
// `enforce_mode` is true, newly created directories are explicitly chmod'd to
// `mode` regardless of umask.
[[nodiscard]] Status MakeDirectories(const std::string& path,
                                     mode_t mode = 0755,
                                     bool enforce_mode = false,
                                     std::string_view label = "directory");

// An exclusively created regular file. `Unlink` removes only `path` (unlink
// never follows a symlink) and closes `fd`.
struct ExclusivePrivateFile {
  UniqueFd fd{};
  std::string path{};

  // Best-effort removal of `path`; also closes `fd`.
  void Unlink() noexcept;
};

// Creates missing parents of `dir` at 0700, opens `dir` with
// O_RDONLY | O_DIRECTORY | O_NOFOLLOW (refusing a symlink at `dir` and
// non-directories), verifies `dir` is owned by geteuid(), and enforces mode
// 0700 on `dir`. Then creates a new file named `<random-hex><extension>` (or
// `<sanitized stem_prefix>-<random-hex><extension>` when `stem_prefix` is
// non-empty after sanitization to at most 64 `[A-Za-z0-9._-]` bytes) inside
// that opened directory via openat with
// O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC at mode 0600, drawing
// fresh random bytes on EEXIST. Existing files and links at the target name
// are never opened or overwritten. `extension` must not contain '/'.
[[nodiscard]] Result<ExclusivePrivateFile> CreateExclusivePrivateFile(
    const std::string& dir, std::string_view extension = ".log",
    std::string_view label = "private file", std::string_view stem_prefix = {});

// Writes all of `bytes` to a new file from CreateExclusivePrivateFile, closes
// it and returns its path. Unlinks the partial file and returns the error on
// any create, write or close failure.
[[nodiscard]] Result<std::string> WriteExclusivePrivateFile(
    const std::string& dir, std::string_view extension, std::string_view bytes,
    std::string_view label = "private file", std::string_view stem_prefix = {});

// Atomically writes `bytes` to `path` via an exclusive temp file
// (`O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC`) + optional `fchmod` + optional
// `fsync` + `rename`.
[[nodiscard]] Status WriteFileAtomically(const std::string& path,
                                         std::string_view bytes,
                                         const AtomicWriteOptions& opts = {});

// Checks via `lstat` that `path` is a regular non-symlink file with no
// group/world permissions (`(mode & 077) == 0`). Returns `ErrorCode::kNotFound`
// when `path` does not exist.
[[nodiscard]] Status VerifySecureRegularFile(const std::string& path,
                                             std::string_view label = "file");

// Reads a security-sensitive regular file (refusing symlinks, non-regular
// files, and group/world permissions `(mode & 077) != 0` on both `lstat` and
// `fstat` after `O_NOFOLLOW | O_NONBLOCK`). Returns `kNotFound` for a missing
// file and `kInvalidArgument` if it exceeds max_bytes, including during read.
[[nodiscard]] Result<std::string> ReadSecureRegularFile(
    const std::string& path, std::string_view label = "file",
    std::size_t max_bytes = std::numeric_limits<std::size_t>::max());

struct DirectoryIdentity {
  std::string path{};
  dev_t device{};
  ino_t inode{};
};

// Open a singly linked regular file below root, enforcing the limit during
// reads. Root itself may be reached via ordinary symlinks and is pinned by
// `expected` (device/inode) when supplied. Aliases may resolve inside root
// only. Private inputs (`allow_alias = false`) require no symlinks beneath
// root.
[[nodiscard]] Result<std::string> ReadFileWithin(
    const std::string& root, const std::string& path, std::size_t limit,
    bool allow_alias = true, const DirectoryIdentity* expected = nullptr);

struct WorkspaceSnapshot {
  bool readable{false};
  bool is_git_repo{false};
  std::vector<std::string> top_entries{};
  bool entries_truncated{false};
};

// Inspects `cwd` for a git repository (walking up to 32 ancestors for `.git`)
// and returns sorted top-level directory entries (with trailing `/` on
// subdirectories), capped at `max_entries`.
[[nodiscard]] WorkspaceSnapshot InspectWorkspaceSnapshot(
    std::string_view cwd, std::size_t max_entries);

}  // namespace pike
