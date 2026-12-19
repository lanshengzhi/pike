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
      {"lone CR before leading LF replacement",
       "cr_ins.txt",
       "a\rb\nc\n",
       {{"b", "\nB"}},
       "a\r\n\nB\nc\n"},
      {"lone CR before deleted range followed by LF",
       "cr_del.txt",
       "a\rX\nb\n",
       {{"X", ""}},
       "a\r\n\nb\n"},
      {"lone CR before CRLF-line leading LF replacement",
       "cr_crlf.txt",
       "a\rb\r\nc\r\n",
       {{"b", "\nB"}},
       "a\r\r\nB\r\nc\r\n"},
      {"classic Mac CR-only file edit",
       "cr_mac.txt",
       "a\rb\rc",
       {{"b", "B1\nB2"}},
       "a\rB1\rB2\rc"},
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
      {"indent shift block",
       "ind.cpp",
       "void f() {\n    if (ok) {\n      run();\n    }\n}\n",
       {{"  if (ok) {\n    run();\n  }", "  if (ready) {\n    go();\n  }"}},
       "void f() {\n    if (ready) {\n      go();\n    }\n}\n"},
      {"indent shift tab+CRLF",
       "tab.cpp",
       "fn() {\r\n\talpha();\r\n\tbeta();\r\n}\r\n",
       {{"  alpha();\n  beta();", "  alpha();\n  gamma();"}},
       "fn() {\r\n\talpha();\r\n\tgamma();\r\n}\r\n"},
      {"indent shift ambiguous rejected",
       "ind_amb.cpp",
       "void a() {\n    foo();\n    bar();\n}\nvoid b() {\n  foo();\n  "
       "bar();\n}\n",
       {{"      foo();\n      bar();", "      baz();\n      qux();"}},
       std::nullopt},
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

  SUBCASE("anchored read line edits use whole-file snapshot") {
    const std::string path = "anchored.cpp";
    h.Write(path, "alpha\nbeta\ngamma\ndelta\n");
    const auto read =
        h.Call("read", R"({"path":"anchored.cpp","anchored":true})", "read");
    REQUIRE(read.success);
    CheckContainsAll(read.content, {"Anchored file: anchored.cpp (snapshot ",
                                    "1\talpha\n", "2\tbeta\n"});
    const std::string marker = "(snapshot ";
    const auto begin = read.content.find(marker);
    REQUIRE(begin != std::string::npos);
    const auto end = read.content.find(')', begin + marker.size());
    REQUIRE(end != std::string::npos);
    const std::string snapshot =
        read.content.substr(begin + marker.size(), end - begin - marker.size());
    CHECK(snapshot.size() == 16U);

    const std::string edit_args =
        R"({"path":"anchored.cpp","snapshot":")" + snapshot +
        R"(","line_edits":[{"start_line":2,"end_line":3,"new_text":"BETA\nGAMMA"},{"start_line":4,"new_text":""}]})";
    const auto edited = h.Call("edit", edit_args, "edit");
    REQUIRE(edited.success);
    CHECK(h.ReadDisk(path) == "alpha\nBETA\nGAMMA\n");

    const auto stale = h.Call("edit", edit_args, "edit");
    CHECK_FALSE(stale.success);
    CHECK(stale.error.code == ErrorCode::kToolExecutionFailed);
    CheckContainsAll(stale.error.message, {"snapshot mismatch"});
    CHECK(h.ReadDisk(path) == "alpha\nBETA\nGAMMA\n");

    const auto missing_snapshot = h.Call(
        "edit",
        R"({"path":"anchored.cpp","line_edits":[{"start_line":1,"new_text":"x"}]})");
    CHECK_FALSE(missing_snapshot.success);
    CHECK(missing_snapshot.error.code == ErrorCode::kToolValidationFailed);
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

TEST_CASE("Default Tool Exposure includes codemode and allows opt-out") {
  using S = std::vector<std::string>;

  ToolHarness fg;
  CHECK(fg.pipeline.ActiveToolNames() ==
        S{"read", "bash", "edit", "write", "grep", "find", "codemode"});
  CHECK(fg.HasActive("codemode"));
  const auto def_schema = FindToolSchema(fg.pipeline, "codemode");
  REQUIRE(def_schema.has_value());
  AssertJsonSnakeCase("tool_schema:codemode", def_schema->parameters_json,
                      true);
  CHECK(fg.pipeline.HasTool("codemode"));
  CHECK_FALSE(fg.pipeline.HasTool("ask_user"));
  CHECK_FALSE(fg.pipeline.HasTool("update_todo"));
  CHECK_FALSE(fg.pipeline.HasTool("propose_plan"));
  CHECK_FALSE(fg.pipeline.HasTool("bash_stop"));

  ToolHarness opt_out_cli{{.selection = {.cli_tools = S{"-codemode"}}}};
  CHECK_FALSE(opt_out_cli.HasActive("codemode"));
  CHECK_FALSE(FindToolSchema(opt_out_cli.pipeline, "codemode").has_value());

  ToolHarness explicit_cli{{.selection = {.cli_tools = S{"read", "bash"}}}};
  CHECK_FALSE(explicit_cli.HasActive("codemode"));
  CHECK_FALSE(FindToolSchema(explicit_cli.pipeline, "codemode").has_value());

  ToolHarness via_config{
      {.selection = {.settings_default_tools = S{"-codemode"}}}};
  CHECK_FALSE(via_config.HasActive("codemode"));
  CHECK_FALSE(FindToolSchema(via_config.pipeline, "codemode").has_value());
}
