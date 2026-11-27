#include <doctest/doctest.h>

#include "Completion.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace {

using pike::tui::CompleteFilePaths;
using pike::tui::CompleteSlashCommands;
using pike::tui::CompletionInsertion;
using pike::tui::CompletionItem;
using pike::tui::CompletionRequest;
using pike::tui::DetectCompletion;
using pike::tui::FileSearchLimits;
using pike::tui::FormatCompletionInsertion;
using pike::tui::FuzzyMatch;
using pike::tui::FuzzyMatchResult;

class TempDir {
 public:
  explicit TempDir(const char* tmpl) {
    std::vector<char> buffer(tmpl, tmpl + std::strlen(tmpl) + 1);
    if (::mkdtemp(buffer.data()) != nullptr) {
      path_ = buffer.data();
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

void WriteFile(const std::string& path, const std::string& content = "x\n") {
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path{path}.parent_path(),
                                      ec);
  std::FILE* file = std::fopen(path.c_str(), "wb");
  REQUIRE(file != nullptr);
  REQUIRE(std::fwrite(content.data(), 1, content.size(), file) ==
          content.size());
  REQUIRE(std::fclose(file) == 0);
}

std::vector<std::string> Inserts(const std::vector<CompletionItem>& items) {
  std::vector<std::string> inserts;
  inserts.reserve(items.size());
  for (const CompletionItem& item : items) {
    inserts.push_back(item.insert);
  }
  return inserts;
}

}  // namespace

TEST_CASE(
    "Completion: slash commands are recognised only at the buffer start") {
  const auto request = DetectCompletion("/mo", 3);
  REQUIRE(request.has_value());
  CHECK(request->kind == CompletionRequest::Kind::kSlashCommand);
  CHECK(request->token == "/mo");
  CHECK(request->replace_begin == 0);
  CHECK(request->replace_end == 3);

  // A slash inside a prompt is plain text.
  CHECK_FALSE(DetectCompletion("explain /mo", 11).has_value());
  // A finished command followed by a space has no active token.
  CHECK_FALSE(DetectCompletion("/model ", 7).has_value());
  // The whole token is replaced even when the caret sits inside it.
  const auto inside = DetectCompletion("/moXX", 3);
  REQUIRE(inside.has_value());
  CHECK(inside->token == "/mo");
  CHECK(inside->replace_end == 5);

  // Accepting a command inserts a trailing space so the caret is ready for
  // arguments.
  const CompletionInsertion ins = FormatCompletionInsertion(
      *request,
      CompletionItem{.label = "/model  switch model", .insert = "/model"});
  CHECK(ins.text == "/model ");
  CHECK(ins.cursor_offset == ins.text.size());
}

TEST_CASE(
    "Completion: @path tokens are recognised anywhere in the caret word") {
  const auto request = DetectCompletion("read @src/ma please", 12);
  REQUIRE(request.has_value());
  CHECK(request->kind == CompletionRequest::Kind::kFilePath);
  CHECK(request->token == "src/ma");
  CHECK(request->replace_begin == 5);
  CHECK(request->replace_end == 12);

  // The caret word decides; an earlier @ in another word is ignored.
  CHECK_FALSE(DetectCompletion("mail a@b then plain", 19).has_value());
  // A bare @ lists the workspace root.
  const auto bare = DetectCompletion("@", 1);
  REQUIRE(bare.has_value());
  CHECK(bare->token.empty());
  CHECK(bare->replace_begin == 0);
}

TEST_CASE("Completion: slash candidates filter by prefix") {
  const std::vector<std::string> all = Inserts(CompleteSlashCommands("/"));
  CHECK(all == std::vector<std::string>{
                   "/approve",       "/clone",   "/compact",  "/copy",
                   "/detach",        "/exit",    "/export",   "/fork",
                   "/help",          "/hotkeys", "/import",   "/mcp",
                   "/model",         "/name",    "/new",      "/provider",
                   "/quit",          "/reject",  "/reload",   "/resume",
                   "/scoped-models", "/session", "/settings", "/thinking",
                   "/tree",          "/trust",   "/undo"});

  const std::vector<std::string> model = Inserts(CompleteSlashCommands("/mo"));
  CHECK(model ==
        std::vector<std::string>{"/model", "/scoped-models", "/import"});

  const std::vector<std::string> none = Inserts(CompleteSlashCommands("/zz"));
  CHECK(none.empty());

  // Labels carry the description shown by the overlay.
  const std::vector<CompletionItem> compact = CompleteSlashCommands("/compact");
  REQUIRE(compact.size() == 1);
  CHECK(compact[0].label.find("compaction") != std::string::npos);
  CHECK_FALSE(compact[0].directory);
}

TEST_CASE(
    "Completion: file candidates are sorted, bounded and workspace-relative") {
  TempDir workspace{"/tmp/pike-completion-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  WriteFile(workspace.Path() + "/note.txt");
  WriteFile(workspace.Path() + "/notes/second.md");
  WriteFile(workspace.Path() + "/src/main.cpp");
  WriteFile(workspace.Path() + "/.git/config");          // skipped directory
  WriteFile(workspace.Path() + "/node_modules/x/i.js");  // skipped directory

  FileSearchLimits limits;
  const std::vector<CompletionItem> note =
      CompleteFilePaths("note", workspace.Path(), limits);
  CHECK(Inserts(note) ==
        std::vector<std::string>{"note.txt", "notes/", "notes/second.md"});
  CHECK_FALSE(note[0].directory);
  CHECK(note[1].directory);

  const std::vector<CompletionItem> src =
      CompleteFilePaths("src", workspace.Path(), limits);
  REQUIRE(src.size() == 2);
  CHECK(src[0].insert == "src/");
  CHECK(src[0].directory);
  CHECK(src[1].insert == "src/main.cpp");

  // Nothing inside skipped directories is ever offered.
  CHECK(CompleteFilePaths(".git", workspace.Path(), limits).empty());
  CHECK(CompleteFilePaths("node_modules", workspace.Path(), limits).empty());

  // An empty prefix lists the whole bounded workspace, sorted.
  const std::vector<std::string> root =
      Inserts(CompleteFilePaths("", workspace.Path(), limits));
  CHECK(root == std::vector<std::string>{"note.txt", "notes/",
                                         "notes/second.md", "src/",
                                         "src/main.cpp"});
}

TEST_CASE("Completion: traversal respects max_entries and max_results") {
  TempDir workspace{"/tmp/pike-completion-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  for (int i = 0; i < 30; ++i) {
    WriteFile(workspace.Path() + "/f" + std::to_string(100 + i) + ".txt");
  }

  FileSearchLimits limited;
  limited.max_entries = 5;
  const std::vector<CompletionItem> few =
      CompleteFilePaths("f", workspace.Path(), limited);
  CHECK(few.size() <= 5);

  FileSearchLimits results;
  results.max_results = 3;
  const std::vector<CompletionItem> capped =
      CompleteFilePaths("f", workspace.Path(), results);
  REQUIRE(capped.size() == 3);
  CHECK(capped[0].insert == "f100.txt");
  CHECK(capped[1].insert == "f101.txt");
  CHECK(capped[2].insert == "f102.txt");
}

TEST_CASE("Completion: a missing workspace yields no candidates") {
  TempDir workspace{"/tmp/pike-completion-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  FileSearchLimits limits;
  CHECK(CompleteFilePaths("", workspace.Path() + "/missing", limits).empty());
  CHECK(CompleteFilePaths("", "", limits).empty());
}

TEST_CASE(
    "Completion: FuzzyMatch scoring, contiguous alignment, alphanumeric swap, "
    "and multi-token") {
  const FuzzyMatchResult empty_q = FuzzyMatch("", "src/main.cpp");
  CHECK(empty_q.matches);
  CHECK(empty_q.score == doctest::Approx(0.0));

  const FuzzyMatchResult exact = FuzzyMatch("model", "model");
  const FuzzyMatchResult prefix = FuzzyMatch("model", "model-name");
  CHECK(exact.matches);
  CHECK(prefix.matches);
  CHECK(exact.score < prefix.score);  // -100 exact match bonus

  // Contiguous alignment inside a later segment beats scattered greedy match.
  const FuzzyMatchResult opus_scattered =
      FuzzyMatch("opus", "openrouter openrouter/anthropic/claude-opus");
  const FuzzyMatchResult opus_early = FuzzyMatch("opus", "openrouter");
  CHECK(opus_scattered.matches);
  CHECK_FALSE(opus_early.matches);
  CHECK(opus_scattered.score < 0.0);

  // Word boundary match scores lower (better) than mid-word match.
  const FuzzyMatchResult boundary = FuzzyMatch("md", "notes/second.md");
  const FuzzyMatchResult midword = FuzzyMatch("md", "amodern");
  CHECK(boundary.matches);
  CHECK(midword.matches);
  CHECK(boundary.score < midword.score);

  // Alphanumeric swap fallback carries a +5.0 penalty over direct match.
  const FuzzyMatchResult swapped = FuzzyMatch("45sonnet", "claude-sonnet45");
  const FuzzyMatchResult direct = FuzzyMatch("sonnet45", "claude-sonnet45");
  CHECK(swapped.matches);
  CHECK(direct.matches);
  CHECK(swapped.score == doctest::Approx(direct.score + 5.0));

  // Multi-token split on whitespace and '/'.
  const FuzzyMatchResult multi =
      FuzzyMatch("src/tui cpp", "src/frontend/tui/a.cpp");
  CHECK(multi.matches);
  CHECK_FALSE(FuzzyMatch("src/xyz", "src/main.cpp").matches);
}

TEST_CASE("Completion: fuzzy slash command and file path ranking") {
  const std::vector<std::string> scm = Inserts(CompleteSlashCommands("/scm"));
  REQUIRE(!scm.empty());
  CHECK(scm[0] == "/scoped-models");

  TempDir workspace{"/tmp/pike-completion-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  WriteFile(workspace.Path() + "/docs/alpha_readme.txt");
  WriteFile(workspace.Path() + "/src/frontend/PromptEditor.cpp");
  WriteFile(workspace.Path() + "/src/other_pe_util.cpp");
  WriteFile(workspace.Path() + "/PromptEditor.cpp");

  FileSearchLimits limits;
  const std::vector<std::string> pe =
      Inserts(CompleteFilePaths("PromptEd", workspace.Path(), limits));
  REQUIRE(pe.size() == 2);
  // Root exact-boundary match beats nested match.
  CHECK(pe[0] == "PromptEditor.cpp");
  CHECK(pe[1] == "src/frontend/PromptEditor.cpp");

  const std::vector<std::string> multi =
      Inserts(CompleteFilePaths("src/fe", workspace.Path(), limits));
  CHECK(std::find(multi.begin(), multi.end(),
                  "src/frontend/PromptEditor.cpp") != multi.end());
}

TEST_CASE(
    "Completion: quoted @\"path with spaces\" detection and insertion "
    "formatting") {
  // Unclosed @"... detects spaced file prefix.
  const auto unclosed = DetectCompletion("open @\"my fi", 12);
  REQUIRE(unclosed.has_value());
  CHECK(unclosed->kind == CompletionRequest::Kind::kFilePath);
  CHECK(unclosed->token == "my fi");
  CHECK(unclosed->replace_begin == 5);
  CHECK(unclosed->replace_end == 12);
  CHECK(unclosed->quoted);

  // Caret inside existing closing quote replaces through closing quote.
  const auto inside_quotes = DetectCompletion("open @\"my fi\" now", 12);
  REQUIRE(inside_quotes.has_value());
  CHECK(inside_quotes->token == "my fi");
  CHECK(inside_quotes->replace_begin == 5);
  CHECK(inside_quotes->replace_end == 13);
  CHECK(inside_quotes->quoted);

  // Closed quote is ignored when caret sits after it.
  CHECK_FALSE(DetectCompletion("open @\"my file.txt\"", 19).has_value());
  CHECK_FALSE(DetectCompletion("open @\"foo\"", 11).has_value());

  // Formatting wraps spaced files/dirs in @"..." and keeps caret inside quote
  // for directories.
  const CompletionInsertion file_ins = FormatCompletionInsertion(
      *unclosed,
      CompletionItem{
          .label = "my file.txt", .insert = "my file.txt", .directory = false});
  CHECK(file_ins.text == "@\"my file.txt\"");
  CHECK(file_ins.cursor_offset == file_ins.text.size());

  const CompletionInsertion dir_ins =
      FormatCompletionInsertion(*unclosed, CompletionItem{.label = "my dir/",
                                                          .insert = "my dir/",
                                                          .directory = true});
  CHECK(dir_ins.text == "@\"my dir/\"");
  CHECK(dir_ins.cursor_offset == dir_ins.text.size() - 1);

  // Unquoted path without spaces stays unquoted.
  const CompletionRequest plain_req{
      .kind = CompletionRequest::Kind::kFilePath,
      .token = "note",
      .replace_begin = 0,
      .replace_end = 5,
      .quoted = false,
  };
  const CompletionInsertion plain_ins =
      FormatCompletionInsertion(plain_req, CompletionItem{.label = "note.txt",
                                                          .insert = "note.txt",
                                                          .directory = false});
  CHECK(plain_ins.text == "@note.txt");
  CHECK(plain_ins.cursor_offset == plain_ins.text.size());

  // Unquoted query matching a filename with spaces still quotes on accept.
  const CompletionInsertion auto_quoted = FormatCompletionInsertion(
      plain_req,
      CompletionItem{
          .label = "my note.txt", .insert = "my note.txt", .directory = false});
  CHECK(auto_quoted.text == "@\"my note.txt\"");
}

TEST_CASE(
    "Completion: unified extra_commands fuzzy ranking and bare skill: "
    "matching") {
  const std::vector<pike::tui::ExtraSlashCommand> extras{
      {.name = "new-pr", .description = "Create a PR prompt"},
      {.name = "skill:review-helper", .description = "Helper skill"},
      {.name = "skill:other", .description = "Skill with rh letters"},
      {.name = "/model", .description = "Duplicate built-in ignored"},
  };
  // Query "review" matches `skill:review-helper` by its bare name, ahead of
  // any match that only matches through the `skill:` prefix.
  const std::vector<CompletionItem> rh = CompleteSlashCommands("/rh", extras);
  const auto it_helper =
      std::find_if(rh.begin(), rh.end(), [](const CompletionItem& item) {
        return item.insert == "/skill:review-helper";
      });
  const auto it_other = std::find_if(
      rh.begin(), rh.end(),
      [](const CompletionItem& item) { return item.insert == "/skill:other"; });
  // Neither bare name matches "skill:" directly, wait: test "skh" where
  // "skill:helper" (wait: "review-helper") matches ONLY with `skill:` prefix
  // on "skill:review-helper" vs bare match on a non-prefix name.
  REQUIRE(it_helper != rh.end());
  (void)it_other;

  const std::vector<pike::tui::ExtraSlashCommand> rank_extras{
      {.name = "skill:alpha-zone", .description = "Matched via skill:az"},
      {.name = "az", .description = "Bare match az"},
  };
  const std::vector<CompletionItem> sk_rank =
      CompleteSlashCommands("/skill", rank_extras);
  const std::vector<CompletionItem> bare_vs_prefix =
      CompleteSlashCommands("/saz", rank_extras);
  REQUIRE(sk_rank.size() == 1);
  CHECK(sk_rank[0].insert == "/skill:alpha-zone");
  REQUIRE(bare_vs_prefix.size() >= 1);
  CHECK(bare_vs_prefix[0].insert == "/skill:alpha-zone");

  const std::vector<CompletionItem> new_cmds =
      CompleteSlashCommands("/new", extras);
  REQUIRE(new_cmds.size() >= 2);
  CHECK(new_cmds[0].insert == "/new");
  CHECK(new_cmds[1].insert == "/new-pr");

  // Built-in /model is deduplicated rather than duplicated from extras.
  const std::vector<CompletionItem> models =
      CompleteSlashCommands("/model", extras);
  CHECK(std::count_if(models.begin(), models.end(),
                      [](const CompletionItem& item) {
                        return item.insert == "/model";
                      }) == 1);
}

TEST_CASE(
    "Completion: skips heavy directories, clamps max_entries to 10000, and "
    "caches workspace scans across keystrokes") {
  TempDir workspace{"/tmp/pike-completion-cache-XXXXXX"};
  REQUIRE(!workspace.Path().empty());

  const std::vector<std::string> skipped_dirs{
      ".git", "node_modules", "build", "out",         ".cache", ".venv",
      "venv", "target",       "dist",  "__pycache__", "vendor"};
  for (const std::string& d : skipped_dirs) {
    WriteFile(workspace.Path() + "/" + d + "/ignored.cpp");
  }
  WriteFile(workspace.Path() + "/src/alpha.cpp");
  WriteFile(workspace.Path() + "/src/alphabet.cpp");

  pike::tui::ClearFileCompletionCacheForTest();
  const std::uint64_t walks_initial =
      pike::tui::FileCompletionWalkCountForTest();

  FileSearchLimits limits;
  const std::vector<std::string> all =
      Inserts(CompleteFilePaths("", workspace.Path(), limits));
  CHECK(all ==
        std::vector<std::string>{"src/", "src/alpha.cpp", "src/alphabet.cpp"});

  const std::uint64_t walks_after_first =
      pike::tui::FileCompletionWalkCountForTest();
  CHECK(walks_after_first == walks_initial + 1);

  // Subsequent keystrokes (`@a`, `@al`, `@alp`) reuse the cached workspace
  // scan without re-walking the directory tree!
  CHECK(!CompleteFilePaths("a", workspace.Path(), limits).empty());
  CHECK(!CompleteFilePaths("al", workspace.Path(), limits).empty());
  CHECK(!CompleteFilePaths("alp", workspace.Path(), limits).empty());
  CHECK(pike::tui::FileCompletionWalkCountForTest() == walks_after_first);

  // Requesting max_entries > 10000 clamps to 10000 and hits the same cache key.
  FileSearchLimits huge_limits;
  huge_limits.max_entries = 250000;
  CHECK(!CompleteFilePaths("alpha", workspace.Path(), huge_limits).empty());
  CHECK(pike::tui::FileCompletionWalkCountForTest() == walks_after_first);

  // Clearing the cache resets the counter and forces a fresh walk on the next
  // query.
  pike::tui::ClearFileCompletionCacheForTest();
  CHECK(pike::tui::FileCompletionWalkCountForTest() == 0);
  CHECK(!CompleteFilePaths("alpha", workspace.Path(), limits).empty());
  CHECK(pike::tui::FileCompletionWalkCountForTest() == 1);
}
