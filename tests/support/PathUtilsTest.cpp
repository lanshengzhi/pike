#include "TestDsl.hpp"

#include "pike/support/PathUtils.hpp"

#include <doctest/doctest.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace {

using pike::test::CreateDirectories;
using pike::test::ScopedEnv;
using pike::test::TempDir;

namespace fs = std::filesystem;

}  // namespace

TEST_SUITE("PathUtils") {
  TEST_CASE(
      "NormalizePathInput trims, normalizes unicode spaces, and strips @") {
    constexpr std::pair<std::string_view, std::string_view> kCases[] = {
        {"  foo.txt  ", "foo.txt"},
        {"@src/main.cpp", "src/main.cpp"},
        {"  @  src/main.cpp ", "src/main.cpp"},
        // U+00A0 (NBSP), U+202F (NNBSP), U+3000 (ideographic space)
        {"my\xC2\xA0"
         "file\xE2\x80\xAF"
         "name\xE3\x80\x80.txt",
         "my file name .txt"},
    };
    for (const auto& [input, expected] : kCases) {
      CAPTURE(input);
      CHECK(pike::NormalizePathInput(input) == expected);
    }
  }

  TEST_CASE("ResolvePathToCwd resolves relative, absolute, and tilde paths") {
    constexpr std::string_view kBase = "/tmp/pike_path_utils_test";
    ScopedEnv home_env{"HOME", "/tmp/pike_fake_home"};

    constexpr std::pair<std::string_view, std::string_view> kCases[] = {
        {"sub/../file.txt", "/tmp/pike_path_utils_test/file.txt"},
        {"@dir/item.cpp", "/tmp/pike_path_utils_test/dir/item.cpp"},
        {"/tmp/example/../out.txt", "/tmp/out.txt"},
        {"~", "/tmp/pike_fake_home"},
        {"~/notes.md", "/tmp/pike_fake_home/notes.md"},
    };
    for (const auto& [input, expected] : kCases) {
      CAPTURE(input);
      auto resolved = pike::ResolvePathToCwd(input, kBase);
      REQUIRE(resolved.has_value());
      CHECK(*resolved == expected);
    }
  }

  TEST_CASE("ResolvePathToCwd stays purely lexical across symlinks") {
    TempDir tmp;
    const fs::path root{tmp.Path()};
    const fs::path real_dir = root / "real" / "nested";
    CreateDirectories(real_dir);
    const fs::path link_path = root / "link";
    REQUIRE(::symlink(real_dir.c_str(), link_path.c_str()) == 0);

    const std::string root_str = root.lexically_normal().generic_string();
    const std::pair<std::string_view, std::string> kCases[] = {
        {"link/file.txt", root_str + "/link/file.txt"},
        {"link/../sibling.txt", root_str + "/sibling.txt"},
    };
    for (const auto& [input, expected] : kCases) {
      CAPTURE(input);
      auto res = pike::ResolvePathToCwd(input, root_str);
      REQUIRE(res.has_value());
      CHECK(*res == expected);
    }
  }

  TEST_CASE("ResolvePathToCwd rejects empty and NUL-containing paths") {
    std::string nul_path = "abc";
    nul_path.push_back('\0');
    nul_path += "def";

    const std::pair<std::string_view, std::string_view> kInvalid[] = {
        {"   @   ", "/tmp"},
        {nul_path, "/tmp"},
        {"file.txt", nul_path},
    };
    for (const auto& [path, cwd] : kInvalid) {
      INFO("path_len=" << path.size() << " cwd_len=" << cwd.size());
      auto res = pike::ResolvePathToCwd(path, cwd);
      CHECK_FALSE(res.has_value());
      CHECK(res.error().code == pike::ErrorCode::kInvalidArgument);
    }
  }
}
