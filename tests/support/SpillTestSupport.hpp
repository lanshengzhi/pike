#pragma once

#include <doctest/doctest.h>
#include <sys/stat.h>

#include <string>
#include <string_view>

namespace pike::test::spill {

// ~25 KiB text command that prints `marker` on line 1 followed by padded lines,
// exceeding the default direct Bash inline budget so it spills.
inline std::string OverflowCommand(std::string_view marker) {
  return "printf '%s\\n' '" + std::string{marker} +
         "'; "
         "i=1; while [ $i -le 400 ]; do printf "
         "'pad-%03d-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\\n' $i; "
         "i=$((i+1)); done";
}

inline bool IsSymlinkPath(const std::string& path) {
  struct stat st{};
  return ::lstat(path.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
}

inline bool IsRegularFilePath(const std::string& path) {
  struct stat st{};
  return ::lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

inline mode_t FileModeOf(const std::string& path) {
  struct stat st{};
  REQUIRE(::lstat(path.c_str(), &st) == 0);
  return st.st_mode & 0777;
}

}  // namespace pike::test::spill
