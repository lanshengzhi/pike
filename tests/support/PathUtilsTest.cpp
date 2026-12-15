#include "TestDsl.hpp"
#include "pike/support/PathUtils.hpp"

#include <doctest/doctest.h>
#include <unistd.h>

#include <filesystem>
#include <string>
#include <string_view>

namespace {

using namespace pike;
using namespace pike::test;
namespace fs = std::filesystem;

}  // namespace

TEST_CASE(
    "PathUtils: normalization, lexical resolution, symlinks, validation") {
  for (const auto& [in, exp] :
       std::initializer_list<std::pair<std::string_view, std::string_view>>{
           {"  foo.txt  ", "foo.txt"},
           {"@src/main.cpp", "src/main.cpp"},
           {"  @  src/main.cpp ", "src/main.cpp"},
           {"my\xC2\xA0"
            "file\xE2\x80\xAF"
            "name\xE3\x80\x80.txt",
            "my file name .txt"}}) {
    CAPTURE(in);
    CHECK(NormalizePathInput(in) == exp);
  }

  ScopedEnv home{"HOME", "/tmp/pike_fake_home"};
  for (const auto& [in, exp] :
       std::initializer_list<std::pair<std::string_view, std::string_view>>{
           {"sub/../file.txt", "/tmp/pike_path_utils_test/file.txt"},
           {"@dir/item.cpp", "/tmp/pike_path_utils_test/dir/item.cpp"},
           {"/tmp/example/../out.txt", "/tmp/out.txt"},
           {"~", "/tmp/pike_fake_home"},
           {"~/notes.md", "/tmp/pike_fake_home/notes.md"}}) {
    CAPTURE(in);
    auto r = ResolvePathToCwd(in, "/tmp/pike_path_utils_test");
    REQUIRE(r.has_value());
    CHECK(*r == exp);
  }

  TempDir tmp;
  const fs::path root{tmp.Path()}, real = root / "real" / "nested";
  CreateDirectories(real);
  REQUIRE(::symlink(real.c_str(), (root / "link").c_str()) == 0);
  const std::string rs = root.lexically_normal().generic_string();
  for (const auto& [in, exp] :
       std::initializer_list<std::pair<std::string_view, std::string>>{
           {"link/file.txt", rs + "/link/file.txt"},
           {"link/../sibling.txt", rs + "/sibling.txt"}}) {
    CAPTURE(in);
    auto r = ResolvePathToCwd(in, rs);
    REQUIRE(r.has_value());
    CHECK(*r == exp);
  }

  std::string nul = "abc";
  nul.push_back('\0');
  nul += "def";
  for (const auto& [p, cwd] :
       std::initializer_list<std::pair<std::string_view, std::string_view>>{
           {"   @   ", "/tmp"},
           {nul, "/tmp"},
           {"file.txt", nul},
           {"file://example.com/path/to/file.txt", "/tmp"},
           {"file:///tmp/bad%00name.txt", "/tmp"}}) {
    INFO("p=" << p.size() << " cwd=" << cwd.size());
    CheckErr(ResolvePathToCwd(p, cwd), ErrorCode::kInvalidArgument);
  }

  // Local file:// URI decoding (including percent-encoding and localhost).
  for (const auto& [in, exp] :
       std::initializer_list<std::pair<std::string_view, std::string_view>>{
           {"file:///tmp/my%20file.txt", "/tmp/my file.txt"},
           {"FILE://localhost/tmp/a%20b/c.txt", "/tmp/a b/c.txt"},
           {"@file:///tmp/prefixed%20doc.pdf", "/tmp/prefixed doc.pdf"}}) {
    CAPTURE(in);
    auto r = ResolvePathToCwd(in, "/tmp");
    REQUIRE(r.has_value());
    CHECK(*r == exp);
  }

  // Candidate resolution preserves literal Unicode-space files when present,
  // and falls back to ASCII-space normalized paths otherwise.
  const std::string nbsp_name =
      "shot\xC2\xA0"
      "1.png";
  const std::string ascii_name = "shot 1.png";
  auto cands = ResolvePathCandidates(nbsp_name, rs);
  REQUIRE(cands.has_value());
  REQUIRE(cands->size() == 2U);
  CHECK((*cands)[0] == rs + "/" + nbsp_name);
  CHECK((*cands)[1] == rs + "/" + ascii_name);

  WriteFile(root / ascii_name, "ascii");
  auto best_ascii = ResolveBestPathToCwd(nbsp_name, rs);
  REQUIRE(best_ascii.has_value());
  CHECK(*best_ascii == rs + "/" + ascii_name);

  WriteFile(root / nbsp_name, "nbsp");
  auto best_nbsp = ResolveBestPathToCwd(nbsp_name, rs);
  REQUIRE(best_nbsp.has_value());
  CHECK(*best_nbsp == rs + "/" + nbsp_name);
}
