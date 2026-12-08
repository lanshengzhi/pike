#pragma once

#include "pike/support/Result.hpp"

#include <cstddef>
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
// `fstat` after `O_NOFOLLOW`). Returns `ErrorCode::kNotFound` if `path` does
// not exist.
[[nodiscard]] Result<std::string> ReadSecureRegularFile(
    const std::string& path, std::string_view label = "file");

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
