#include "JsonContractChecks.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <pike/support/EventLoop.hpp>
#include <pike/support/Result.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include "ToolsTestHelpers.hpp"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using pike::test::ReadFileOrEmpty;
using pike::test::WriteFile;

using pike::test::TempDir;

using pike::tools::ToolCallRequest;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;

// RAII-owned unique temporary directory (mkdtemp + recursive removal).
std::string JoinPath(std::string_view base, std::string_view name) {
  return std::string{base} + "/" + std::string{name};
}

std::string JsonEscape(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8);
  for (const char ch : text) {
    switch (ch) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out.push_back(ch);
    }
  }
  return out;
}

std::string EditArgsJson(
    std::string_view path,
    std::vector<std::pair<std::string, std::string>> edits) {
  std::string json = R"({"path":")" + JsonEscape(path) + R"(","edits":[)";
  for (std::size_t i = 0; i < edits.size(); ++i) {
    if (i != 0) {
      json.push_back(',');
    }
    json += R"({"old_text":")" + JsonEscape(edits[i].first) +
            R"(","new_text":")" + JsonEscape(edits[i].second) + R"("})";
  }
  json += "]}";
  return json;
}

ToolOutcome RunEdit(pike::EventLoop& loop, ToolPipeline& pipeline,
                    const std::string& path,
                    std::vector<std::pair<std::string, std::string>> edits) {
  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{.id = "edit_call",
                      .name = "edit",
                      .arguments = EditArgsJson(path, std::move(edits))}};
  std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);
  if (outcomes.empty()) {
    return ToolOutcome{};
  }
  return std::move(outcomes.front());
}

}  // namespace

TEST_CASE("edit conformance: fuzzy matching tolerates trailing whitespace") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  WriteFile(JoinPath(workspace.Path(), "fuzzy.txt"),
            "keep \t\nalpha\nbravo   \ncharlie\n");

  const ToolOutcome outcome = RunEdit(loop, pipeline, "fuzzy.txt",
                                      {{"bravo\ncharlie", "BRAVO\nCHARLIE"}});

  CHECK(outcome.success == true);
  // Untouched lines keep their exact bytes, including trailing whitespace.
  CHECK(ReadFileOrEmpty(JoinPath(workspace.Path(), "fuzzy.txt")) ==
        "keep \t\nalpha\nBRAVO\nCHARLIE\n");
}

TEST_CASE("edit conformance: fuzzy matching folds smart quotes and dashes") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  WriteFile(JoinPath(workspace.Path(), "quotes.txt"),
            "it\xE2\x80\x99s\xC2\xA0"
            "a \xE2\x80\x94 dash\n");

  const ToolOutcome outcome = RunEdit(loop, pipeline, "quotes.txt",
                                      {{"it's a - dash", "it is one dash"}});

  CHECK(outcome.success == true);
  CHECK(ReadFileOrEmpty(JoinPath(workspace.Path(), "quotes.txt")) ==
        "it is one dash\n");
}

TEST_CASE("edit conformance: fuzzy matching folds fullwidth forms and spaces") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  // Fullwidth "pike:" followed by an ideographic space.
  WriteFile(JoinPath(workspace.Path(), "wide.txt"),
            "\xEF\xBD\x90\xEF\xBD\x89\xEF\xBD\x8B\xEF\xBD\x85\xEF\xBC\x9A"
            "\xE3\x80\x80name\n");

  const ToolOutcome outcome =
      RunEdit(loop, pipeline, "wide.txt", {{"pike: name", "pike name"}});

  CHECK(outcome.success == true);
  CHECK(ReadFileOrEmpty(JoinPath(workspace.Path(), "wide.txt")) ==
        "pike name\n");
}

TEST_CASE("edit conformance: CRLF files keep their line endings") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  const std::string path = JoinPath(workspace.Path(), "crlf.txt");
  WriteFile(path, "a\r\nb\r\nc\r\n");

  const ToolOutcome outcome =
      RunEdit(loop, pipeline, "crlf.txt", {{"b\nc", "B\nC"}});

  CHECK(outcome.success == true);
  CHECK(ReadFileOrEmpty(path) == "a\r\nB\r\nC\r\n");
}

TEST_CASE("edit conformance: a UTF-8 BOM survives edits") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  const std::string path = JoinPath(workspace.Path(), "bom.txt");
  WriteFile(path, "\xEF\xBB\xBFhello\n");

  const ToolOutcome outcome =
      RunEdit(loop, pipeline, "bom.txt", {{"hello", "bye"}});

  CHECK(outcome.success == true);
  CHECK(ReadFileOrEmpty(path) ==
        "\xEF\xBB\xBF"
        "bye\n");
}

TEST_CASE(
    "edit conformance: fuzzy rewrite preserves untouched line bytes and CRLF") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  const std::string path = JoinPath(workspace.Path(), "mixed.txt");
  WriteFile(path, "a\r\nkeep   \r\nb\r\n");

  const ToolOutcome outcome =
      RunEdit(loop, pipeline, "mixed.txt", {{"keep\nb", "KEEP\nB"}});

  CHECK(outcome.success == true);
  CHECK(ReadFileOrEmpty(path) == "a\r\nKEEP\r\nB\r\n");
}

TEST_CASE("edit conformance: identical replacement is rejected") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  WriteFile(JoinPath(workspace.Path(), "nochange.txt"), "same\n");

  const ToolOutcome outcome =
      RunEdit(loop, pipeline, "nochange.txt", {{"same", "same"}});

  CHECK(outcome.success == false);
  CHECK(outcome.error.message ==
        "No changes made to nochange.txt. The replacement produced identical "
        "content. This might indicate an issue with special characters or the "
        "text not existing as expected.");
}

TEST_CASE("edit conformance: missing text reports the canonical wording") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  WriteFile(JoinPath(workspace.Path(), "missing.txt"), "present\n");

  SUBCASE("single edit") {
    const ToolOutcome outcome =
        RunEdit(loop, pipeline, "missing.txt", {{"absent", "x"}});
    CHECK(outcome.success == false);
    CHECK(outcome.error.message ==
          "Could not find the exact text in missing.txt. The old text must "
          "match exactly including all whitespace and newlines.");
  }

  SUBCASE("multiple edits name the failing index") {
    const ToolOutcome outcome = RunEdit(loop, pipeline, "missing.txt",
                                        {{"present", "x"}, {"absent", "y"}});
    CHECK(outcome.success == false);
    CHECK(outcome.error.message ==
          "Could not find edits[1] in missing.txt. The oldText must match "
          "exactly including all whitespace and newlines.");
  }
}

TEST_CASE("edit conformance: ambiguous text reports the canonical wording") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  WriteFile(JoinPath(workspace.Path(), "dup.txt"), "dup dup\n");

  SUBCASE("single edit") {
    const ToolOutcome outcome =
        RunEdit(loop, pipeline, "dup.txt", {{"dup", "x"}});
    CHECK(outcome.success == false);
    CHECK(outcome.error.message ==
          "Found 2 occurrences of the text in dup.txt. The text must be "
          "unique. Please provide more context to make it unique.");
  }

  SUBCASE("multiple edits name the failing index") {
    const ToolOutcome outcome =
        RunEdit(loop, pipeline, "dup.txt", {{"dup", "1"}, {"dup", "2"}});
    CHECK(outcome.success == false);
    CHECK(outcome.error.message ==
          "Found 2 occurrences of edits[0] in dup.txt. Each oldText must be "
          "unique. Please provide more context to make it unique.");
  }
}

TEST_CASE("edit conformance: overlapping edits report the canonical wording") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  WriteFile(JoinPath(workspace.Path(), "overlap.txt"), "abcdef\n");

  const ToolOutcome outcome =
      RunEdit(loop, pipeline, "overlap.txt", {{"abc", "X"}, {"cde", "Y"}});

  CHECK(outcome.success == false);
  CHECK(outcome.error.message ==
        "edits[0] and edits[1] overlap in overlap.txt. Merge them into one "
        "edit or target disjoint regions.");
}

TEST_CASE("bash conformance: a command without a timeout parameter runs") {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{.id = "no_timeout",
                      .name = "bash",
                      .arguments = R"({"command":"sleep 0.2"})"}};
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);

  REQUIRE(outcomes.size() == 1);
  CHECK(outcomes[0].success == true);
}

TEST_CASE("Built-in tool names and argument schemas use snake_case") {
  TempDir workspace;
  REQUIRE_FALSE(workspace.Path().empty());
  pike::EventLoop loop;
  pike::tools::ToolPipeline::Config cfg{};
  cfg.workspace_root = workspace.Path();
  pike::tools::ToolPipeline pipeline(loop, std::move(cfg));

  // Activate every registered built-in tool (direct + deferred) so every
  // built-in ToolSchema is validated.
  const auto all_names = pipeline.AllToolNames();
  REQUIRE(!all_names.empty());
  pipeline.SetActiveTools(all_names);

  const auto schemas = pipeline.ToolSchemas();
  REQUIRE(!schemas.empty());
  for (const auto& schema : schemas) {
    INFO("tool=" << schema.name);
    CHECK(pike::test::IsSnakeCaseKey(schema.name));
    pike::test::AssertJsonSnakeCase("tool_schema:" + schema.name,
                                    schema.parameters_json,
                                    /*allow_json_schema_keywords=*/true);
  }
}
