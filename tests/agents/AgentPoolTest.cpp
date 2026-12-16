#include "TestDsl.hpp"
#include "pike/agents/AgentPool.hpp"

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::test::sse;

frontend::SessionChannel::Options PoolRuntime() {
  frontend::SessionChannel::Options options{
      .spec =
          {
              .session_mode = session::SessionOpenSpec::Mode::kInMemory,
              .provider = "local",
              .model = "local/one",
              .no_tools = true,
              .no_mcp = true,
              .offline = true,
              .no_context_files = true,
              .system_prompt = "pool test",
              .no_skills = true,
              .no_prompt_templates = true,
              .no_themes = true,
          },
  };
  return options;
}

std::string PoolConfig(std::string_view base_url) {
  return R"({"providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
         std::string{base_url} +
         R"(","models":[{"id":"one","context_window":200000},{"id":"two","context_window":200000}]}}})";
}

testing::HttpResponseScript TextResponse(std::string_view text) {
  return StreamBuilder{}
      .AnthropicMessageStart(11)
      .AnthropicText(0, text)
      .Event("content_block_stop", R"({"type":"content_block_stop","index":0})")
      .AnthropicMessageDelta("end_turn", 7)
      .AnthropicMessageStop()
      .Response();
}

testing::HttpResponseScript ToolUseResponse(std::string_view tool_id,
                                            std::string_view tool_name,
                                            std::string_view input_json) {
  const std::array<std::string_view, 1> parts{input_json};
  return StreamBuilder{}
      .AnthropicMessageStart(11)
      .AnthropicToolUse(0, tool_id, tool_name, parts)
      .AnthropicMessageDelta("tool_use", 7)
      .AnthropicMessageStop()
      .Response();
}

const json::Value& ParseHttpBody(std::string_view raw_req, json::Value& doc) {
  const std::size_t sep = raw_req.find("\r\n\r\n");
  REQUIRE(sep != std::string_view::npos);
  doc = ParseJson(raw_req.substr(sep + 4));
  return doc;
}

}  // namespace

TEST_CASE("AgentPool: independent tasks return turns, usage, and text") {
  TempDir dir;
  EventLoop loop;
  std::size_t requests = 0;
  testing::LoopbackHttpServer server{loop, [&](std::string_view) {
                                       ++requests;
                                       return TextResponse("pool-ok");
                                     }};
  REQUIRE(server.ok());

  const std::string config = dir.Path() + "/config.json";
  REQUIRE(TryWriteFile(config, PoolConfig(server.BaseUrl())));
  ScopedEnv config_dir{"PIKE_CONFIG_DIR", dir.Path()};
  ScopedEnv workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  agents::AgentPool pool{loop,
                         {.runtime = PoolRuntime(), .max_concurrency = 2}};
  REQUIRE(pool.Submit({.id = "a", .prompt = "first"}).has_value());
  REQUIRE(pool.Submit({.id = "b", .prompt = "second"}).has_value());
  auto drained = pool.Drain();
  REQUIRE(drained.has_value());
  REQUIRE(drained->size() == 2U);
  for (const auto& result : *drained) {
    CHECK(result.status == agents::AgentStatus::kCompleted);
    CHECK(result.turns == 1U);
    CHECK(result.usage.input == 11);
    CHECK(result.usage.output == 7);
    CHECK(result.usage.total_tokens == 18);
    CHECK(result.text == "pool-ok");
    CHECK(result.error.empty());
  }
  CHECK(requests == 2U);
}

TEST_CASE("AgentPool: bounded concurrency limits simultaneous inference") {
  TempDir dir;
  EventLoop loop;
  std::size_t requests = 0;
  int in_flight = 0;
  int max_in_flight = 0;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view) {
        ++requests;
        ++in_flight;
        max_in_flight = std::max(max_in_flight, in_flight);
        (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{25},
                                      [&] { --in_flight; });
        auto response = TextResponse("bounded");
        response.chunk_delays_ms = {30};
        return response;
      }};
  REQUIRE(server.ok());
  REQUIRE(
      TryWriteFile(dir.Path() + "/config.json", PoolConfig(server.BaseUrl())));
  ScopedEnv config_dir{"PIKE_CONFIG_DIR", dir.Path()};
  ScopedEnv workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  agents::AgentPool pool{loop,
                         {.runtime = PoolRuntime(), .max_concurrency = 2}};
  for (int i = 0; i < 5; ++i) {
    REQUIRE(pool.Submit({.id = std::to_string(i), .prompt = "bounded"})
                .has_value());
  }
  auto drained = pool.Drain();
  REQUIRE(drained.has_value());
  CHECK(drained->size() == 5U);
  CHECK(requests == 5U);
  CHECK(max_in_flight == 2);
}

TEST_CASE(
    "AgentPool: failures are isolated and CancelAll aborts active tasks") {
  TempDir dir;
  EventLoop loop;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view request) -> testing::HttpResponseScript {
        if (request.find("fail-task") != std::string_view::npos) {
          return JsonResponse(
              R"({"type":"error","error":{"type":"api_error","message":"loopback failure"}})",
              500);
        }
        return {.hang = true};
      }};
  REQUIRE(server.ok());
  REQUIRE(
      TryWriteFile(dir.Path() + "/config.json", PoolConfig(server.BaseUrl())));
  ScopedEnv config_dir{"PIKE_CONFIG_DIR", dir.Path()};
  ScopedEnv workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  agents::AgentPool pool{loop,
                         {.runtime = PoolRuntime(), .max_concurrency = 2}};
  REQUIRE(pool.Submit({.id = "failure", .prompt = "fail-task"}).has_value());
  REQUIRE(pool.Submit({.id = "hold-a", .prompt = "hold-task"}).has_value());
  REQUIRE(pool.Submit({.id = "hold-b", .prompt = "hold-task"}).has_value());
  (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{50},
                                [&] { pool.CancelAll(); });

  auto drained = pool.Drain();
  REQUIRE(drained.has_value());
  REQUIRE(drained->size() == 3U);
  const auto failed =
      std::ranges::find(*drained, "failure", &agents::AgentResult::id);
  REQUIRE(failed != drained->end());
  CHECK(failed->status == agents::AgentStatus::kError);
  CHECK(failed->turns == 0U);
  CHECK_FALSE(failed->error.empty());
  for (const auto* id : {"hold-a", "hold-b"}) {
    const auto cancelled =
        std::ranges::find(*drained, id, &agents::AgentResult::id);
    REQUIRE(cancelled != drained->end());
    CHECK(cancelled->status == agents::AgentStatus::kAborted);
  }
}

TEST_CASE(
    "AgentPool: warm_prefix_cache gates siblings until leader finishes turn "
    "1") {
  TempDir dir;
  EventLoop loop;
  std::vector<std::string> request_order;
  int in_flight = 0;
  int in_flight_during_first = 0;
  int max_in_flight_after_first = 0;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (!req.starts_with("POST ")) return JsonResponse("{}", 404);
        ++in_flight;
        const bool is_first = request_order.empty();
        if (is_first) {
          in_flight_during_first = in_flight;
        } else {
          max_in_flight_after_first =
              std::max(max_in_flight_after_first, in_flight);
        }
        request_order.emplace_back(req.find("leader") != std::string_view::npos
                                       ? "leader"
                                       : "sibling");
        (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{25},
                                      [&] { --in_flight; });
        auto response = TextResponse("warmed");
        response.chunk_delays_ms = {30};
        return response;
      }};
  REQUIRE(server.ok());
  REQUIRE(
      TryWriteFile(dir.Path() + "/config.json", PoolConfig(server.BaseUrl())));
  ScopedEnv config_dir{"PIKE_CONFIG_DIR", dir.Path()};
  ScopedEnv workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  agents::AgentPool pool{loop,
                         {.runtime = PoolRuntime(),
                          .max_concurrency = 3,
                          .warm_prefix_cache = true,
                          .warm_timeout = std::chrono::seconds{5}}};
  REQUIRE(pool.Submit({.id = "t0", .prompt = "leader"}).has_value());
  REQUIRE(pool.Submit({.id = "t1", .prompt = "sibling-1"}).has_value());
  REQUIRE(pool.Submit({.id = "t2", .prompt = "sibling-2"}).has_value());
  REQUIRE(pool.Submit({.id = "t3", .prompt = "sibling-3"}).has_value());
  auto drained = pool.Drain();
  REQUIRE(drained.has_value());
  REQUIRE(drained->size() == 4U);
  CHECK(request_order.size() == 4U);
  CHECK(request_order.front() == "leader");
  CHECK(in_flight_during_first == 1);
  CHECK(max_in_flight_after_first >= 2);
  const auto stats = pool.Stats();
  CHECK(stats.warm_leaders_dispatched == 1U);
  CHECK(stats.warm_groups_completed == 1U);
  CHECK(stats.warm_timeouts == 0U);
}

TEST_CASE("AgentPool: warm_prefix_cache timeout fallback releases siblings") {
  TempDir dir;
  EventLoop loop;
  std::size_t requests = 0;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (!req.starts_with("POST ")) return JsonResponse("{}", 404);
        ++requests;
        if (req.find("slow-leader") != std::string_view::npos) {
          auto response = TextResponse("slow-done");
          response.chunk_delays_ms = {120};
          return response;
        }
        return TextResponse("sibling-fast");
      }};
  REQUIRE(server.ok());
  REQUIRE(
      TryWriteFile(dir.Path() + "/config.json", PoolConfig(server.BaseUrl())));
  ScopedEnv config_dir{"PIKE_CONFIG_DIR", dir.Path()};
  ScopedEnv workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  agents::AgentPool pool{loop,
                         {.runtime = PoolRuntime(),
                          .max_concurrency = 2,
                          .warm_prefix_cache = true,
                          .warm_timeout = std::chrono::milliseconds{30}}};
  REQUIRE(pool.Submit({.id = "leader", .prompt = "slow-leader"}).has_value());
  REQUIRE(pool.Submit({.id = "sib", .prompt = "sibling"}).has_value());
  auto drained = pool.Drain();
  REQUIRE(drained.has_value());
  REQUIRE(drained->size() == 2U);
  CHECK(requests == 2U);
  const auto stats = pool.Stats();
  CHECK(stats.warm_leaders_dispatched == 1U);
  CHECK(stats.warm_timeouts == 1U);
}

TEST_CASE(
    "AgentPool: RunReadOnlyFanOut preserves deterministic input order across "
    "concurrent branches") {
  TempDir dir;
  EventLoop loop;
  int in_flight = 0;
  int max_in_flight = 0;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        ++in_flight;
        max_in_flight = std::max(max_in_flight, in_flight);
        std::string answer = "unknown";
        int delay_ms = 0;
        if (req.find("probe-alpha") != std::string_view::npos) {
          answer = "alpha-slow";
          delay_ms = 60;
        } else if (req.find("probe-beta") != std::string_view::npos) {
          answer = "beta-medium";
          delay_ms = 30;
        } else if (req.find("probe-gamma") != std::string_view::npos) {
          answer = "gamma-fast";
          delay_ms = 0;
        } else if (req.find("probe-delta") != std::string_view::npos) {
          answer = "delta-quick";
          delay_ms = 10;
        }
        (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{delay_ms + 5},
                                      [&] { --in_flight; });
        auto response = TextResponse(answer);
        if (delay_ms > 0) response.chunk_delays_ms = {delay_ms};
        return response;
      }};
  REQUIRE(server.ok());
  REQUIRE(
      TryWriteFile(dir.Path() + "/config.json", PoolConfig(server.BaseUrl())));
  ScopedEnv config_dir{"PIKE_CONFIG_DIR", dir.Path()};
  ScopedEnv workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  agents::AgentPool pool{loop,
                         {.runtime = PoolRuntime(), .max_concurrency = 2}};
  auto report = pool.RunReadOnlyFanOut({
      {.id = "alpha", .prompt = "probe-alpha"},
      {.id = "beta", .prompt = "probe-beta"},
      {.id = "gamma", .prompt = "probe-gamma"},
      {.id = "delta", .prompt = "probe-delta"},
  });
  REQUIRE(report.has_value());
  CHECK(max_in_flight <= 2);
  REQUIRE(report->branches.size() == 4U);
  CHECK(report->completed_count == 4U);
  CHECK(report->error_count == 0U);
  CHECK(report->aborted_count == 0U);
  CHECK(report->total_usage.input == 44);
  CHECK(report->total_usage.output == 28);
  CHECK(report->total_usage.total_tokens == 72);

  CHECK(report->branches[0].id == "alpha");
  CHECK(report->branches[0].text == "alpha-slow");
  CHECK(report->branches[1].id == "beta");
  CHECK(report->branches[1].text == "beta-medium");
  CHECK(report->branches[2].id == "gamma");
  CHECK(report->branches[2].text == "gamma-fast");
  CHECK(report->branches[3].id == "delta");
  CHECK(report->branches[3].text == "delta-quick");
}

TEST_CASE(
    "AgentPool: RunReadOnlyFanOut enforces strict read-only tool allowlist") {
  TempDir dir;
  EventLoop loop;
  const std::string probe_path = dir.Path() + "/probe.txt";
  const std::string forbidden_write_path = dir.Path() + "/forbidden.txt";
  REQUIRE(TryWriteFile(probe_path, "secret-marker-42\n"));

  std::vector<std::vector<std::string>> observed_declared_tools;
  bool blocked_mutating_tool_observed = false;
  bool read_tool_output_observed = false;

  testing::LoopbackHttpServer server{
      loop, [&](std::string_view raw_req) -> testing::HttpResponseScript {
        json::Value doc;
        const auto& body = ParseHttpBody(raw_req, doc);
        const auto& tools_arr = RequireArray(body, "tools");
        std::vector<std::string> names;
        for (const auto& entry : tools_arr) {
          const auto name = entry.GetString("name");
          REQUIRE(name.has_value());
          names.emplace_back(*name);
        }
        observed_declared_tools.push_back(std::move(names));

        const std::string_view body_str =
            raw_req.substr(raw_req.find("\r\n\r\n") + 4);
        if (body_str.find("secret-marker-42") != std::string_view::npos) {
          read_tool_output_observed = true;
          return TextResponse("read-verified");
        }
        if (body_str.find("tool_result") != std::string_view::npos &&
            body_str.find("call-write") != std::string_view::npos) {
          if (body_str.find("is_error\":true") != std::string_view::npos ||
              body_str.find("not") != std::string_view::npos ||
              body_str.find("Unknown") != std::string_view::npos ||
              body_str.find("disabled") != std::string_view::npos) {
            blocked_mutating_tool_observed = true;
          }
          return TextResponse("write-blocked");
        }
        if (body_str.find("branch-read") != std::string_view::npos) {
          return ToolUseResponse("call-read", "read",
                                 R"({"path":"probe.txt"})");
        }
        if (body_str.find("branch-write") != std::string_view::npos) {
          return ToolUseResponse(
              "call-write", "write",
              R"({"path":"forbidden.txt","content":"mutated"})");
        }
        return TextResponse("unexpected");
      }};
  REQUIRE(server.ok());
  REQUIRE(
      TryWriteFile(dir.Path() + "/config.json", PoolConfig(server.BaseUrl())));
  ScopedEnv config_dir{"PIKE_CONFIG_DIR", dir.Path()};
  ScopedEnv workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  // Caller supplies permissive/conflicting runtime tool settings;
  // RunReadOnlyFanOut must override them with strict read-only enforcement.
  auto runtime = PoolRuntime();
  runtime.spec.no_tools = true;
  runtime.spec.tools = {"bash", "write", "edit", "read"};
  runtime.spec.codemode = pike::tools::CodemodePolicy::kOn;
  runtime.spec.execution_policy = pike::tools::ExecutionPolicy::FullAccess();

  agents::AgentPool pool{loop,
                         {.runtime = std::move(runtime), .max_concurrency = 2}};
  auto report = pool.RunReadOnlyFanOut({
      {.id = "reader", .prompt = "branch-read"},
      {.id = "writer", .prompt = "branch-write"},
  });
  REQUIRE(report.has_value());
  REQUIRE(report->branches.size() == 2U);
  CHECK(report->completed_count == 2U);
  CHECK(report->branches[0].text == "read-verified");
  CHECK(report->branches[1].text == "write-blocked");
  CHECK(read_tool_output_observed);
  CHECK(blocked_mutating_tool_observed);
  CHECK_FALSE(std::filesystem::exists(forbidden_write_path));

  const std::vector<std::string> expected_sorted{"find", "grep", "read"};
  REQUIRE(observed_declared_tools.size() >= 2U);
  for (const auto& tool_list : observed_declared_tools) {
    auto sorted = tool_list;
    std::sort(sorted.begin(), sorted.end());
    CHECK(sorted == expected_sorted);
  }
  for (const auto& branch : report->branches) {
    auto sorted = branch.active_tools;
    std::sort(sorted.begin(), sorted.end());
    CHECK(sorted == expected_sorted);
  }
}

TEST_CASE(
    "AgentPool: RunReadOnlyFanOut isolates branch failures and timeouts") {
  TempDir dir;
  EventLoop loop;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (req.find("http-fail") != std::string_view::npos) {
          return JsonResponse(
              R"({"type":"error","error":{"type":"api_error","message":"branch http 500"}})",
              500);
        }
        if (req.find("hang-timeout") != std::string_view::npos) {
          return {.hang = true};
        }
        if (req.find("ok-before") != std::string_view::npos) {
          auto resp = TextResponse("before-done");
          resp.chunk_delays_ms = {20};
          return resp;
        }
        return TextResponse("after-done");
      }};
  REQUIRE(server.ok());
  REQUIRE(
      TryWriteFile(dir.Path() + "/config.json", PoolConfig(server.BaseUrl())));
  ScopedEnv config_dir{"PIKE_CONFIG_DIR", dir.Path()};
  ScopedEnv workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  agents::AgentPool pool{loop,
                         {.runtime = PoolRuntime(), .max_concurrency = 4}};
  auto report = pool.RunReadOnlyFanOut(
      {
          {.id = "healthy-before", .prompt = "ok-before"},
          {.id = "failing", .prompt = "http-fail"},
          {.id = "slow-timeout", .prompt = "hang-timeout"},
          {.id = "healthy-after", .prompt = "ok-after"},
      },
      {.branch_timeout = std::chrono::milliseconds{150}});
  REQUIRE(report.has_value());
  REQUIRE(report->branches.size() == 4U);
  CHECK(report->completed_count == 2U);
  CHECK(report->error_count == 2U);
  CHECK(report->aborted_count == 0U);

  CHECK(report->branches[0].id == "healthy-before");
  CHECK(report->branches[0].status == agents::AgentStatus::kCompleted);
  CHECK(report->branches[0].text == "before-done");

  CHECK(report->branches[1].id == "failing");
  CHECK(report->branches[1].status == agents::AgentStatus::kError);
  CHECK_FALSE(report->branches[1].error.empty());

  CHECK(report->branches[2].id == "slow-timeout");
  CHECK(report->branches[2].status == agents::AgentStatus::kError);
  CheckHas(report->branches[2].error, "timed out");

  CHECK(report->branches[3].id == "healthy-after");
  CHECK(report->branches[3].status == agents::AgentStatus::kCompleted);
  CHECK(report->branches[3].text == "after-done");
}

TEST_CASE("AgentPool: FormatExploreSummary bounds per-branch output cleanly") {
  CHECK(agents::FormatExploreSummary(agents::ExploreReport{}) ==
        "Explore summary: 0/0 completed.\n");

  std::string long_body(120, 'x');
  // Place a 3-byte UTF-8 arrow right across a 64-byte truncation split point.
  // With suffix "... [truncated]" (15 chars), keep starts at 64 - 15 = 49.
  long_body.replace(48, 3, "\xE2\x86\x92");

  agents::ExploreReport report{
      .branches =
          {
              {.id = "long",
               .status = agents::AgentStatus::kCompleted,
               .turns = 2,
               .text = "  " + long_body + "  "},
              {.id = "empty",
               .status = agents::AgentStatus::kCompleted,
               .turns = 1,
               .text = "   \n\t  "},
              {.id = "failed",
               .status = agents::AgentStatus::kError,
               .turns = 1,
               .text = "partial finding",
               .error = "upstream 500"},
              {.id = "stopped",
               .status = agents::AgentStatus::kAborted,
               .turns = 0},
          },
      .completed_count = 2,
      .error_count = 1,
      .aborted_count = 1,
  };

  const std::string summary64 = agents::FormatExploreSummary(report, 64);
  CheckHas(summary64, "Explore summary (2/4 completed, 1 failed, 1 aborted):");
  CheckHas(summary64, "- [long] completed (turns=2):\n");
  CheckHas(summary64, "... [truncated]");
  CheckHas(summary64, "- [empty] completed (turns=1):\n(no output)");
  CheckHas(summary64,
           "- [failed] error (turns=1):\nerror: upstream 500\npartial finding");
  CheckHas(summary64, "- [stopped] aborted (turns=0):\naborted");

  // Verify the truncated body for [long] stays strictly within 64 bytes and
  // did not slice inside the 3-byte UTF-8 sequence at offset 48..50.
  const std::string marker = "- [long] completed (turns=2):\n";
  const std::size_t body_start = summary64.find(marker);
  REQUIRE(body_start != std::string::npos);
  const std::size_t body_begin = body_start + marker.size();
  const std::size_t body_end = summary64.find('\n', body_begin);
  REQUIRE(body_end != std::string::npos);
  const std::string_view rendered_long{summary64.data() + body_begin,
                                       body_end - body_begin};
  CHECK(rendered_long.size() <= 64U);
  CHECK(rendered_long.ends_with("... [truncated]"));
  const std::string_view prefix =
      rendered_long.substr(0, rendered_long.size() - 15U);
  CHECK(prefix.size() == 48U);

  // Small cap uses "..." suffix and never exceeds cap.
  const std::string summary16 = agents::FormatExploreSummary(report, 16);
  CheckHas(summary16, "...");
  CheckLacks(summary16, "... [truncated]");

  // Zero cap suppresses branch bodies cleanly without underflow.
  const std::string summary0 = agents::FormatExploreSummary(report, 0);
  CheckHas(summary0, "- [long] completed (turns=2)\n");
  CheckLacks(summary0, "xxxx");
}

TEST_CASE(
    "AgentPool: RunReadOnlyFanOut validates inputs and clamps concurrency") {
  TempDir dir;
  EventLoop loop;
  int in_flight = 0;
  int max_in_flight = 0;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view) -> testing::HttpResponseScript {
        ++in_flight;
        max_in_flight = std::max(max_in_flight, in_flight);
        (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{25},
                                      [&] { --in_flight; });
        auto resp = TextResponse("ok");
        resp.chunk_delays_ms = {30};
        return resp;
      }};
  REQUIRE(server.ok());
  REQUIRE(
      TryWriteFile(dir.Path() + "/config.json", PoolConfig(server.BaseUrl())));
  ScopedEnv config_dir{"PIKE_CONFIG_DIR", dir.Path()};
  ScopedEnv workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  agents::AgentPool pool{loop,
                         {.runtime = PoolRuntime(), .max_concurrency = 2}};

  auto empty_report = pool.RunReadOnlyFanOut({});
  REQUIRE(empty_report.has_value());
  CHECK(empty_report->branches.empty());

  CheckErr(pool.RunReadOnlyFanOut({{.id = "bad", .prompt = ""}}),
           ErrorCode::kInvalidArgument);
  CheckErr(pool.RunReadOnlyFanOut(
               {{.id = "dup", .prompt = "p1"}, {.id = "dup", .prompt = "p2"}}),
           ErrorCode::kAlreadyExists);

  // ExploreOptions.max_concurrency=8 must still clamp to AgentPool's 2.
  auto clamped_report = pool.RunReadOnlyFanOut(
      {
          {.prompt = "first"},
          {.prompt = "second"},
          {.prompt = "third"},
      },
      {.max_concurrency = 8});
  REQUIRE(clamped_report.has_value());
  REQUIRE(clamped_report->branches.size() == 3U);
  CHECK(clamped_report->branches[0].id == "branch-1");
  CHECK(clamped_report->branches[1].id == "branch-2");
  CHECK(clamped_report->branches[2].id == "branch-3");
  CHECK(max_in_flight <= 2);
}
