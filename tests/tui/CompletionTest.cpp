#include "pike/tui/internal/Completion.hpp"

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
using pike::tui::ExtractSkillMentions;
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
    "FormatCompletionInsertion: preserves '@' trigger and guards bare leading "
    "'!' and single-segment absolute paths") {
  SUBCASE("bare directory path is inserted as typed") {
    const CompletionRequest req{
        CompletionRequest::Kind::kFilePath, "../pi", 0, 5, false, false};
    const auto ins = FormatCompletionInsertion(
        req, CompletionItem{"../pike/", "../pike/", true});
    CHECK(ins.text == "../pike/");
    CHECK(ins.cursor_offset == ins.text.size());
  }

  SUBCASE("'@' trigger prefix is preserved on insert") {
    const CompletionRequest req{
        CompletionRequest::Kind::kFilePath, "../pi", 0, 6, false, true};
    const auto ins = FormatCompletionInsertion(
        req, CompletionItem{"../pike/", "../pike/", true});
    CHECK(ins.text == "@../pike/");
    CHECK(ins.cursor_offset == ins.text.size());
  }

  SUBCASE("leading '!' filename from '@' completion keeps '@' prefix") {
    const CompletionRequest req{
        CompletionRequest::Kind::kFilePath, "!da", 0, 4, false, true};
    const auto ins = FormatCompletionInsertion(
        req, CompletionItem{"!date.txt", "!date.txt", false});
    CHECK(ins.text == "@!date.txt");
    CHECK(ins.cursor_offset == ins.text.size());
  }

  SUBCASE("single-segment absolute path from '@' completion keeps '@'") {
    const CompletionRequest req{
        CompletionRequest::Kind::kFilePath, "/ex", 0, 4, false, true};
    const auto ins = FormatCompletionInsertion(
        req, CompletionItem{"/export", "/export", false});
    CHECK(ins.text == "@/export");
    CHECK(ins.cursor_offset == ins.text.size());
  }

  SUBCASE("bare leading '!' path is prefixed with './'") {
    const CompletionRequest req{
        CompletionRequest::Kind::kFilePath, "./!da", 0, 5, false, false};
    const auto ins = FormatCompletionInsertion(
        req, CompletionItem{"!date.txt", "!date.txt", false});
    CHECK(ins.text == "./!date.txt");
    CHECK(ins.cursor_offset == ins.text.size());
  }

  SUBCASE("bare single-segment absolute path is quoted") {
    const CompletionRequest req{
        CompletionRequest::Kind::kFilePath, "/ex", 0, 3, false, false};
    const auto ins = FormatCompletionInsertion(
        req, CompletionItem{"/export", "/export", false});
    CHECK(ins.text == "\"/export\"");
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

  SUBCASE("'@' path with spaces keeps '@' outside the quotes") {
    const CompletionRequest req{
        CompletionRequest::Kind::kFilePath, "../my", 0, 6, false, true};
    const auto ins = FormatCompletionInsertion(
        req, CompletionItem{"../my dir/", "../my dir/", true});
    CHECK(ins.text == "@\"../my dir/\"");
    CHECK(ins.cursor_offset == ins.text.size() - 1);
  }

  SUBCASE("quoted path without '@' continues directory completion") {
    const auto req = DetectCompletion("\"../my dir/\"", 11);
    REQUIRE(req.has_value());
    CHECK(req->kind == CompletionRequest::Kind::kFilePath);
    CHECK(req->token == "../my dir/");
    CHECK(req->quoted);
    CHECK_FALSE(req->at_prefix);
  }
}

TEST_CASE("CompleteFilePaths: respects .gitignore and .ignore in workspace") {
  pike::test::TempDir repo{};
  std::filesystem::create_directories(std::filesystem::path{repo.Path()} /
                                      ".git");
  std::filesystem::create_directories(std::filesystem::path{repo.Path()} /
                                      "src");
  std::filesystem::create_directories(std::filesystem::path{repo.Path()} /
                                      "ignored_dir");
  pike::test::WriteFile(std::filesystem::path{repo.Path()} / ".gitignore",
                        "ignored_dir/\n*.log\n!keep.log\n");
  pike::test::WriteFile(std::filesystem::path{repo.Path()} / ".ignore",
                        "local_hidden.txt\n");
  pike::test::WriteFile(std::filesystem::path{repo.Path()} / "src/app.cpp",
                        "int main() {}");
  pike::test::WriteFile(std::filesystem::path{repo.Path()} / "debug.log", "x");
  pike::test::WriteFile(std::filesystem::path{repo.Path()} / "keep.log", "y");
  pike::test::WriteFile(std::filesystem::path{repo.Path()} / "local_hidden.txt",
                        "z");
  pike::test::WriteFile(
      std::filesystem::path{repo.Path()} / "ignored_dir/secret.cpp", "s");
  pike::test::WriteFile(std::filesystem::path{repo.Path()} / "!important.txt",
                        "bang");

  const auto items = CompleteFilePaths("", repo.Path(), FileSearchLimits{});
  CHECK(HasInsert(items, "src/app.cpp"));
  CHECK(HasInsert(items, "keep.log"));
  CHECK(HasInsert(items, "!important.txt"));
  CHECK_FALSE(HasInsert(items, "debug.log"));
  CHECK_FALSE(HasInsert(items, "local_hidden.txt"));
  CHECK_FALSE(HasInsert(items, "ignored_dir/"));
  CHECK_FALSE(HasInsert(items, "ignored_dir/secret.cpp"));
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

TEST_CASE("DetectCompletion and CompleteSkills: '$' triggers skill picker") {
  using pike::tui::CompleteSkills;
  using pike::tui::SkillCompletionOption;

  SUBCASE("bare '$' and '$query' trigger kSkill") {
    const auto bare = DetectCompletion("$", 1);
    REQUIRE(bare.has_value());
    CHECK(bare->kind == CompletionRequest::Kind::kSkill);
    CHECK(bare->token == "$");
    CHECK(bare->replace_begin == 0U);
    CHECK(bare->replace_end == 1U);

    const auto mid = DetectCompletion("please ($tri)", 12);
    REQUIRE(mid.has_value());
    CHECK(mid->kind == CompletionRequest::Kind::kSkill);
    CHECK(mid->token == "$tri");
    CHECK(mid->replace_begin == 8U);
    CHECK(mid->replace_end == 12U);
  }

  SUBCASE(
      "ignores mid-word '$', '$$', quoted '$', closed mentions, and bash "
      "mode") {
    CHECK_FALSE(DetectCompletion("foo$bar", 7).has_value());
    CHECK_FALSE(DetectCompletion("$$pid", 5).has_value());
    CHECK_FALSE(DetectCompletion("\"$HOME\"", 6).has_value());
    CHECK_FALSE(DetectCompletion("'$why'", 6).has_value());
    CHECK_FALSE(DetectCompletion("`$why`", 6).has_value());
    const std::string cjk_quoted = "“$why”";
    CHECK_FALSE(DetectCompletion(cjk_quoted, cjk_quoted.size()).has_value());
    CHECK_FALSE(DetectCompletion("$why:", 5).has_value());
    const auto before_colon = DetectCompletion("$why:", 4);
    REQUIRE(before_colon.has_value());
    CHECK(before_colon->kind == CompletionRequest::Kind::kSkill);
    CHECK_FALSE(DetectCompletion("!echo $tri", 10).has_value());

    const std::string cjk = "项目的$tri";
    const auto cjk_req = DetectCompletion(cjk, cjk.size());
    REQUIRE(cjk_req.has_value());
    CHECK(cjk_req->kind == CompletionRequest::Kind::kSkill);
    CHECK(cjk_req->token == "$tri");
    CHECK(cjk_req->replace_begin == std::string_view("项目的").size());
  }

  SUBCASE("FormatCompletionInsertion keeps $skill inline with trailing space") {
    const CompletionRequest req{CompletionRequest::Kind::kSkill, "$tri", 8, 12,
                                false};
    const auto ins =
        FormatCompletionInsertion(req, CompletionItem{"$triage", "triage"});
    CHECK(ins.text == "$triage ");
    CHECK(ins.cursor_offset == ins.text.size());
  }

  SUBCASE("ExtractSkillMentions resolves inline $skill and leaves $VAR alone") {
    const std::vector<SkillCompletionOption> skills = {
        {"why", "Why helper"},
        {"how", "How helper"},
    };
    CHECK(ExtractSkillMentions("请给出这个项目的 $why & $how", skills) ==
          std::vector<std::string>{"why", "how"});
    CHECK(ExtractSkillMentions("项目的$why，再看$how", skills) ==
          std::vector<std::string>{"why", "how"});
    CHECK(ExtractSkillMentions("$how then $why and $how", skills) ==
          std::vector<std::string>{"how", "why"});
    CHECK(ExtractSkillMentions("explain $why: please", skills) ==
          std::vector<std::string>{"why"});
    CHECK(
        ExtractSkillMentions("\"$why\" '$why' `$why` “$why”", skills).empty());
    CHECK(ExtractSkillMentions("don't $why", skills) ==
          std::vector<std::string>{"why"});
    CHECK(ExtractSkillMentions("check $PATH and $UNKNOWN", skills).empty());
    CHECK(ExtractSkillMentions("foo$why $$why \"$why\"", skills).empty());
    CHECK(ExtractSkillMentions("!echo $why", skills).empty());
  }

  SUBCASE("CompleteSkills fuzzy-matches names and ignores unmatched $VAR") {
    const std::vector<SkillCompletionOption> skills = {
        {"triage", "Triage helper"},
        {"code-review", "Review changes"},
    };
    const auto all = CompleteSkills("$", skills);
    CHECK(HasInsert(all, "triage"));
    CHECK(HasInsert(all, "code-review"));

    const auto matched = CompleteSkills("$rev", skills);
    REQUIRE(matched.size() == 1U);
    CHECK(matched[0].insert == "code-review");
    CHECK(matched[0].label == "$code-review  Review changes");

    CHECK(CompleteSkills("$PATH", skills).empty());
  }
}
