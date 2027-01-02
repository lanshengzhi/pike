#include "Workspace.hpp"

#include "pike/support/StringUtils.hpp"
#include "pike/support/FileUtils.hpp"

#include <filesystem>
#include <system_error>
#include <utility>

namespace pike::config::workspace {
namespace {
namespace fs = std::filesystem;

}  // namespace

Result<std::vector<std::string>> Directories(std::string_view cwd) {
  std::error_code ec;
  auto current = fs::canonical(cwd, ec);
  if (ec || !fs::is_directory(current, ec)) {
    return Fail(ErrorCode::kIoError,
                "cannot identify workspace: " + std::string{cwd});
  }
  std::vector<std::string> dirs;
  while (dirs.size() < 64) {
    dirs.push_back(current.string());
    const auto marker = current / ".git";
    const auto status = fs::symlink_status(marker, ec);
    if (status.type() == fs::file_type::directory) return dirs;
    if (status.type() == fs::file_type::regular) {
      PIKE_ASSIGN_OR_RETURN(
          const auto text,
          ReadFileWithin(dirs.back(), marker.string(), 8192, false));
      const auto line = TrimAscii(text);
      if (line.starts_with("gitdir:") && !TrimAscii(line.substr(7)).empty())
        return dirs;
    }
    if (status.type() != fs::file_type::not_found) {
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
