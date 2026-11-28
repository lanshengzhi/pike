#include "pike/support/PathUtils.hpp"

#include <doctest/doctest.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

namespace {

namespace fs = std::filesystem;

class ScopedHomeEnv {
 public:
  explicit ScopedHomeEnv(std::string value) {
    if (const char* cur = std::getenv("HOME"); cur != nullptr) {
      saved_ = std::string{cur};
    }
    REQUIRE(::setenv("HOME", value.c_str(), 1) == 0);
  }

  ~ScopedHomeEnv() {
    if (saved_.has_value()) {
      (void)::setenv("HOME", saved_->c_str(), 1);
    } else {
      (void)::unsetenv("HOME");
    }
  }

  ScopedHomeEnv(const ScopedHomeEnv&) = delete;
  ScopedHomeEnv& operator=(const ScopedHomeEnv&) = delete;

 private:
  std::optional<std::string> saved_{};
};

}  // namespace

TEST_SUITE("PathUtils") {
  TEST_CASE(
      "NormalizePathInput trims, normalizes unicode spaces, and strips @") {
    CHECK(pike::NormalizePathInput("  foo.txt  ") == "foo.txt");
    CHECK(pike::NormalizePathInput("@src/main.cpp") == "src/main.cpp");
    CHECK(pike::NormalizePathInput("  @  src/main.cpp ") == "src/main.cpp");
    // U+00A0 (NBSP), U+202F (NNBSP), U+3000 (ideographic space)
    CHECK(pike::NormalizePathInput("my\xC2\xA0"
                                   "file\xE2\x80\xAF"
                                   "name\xE3\x80\x80.txt") ==
          "my file name .txt");
  }

  TEST_CASE("ResolvePathToCwd resolves relative, absolute, and tilde paths") {
    std::error_code ec;
    const fs::path tmp_root = fs::temp_directory_path(ec);
    REQUIRE(!ec);
    const fs::path base = tmp_root / "pike_path_utils_test";
    const std::string base_str = base.lexically_normal().generic_string();

    auto rel = pike::ResolvePathToCwd("sub/../file.txt", base_str);
    REQUIRE(rel.has_value());
    CHECK(*rel == (base / "file.txt").lexically_normal().generic_string());

    auto at_prefixed = pike::ResolvePathToCwd("@dir/item.cpp", base_str);
    REQUIRE(at_prefixed.has_value());
    CHECK(*at_prefixed ==
          (base / "dir" / "item.cpp").lexically_normal().generic_string());

    auto abs = pike::ResolvePathToCwd("/tmp/example/../out.txt", base_str);
    REQUIRE(abs.has_value());
    CHECK(*abs == "/tmp/out.txt");

    const std::string fake_home =
        (base / "fake_home").lexically_normal().generic_string();
    ScopedHomeEnv home_env{fake_home};

    auto home_only = pike::ResolvePathToCwd("~", base_str);
    REQUIRE(home_only.has_value());
    CHECK(*home_only == fake_home);

    auto home_child = pike::ResolvePathToCwd("~/notes.md", base_str);
    REQUIRE(home_child.has_value());
    CHECK(*home_child == fake_home + "/notes.md");
  }

  TEST_CASE("ResolvePathToCwd stays purely lexical across symlinks") {
    std::error_code ec;
    const fs::path tmp_root = fs::temp_directory_path(ec);
    REQUIRE(!ec);
    const fs::path root =
        tmp_root / ("pike_path_utils_lex_" + std::to_string(::getpid()));
    const fs::path real_dir = root / "real" / "nested";
    fs::remove_all(root, ec);
    REQUIRE(fs::create_directories(real_dir, ec));
    REQUIRE(!ec);
    const fs::path link_path = root / "link";
    REQUIRE(::symlink(real_dir.c_str(), link_path.c_str()) == 0);

    const std::string root_str = root.lexically_normal().generic_string();
    auto through_link = pike::ResolvePathToCwd("link/file.txt", root_str);
    REQUIRE(through_link.has_value());
    CHECK(*through_link == root_str + "/link/file.txt");

    auto dotdot = pike::ResolvePathToCwd("link/../sibling.txt", root_str);
    REQUIRE(dotdot.has_value());
    CHECK(*dotdot == root_str + "/sibling.txt");

    fs::remove_all(root, ec);
  }

  TEST_CASE("ResolvePathToCwd rejects empty and NUL-containing paths") {
    auto empty = pike::ResolvePathToCwd("   @   ", "/tmp");
    CHECK_FALSE(empty.has_value());
    CHECK(empty.error().code == pike::ErrorCode::kInvalidArgument);

    std::string nul_path = "abc";
    nul_path.push_back('\0');
    nul_path += "def";
    auto nul_res = pike::ResolvePathToCwd(nul_path, "/tmp");
    CHECK_FALSE(nul_res.has_value());
    CHECK(nul_res.error().code == pike::ErrorCode::kInvalidArgument);

    auto nul_cwd = pike::ResolvePathToCwd("file.txt", nul_path);
    CHECK_FALSE(nul_cwd.has_value());
    CHECK(nul_cwd.error().code == pike::ErrorCode::kInvalidArgument);
  }
}
