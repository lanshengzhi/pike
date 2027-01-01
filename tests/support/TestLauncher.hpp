#pragma once

#include "TestPaths.hpp"

#include <filesystem>
#include <string>

namespace pike::test {

// Sibling executable built alongside pike by CMake (see TestLauncher.cpp).
[[nodiscard]] inline std::string TestLauncherBin() {
  return (std::filesystem::path{PikeBin()}.parent_path() / "pike_test_launcher")
      .string();
}

}  // namespace pike::test
