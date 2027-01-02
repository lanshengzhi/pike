#include "Workspace.hpp"

#include "pike/support/StringUtils.hpp"
#include "pike/support/FileUtils.hpp"

#include <sys/stat.h>

#include <filesystem>
#include <system_error>
#include <utility>

namespace pike::config::workspace {
namespace {
namespace fs = std::filesystem;

}  // namespace

Result<std::vector<DirectoryIdentity>> Directories(std::string_view cwd) {
  std::error_code ec;
  auto current = fs::canonical(cwd, ec);
  if (ec || !fs::is_directory(current, ec)) {
    return Fail(ErrorCode::kIoError,
                "cannot identify workspace: " + std::string{cwd});
  }
  std::vector<DirectoryIdentity> dirs;
  while (dirs.size() < 64) {
    struct stat identity{};
    if (::lstat(current.c_str(), &identity) != 0 ||
        !S_ISDIR(identity.st_mode)) {
      return Fail(ErrorCode::kIoError,
                  "cannot identify workspace directory: " + current.string());
    }
    dirs.push_back({.path = current.string(),
                    .device = identity.st_dev,
                    .inode = identity.st_ino});
    const auto marker = current / ".git";
    const auto link_status = fs::symlink_status(marker, ec);
    if (link_status.type() == fs::file_type::not_found) {
      // No marker in this directory; continue to the parent below.
    } else {
      if (link_status.type() == fs::file_type::none) {
        return Fail(ErrorCode::kIoError,
                    "cannot inspect worktree marker: " + marker.string());
      }
      // Follow a .git directory symlink (used by multi-repo checkout tools)
      // or a direct .git gitdir file; refuse dangling or non-file markers.
      ec.clear();
      const auto status = fs::status(marker, ec);
      if (status.type() == fs::file_type::directory) return dirs;
      if (status.type() == fs::file_type::regular) {
        std::error_code canon_ec;
        const auto resolved = fs::canonical(marker, canon_ec);
        if (canon_ec) {
          return Fail(ErrorCode::kIoError,
                      "cannot resolve worktree marker: " + marker.string());
        }
        PIKE_ASSIGN_OR_RETURN(const auto text,
                              ReadFileWithin(resolved.parent_path().string(),
                                             resolved.string(), 8192, false));
        const auto line = TrimAscii(text);
        if (line.starts_with("gitdir:") && !TrimAscii(line.substr(7)).empty())
          return dirs;
      }
      return Fail(ErrorCode::kIoError,
                  "invalid worktree boundary: " + marker.string());
    }
    if (current == current.root_path()) {
      dirs.resize(1);
      return dirs;
    }
    current = current.parent_path();
  }
  return Fail(ErrorCode::kInvalidArgument,
              "worktree boundary exceeds 64 levels");
}

}  // namespace pike::config::workspace
