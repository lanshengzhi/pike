#include "JsonContractChecks.hpp"
#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include <array>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using pike::test::MakeEditArgs;
using pike::test::ToolHarness;
using EditPair = std::pair<std::string_view, std::string_view>;

}  // namespace

TEST_CASE("edit conformance: fuzzy matching, CRLF, and BOM preservation") {
  ToolHarness h;
  struct PositiveCase {
    std::string_view name;
    std::string_view file;
    std::string_view initial;
    std::vector<EditPair> edits;
    std::string_view expected;
  };
  const std::vector<PositiveCase> cases{
      {"trailing whitespace",
       "fuzzy.txt",
       "keep \t\nalpha\nbravo   \ncharlie\n",
       {{"bravo\ncharlie", "BRAVO\nCHARLIE"}},
       "keep \t\nalpha\nBRAVO\nCHARLIE\n"},
      {"smart quotes and dashes",
       "quotes.txt",
       "it\xE2\x80\x99s\xC2\xA0"
       "a \xE2\x80\x94 dash\n",
       {{"it's a - dash", "it is one dash"}},
       "it is one dash\n"},
      {"fullwidth forms and spaces",
       "wide.txt",
       "\xEF\xBD\x90\xEF\xBD\x89\xEF\xBD\x8B\xEF\xBD\x85\xEF\xBC\x9A"
       "\xE3\x80\x80name\n",
       {{"pike: name", "pike name"}},
       "pike name\n"},
      {"CRLF preservation",
       "crlf.txt",
       "a\r\nb\r\nc\r\n",
       {{"b\nc", "B\nC"}},
       "a\r\nB\r\nC\r\n"},
      {"UTF-8 BOM survival",
       "bom.txt",
       "\xEF\xBB\xBFhello\n",
       {{"hello", "bye"}},
       "\xEF\xBB\xBF"
       "bye\n"},
      {"fuzzy rewrite keeps untouched bytes and CRLF",
       "mixed.txt",
       "a\r\nkeep   \r\nb\r\n",
       {{"keep\nb", "KEEP\nB"}},
       "a\r\nKEEP\r\nB\r\n"},
  };
  for (const auto& tc : cases) {
    CAPTURE(tc.name);
    h.Write(tc.file, tc.initial);
    const auto out = h.Call("edit", MakeEditArgs(tc.file, tc.edits), "edit");
    CHECK(out.success == true);
    CHECK(h.ReadDisk(tc.file) == tc.expected);
  }
}

TEST_CASE("edit conformance: rejects invalid edits without modifying files") {
  ToolHarness h;
  struct NegativeCase {
    std::string_view name;
    std::string_view file;
    std::string_view initial;
    std::vector<EditPair> edits;
  };
  const std::vector<NegativeCase> cases{
      {"identical replacement", "nochange.txt", "same\n", {{"same", "same"}}},
      {"missing text single", "missing.txt", "present\n", {{"absent", "x"}}},
      {"missing text batch",
       "missing.txt",
       "present\n",
       {{"present", "x"}, {"absent", "y"}}},
      {"ambiguous text single", "dup.txt", "dup dup\n", {{"dup", "x"}}},
      {"ambiguous text batch",
       "dup.txt",
       "dup dup\n",
       {{"dup", "1"}, {"dup", "2"}}},
      {"overlapping edits",
       "overlap.txt",
       "abcdef\n",
       {{"abc", "X"}, {"cde", "Y"}}},
  };
  for (const auto& tc : cases) {
    CAPTURE(tc.name);
    h.Write(tc.file, tc.initial);
    const auto out = h.Call("edit", MakeEditArgs(tc.file, tc.edits), "edit");
    CHECK(out.success == false);
    CHECK(out.error.code == pike::ErrorCode::kToolExecutionFailed);
    CHECK(h.ReadDisk(tc.file) == tc.initial);
  }
}

TEST_CASE("Built-in tool names and argument schemas use snake_case") {
  ToolHarness h;
  const auto all_names = h.pipeline.AllToolNames();
  REQUIRE(!all_names.empty());
  h.pipeline.SetActiveTools(all_names);

  const auto schemas = h.pipeline.ToolSchemas();
  REQUIRE(!schemas.empty());
  for (const auto& schema : schemas) {
    INFO("tool=" << schema.name);
    CHECK(pike::test::IsSnakeCaseKey(schema.name));
    pike::test::AssertJsonSnakeCase("tool_schema:" + schema.name,
                                    schema.parameters_json,
                                    /*allow_json_schema_keywords=*/true);
  }
}
