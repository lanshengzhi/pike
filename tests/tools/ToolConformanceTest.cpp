#include "JsonContractChecks.hpp"
#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace pike;
using namespace pike::test;
using EditPair = std::pair<std::string_view, std::string_view>;

struct EditCase {
  std::string_view name, file, initial;
  std::vector<EditPair> edits;
  std::optional<std::string_view> expected;
};

}  // namespace

TEST_CASE(
    "edit conformance: fuzzy matching, CRLF, BOM, and invalid-edit rejection") {
  ToolHarness h;
  const std::vector<EditCase> cases{
      {"trailing ws",
       "f.txt",
       "keep \t\nalpha\nbravo   \ncharlie\n",
       {{"bravo\ncharlie", "BRAVO\nCHARLIE"}},
       "keep \t\nalpha\nBRAVO\nCHARLIE\n"},
      {"smart quotes/dashes",
       "q.txt",
       "it\xE2\x80\x99s\xC2\xA0"
       "a \xE2\x80\x94 dash\n",
       {{"it's a - dash", "it is one dash"}},
       "it is one dash\n"},
      {"fullwidth forms",
       "w.txt",
       "\xEF\xBD\x90\xEF\xBD\x89\xEF\xBD\x8B\xEF\xBD\x85\xEF\xBC\x9A"
       "\xE3\x80\x80name\n",
       {{"pike: name", "pike name"}},
       "pike name\n"},
      {"CRLF",
       "c.txt",
       "a\r\nb\r\nc\r\n",
       {{"b\nc", "B\nC"}},
       "a\r\nB\r\nC\r\n"},
      {"UTF-8 BOM",
       "b.txt",
       "\xEF\xBB\xBFhello\n",
       {{"hello", "bye"}},
       "\xEF\xBB\xBF"
       "bye\n"},
      {"fuzzy+CRLF",
       "m.txt",
       "a\r\nkeep   \r\nb\r\n",
       {{"keep\nb", "KEEP\nB"}},
       "a\r\nKEEP\r\nB\r\n"},
      {"identical", "n.txt", "same\n", {{"same", "same"}}, std::nullopt},
      {"missing single",
       "ms.txt",
       "present\n",
       {{"absent", "x"}},
       std::nullopt},
      {"missing batch",
       "mb.txt",
       "present\n",
       {{"present", "x"}, {"absent", "y"}},
       std::nullopt},
      {"ambiguous single", "ds.txt", "dup dup\n", {{"dup", "x"}}, std::nullopt},
      {"ambiguous batch",
       "db.txt",
       "dup dup\n",
       {{"dup", "1"}, {"dup", "2"}},
       std::nullopt},
      {"overlapping",
       "ov.txt",
       "abcdef\n",
       {{"abc", "X"}, {"cde", "Y"}},
       std::nullopt},
  };
  for (const auto& tc : cases) {
    CAPTURE(tc.name);
    h.Write(tc.file, tc.initial);
    const auto out = h.Call("edit", MakeEditArgs(tc.file, tc.edits), "edit");
    CHECK(out.success == tc.expected.has_value());
    if (!tc.expected) CHECK(out.error.code == ErrorCode::kToolExecutionFailed);
    CHECK(h.ReadDisk(tc.file) == tc.expected.value_or(tc.initial));
  }
}

TEST_CASE("Built-in tool names and argument schemas use snake_case") {
  ToolHarness h;
  const auto all = h.pipeline.AllToolNames();
  REQUIRE(!all.empty());
  h.pipeline.SetActiveTools(all);
  const auto schemas = h.pipeline.ToolSchemas();
  REQUIRE(!schemas.empty());
  for (const auto& s : schemas) {
    CAPTURE(s.name);
    CHECK(IsSnakeCaseKey(s.name));
    AssertJsonSnakeCase("tool_schema:" + s.name, s.parameters_json, true);
  }
}
