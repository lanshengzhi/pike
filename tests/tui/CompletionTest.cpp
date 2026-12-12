#include "pike/tui/Completion.hpp"

#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

namespace {

using pike::tui::CompleteFilePaths;
using pike::tui::CompletionItem;
using pike::tui::CompletionRequest;
using pike::tui::DetectCompletion;
using pike::tui::FileSearchLimits;
using pike::tui::FormatCompletionInsertion;

std::vector<std::string> Inserts(const std::vector<CompletionItem>& items) {
  std::vector<std::string> out;
  out.reserve(items.size());
  for (const auto& it : items) out.push_back(it.insert);
  return out;
}

bool HasInsert(const std::vector<CompletionItem>& items,
               std::string_view insert) {
  return std::any_of(items.begin(), items.end(),
                     [&](const auto& it) { return it.insert == insert; });
}

// parent/
//   work/          <- workspace root
//   pike/
//     src/
//     README.md
//   notes.txt
struct ParentFixture {
  pike::test::TempDir parent{};
  std::filesystem::path root{};
  std::filesystem::path workspace{};

  ParentFixture() : root(parent.Path()), workspace(root / "work") {
    std::filesystem::create_directories(workspace);
    std::filesystem::create_directories(root / "pike/src");
    pike::test::WriteFile(root / "pike/README.md", "r");
    pike::test::WriteFile(root / "notes.txt", "n");
  }
};

}  // namespace

TEST_CASE(
    "DetectCompletion: bare relative path token triggers file "
    "completion") {
  const auto req = DetectCompletion("../", 3);
  REQUIRE(req.has_value());
  CHECK(req->kind == CompletionRequest::Kind::kFilePath);
  CHECK(req->token == "../");
  CHECK(req->replace_begin == 0U);
  CHECK(req->replace_end == 3U);
  CHECK_FALSE(req->quoted);
}

TEST_CASE(
    "CompleteFilePaths: path prefix matches final component and "
    "drills into directories") {
  ParentFixture f;

  SUBCASE("case-insensitive basename prefix") {
    const auto items =
        CompleteFilePaths("../PI", f.workspace.string(), FileSearchLimits{});
    CHECK(HasInsert(items, "../pike/"));
    CHECK_FALSE(HasInsert(items, "../notes.txt"));
  }

  SUBCASE("drill into completed directory") {
    const auto items =
        CompleteFilePaths("../pike/", f.workspace.string(), FileSearchLimits{});
    CHECK(HasInsert(items, "../pike/src/"));
    CHECK(HasInsert(items, "../pike/README.md"));
  }

  SUBCASE("missing directory yields no items") {
    const auto items =
        CompleteFilePaths("../nope/", f.workspace.string(), FileSearchLimits{});
    CHECK(items.empty());
  }
}

TEST_CASE("CompleteFilePaths: './' and absolute prefixes keep typed form") {
  ParentFixture f;

  SUBCASE("dot-relative") {
    pike::test::WriteFile(f.workspace / "local.md", "l");
    const auto items =
        CompleteFilePaths("./lo", f.workspace.string(), FileSearchLimits{});
    CHECK(HasInsert(items, "./local.md"));
  }

  SUBCASE("absolute") {
    const std::string abs = (f.root / "pike/RE").string();
    const auto items =
        CompleteFilePaths(abs, f.workspace.string(), FileSearchLimits{});
    CHECK(HasInsert(items, (f.root / "pike/README.md").string()));
  }

  SUBCASE(
      "DetectCompletion treats absolute path as file path, not slash "
      "command") {
    const auto req = DetectCompletion("/tmp/pi", 7);
    REQUIRE(req.has_value());
    CHECK(req->kind == CompletionRequest::Kind::kFilePath);
    CHECK(req->token == "/tmp/pi");
  }

  SUBCASE("DetectCompletion keeps plain slash token as slash command") {
    const auto req = DetectCompletion("/pl", 3);
    REQUIRE(req.has_value());
    CHECK(req->kind == CompletionRequest::Kind::kSlashCommand);
  }
}

TEST_CASE("CompleteFilePaths: '~' expands to the home directory") {
  pike::test::TempDir home{};
  pike::test::ScopedEnv env{"HOME", home.Path()};
  std::filesystem::create_directories(std::filesystem::path{home.Path()} /
                                      "Downloads");
  pike::test::WriteFile(std::filesystem::path{home.Path()} / "notes.md", "n");

  SUBCASE("tilde alone lists home contents as '~/'") {
    const auto items =
        CompleteFilePaths("~", "/nonexistent-workspace", FileSearchLimits{});
    CHECK(HasInsert(items, "~/Downloads/"));
    CHECK(HasInsert(items, "~/notes.md"));
  }

  SUBCASE("tilde slash with basename prefix") {
    const auto items = CompleteFilePaths("~/dow", "/nonexistent-workspace",
                                         FileSearchLimits{});
    CHECK(HasInsert(items, "~/Downloads/"));
    CHECK_FALSE(HasInsert(items, "~/notes.md"));
  }
}

TEST_CASE(
    "FormatCompletionInsertion: bare path stays bare, '@' path keeps "
    "'@'") {
  SUBCASE("bare directory path is inserted as typed") {
    const CompletionRequest req{
        CompletionRequest::Kind::kFilePath, "../pi", 0, 5, false, false};
    const auto ins = FormatCompletionInsertion(
        req, CompletionItem{"../pike/", "../pike/", true});
    CHECK(ins.text == "../pike/");
    CHECK(ins.cursor_offset == ins.text.size());
  }

  SUBCASE("'@' path keeps the '@' prefix") {
    const CompletionRequest req{
        CompletionRequest::Kind::kFilePath, "../pi", 0, 6, false, true};
    const auto ins = FormatCompletionInsertion(
        req, CompletionItem{"../pike/", "../pike/", true});
    CHECK(ins.text == "@../pike/");
    CHECK(ins.cursor_offset == ins.text.size());
  }

  SUBCASE("bare path with spaces is quoted with cursor inside the quote") {
    const CompletionRequest req{
        CompletionRequest::Kind::kFilePath, "../my", 0, 5, false, false};
    const auto ins = FormatCompletionInsertion(
        req, CompletionItem{"../my dir/", "../my dir/", true});
    CHECK(ins.text == "\"../my dir/\"");
    CHECK(ins.cursor_offset == ins.text.size() - 1);
  }
}

TEST_CASE("CompleteFilePaths: '../' lists parent directory entries") {
  ParentFixture f;
  const auto items =
      CompleteFilePaths("../", f.workspace.string(), FileSearchLimits{});
  CHECK(HasInsert(items, "../pike/"));
  CHECK(HasInsert(items, "../notes.txt"));

  // Directories sort before files.
  const auto inserts = Inserts(items);
  const auto dir_pos = std::find(inserts.begin(), inserts.end(), "../pike/");
  const auto file_pos =
      std::find(inserts.begin(), inserts.end(), "../notes.txt");
  REQUIRE(dir_pos != inserts.end());
  REQUIRE(file_pos != inserts.end());
  CHECK(dir_pos < file_pos);
}
