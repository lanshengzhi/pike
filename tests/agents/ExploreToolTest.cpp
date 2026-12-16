#include "TestDsl.hpp"
#include "pike/agents/ExploreTool.hpp"

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::test::sse;

namespace explore_tool_test {

frontend::SessionChannel::Options BaseToolRuntimeSpec(std::string cwd) {
  return {
      .spec =
          {
              .session_mode = session::SessionOpenSpec::Mode::kInMemory,
              .cwd = std::move(cwd),
              .provider = "local",
              .model = "local/one",
              .no_tools = true,
              .no_mcp = true,
              .offline = true,
              .no_context_files = true,
              .system_prompt = "explore tool test",
              .no_skills = true,
              .no_prompt_templates = true,
              .no_themes = true,
          },
  };
}

std::string LoopbackProviderConfig(std::string_view base_url) {
  return R"({"providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
         std::string{base_url} +
         R"(","models":[{"id":"one","context_window":200000}]}}})";
}

testing::HttpResponseScript TextResponse(std::string_view text) {
  return StreamBuilder{}
      .AnthropicMessageStart(10)
      .AnthropicText(0, text)
      .Event("content_block_stop", R"({"type":"content_block_stop","index":0})")
      .AnthropicMessageDelta("end_turn", 5)
      .AnthropicMessageStop()
      .Response();
}

testing::HttpResponseScript ToolUseResponse(std::string_view tool_id,
                                            std::string_view tool_name,
                                            std::string_view input_json) {
  const std::array<std::string_view, 1> parts{input_json};
  return StreamBuilder{}
      .AnthropicMessageStart(10)
      .AnthropicToolUse(0, tool_id, tool_name, parts)
      .AnthropicMessageDelta("tool_use", 5)
      .AnthropicMessageStop()
      .Response();
}

}  // namespace explore_tool_test

}  // namespace

TEST_CASE(
    "ExploreTool: registration stays opt-in and preserves default tools") {
  ToolHarness h;
  auto models = ai::ModelRuntime::CreateMock();
  auto tool = agents::MakeExploreParallelTool(h.loop, models);

  CHECK(tool.schema.name == "explore_parallel");
  CHECK(tool.exposure == tools::ToolExposure::kDirect);
  CHECK(tool.read_only);
  CHECK_FALSE(tool.default_active);
  CHECK_FALSE(tool.schema.description.empty());
  CHECK_FALSE(tool.schema.parameters_json.empty());

  const std::vector<std::string> default_active = h.pipeline.ActiveToolNames();
  CHECK(default_active == std::vector<std::string>{"read", "bash", "edit",
                                                   "write", "grep", "find"});

  h.Register(std::move(tool));
  CHECK(h.pipeline.HasTool("explore_parallel"));
  CHECK(h.pipeline.ActiveToolNames() == default_active);
  CHECK_FALSE(FindToolSchema(h.pipeline, "explore_parallel").has_value());

  // Activatable via SetActiveTools.
  std::vector<std::string> activated = default_active;
  activated.emplace_back("explore_parallel");
  h.pipeline.SetActiveTools(activated);
  CHECK(h.HasActive("explore_parallel"));
  CHECK(FindToolSchema(h.pipeline, "explore_parallel").has_value());

  // Resetting tool selection returns it to inactive unless +explore_parallel is
  // specified.
  h.pipeline.ConfigureToolSelection({});
  CHECK(h.pipeline.ActiveToolNames() == default_active);
  CHECK_FALSE(FindToolSchema(h.pipeline, "explore_parallel").has_value());

  // Activatable via +explore_parallel modifier both after and before
  // RegisterTool.
  h.pipeline.ConfigureToolSelection(
      {.cli_tools = std::vector<std::string>{"+explore_parallel"}});
  CHECK(h.HasActive("explore_parallel"));
  CHECK(FindToolSchema(h.pipeline, "explore_parallel").has_value());
  for (const auto& name : default_active) {
    CHECK(h.HasActive(name));
  }

  ToolHarness pre_selected{{.selection = {.cli_tools = std::vector<std::string>{
                                              "+explore_parallel"}}}};
  auto models2 = ai::ModelRuntime::CreateMock();
  pre_selected.Register(
      agents::MakeExploreParallelTool(pre_selected.loop, models2));
  CHECK(pre_selected.HasActive("explore_parallel"));
  CHECK(FindToolSchema(pre_selected.pipeline, "explore_parallel").has_value());
}

TEST_CASE(
    "ExploreTool: executes 3 parallel read-only queries via ToolPipeline and "
    "preserves deterministic order") {
  ToolHarness h;
  h.Write("alpha.txt", "alpha-secret-line\n");
  const std::string forbidden_path = h.Path("forbidden.txt");

  int in_flight = 0;
  int max_in_flight = 0;
  testing::LoopbackHttpServer server{
      h.loop, [&](std::string_view raw_req) -> testing::HttpResponseScript {
        ++in_flight;
        max_in_flight = std::max(max_in_flight, in_flight);
        int delay_ms = 0;
        testing::HttpResponseScript script =
            explore_tool_test::TextResponse("unexpected");

        if (raw_req.find("alpha-secret-line") != std::string_view::npos) {
          script = explore_tool_test::TextResponse("alpha-read-ok");
        } else if (raw_req.find("tool_result") != std::string_view::npos &&
                   raw_req.find("call-write") != std::string_view::npos) {
          script = explore_tool_test::TextResponse("gamma-write-blocked");
        } else if (raw_req.find("query-alpha") != std::string_view::npos) {
          delay_ms = 50;
          script = explore_tool_test::ToolUseResponse(
              "call-read", "read", R"({"path":"alpha.txt"})");
        } else if (raw_req.find("query-beta") != std::string_view::npos) {
          delay_ms = 20;
          script = explore_tool_test::TextResponse("beta-fast-ok");
        } else if (raw_req.find("query-gamma") != std::string_view::npos) {
          delay_ms = 0;
          script = explore_tool_test::ToolUseResponse(
              "call-write", "write",
              R"({"path":"forbidden.txt","content":"should-not-write"})");
        }

        (void)h.loop.ScheduleTimerAfter(std::chrono::milliseconds{delay_ms + 5},
                                        [&] { --in_flight; });
        if (delay_ms > 0) script.chunk_delays_ms = {delay_ms};
        return script;
      }};
  REQUIRE(server.ok());

  const std::string config_dir = h.Path("config");
  WriteFileWithParents(
      config_dir + "/config.json",
      explore_tool_test::LoopbackProviderConfig(server.BaseUrl()));
  ScopedEnv env_cfg{"PIKE_CONFIG_DIR", config_dir};
  ScopedEnv env_ws{"PIKE_WORKSPACE", h.workspace.Path()};
  ScopedEnv env_retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  auto http = HttpClient::Create(h.loop);
  REQUIRE(http.has_value());
  auto models = ai::ModelRuntime::Open(*http, {.cwd = h.workspace.Path(),
                                               .config_dir = config_dir,
                                               .project_trusted = true,
                                               .offline = true});
  REQUIRE(models.has_value());

  h.Register(agents::MakeExploreParallelTool(
      h.loop, *models,
      {.pool_options = {.runtime = explore_tool_test::BaseToolRuntimeSpec(
                            h.workspace.Path()),
                        .max_concurrency = 4},
       .explore_options = {.branch_timeout = std::chrono::seconds{5}}}));
  h.pipeline.ActivateTools(std::array<std::string, 1>{"explore_parallel"});

  const tools::ToolOutcome out = h.Call(
      "explore_parallel",
      R"({"queries":[{"id":"first","prompt":"query-alpha"},{"id":"second","prompt":"query-beta"},{"id":"third","prompt":"query-gamma"}],"max_concurrency":3})");
  CAPTURE(out.content);
  REQUIRE(out.success);
  CHECK(out.name == "explore_parallel");
  CHECK(max_in_flight >= 2);
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(forbidden_path, ec));

  const std::size_t pos_first = out.content.find("- [first] completed");
  const std::size_t pos_second = out.content.find("- [second] completed");
  const std::size_t pos_third = out.content.find("- [third] completed");
  REQUIRE(pos_first != std::string::npos);
  REQUIRE(pos_second != std::string::npos);
  REQUIRE(pos_third != std::string::npos);
  CHECK(pos_first < pos_second);
  CHECK(pos_second < pos_third);

  CheckContainsAll(out.content,
                   {"Explore summary (3/3 completed):", "alpha-read-ok",
                    "beta-fast-ok", "gamma-write-blocked"});
}

TEST_CASE("ExploreTool: executes cleanly with offline CreateMock runtime") {
  ToolHarness h;
  const std::string config_dir = h.Path("config");
  WriteFileWithParents(config_dir + "/config.json", "{}");
  ScopedEnv env_cfg{"PIKE_CONFIG_DIR", config_dir};
  ScopedEnv env_ws{"PIKE_WORKSPACE", h.workspace.Path()};

  auto models = ai::ModelRuntime::CreateMock({
      .hook = [&](const ai::InferenceRequest& req,
                  ai::MockStreamControl ctl) -> ai::MockCancelCallback {
        std::string reply = "mock-default";
        if (!req.messages.empty() && !req.messages.back().content.empty()) {
          reply = "reply:" + req.messages.back().content;
        }
        (void)h.loop.ScheduleTimerAfter(
            std::chrono::milliseconds{5}, [ctl, reply]() {
              ctl.emit(ai::TextDelta{.text = reply});
              ctl.emit(ai::StreamFinished{.reason = ai::FinishReason::kStop});
              ctl.finish(Ok());
            });
        return {};
      },
  });

  h.Register(agents::MakeExploreParallelTool(
      h.loop, models,
      {.pool_options = {
           .runtime =
               {
                   .spec =
                       {
                           .session_mode =
                               session::SessionOpenSpec::Mode::kInMemory,
                           .cwd = h.workspace.Path(),
                           .config_dir = config_dir,
                           .no_context_files = true,
                           .system_prompt = "mock explore",
                           .no_skills = true,
                           .no_prompt_templates = true,
                           .no_themes = true,
                       },
               },
           .max_concurrency = 3}}));
  h.pipeline.ActivateTools(std::array<std::string, 1>{"explore_parallel"});

  const tools::ToolOutcome out = h.Call(
      "explore_parallel",
      R"({"queries":[{"prompt":"inspect one"},{"prompt":"inspect two"},{"prompt":"inspect three"}]})");
  CAPTURE(out.content);
  REQUIRE(out.success);
  CheckContainsAll(out.content,
                   {"Explore summary (3/3 completed):",
                    "- [branch-1] completed (turns=1):\nreply:inspect one",
                    "- [branch-2] completed (turns=1):\nreply:inspect two",
                    "- [branch-3] completed (turns=1):\nreply:inspect three"});
}

TEST_CASE("ExploreTool: validates input JSON and rejects invalid bounds") {
  ToolHarness h;
  std::size_t inference_calls = 0;
  auto models = ai::ModelRuntime::CreateMock({
      .hook = [&](const ai::InferenceRequest&,
                  ai::MockStreamControl ctl) -> ai::MockCancelCallback {
        ++inference_calls;
        ctl.finish(Ok());
        return {};
      },
  });

  h.Register(agents::MakeExploreParallelTool(
      h.loop, models, {.max_queries = 2, .max_chars_per_branch = 200}));
  h.pipeline.ActivateTools(std::array<std::string, 1>{"explore_parallel"});

  const std::array<std::pair<const char*, const char*>, 13> bad_cases{{
      {"empty object", "{}"},
      {"empty queries", R"({"queries":[]})"},
      {"non-array queries", R"({"queries":"oops"})"},
      {"missing prompt", R"({"queries":[{"id":"only-id"}]})"},
      {"empty prompt", R"({"queries":[{"id":"a","prompt":""}]})"},
      {"whitespace prompt", R"({"queries":[{"prompt":"   \t\n"}]})"},
      {"exceeds max_queries",
       R"({"queries":[{"prompt":"p1"},{"prompt":"p2"},{"prompt":"p3"}]})"},
      {"duplicate id",
       R"({"queries":[{"id":"dup","prompt":"p1"},{"id":"dup","prompt":"p2"}]})"},
      {"non-string id", R"({"queries":[{"id":42,"prompt":"p1"}]})"},
      {"zero max_concurrency",
       R"({"queries":[{"prompt":"p1"}],"max_concurrency":0})"},
      {"negative max_concurrency",
       R"({"queries":[{"prompt":"p1"}],"max_concurrency":-2})"},
      {"negative max_chars_per_branch",
       R"({"queries":[{"prompt":"p1"}],"max_chars_per_branch":-1})"},
      {"unknown top-level key",
       R"({"queries":[{"prompt":"p1"}],"extra":true})"},
  }};

  for (std::size_t i = 0; i < bad_cases.size(); ++i) {
    CAPTURE(bad_cases[i].first);
    const tools::ToolOutcome out = h.Call(
        "explore_parallel", bad_cases[i].second, "bad_" + std::to_string(i));
    CHECK_FALSE(out.success);
    CHECK(out.error.code == ErrorCode::kToolExecutionFailed);
    CHECK_FALSE(out.content.empty());
  }
  CHECK(inference_calls == 0U);
}

TEST_CASE(
    "ExploreTool: partial branch failure keeps summary non-error while all "
    "failing marks is_error") {
  ToolHarness h;
  testing::LoopbackHttpServer server{
      h.loop, [&](std::string_view raw_req) -> testing::HttpResponseScript {
        if (raw_req.find("must-fail") != std::string_view::npos) {
          return JsonResponse(
              R"({"type":"error","error":{"type":"api_error","message":"upstream branch error"}})",
              500);
        }
        if (raw_req.find("ok-one") != std::string_view::npos) {
          return explore_tool_test::TextResponse("branch-one-answer");
        }
        return explore_tool_test::TextResponse("branch-three-answer");
      }};
  REQUIRE(server.ok());

  const std::string config_dir = h.Path("config");
  WriteFileWithParents(
      config_dir + "/config.json",
      explore_tool_test::LoopbackProviderConfig(server.BaseUrl()));
  ScopedEnv env_cfg{"PIKE_CONFIG_DIR", config_dir};
  ScopedEnv env_ws{"PIKE_WORKSPACE", h.workspace.Path()};
  ScopedEnv env_retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  auto http = HttpClient::Create(h.loop);
  REQUIRE(http.has_value());
  auto models = ai::ModelRuntime::Open(*http, {.cwd = h.workspace.Path(),
                                               .config_dir = config_dir,
                                               .project_trusted = true,
                                               .offline = true});
  REQUIRE(models.has_value());

  h.Register(agents::MakeExploreParallelTool(
      h.loop, *models,
      {.pool_options = {.runtime = explore_tool_test::BaseToolRuntimeSpec(
                            h.workspace.Path()),
                        .max_concurrency = 3}}));
  h.pipeline.ActivateTools(std::array<std::string, 1>{"explore_parallel"});

  // Partial failure: 2 completed, 1 failed -> success = true with error note.
  const tools::ToolOutcome partial = h.Call(
      "explore_parallel",
      R"({"queries":[{"id":"b1","prompt":"ok-one"},{"id":"b2","prompt":"must-fail"},{"id":"b3","prompt":"ok-three"}],"max_chars_per_branch":64})",
      "partial");
  CAPTURE(partial.content);
  REQUIRE(partial.success);
  CheckContainsAll(partial.content,
                   {"Explore summary (2/3 completed, 1 failed):",
                    "- [b1] completed", "branch-one-answer", "- [b2] error",
                    "error:", "- [b3] completed", "branch-three-answer"});

  // Total failure: 0 completed -> success = false (is_error = true) with
  // formatted summary.
  const tools::ToolOutcome all_bad = h.Call(
      "explore_parallel",
      R"({"queries":[{"id":"f1","prompt":"must-fail"},{"id":"f2","prompt":"must-fail"}]})",
      "all_bad");
  CAPTURE(all_bad.content);
  CHECK_FALSE(all_bad.success);
  CHECK(all_bad.error.code == ErrorCode::kToolExecutionFailed);
  CheckContainsAll(all_bad.content,
                   {"Explore summary (0/2 completed, 2 failed):",
                    "- [f1] error", "- [f2] error"});
}

TEST_CASE("ExploreTool: cancellation aborts in-flight branches cleanly") {
  ToolHarness h;
  const std::string config_dir = h.Path("config");
  WriteFileWithParents(config_dir + "/config.json", "{}");
  ScopedEnv env_cfg{"PIKE_CONFIG_DIR", config_dir};
  ScopedEnv env_ws{"PIKE_WORKSPACE", h.workspace.Path()};

  std::size_t started = 0;
  std::size_t cancelled = 0;
  auto models = ai::ModelRuntime::CreateMock({
      .hook = [&](const ai::InferenceRequest&,
                  ai::MockStreamControl) -> ai::MockCancelCallback {
        ++started;
        return [&cancelled]() { ++cancelled; };
      },
  });

  h.Register(agents::MakeExploreParallelTool(
      h.loop, models,
      {.pool_options = {
           .runtime =
               {
                   .spec =
                       {
                           .session_mode =
                               session::SessionOpenSpec::Mode::kInMemory,
                           .cwd = h.workspace.Path(),
                           .config_dir = config_dir,
                           .no_context_files = true,
                           .system_prompt = "cancel explore",
                           .no_skills = true,
                           .no_prompt_templates = true,
                           .no_themes = true,
                       },
               },
           .max_concurrency = 2}}));
  h.pipeline.ActivateTools(std::array<std::string, 1>{"explore_parallel"});

  const tools::ToolCallRequest req{
      .id = "exp_cancel",
      .name = "explore_parallel",
      .arguments =
          R"({"queries":[{"id":"c1","prompt":"hang 1"},{"id":"c2","prompt":"hang 2"}]})",
  };
  std::optional<std::vector<tools::ToolOutcome>> outcomes;
  const pike::OpId batch_op =
      h.pipeline.StartBatch(std::span<const tools::ToolCallRequest>{&req, 1},
                            [&outcomes](std::vector<tools::ToolOutcome> out) {
                              outcomes = std::move(out);
                            });
  REQUIRE(batch_op != 0);
  (void)h.loop.ScheduleTimerAfter(std::chrono::milliseconds{20},
                                  [&] { (void)h.pipeline.Cancel(batch_op); });
  const Status pumped =
      h.loop.RunUntil(batch_op, EventLoop::Now() + std::chrono::seconds{5});
  REQUIRE(pumped.has_value());
  REQUIRE(outcomes.has_value());
  REQUIRE(outcomes->size() == 1U);
  CHECK_FALSE(outcomes->front().success);
  CHECK(outcomes->front().error.code == ErrorCode::kCancelled);
  CHECK(started == 2U);
  CHECK(cancelled == 2U);
}
