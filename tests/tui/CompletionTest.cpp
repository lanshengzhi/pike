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
using pike::tui::CompletionItem;
using pike::tui::CompletionRequest;
using pike::tui::DetectCompletion;
using pike::tui::FileSearchLimits;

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
                   "/clone",         "/compact", "/copy",     "/exit",
                   "/export",        "/fork",    "/help",     "/hotkeys",
                   "/import",        "/mcp",     "/model",    "/name",
                   "/new",           "/quit",    "/reload",   "/resume",
                   "/scoped-models", "/session", "/settings", "/thinking",
                   "/tree",          "/trust"});

  const std::vector<std::string> model = Inserts(CompleteSlashCommands("/mo"));
  CHECK(model == std::vector<std::string>{"/model"});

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
