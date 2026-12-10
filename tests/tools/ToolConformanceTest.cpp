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

TEST_CASE("Default Tool Exposure excludes codemode and allows opt-in") {
  using S = std::vector<std::string>;

  ToolHarness fg;
  CHECK(fg.pipeline.ActiveToolNames() == S{"read", "bash", "edit", "write",
                                           "grep", "find", "ask_user",
                                           "update_todo", "propose_plan"});
  CHECK_FALSE(fg.HasActive("codemode"));
  CHECK_FALSE(FindToolSchema(fg.pipeline, "codemode").has_value());
  CHECK(fg.pipeline.HasTool("codemode"));
  CHECK(FindToolSchema(fg.pipeline, "ask_user").has_value());

  ToolHarness bg{{.bash = {.background_tasks_enabled = true}}};
  CHECK(bg.pipeline.ActiveToolNames() == S{"read", "bash", "bash_stop", "edit",
                                           "write", "grep", "find", "ask_user",
                                           "update_todo", "propose_plan"});
  CHECK_FALSE(bg.HasActive("codemode"));

  ToolHarness via_cli{{.selection = {.cli_tools = S{"+codemode"}}}};
  CHECK(via_cli.HasActive("codemode"));
  const auto cli_schema = FindToolSchema(via_cli.pipeline, "codemode");
  REQUIRE(cli_schema.has_value());
  AssertJsonSnakeCase("tool_schema:codemode", cli_schema->parameters_json,
                      true);

  ToolHarness via_config{
      {.selection = {.settings_default_tools = S{"+codemode"}}}};
  CHECK(via_config.HasActive("codemode"));
  CHECK(FindToolSchema(via_config.pipeline, "codemode").has_value());
}

TEST_CASE("ask_user: validation and non-interactive soft error") {
  ToolHarness h;
  const auto schema = FindToolSchema(h.pipeline, "ask_user");
  REQUIRE(schema.has_value());
  AssertJsonSnakeCase("tool_schema:ask_user", schema->parameters_json, true);

  // Empty questions array rejected.
  const auto empty_q = h.Call("ask_user", R"({"questions":[]})", "au_empty");
  CHECK_FALSE(empty_q.success);
  CHECK(empty_q.error.code == ErrorCode::kToolValidationFailed);

  // Duplicate question IDs rejected.
  const auto dup_q = h.Call("ask_user",
                            R"({"questions":[
        {"id":"q1","header":"H1","question":"First?"},
        {"id":"q1","header":"H2","question":"Second?"}
      ]})",
                            "au_dup");
  CHECK_FALSE(dup_q.success);
  CHECK(dup_q.error.code == ErrorCode::kToolValidationFailed);

  // allow_custom_answer: false with no options rejected.
  const auto unanswerable = h.Call("ask_user",
                                   R"({"questions":[
        {"id":"q1","header":"H1","question":"Pick one","allow_custom_answer":false}
      ]})",
                                   "au_unans");
  CHECK_FALSE(unanswerable.success);
  CHECK(unanswerable.error.code == ErrorCode::kToolValidationFailed);

  // Valid call with no question handler returns immediate soft tool error.
  const auto non_interactive = h.Call("ask_user",
                                      R"({"questions":[
        {"id":"q1","header":"Framework","question":"Which one?",
         "options":[{"label":"Qt","description":"Qt Quick","value":"qt"}],
         "initial_answer":"qt","required":true}
      ]})",
                                      "au_ni");
  CHECK_FALSE(non_interactive.success);
  CHECK(non_interactive.error.code != ErrorCode::kCancelled);
  CHECK(non_interactive.structured_json.has_value());
  CheckHas(*non_interactive.structured_json, "non_interactive");

  // Optional question with min_selections > 0 accepts explicit blank answer
  // `{ question_id, selected_values: [] }` (and whitespace-only custom_text),
  // while still rejecting a partial non-empty selection.
  {
    const StructuredQuestionRequest req{
        .tool_call_id = "au_opt_min",
        .questions = {StructuredQuestionItem{
            .id = "q_opt",
            .header = "Optional",
            .question = "Pick at least two if answering",
            .options =
                {
                    {.label = "A", .description = "Option A", .value = "a"},
                    {.label = "B", .description = "Option B", .value = "b"},
                    {.label = "C", .description = "Option C", .value = "c"},
                },
            .multi_select = true,
            .min_selections = 2U,
            .allow_custom_answer = true,
            .required = false,
        }},
    };

    const StructuredQuestionResponse blank_resp{
        .outcome = StructuredQuestionOutcome::kAnswered,
        .answers = {StructuredQuestionAnswer{
            .question_id = "q_opt",
            .selected_values = {},
        }},
    };
    CHECK(ValidateStructuredQuestionResponse(req, blank_resp).has_value());

    const StructuredQuestionResponse whitespace_resp{
        .outcome = StructuredQuestionOutcome::kAnswered,
        .answers = {StructuredQuestionAnswer{
            .question_id = "q_opt",
            .selected_values = {},
            .custom_text = "   \t ",
        }},
    };
    CHECK(ValidateStructuredQuestionResponse(req, whitespace_resp).has_value());

    const StructuredQuestionResponse partial_resp{
        .outcome = StructuredQuestionOutcome::kAnswered,
        .answers = {StructuredQuestionAnswer{
            .question_id = "q_opt",
            .selected_values = {"a"},
        }},
    };
    const auto partial_status =
        ValidateStructuredQuestionResponse(req, partial_resp);
    CHECK_FALSE(partial_status.has_value());
    CHECK(partial_status.error().code == ErrorCode::kValidationError);

    const StructuredQuestionResponse valid_resp{
        .outcome = StructuredQuestionOutcome::kAnswered,
        .answers = {StructuredQuestionAnswer{
            .question_id = "q_opt",
            .selected_values = {"a", "b"},
        }},
    };
    CHECK(ValidateStructuredQuestionResponse(req, valid_resp).has_value());
  }
}

TEST_CASE(
    "Planning tools: update_todo and propose_plan kModelOnly exposure, "
    "validation, and execution") {
  ToolHarness h;
  REQUIRE(h.HasActive("update_todo"));
  REQUIRE(h.HasActive("propose_plan"));
  const auto todo_schema = FindToolSchema(h.pipeline, "update_todo");
  const auto plan_schema = FindToolSchema(h.pipeline, "propose_plan");
  REQUIRE(todo_schema.has_value());
  REQUIRE(plan_schema.has_value());
  AssertJsonSnakeCase("tool_schema:update_todo", todo_schema->parameters_json,
                      true);
  AssertJsonSnakeCase("tool_schema:propose_plan", plan_schema->parameters_json,
                      true);

  // Stay declared top-level even under codemode.mode == only.
  ToolHarness only_h{{.codemode = {.mode = CodemodeMode::kOnly},
                      .selection = {.implicit_activate_codemode = true}}};
  CHECK(FindToolSchema(only_h.pipeline, "codemode").has_value());
  CHECK(FindToolSchema(only_h.pipeline, "update_todo").has_value());
  CHECK(FindToolSchema(only_h.pipeline, "propose_plan").has_value());
  CHECK_FALSE(FindToolSchema(only_h.pipeline, "read").has_value());

  // Rejected from tool_call wrapper as model-only.
  (void)h.pipeline.ActivateTools(
      std::array<std::string, 1>{std::string{"tool_call"}});
  const auto wrapped_todo = h.Call(
      "tool_call",
      R"({"name":"update_todo","arguments":{"items":[{"text":"a","status":"pending"}]}})",
      "tc_wrap_todo");
  CHECK_FALSE(wrapped_todo.success);
  CHECK(wrapped_todo.error.code == ErrorCode::kToolValidationFailed);
  CHECK(wrapped_todo.error.message.find("model-only") != std::string::npos);

  const auto wrapped_plan = h.Call(
      "tool_call",
      R"({"name":"propose_plan","arguments":{"plan_markdown":"# Plan"}})",
      "tc_wrap_plan");
  CHECK_FALSE(wrapped_plan.success);
  CHECK(wrapped_plan.error.code == ErrorCode::kToolValidationFailed);
  CHECK(wrapped_plan.error.message.find("model-only") != std::string::npos);

  // update_todo validation & execution.
  CHECK_FALSE(h.Call("update_todo",
                     R"({"items":[{"text":"  ","status":"pending"}]})",
                     "t_bad_text")
                  .success);
  CHECK_FALSE(h.Call("update_todo",
                     R"({"items":[{"text":"a","status":"bogus"}]})",
                     "t_bad_status")
                  .success);

  const auto todo_ok = h.Call(
      "update_todo",
      R"({"explanation":"Starting work","items":[{"id":"1","text":"Write tests","status":"in_progress"},{"text":"Ship","status":"pending"}]})",
      "t_ok");
  REQUIRE(todo_ok.success);
  REQUIRE(todo_ok.structured_json.has_value());
  auto todo_doc = json::Parse(*todo_ok.structured_json);
  REQUIRE(todo_doc.has_value());
  CHECK(todo_doc->GetString("kind") == "todo_list");
  CHECK(todo_doc->GetString("explanation") == "Starting work");
  const auto* items = todo_doc->GetArray("items");
  REQUIRE(items != nullptr);
  REQUIRE(items->size() == 2U);
  CHECK((*items)[0].GetString("id") == "1");
  CHECK((*items)[0].GetString("text") == "Write tests");
  CHECK((*items)[0].GetString("status") == "in_progress");
  CHECK_FALSE((*items)[1].Contains("id"));
  CHECK((*items)[1].GetString("text") == "Ship");
  CHECK((*items)[1].GetString("status") == "pending");

  // propose_plan validation & immediate capture-and-settle execution.
  CHECK_FALSE(
      h.Call("propose_plan", R"({"plan_markdown":"   "})", "p_bad").success);
  const auto plan_ok = h.Call(
      "propose_plan",
      R"({"title":"Migration Plan","plan_markdown":"# Plan\n- Step 1\n"})",
      "call_plan_42");
  REQUIRE(plan_ok.success);
  CHECK(plan_ok.content.find("feedback") != std::string::npos);
  REQUIRE(plan_ok.structured_json.has_value());
  auto plan_doc = json::Parse(*plan_ok.structured_json);
  REQUIRE(plan_doc.has_value());
  CHECK(plan_doc->GetString("kind") == "proposed_plan");
  CHECK(plan_doc->GetString("plan_id") == "call_plan_42");
  CHECK(plan_doc->GetString("title") == "Migration Plan");
  CHECK(plan_doc->GetString("plan_markdown") == "# Plan\n- Step 1\n");
}
