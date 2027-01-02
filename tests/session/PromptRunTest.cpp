#include "ImageTestData.hpp"
#include "TestDsl.hpp"
#include "pike/support/MediaBlobStore.hpp"

#include <algorithm>
#include <string>
#include <unistd.h>
#include <variant>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;
using namespace std::chrono_literals;

bool HasImage(const InferenceRequest& request) {
  return std::ranges::any_of(request.messages, [](const auto& message) {
    return std::ranges::any_of(message.content_blocks, [](const auto& block) {
      return std::holds_alternative<ImageBlock>(block);
    });
  });
}

RecoveryConfig FastRec(std::chrono::milliseconds base,
                       std::chrono::milliseconds tick,
                       std::uint32_t retries = 2,
                       std::uint32_t compactions = 2) {
  return {.max_retries = retries,
          .max_compactions = compactions,
          .base_retry_delay = base,
          .max_retry_delay = base * 4,
          .countdown_tick = tick};
}

}  // namespace

TEST_CASE("PromptRun: multi-turn loop, error survival, and bash framing") {
  SUBCASE("reads, edits, persists details_json, and streams deltas") {
    SessionHarness h{
        {.turns =
             {ToolTurn(
                  {TextDelta{"Checking."},
                   MakeToolCall("c1", "read", R"({"path":"target.txt"})")}),
              ToolTurn({MakeToolCall(
                  "c2", "edit",
                  R"({"path":"target.txt","edits":[{"old_text":"before","new_text":"after"}]})")}),
              TextTurn("Updated target.")}},
        "s-loop",
        {}};
    WriteFile(h.workspace.Path() + "/target.txt", "before\n");
    std::string streamed;
    auto sub = OnPatch<AssistantTextDelta>(
        h.coordinator, [&](const auto& d) { streamed += d.text; });
    REQUIRE(h.Prompt("update").has_value());
    sub.Reset();
    CHECK(ReadFile(h.workspace.Path() + "/target.txt") == "after\n");
    CHECK(LastAssistantText(h.Snapshot()) == "Updated target.");
    CHECK(streamed.find("Updated target.") != std::string::npos);
    const auto* tr = h.FindTool("c1");
    REQUIRE(tr != nullptr);
    CHECK_FALSE(tr->details_json.empty());
    CHECK(tr->details_json.find("\"file_identity\"") != std::string::npos);
    CHECK(tr->details_json.find("before") == std::string::npos);
  }

  SUBCASE("tool failures feed back, provider errors fail, and bash framing") {
    SessionHarness ok{
        {.turns = {ToolTurn({MakeToolCall("bad", "read",
                                          R"({"path":"missing.txt"})"),
                             MakeToolCall("sh_fail", "bash",
                                          R"({"command":"echo oops; exit 3"})"),
                             MakeToolCall("sh_bad", "bash",
                                          R"({"command":"   "})")}),
                   TextTurn("handled error")}},
        "s-tfail"};
    REQUIRE(ok.Prompt("read missing").has_value());
    CHECK(LastAssistantText(ok.Snapshot()) == "handled error");
    const auto* fail = ok.FindTool("sh_fail");
    const auto* bad = ok.FindTool("sh_bad");
    REQUIRE(fail != nullptr);
    REQUIRE(bad != nullptr);
    CHECK_FALSE(fail->success);
    CHECK(fail->content == "oops\nCommand exited with code 3");
    CHECK(fail->content.find("Error[") == std::string::npos);
    CHECK(fail->error_code == "SubprocessFailed");
    CHECK(fail->details_json.find("oops") == std::string::npos);
    const auto fdet = ParseJson(fail->details_json);
    CHECK_FALSE(fdet.Contains("output"));
    CHECK(fdet.GetString("execution_stop") == "exited");
    CHECK(fdet.GetInt64("exit_code") == 3);
    CHECK_FALSE(bad->success);
    CHECK(bad->content.starts_with("Error[InvalidArgument]: "));
    CHECK(bad->error_code == "InvalidArgument");

    SessionHarness err{
        {.turns = {ErrorTurn(ErrorCode::kAuthError, "bad key")}}, "s-aerr", {}};
    CheckErr(err.Prompt("hi"), ErrorCode::kAuthError);
  }
}

TEST_CASE("PromptRun: a warm cache cannot hide a same-size replacement") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;
  TempSessionDir sessions;
  TempDir data;
  const std::string original = MakeMinimalPng(2, 3);
  const std::string replacement = MakeMinimalPng(3, 2);
  REQUIRE(original.size() == replacement.size());
  REQUIRE(original != replacement);
  const std::string path = ws.Path() + "/pic.png";
  WriteFile(path, original);

  auto rt = ModelRuntime::CreateMock(
      {.turns = {TextTurn("first"), TextTurn("second")}});
  const SessionCoordinator::Config config{.model = "mock",
                                          .data_dir = data.Path()};
  auto coord = OpenDurableSession(
      loop, rt, pipe, SessionOpenSpec::New("", sessions.path()), config);
  const SubmitPrompt prompt{.prompt = "inspect",
                            .attachments = {{.path = path}}};
  REQUIRE(SubmitPromptAndWait(loop, *coord, prompt).has_value());
  REQUIRE(rt.Inference().RecordedRequests().size() == 1U);
  REQUIRE(HasImage(rt.Inference().RecordedRequests().back()));
  const auto* record = FindRecord<UserPromptRecord>(
      coord->Snapshot(),
      [](const auto& user) { return !user.attachments.empty(); });
  REQUIRE(record != nullptr);
  const std::string digest =
      std::get<UserPromptRecord>(*record->record).attachments.front().sha256;
  const auto blob = MediaBlobStore{data.Path()}.BlobPath(digest);
  REQUIRE(blob.has_value());
  WriteFile(*blob, replacement);

  REQUIRE(PromptSync(loop, *coord, "follow up").has_value());
  REQUIRE(rt.Inference().RecordedRequests().size() == 2U);
  CHECK_FALSE(HasImage(rt.Inference().RecordedRequests().back()));
}

TEST_CASE("PromptRun: interleaved blocks, vision gate, and shell env") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;
  WriteFile(ws.Path() + "/pic.png", MakeMinimalPng(2, 2));

  SUBCASE("preserves interleaved blocks and thought signatures") {
    SessionTestFixture::Run run{
        loop,
        pipe,
        {.turns = {ToolTurn(
                       {ReasoningDelta{"T1"}, ThinkingSignature{"sig1"},
                        TextDelta{"P1"},
                        ToolCallDelta{0, "c1", "bash", R"({"command":"true"})"},
                        ReasoningDelta{"T2"}, ThinkingSignature{"sig2"},
                        TextDelta{"P2"},
                        ToolCallDelta{1, "c2", "bash", R"({"command":"true"})"},
                        MakeToolCall("c1", "bash", R"({"command":"true"})"),
                        MakeToolCall("c2", "bash", R"({"command":"true"})")}),
                   TextTurn("done")}},
        "s-interleaved",
        {.model = "gemini"}};
    REQUIRE(PromptSync(loop, run.coordinator, "go").has_value());
    const auto* e = FindRecord<AssistantTurnRecord>(
        run.coordinator.Snapshot(), [](const auto&) { return true; });
    REQUIRE(e != nullptr);
    const auto& first = std::get<AssistantTurnRecord>(*e->record);
    REQUIRE(first.blocks.size() == 6);
    REQUIRE(first.tool_calls.size() == 2);
    CHECK(first.tool_calls[0].thought_signature == "sig1");
    CHECK(first.tool_calls[1].thought_signature == "sig2");
    CHECK(run.models.Inference().RecordedRequests()[1].messages[1].blocks ==
          first.blocks);
  }

  SUBCASE("publishes live AssistantToolCallDelta patches before turn commit") {
    SessionTestFixture::Run run{
        loop,
        pipe,
        {.turns = {ToolTurn({ToolCallDelta{0, "c_live", "bash", R"({"com)"},
                             ToolCallDelta{0, "", "", R"(mand":"true"})"},
                             MakeToolCall("c_live", "bash",
                                          R"({"command":"true"})")}),
                   TextTurn("done")}},
        "s-live-tcd",
        {.model = "mock"}};
    std::vector<AssistantToolCallDelta> deltas;
    bool saw_before_commit = false;
    bool committed = false;
    auto sub = run.coordinator.Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
        if (const auto* d = std::get_if<AssistantToolCallDelta>(&p->payload)) {
          deltas.push_back(*d);
          if (!committed) saw_before_commit = true;
        } else if (const auto* r = std::get_if<RecordAppended>(&p->payload)) {
          if (std::holds_alternative<AssistantTurnRecord>(r->record)) {
            committed = true;
          }
        }
      }
    });
    REQUIRE(PromptSync(loop, run.coordinator, "run").has_value());
    REQUIRE(deltas.size() == 2U);
    CHECK(saw_before_commit);
    CHECK(deltas[0].id == "c_live");
    CHECK(deltas[0].name == "bash");
    CHECK(deltas[0].arguments_delta == R"({"com)");
    CHECK(deltas[1].arguments_delta == R"(mand":"true"})");
    CHECK(run.coordinator.Snapshot().streaming_tool_calls.empty());
  }

  SUBCASE("vision gate filters images per-model while persisting tool result") {
    struct Case {
      const char* name;
      std::string model;
      std::vector<ModelInfo> models;
      bool expect_img_in_request;
    };
    const Case kCases[] = {
        {"text_only_declared",
         "text-only",
         {{.id = "text-only",
           .provider = "mock",
           .input_modalities = {InputModality::kText},
           .input_modalities_provenance = MetadataProvenance::kDeclared}},
         false},
        {"unknown_passthrough", "unknown", {}, true},
        {"vision",
         "vis",
         {{.id = "vis",
           .provider = "mock",
           .input_modalities = {InputModality::kText, InputModality::kImage},
           .input_modalities_provenance = MetadataProvenance::kDeclared}},
         true},
    };
    for (const auto& tc : kCases) {
      CAPTURE(tc.name);
      SessionTestFixture::Run run{
          loop,
          pipe,
          {.turns = {ToolTurn({MakeToolCall("img", "read",
                                            R"({"path":"pic.png"})")}),
                     TextTurn("ok")},
           .models = tc.models},
          "s-vis",
          {.model = tc.model}};
      REQUIRE(PromptSync(loop, run.coordinator, "see").has_value());
      const auto* rec = FindToolRecord(run.coordinator.Snapshot(), "img");
      REQUIRE(rec != nullptr);
      CHECK(rec->success);
      REQUIRE(run.models.Inference().RecordedRequests().size() == 2);
      CHECK(HasImage(run.models.Inference().RecordedRequests().back()) ==
            tc.expect_img_in_request);
    }
  }

  SUBCASE("model bash gets session env while operator bash strips it") {
    SessionTestFixture::Run run{
        loop,
        pipe,
        {.turns =
             {ToolTurn({MakeToolCall(
                  "env", "bash",
                  R"({"command":"printf '%s|%s' \"$PIKE_SESSION_ID\" \"$PIKE_MODEL\""})")}),
              TextTurn("ok")}},
        "s-env",
        {.model = "mock-model"}};
    REQUIRE(PromptSync(loop, run.coordinator, "check").has_value());
    const auto* rec = FindToolRecord(run.coordinator.Snapshot(), "env");
    REQUIRE(rec != nullptr);
    CHECK(rec->content == "s-env|mock-model");

    const ScopedEnv sid{"PIKE_SESSION_ID", "leaked"},
        mod{"PIKE_MODEL", "leaked"};
    SessionTestFixture::Run ub{
        loop,
        pipe,
        {},
        "s-user-bash",
        {.model = "mock-model", .user_bash_working_directory = ws.Path()}};
    REQUIRE(SubmitUserBashAndWait(
                loop, ub.coordinator,
                RunUserBash{
                    .command =
                        R"(printf '[%s|%s]' "$PIKE_SESSION_ID" "$PIKE_MODEL")",
                    .exclude_from_context = true})
                .has_value());
    CHECK(FindRecord<UserBashRecord>(
              ub.coordinator.Snapshot(),
              [](const auto& c) { return c.output == "[|]"; }) != nullptr);
  }
}

TEST_CASE(
    "PromptRun: immutable genesis, tool_search activation and reload deltas") {
  SUBCASE(
      "tool_search promotes a direct call across resume and branch "
      "switches") {
    EventLoop loop;
    TempDir ws;
    TempSessionDir sdir;
    const std::string order_schema =
        R"({"type":"object","properties":{"order_id":{"type":"integer"}},"required":["order_id"],"additionalProperties":false})";
    auto mk_ord = [&] {
      return DynamicTool{
          .schema = {.name = "mcp__t3-code__lookup_order",
                     .description = "Look up a customer order by ID",
                     .parameters_json = order_schema},
          .exposure = ToolExposure::kDeferred,
          .read_only = true,
          .start = [](const ToolCallRequest& req, auto done) -> AsyncOp {
            done(DynamicToolResult{.content = "order:" + req.arguments});
            return {};
          },
      };
    };
    auto has_t = [](const std::vector<ToolSchema>& ts, std::string_view n) {
      return std::ranges::any_of(ts,
                                 [&](const auto& t) { return t.name == n; });
    };
    const ToolPipeline::Config order_config{
        .workspace_root = ws.Path(),
        .selection = {.cli_tools = std::vector<std::string>{"read", "bash",
                                                            "tool_search"}}};
    ToolPipeline pipe{loop, order_config};
    REQUIRE(pipe.RegisterTool(mk_ord()).has_value());
    auto rt = ModelRuntime::CreateMock(
        {.turns = {ToolTurn({MakeToolCall("ts", "tool_search",
                                          R"({"query":"customer order"})")}),
                   ToolTurn({MakeToolCall("ord", "mcp__t3-code__lookup_order",
                                          R"({"order_id":42})")}),
                   TextTurn("done 1")}});
    auto c = OpenDurableSession(loop, rt, pipe,
                                SessionOpenSpec::New("ctx-delta", sdir.path()),
                                {.model = "mock-model"});
    CHECK_FALSE(c->Snapshot().has_committed_genesis);

    std::vector<ActiveToolExecution> started_tools;
    auto sub = c->Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* patch = std::get_if<ReadModelPatch>(&ev)) {
        if (const auto* started = std::get_if<ToolStarted>(&patch->payload)) {
          started_tools.push_back(started->tool);
        }
      }
    });

    REQUIRE(PromptSync(loop, *c, "find").has_value());
    CHECK(c->Snapshot().has_committed_genesis);

    const auto& reqs = rt.Inference().RecordedRequests();
    REQUIRE(reqs.size() == 3U);
    CHECK_FALSE(has_t(reqs[0].tools, "mcp__t3-code__lookup_order"));
    CHECK(has_t(reqs[1].tools, "mcp__t3-code__lookup_order"));
    CHECK(reqs[1].tools == reqs[2].tools);
    CHECK(reqs[1].tool_prefix_key == reqs[0].cache.routing_key);
    CHECK(reqs[1].tool_additions.size() == 1);
    CHECK(reqs[2].tool_additions == reqs[1].tool_additions);
    for (const auto& req : reqs) {
      CHECK(req.system == reqs[0].system);
      CHECK(has_t(req.tools, "tool_search"));
      CHECK_FALSE(has_t(req.tools, "tool_call"));
    }

    REQUIRE(started_tools.size() == 2U);
    CHECK(started_tools[1].tool_call_id == "ord");
    CHECK(started_tools[1].tool_name == "mcp__t3-code__lookup_order");
    CHECK(started_tools[1].arguments_json == R"({"order_id":42})");
    const auto* ord_rec = FindToolRecord(c->Snapshot(), "ord");
    REQUIRE(ord_rec != nullptr);
    CHECK(ord_rec->success);
    CHECK(ord_rec->tool_name == "mcp__t3-code__lookup_order");
    CHECK(ord_rec->arguments_json == R"({"order_id":42})");
    CHECK(ord_rec->content == R"(order:{"order_id":42})");

    const std::string tip = c->Snapshot().active_cursor,
                      loc = c->Snapshot().session_locator;
    const auto restored_tools = reqs[1].tools;
    const std::string restored_key = reqs[1].cache.routing_key;
    sub.Reset();
    c.reset();

    ToolPipeline rp{loop, order_config};
    auto rrt = ModelRuntime::CreateMock(
        {.turns = {TextTurn("resumed"), TextTurn("restored"),
                   TextTurn("summary"), TextTurn("after compaction")}});
    auto rc = OpenDurableSession(loop, rrt, rp,
                                 SessionOpenSpec::Open(loc, sdir.path()));
    CHECK(rc->Snapshot().has_committed_genesis);

    REQUIRE(rp.RegisterTool(mk_ord()).has_value());
    REQUIRE(PromptSync(loop, *rc, "on resumed").has_value());
    CHECK(rrt.Inference().RecordedRequests().back().tools == restored_tools);
    CHECK(rrt.Inference().RecordedRequests().back().cache.routing_key ==
          restored_key);

    // Switching to empty root clears active-branch genesis until turn 1 commits
    // a new genesis; switching back restores has_committed_genesis.
    REQUIRE(rc->Submit(SwitchBranch{.record_id = ""}).has_value());
    CHECK_FALSE(rc->Snapshot().has_committed_genesis);
    CHECK_FALSE(has_t(rp.ToolSchemas(), "mcp__t3-code__lookup_order"));
    REQUIRE(rc->Submit(SwitchBranch{.record_id = tip}).has_value());
    CHECK(rc->Snapshot().has_committed_genesis);
    REQUIRE(PromptSync(loop, *rc, "back on original").has_value());
    CHECK(rrt.Inference().RecordedRequests().back().tools == restored_tools);
    CHECK(rrt.Inference().RecordedRequests().back().cache.routing_key ==
          restored_key);
    REQUIRE(SubmitAndWaitPatch<CompactionFinished>(
                loop, *rc, SessionCommand{CompactSession{}})
                .has_value());
    REQUIRE(PromptSync(loop, *rc, "after compaction").has_value());
    CHECK(rrt.Inference().RecordedRequests().back().tools == restored_tools);
    REQUIRE(rc->Submit(ForkSession{}).has_value());
    CHECK(rp.ToolSchemas() == restored_tools);
    rc.reset();

    ToolPipeline restricted{
        loop,
        {.workspace_root = ws.Path(),
         .selection = {.no_builtin_tools = true,
                       .exclude_tools = {"mcp__t3-code__*"}}}};
    REQUIRE(restricted.RegisterTool(mk_ord()).has_value());
    auto filtered_rt =
        ModelRuntime::CreateMock({.turns = {TextTurn("filtered")}});
    auto filtered = OpenDurableSession(loop, filtered_rt, restricted,
                                       SessionOpenSpec::Open(loc, sdir.path()));
    REQUIRE(PromptSync(loop, *filtered, "filtered").has_value());
    const auto& filtered_request =
        filtered_rt.Inference().RecordedRequests().back();
    CHECK(filtered_request.tools.empty());
    CHECK(filtered_request.tool_additions.empty());
  }

  SUBCASE("resource reload delivers changed/removed sections via deltas") {
    TempDir cd;
    SessionTestFixture f;
    WriteFileWithParents(f.workspace.Path() + "/AGENTS.md",
                         "STABLE_RULES_DO_NOT_REDUMP\n");
    const std::string ap = f.workspace.Path() + "/.pike/APPEND_SYSTEM.md";
    WriteFileWithParents(ap, "APPEND_V1\n");
    SessionTestFixture::Run run{
        f.loop,
        f.pipeline,
        {.turns = {TextTurn("initial"), TextTurn("updated"),
                   TextTurn("removed"), TextTurn("steady")}},
        "s-reload",
        {.model = "mock-model",
         .resources =
             config::ResourceLoaderOptions{.cwd = f.workspace.Path(),
                                           .config_dir = cd.Path(),
                                           .project_trust_override = true}}};
    auto& c = run.coordinator;
    REQUIRE(PromptSync(f.loop, c, "initial").has_value());
    WriteFile(ap, "APPEND_V2\n");
    REQUIRE(c.Submit(ReloadResources{}).has_value());
    REQUIRE(PromptSync(f.loop, c, "t2").has_value());
    REQUIRE(::unlink(ap.c_str()) == 0);
    REQUIRE(c.Submit(ReloadResources{}).has_value());
    REQUIRE(PromptSync(f.loop, c, "t3").has_value());
    REQUIRE(c.Submit(ReloadResources{}).has_value());
    REQUIRE(PromptSync(f.loop, c, "t4").has_value());

    const auto reqs = run.models.Inference().RecordedRequests();
    REQUIRE(reqs.size() == 4);
    CheckContainsAll(reqs[0].system,
                     {"STABLE_RULES_DO_NOT_REDUMP", "APPEND_V1"});
    for (std::size_t i = 1; i < 4; ++i) {
      CAPTURE(i);
      CHECK(reqs[i].system == reqs[0].system);
    }
    REQUIRE(reqs[1].messages.size() == reqs[0].messages.size() + 3);
    CHECK(reqs[1].messages[0] == reqs[0].messages[0]);
    CHECK(reqs[1].messages[2].content.find("APPEND_V2") != std::string::npos);
    CHECK(reqs[1].messages[2].content.find("STABLE_RULES_DO_NOT_REDUMP") ==
          std::string::npos);

    auto chk_pref = [&](std::size_t a, std::size_t b, std::size_t delta) {
      REQUIRE(reqs[b].messages.size() == reqs[a].messages.size() + delta);
      for (std::size_t i = 0; i < reqs[a].messages.size(); ++i) {
        CAPTURE(b);
        CAPTURE(i);
        CHECK(reqs[b].messages[i] == reqs[a].messages[i]);
      }
    };
    chk_pref(1, 2, 3);
    CHECK_FALSE(reqs[2].messages[5].content.empty());
    CheckContainsNone(reqs[2].messages[5].content,
                      {"STABLE_RULES_DO_NOT_REDUMP", "APPEND_V2"});
    chk_pref(2, 3, 2);
  }
}

TEST_CASE("PromptRun recovery: retry backoff, transient codes, interrupt") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  SUBCASE("rate-limit retry skips tools; partial output never retries") {
    Error rl = MakeError(ErrorCode::kRateLimited, "slow down");
    rl.retry_after_ms = 25;
    SessionCoordinator::Config cfg{.model = "mock-model",
                                   .recovery = FastRec(1ms, 5ms)};
    SessionTestFixture::Run run{
        loop,
        pipe,
        {.turns = {ToolTurn({BashCall("c1", "printf x >> side.txt")}),
                   {.terminal_error = rl},
                   TextTurn("recovered")}},
        "s-retry",
        cfg};
    StreamRecorder rec{run.coordinator};
    const auto t0 = EventLoop::Now();
    REQUIRE(PromptSync(loop, run.coordinator, "go").has_value());
    rec.Reset();
    CHECK(EventLoop::Now() - t0 >= 25ms);
    CHECK(ReadFile(ws.Path() + "/side.txt") == "x");
    CHECK(LastAssistantText(run.coordinator.Snapshot()) == "recovered");
    CHECK(CountPatches<RecoveryRetryScheduled>(rec.Captured().patches) == 1);
    CHECK(CountPatches<RecoveryRetryCountdown>(rec.Captured().patches) >= 1);
    CHECK(CountPatches<RecoveryRetryStarted>(rec.Captured().patches) == 1);

    SessionTestFixture::Run part{
        loop,
        pipe,
        {.turns = {{.events = {TextDelta{"partial"}}, .terminal_error = rl},
                   TextTurn("must not run")}},
        "s-partial",
        cfg};
    CHECK_FALSE(PromptSync(loop, part.coordinator, "go").has_value());
    CHECK(part.models.Inference().RecordedRequests().size() == 1);
  }

  SUBCASE("backoff clamping, transient vs non-transient, backoff interrupt") {
    MockScript exp;
    for (int i = 0; i < 4; ++i)
      exp.turns.push_back(ErrorTurn(ErrorCode::kUpstreamServerError, "503"));
    SessionTestFixture::Run run{loop,
                                pipe,
                                std::move(exp),
                                "s-exp",
                                {.recovery = {.max_retries = 3,
                                              .base_retry_delay = 4ms,
                                              .max_retry_delay = 12ms,
                                              .countdown_tick = 2ms}}};
    std::vector<std::uint64_t> delays;
    auto sub = OnPatch<RecoveryRetryScheduled>(
        run.coordinator, [&](const auto& s) { delays.push_back(s.delay_ms); });
    REQUIRE_FALSE(PromptSync(loop, run.coordinator, "go").has_value());
    sub.Reset();
    CHECK(delays == std::vector<std::uint64_t>{4, 8, 12});

    for (const auto& [code, ret] :
         std::initializer_list<std::pair<ErrorCode, bool>>{
             {ErrorCode::kNetworkError, true},
             {ErrorCode::kTimeout, true},
             {ErrorCode::kRateLimited, true},
             {ErrorCode::kAuthError, false},
             {ErrorCode::kUpstreamBadRequest, false},
             {ErrorCode::kCancelled, false}}) {
      CAPTURE(code);
      SessionTestFixture::Run r{
          loop,
          pipe,
          {.turns = {ErrorTurn(code, "err"), TextTurn("ok")}},
          "s-code",
          {.recovery = FastRec(1ms, 1ms, ret ? 1 : 2)}};
      CHECK(PromptSync(loop, r.coordinator, "g").has_value() == ret);
      if (!ret) CHECK(r.models.Inference().RecordedRequests().size() == 1);
    }

    SessionTestFixture::Run irun{
        loop,
        pipe,
        {.turns = {ErrorTurn(ErrorCode::kRateLimited, "429"),
                   TextTurn("should not run")}},
        "s-int",
        {.recovery = FastRec(5000ms, 500ms, 2)}};
    auto isub = OnFirstPatch<RecoveryRetryScheduled>(irun.coordinator, [&] {
      CHECK(irun.coordinator.Submit(InterruptRun{}).has_value());
    });
    const auto t0 = EventLoop::Now();
    REQUIRE_FALSE(PromptSync(loop, irun.coordinator, "go").has_value());
    isub.Reset();
    CHECK(EventLoop::Now() - t0 < 2s);
    CHECK(irun.coordinator.Snapshot().last_outcome == RunOutcome::kAborted);
  }
}

TEST_CASE(
    "PromptRun: authoritative turn_id lifecycle and ReadModel projection") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  SUBCASE("assigns unique turn_id on PromptAdmitted shared across steering") {
    SessionTestFixture::Run run{
        loop,
        pipe,
        {.turns = {ToolTurn({BashCall("tc1", "echo tool-ok")}),
                   TextTurn("steered final"), TextTurn("second run reply")}},
        "s-turn-id",
        {.model = "mock-model"}};
    StreamRecorder rec{run.coordinator};
    std::vector<std::string> admitted_ids;
    std::vector<std::string> active_during_admit;
    std::vector<std::string> finished_ids;
    bool steered = false;

    auto obs = run.coordinator.Subscribe([&](const ReadModelEvent& ev) {
      const auto* patch = std::get_if<ReadModelPatch>(&ev);
      if (!patch) return;
      if (const auto* adm = std::get_if<PromptAdmitted>(&patch->payload)) {
        admitted_ids.push_back(adm->turn_id);
        active_during_admit.push_back(
            run.coordinator.Snapshot().active_turn_id);
      } else if (std::holds_alternative<ToolStarted>(patch->payload) &&
                 !steered) {
        steered = true;
        CHECK(run.coordinator
                  .Submit(SubmitPrompt{.prompt = "mid-run steer",
                                       .delivery = PromptDelivery::kSteer})
                  .has_value());
      } else if (const auto* fin = std::get_if<RunFinished>(&patch->payload)) {
        finished_ids.push_back(fin->turn_id);
      }
    });

    REQUIRE(PromptSync(loop, run.coordinator, "first prompt").has_value());
    REQUIRE(admitted_ids.size() == 1U);
    CHECK_FALSE(admitted_ids[0].empty());
    CHECK(active_during_admit[0] == admitted_ids[0]);
    REQUIRE(finished_ids.size() == 1U);
    CHECK(finished_ids[0] == admitted_ids[0]);
    CHECK(run.coordinator.Snapshot().active_turn_id.empty());
    CHECK(run.coordinator.Snapshot().last_turn_id == admitted_ids[0]);
    CHECK_FALSE(run.coordinator.Snapshot().last_prompt_dropped);

    const std::string t1 = admitted_ids[0];
    const auto* steer_rec = FindRecord<UserPromptRecord>(
        run.coordinator.Snapshot(),
        [](const auto& u) { return u.text == "mid-run steer"; });
    REQUIRE(steer_rec != nullptr);
    CHECK(steer_rec->turn_id == std::optional<std::string>{t1});

    // Every record committed during run 1 shares the authoritative turn_id.
    REQUIRE_FALSE(run.coordinator.Snapshot().records.empty());
    for (const auto& entry : run.coordinator.Snapshot().records) {
      CHECK(entry.turn_id == std::optional<std::string>{t1});
    }

    // Second PromptRun assigns a distinct turn_id.
    REQUIRE(PromptSync(loop, run.coordinator, "second prompt").has_value());
    REQUIRE(admitted_ids.size() == 2U);
    CHECK_FALSE(admitted_ids[1].empty());
    CHECK(admitted_ids[1] != t1);
    CHECK(active_during_admit[1] == admitted_ids[1]);
    REQUIRE(finished_ids.size() == 2U);
    CHECK(finished_ids[1] == admitted_ids[1]);
    CHECK(run.coordinator.Snapshot().active_turn_id.empty());
    CHECK(run.coordinator.Snapshot().last_turn_id == admitted_ids[1]);

    const auto* u2 = FindRecord<UserPromptRecord>(
        run.coordinator.Snapshot(),
        [](const auto& u) { return u.text == "second prompt"; });
    REQUIRE(u2 != nullptr);
    CHECK(u2->turn_id == std::optional<std::string>{admitted_ids[1]});

    obs.Reset();
    VerifyPatchesMatchSnapshot(rec, run.coordinator.Snapshot());
  }
}

TEST_CASE("PromptRun: host-neutral ResumeRun lifecycle") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  auto count_kind = [](const ReadModelBase& snap, auto pred) {
    std::size_t n = 0;
    for (const auto& r : snap.records) {
      if (r.record && pred(*r.record)) ++n;
    }
    return n;
  };

  SUBCASE(
      "resumes after aborted and errored turns without empty prompt or genesis "
      "mutation") {
    MockScript script{.turns = {
                          ErrorTurn(ErrorCode::kCancelled, "aborted mid-stream",
                                    {TextDelta{"partial abort"}}),
                          TextTurn("resumed after abort"),
                          ToolTurn({BashCall("tc_r1", "echo check-ok")}),
                          ErrorTurn(ErrorCode::kUpstreamServerError,
                                    "upstream 500", {TextDelta{"partial err"}}),
                          TextTurn("resumed after tool error"),
                      }};
    SessionCoordinator::Config cfg{.system_prompt = "Stable system prompt",
                                   .model = "mock-model"};
    cfg.recovery.max_retries = 0;
    SessionTestFixture::Run run{loop, pipe, std::move(script), "s-resume-run",
                                cfg};
    StreamRecorder rec{run.coordinator};

    std::vector<PromptAdmitted> admitted;
    std::vector<RunFinished> finished;
    auto obs = run.coordinator.Subscribe([&](const ReadModelEvent& ev) {
      const auto* patch = std::get_if<ReadModelPatch>(&ev);
      if (!patch) return;
      if (const auto* a = std::get_if<PromptAdmitted>(&patch->payload)) {
        admitted.push_back(*a);
      } else if (const auto* rf = std::get_if<RunFinished>(&patch->payload)) {
        finished.push_back(*rf);
      }
    });

    // Turn 1: aborts with partial output, committing genesis + prompt + aborted
    // assistant.
    CHECK_FALSE(PromptSync(loop, run.coordinator, "solve puzzle").has_value());
    REQUIRE(admitted.size() == 1U);
    REQUIRE(finished.size() == 1U);
    CHECK(finished[0].outcome == RunOutcome::kAborted);
    CHECK_FALSE(finished[0].prompt_dropped);
    const std::string t1 = admitted[0].turn_id;
    REQUIRE_FALSE(t1.empty());
    CHECK(count_kind(run.coordinator.Snapshot(), [](const auto& r) {
            return std::holds_alternative<SessionGenesisRecord>(r);
          }) == 1U);
    CHECK(count_kind(run.coordinator.Snapshot(), [](const auto& r) {
            return std::holds_alternative<UserPromptRecord>(r);
          }) == 1U);

    // ResumeRun after abort.
    REQUIRE(run.coordinator.Submit(ResumeRun{}).has_value());
    REQUIRE(PumpUntil(
        loop,
        [&] { return finished.size() >= 2U && run.coordinator.turn_settled(); },
        3s));
    REQUIRE(admitted.size() == 2U);
    CHECK(admitted[1].prompt.empty());
    const std::string t2 = admitted[1].turn_id;
    REQUIRE_FALSE(t2.empty());
    CHECK(t2 != t1);
    CHECK(finished[1].outcome == RunOutcome::kCompleted);
    CHECK(finished[1].turn_id == t2);
    CHECK_FALSE(finished[1].prompt_dropped);
    CHECK(LastAssistantText(run.coordinator.Snapshot()) ==
          "resumed after abort");

    // No empty UserPromptRecord added and Session Genesis is immutable.
    CHECK(count_kind(run.coordinator.Snapshot(), [](const auto& r) {
            return std::holds_alternative<SessionGenesisRecord>(r);
          }) == 1U);
    CHECK(count_kind(run.coordinator.Snapshot(), [](const auto& r) {
            return std::holds_alternative<UserPromptRecord>(r);
          }) == 1U);
    const auto* resumed_asst = FindRecord<AssistantTurnRecord>(
        run.coordinator.Snapshot(),
        [](const auto& a) { return a.text == "resumed after abort"; });
    REQUIRE(resumed_asst != nullptr);
    CHECK(resumed_asst->turn_id == std::optional<std::string>{t2});

    // Compiled request elided trailing aborted assistant and preserved genesis
    // + routing key verbatim.
    {
      const auto reqs = run.models.Inference().RecordedRequests();
      REQUIRE(reqs.size() == 2U);
      CHECK(reqs[1].system == reqs[0].system);
      CHECK(reqs[1].tools == reqs[0].tools);
      CHECK(reqs[1].cache.routing_key == reqs[0].cache.routing_key);
      REQUIRE(reqs[1].messages.size() == 1U);
      CHECK(reqs[1].messages[0].role == MessageRole::kUser);
      CHECK(reqs[1].messages[0].content == "solve puzzle");
    }

    // Turn 3: tool batch succeeds, then follow-up inference errors.
    CHECK_FALSE(PromptSync(loop, run.coordinator, "run check").has_value());
    REQUIRE(finished.size() == 3U);
    CHECK(finished[2].outcome == RunOutcome::kError);
    const std::string t3 = admitted[2].turn_id;

    // ResumeRun after post-tool error elides trailing errored assistant.
    REQUIRE(run.coordinator.Submit(ResumeRun{}).has_value());
    REQUIRE(PumpUntil(
        loop,
        [&] { return finished.size() >= 4U && run.coordinator.turn_settled(); },
        3s));
    REQUIRE(admitted.size() == 4U);
    const std::string t4 = admitted[3].turn_id;
    REQUIRE_FALSE(t4.empty());
    CHECK(t4 != t3);
    CHECK(finished[3].outcome == RunOutcome::kCompleted);
    CHECK(finished[3].turn_id == t4);
    CHECK(LastAssistantText(run.coordinator.Snapshot()) ==
          "resumed after tool error");
    CHECK(count_kind(run.coordinator.Snapshot(), [](const auto& r) {
            return std::holds_alternative<SessionGenesisRecord>(r);
          }) == 1U);
    CHECK(count_kind(run.coordinator.Snapshot(), [](const auto& r) {
            return std::holds_alternative<UserPromptRecord>(r);
          }) == 2U);

    const auto reqs = run.models.Inference().RecordedRequests();
    REQUIRE(reqs.size() == 5U);
    CHECK(reqs[4].system == reqs[0].system);
    CHECK(reqs[4].tools == reqs[0].tools);
    CHECK(reqs[4].cache.routing_key == reqs[0].cache.routing_key);
    REQUIRE(reqs[4].messages.size() == 5U);
    CHECK(reqs[4].messages[0].role == MessageRole::kUser);
    CHECK(reqs[4].messages[1].role == MessageRole::kAssistant);
    CHECK(reqs[4].messages[2].role == MessageRole::kUser);
    CHECK(reqs[4].messages[3].role == MessageRole::kAssistant);
    CHECK(reqs[4].messages[4].role == MessageRole::kTool);
    CHECK(reqs[4].messages[4].tool_call_id == "tc_r1");

    obs.Reset();
    VerifyPatchesMatchSnapshot(rec, run.coordinator.Snapshot());
  }

  SUBCASE("rejects ResumeRun when empty, busy, or switched to root") {
    ManualStreamRuntime manual{99};
    auto c = OpenInMemorySession(loop, manual.Runtime(), pipe, "s-resume-guard",
                                 {.model = "mock-model"});
    // Empty session has no resumable context.
    CheckErr(c->Submit(ResumeRun{}), ErrorCode::kInvalidArgument);

    // Busy session rejects ResumeRun.
    REQUIRE(c->Submit(SubmitPrompt{"hello"}).has_value());
    REQUIRE(manual.Streams().size() == 1U);
    CheckErr(c->Submit(ResumeRun{}), ErrorCode::kInvalidArgument);
    manual.CompleteStream(manual.Streams()[0].op, "world");
    REQUIRE(c->turn_settled());

    // Switching to root leaves active branch without resumable context.
    REQUIRE(c->Submit(SwitchBranch{.record_id = ""}).has_value());
    CheckErr(c->Submit(ResumeRun{}), ErrorCode::kInvalidArgument);
  }
}

TEST_CASE("PromptRun: prompt_dropped and active-branch turn_id lookup") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  SUBCASE(
      "pre-commit abort or error reports prompt_dropped and lookup misses") {
    // 1. Fresh session pre-commit provider error.
    {
      SessionTestFixture::Run run{
          loop,
          pipe,
          {.turns = {ErrorTurn(ErrorCode::kAuthError, "bad key")}},
          "s-drop-err",
          {.model = "mock-model"}};
      std::optional<RunFinished> fin;
      auto sub = OnPatch<RunFinished>(run.coordinator,
                                      [&](const auto& r) { fin = r; });
      CheckErr(PromptSync(loop, run.coordinator, "never committed"),
               ErrorCode::kAuthError);
      sub.Reset();
      REQUIRE(fin.has_value());
      CHECK(fin->outcome == RunOutcome::kError);
      CHECK(fin->prompt_dropped);
      CHECK_FALSE(fin->turn_id.empty());
      CHECK(run.coordinator.Snapshot().last_prompt_dropped);
      CHECK(run.coordinator.Snapshot().records.empty());
      CHECK_FALSE(
          ActiveBranchHasTurn(run.coordinator.Snapshot(), fin->turn_id));
      const auto kept = run.coordinator.HasTurnOnActiveBranch(fin->turn_id);
      REQUIRE(kept.has_value());
      CHECK_FALSE(*kept);
    }

    // 2. Fresh session pre-commit abort before first token.
    {
      ManualStreamRuntime manual{202};
      auto c = OpenInMemorySession(loop, manual.Runtime(), pipe, "s-drop-abort",
                                   {.model = "mock-model"});
      std::optional<RunFinished> fin;
      auto sub = OnPatch<RunFinished>(*c, [&](const auto& r) { fin = r; });
      REQUIRE(c->Submit(SubmitPrompt{"aborted early"}).has_value());
      REQUIRE(manual.Streams().size() == 1U);
      REQUIRE(c->Submit(InterruptRun{}).has_value());
      sub.Reset();
      REQUIRE(fin.has_value());
      CHECK(fin->outcome == RunOutcome::kAborted);
      CHECK(fin->prompt_dropped);
      CHECK(c->Snapshot().last_prompt_dropped);
      CHECK(c->Snapshot().records.empty());
      CHECK_FALSE(ActiveBranchHasTurn(c->Snapshot(), fin->turn_id));
      const auto kept = c->HasTurnOnActiveBranch(fin->turn_id);
      REQUIRE(kept.has_value());
      CHECK_FALSE(*kept);
    }

    // 3. Existing session: interrupt synchronously on PromptAdmitted (before
    // inference starts) drops prompt; partial output commits prompt.
    {
      SessionTestFixture::Run run{
          loop,
          pipe,
          {.turns = {TextTurn("turn 1 ok"),
                     ErrorTurn(ErrorCode::kCancelled, "aborted partial",
                               {TextDelta{"partial"}})}},
          "s-drop-turn2",
          {.model = "mock-model"}};
      REQUIRE(PromptSync(loop, run.coordinator, "turn 1").has_value());
      const std::string t1 = run.coordinator.Snapshot().last_turn_id;
      REQUIRE_FALSE(t1.empty());

      std::optional<RunFinished> drop_fin;
      auto rf_sub = OnPatch<RunFinished>(run.coordinator,
                                         [&](const auto& r) { drop_fin = r; });
      auto adm_sub = OnFirstPatch<PromptAdmitted>(run.coordinator, [&] {
        CHECK(run.coordinator.Submit(InterruptRun{}).has_value());
      });
      CHECK_FALSE(
          PromptSync(loop, run.coordinator, "dropped turn 2").has_value());
      adm_sub.Reset();
      REQUIRE(drop_fin.has_value());
      CHECK(drop_fin->outcome == RunOutcome::kAborted);
      CHECK(drop_fin->prompt_dropped);
      CHECK(run.coordinator.Snapshot().last_prompt_dropped);
      CHECK(FindRecord<UserPromptRecord>(run.coordinator.Snapshot(),
                                         [](const auto& u) {
                                           return u.text == "dropped turn 2";
                                         }) == nullptr);
      CHECK(ActiveBranchHasTurn(run.coordinator.Snapshot(), t1));
      CHECK_FALSE(
          ActiveBranchHasTurn(run.coordinator.Snapshot(), drop_fin->turn_id));
      const auto k1 = run.coordinator.HasTurnOnActiveBranch(t1);
      const auto k2 = run.coordinator.HasTurnOnActiveBranch(drop_fin->turn_id);
      REQUIRE(k1.has_value());
      REQUIRE(k2.has_value());
      CHECK(*k1);
      CHECK_FALSE(*k2);

      // Post-commit abort (partial output emitted) commits UserPromptRecord
      // with prompt_dropped == false.
      drop_fin.reset();
      CHECK_FALSE(
          PromptSync(loop, run.coordinator, "committed partial").has_value());
      rf_sub.Reset();
      REQUIRE(drop_fin.has_value());
      CHECK(drop_fin->outcome == RunOutcome::kAborted);
      CHECK_FALSE(drop_fin->prompt_dropped);
      CHECK_FALSE(run.coordinator.Snapshot().last_prompt_dropped);
      CHECK(ActiveBranchHasTurn(run.coordinator.Snapshot(), drop_fin->turn_id));
    }
  }

  SUBCASE(
      "active-branch turn_id lookup distinguishes inactive branches from "
      "the deferred prefix") {
    TempSessionDir sdir;
    SessionCoordinator::Config cfg{.model = "mock-model"};
    cfg.compaction.keep_recent_tokens = 1;
    std::string locator;
    std::string t1, t2, t_mid, t_post;

    {
      constexpr int kPreCompactTurns = 34;
      const std::string pad(18000, 'c');
      MockScript script;
      // t1 + off-branch t2 + kPreCompactTurns on active branch + compaction
      // summary + t_post.
      script.turns.push_back(TextTurn("r1 " + std::string(40, 'a')));
      script.turns.push_back(TextTurn("r2-off " + std::string(40, 'b')));
      for (int i = 0; i < kPreCompactTurns; ++i) {
        script.turns.push_back(
            TextTurn("rmid-" + std::to_string(i) + " " + pad));
      }
      script.turns.push_back(TextTurn("compaction summary"));
      script.turns.push_back(TextTurn("r-post compaction"));

      auto rt = ModelRuntime::CreateMock(std::move(script));
      auto c = OpenDurableSession(
          loop, rt, pipe, SessionOpenSpec::New("lookup-test", sdir.path()),
          cfg);
      REQUIRE(PromptSync(loop, *c, "u1 " + std::string(40, 'x')).has_value());
      t1 = c->Snapshot().last_turn_id;
      const std::string t1_leaf = c->Snapshot().active_cursor;

      REQUIRE(
          PromptSync(loop, *c, "u2-off " + std::string(40, 'y')).has_value());
      t2 = c->Snapshot().last_turn_id;
      CHECK(ActiveBranchHasTurn(c->Snapshot(), t1));
      CHECK(ActiveBranchHasTurn(c->Snapshot(), t2));
      CHECK_FALSE(ActiveBranchHasTurn(c->Snapshot(), ""));
      CHECK_FALSE(ActiveBranchHasTurn(c->Snapshot(), "unknown-turn"));

      // Branch back to t1_leaf: t2 becomes off-branch.
      REQUIRE(c->Submit(SwitchBranch{.record_id = t1_leaf}).has_value());
      CHECK(ActiveBranchHasTurn(c->Snapshot(), t1));
      CHECK_FALSE(ActiveBranchHasTurn(c->Snapshot(), t2));

      for (int i = 0; i < kPreCompactTurns; ++i) {
        REQUIRE(PromptSync(loop, *c, "umid-" + std::to_string(i) + " " + pad)
                    .has_value());
        if (i == 5) {
          t_mid = c->Snapshot().last_turn_id;
        }
      }
      REQUIRE_FALSE(t_mid.empty());
      CHECK(ActiveBranchHasTurn(c->Snapshot(), t1));
      CHECK_FALSE(ActiveBranchHasTurn(c->Snapshot(), t2));
      CHECK(ActiveBranchHasTurn(c->Snapshot(), t_mid));

      // Compact so pre-compaction turns (including t_mid) move into deferred
      // prefix on reopen.
      REQUIRE(SubmitAndWaitPatch<CompactionFinished>(
                  loop, *c, SessionCommand{CompactSession{}})
                  .has_value());
      REQUIRE(PromptSync(loop, *c, "u-post after compact").has_value());
      t_post = c->Snapshot().last_turn_id;
      locator = c->Snapshot().session_locator;
      REQUIRE_FALSE(locator.empty());
    }

    // Reopen lazily: t_post is in loaded suffix, t_mid is in deferred prefix,
    // t2 is off-branch.
    auto rt2 = ModelRuntime::CreateMock({});
    auto reopened = OpenDurableSession(
        loop, rt2, pipe, SessionOpenSpec::Open(locator, sdir.path()), cfg);
    REQUIRE(reopened->Snapshot().has_deferred_prefix);
    CHECK(ActiveBranchHasTurn(reopened->Snapshot(), t_mid));
    CHECK_FALSE(ActiveBranchHasTurn(reopened->Snapshot(), t2));

    // Fast path for post-compaction turn does not hydrate deferred prefix.
    const auto has_post = reopened->HasTurnOnActiveBranch(t_post);
    REQUIRE(has_post.has_value());
    CHECK(*has_post);
    CHECK(reopened->Snapshot().has_deferred_prefix);

    // The retained ID answers the lookup while the old records stay deferred.
    const auto has_mid = reopened->HasTurnOnActiveBranch(t_mid);
    REQUIRE(has_mid.has_value());
    CHECK(*has_mid);
    CHECK(reopened->Snapshot().has_deferred_prefix);
    CHECK_FALSE(reopened->HasTurnOnActiveBranch(t2).value_or(true));
    CHECK(reopened->Snapshot().has_deferred_prefix);

    REQUIRE(reopened->EnsureFullHistoryLoaded().has_value());
    CHECK_FALSE(reopened->Snapshot().has_deferred_prefix);

    // Off-branch turn remains false even after full hydration.
    const auto has_t2 = reopened->HasTurnOnActiveBranch(t2);
    REQUIRE(has_t2.has_value());
    CHECK_FALSE(*has_t2);

    const auto has_t1 = reopened->HasTurnOnActiveBranch(t1);
    REQUIRE(has_t1.has_value());
    CHECK(*has_t1);
  }
}

TEST_CASE(
    "PromptRun: truncated FinishReason::kLength tool-call safety and "
    "overflow/length recovery") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  SUBCASE(
      "FinishReason::kLength with tool calls skips execution, commits "
      "synthetic error tool results, and continues loop") {
    const std::string side_effect = ws.Path() + "/should-not-exist.txt";
    const std::string good_file = ws.Path() + "/reissued.txt";

    MockTurn truncated_turn{
        .events = {
            TextDelta{"starting writes"},
            MakeToolCall(
                "tc_trunc_1", "write",
                R"({"path":"should-not-exist.txt","content":"truncated"})", 0),
            BashCall("tc_trunc_2", "touch '" + side_effect + "'"),
            StreamFinished{.reason = FinishReason::kLength},
        }};
    MockTurn recovered_tool_turn = ToolTurn(
        {MakeToolCall("tc_good", "write",
                      R"({"path":"reissued.txt","content":"complete"})", 0)});

    SessionCoordinator::Config cfg{.model = "mock-model"};
    SessionTestFixture::Run run{
        loop,
        pipe,
        {.turns = {std::move(truncated_turn), std::move(recovered_tool_turn),
                   TextTurn("re-issued and succeeded")}},
        "s-trunc-tools",
        cfg};

    std::vector<std::string> started_ids;
    auto sub = OnPatch<ToolStarted>(run.coordinator, [&](const auto& p) {
      started_ids.push_back(p.tool.tool_call_id);
    });

    REQUIRE(PromptSync(loop, run.coordinator, "write file").has_value());
    sub.Reset();

    // Truncated tool calls must NEVER have been executed.
    std::error_code ec;
    CHECK_FALSE(std::filesystem::exists(side_effect, ec));
    CHECK(std::filesystem::exists(good_file, ec));
    CHECK(started_ids == std::vector<std::string>{"tc_good"});

    // Both truncated calls received synthetic error ToolExecutionRecords.
    std::vector<ToolExecutionRecord> tool_recs;
    for (const auto& rec : run.coordinator.Snapshot().records) {
      if (const auto* t = std::get_if<ToolExecutionRecord>(rec.record.get())) {
        tool_recs.push_back(*t);
      }
    }
    REQUIRE(tool_recs.size() == 3U);
    CHECK(tool_recs[0].tool_call_id == "tc_trunc_1");
    CHECK_FALSE(tool_recs[0].success);
    CHECK(tool_recs[0].content.find("output token limit") != std::string::npos);
    CHECK(tool_recs[1].tool_call_id == "tc_trunc_2");
    CHECK_FALSE(tool_recs[1].success);
    CHECK(tool_recs[1].content.find("output token limit") != std::string::npos);
    CHECK(tool_recs[2].tool_call_id == "tc_good");
    CHECK(tool_recs[2].success);

    // Next turn request carried the synthetic tool error results to the model.
    const auto reqs = run.models.Inference().RecordedRequests();
    REQUIRE(reqs.size() == 3U);
    const auto count_trunc_results =
        std::ranges::count_if(reqs[1].messages, [](const auto& m) {
          return m.role == MessageRole::kTool &&
                 (m.tool_call_id == "tc_trunc_1" ||
                  m.tool_call_id == "tc_trunc_2");
        });
    CHECK(count_trunc_results == 2);
    CHECK(LastAssistantText(run.coordinator.Snapshot()) ==
          "re-issued and succeeded");
  }

  SUBCASE(
      "silent overflow (input + cache_read + cache_write > context_window) "
      "preserves response and triggers bounded reactive compaction") {
    SessionCoordinator::Config cfg{.model = "silent-m", .provider = "gw"};
    cfg.compaction.enabled = true;
    cfg.compaction.reserve_tokens = 16'000;
    cfg.compaction.keep_recent_tokens = 1;
    cfg.recovery.max_compactions = 1;
    SessionTestFixture::Run run{
        loop,
        pipe,
        {.turns = {UsageTurn("completed despite overflow",
                             {.input = 40'000,
                              .output = 200,
                              .cache_read = 55'000,
                              .cache_write = 10'000,
                              .total_tokens = 105'200}),
                   TextTurn("SILENT-OVERFLOW-SUM")},
         .models = {{.id = "silent-m",
                     .provider = "gw",
                     .context_window = 100'000,
                     .max_output_tokens = 8192}}},
        "s-silent-overflow",
        cfg};

    std::vector<CompactionStarted> started;
    std::vector<CompactionCompleted> completed;
    auto sub_s = OnPatch<CompactionStarted>(
        run.coordinator, [&](const auto& p) { started.push_back(p); });
    auto sub_c = OnPatch<CompactionCompleted>(
        run.coordinator, [&](const auto& p) { completed.push_back(p); });

    REQUIRE(PromptSync(loop, run.coordinator, "big context").has_value());
    REQUIRE(started.size() == 1U);
    CHECK(started[0].reason == "overflow");
    CHECK(started[0].trigger == "reactive");
    REQUIRE(completed.size() == 1U);
    CHECK(completed[0].status == "completed");
    CHECK(completed[0].trigger == "reactive");
    CHECK(completed[0].summary.find("SILENT-OVERFLOW-SUM") !=
          std::string::npos);

    // Completed assistant response was preserved before the compaction record.
    CHECK(LastAssistantText(run.coordinator.Snapshot()) ==
          "completed despite overflow");
    REQUIRE(Boundaries(run.coordinator.Snapshot()).size() == 1U);
  }

  SUBCASE(
      "recoverable FinishReason::kLength triggers reactive compaction and "
      "retry, bounded by max_compactions, while full-output kLength does not") {
    // 1. Recoverable length stop (output 120 < max_output_tokens 8192) compacts
    //    and retries cleanly.
    {
      MockTurn short_length{
          .events = {
              TextDelta{"cut off"},
              TokenUsage{
                  .input = 80'000, .output = 120, .total_tokens = 80'120},
              StreamFinished{.reason = FinishReason::kLength}}};
      SessionCoordinator::Config cfg{.model = "len-m", .provider = "gw"};
      cfg.compaction.enabled = true;
      cfg.compaction.keep_recent_tokens = 10;
      cfg.recovery.max_compactions = 2;
      SessionTestFixture::Run run{
          loop,
          pipe,
          {.turns = {TextTurn("ans 1"), TextTurn("ans 2"),
                     std::move(short_length), TextTurn("LEN-RECOVERY-SUM"),
                     TextTurn("full recovered reply")},
           .models = {{.id = "len-m",
                       .provider = "gw",
                       .context_window = 100'000,
                       .max_output_tokens = 8192}}},
          "s-recoverable-length",
          cfg};
      REQUIRE(PromptSync(loop, run.coordinator, "req 1").has_value());
      REQUIRE(PromptSync(loop, run.coordinator, "req 2").has_value());
      REQUIRE(PromptSync(loop, run.coordinator, "req 3").has_value());
      REQUIRE(Boundaries(run.coordinator.Snapshot()).size() == 1U);
      CHECK(Boundaries(run.coordinator.Snapshot())[0].summary.find(
                "LEN-RECOVERY-SUM") != std::string::npos);
      CHECK(LastAssistantText(run.coordinator.Snapshot()) ==
            "full recovered reply");
    }

    // 2. Persistent recoverable kLength is strictly bounded by max_compactions
    //    and cannot loop infinitely.
    {
      auto make_len = [] {
        return MockTurn{
            .events = {
                TextDelta{"still cut"},
                TokenUsage{
                    .input = 80'000, .output = 50, .total_tokens = 80'050},
                StreamFinished{.reason = FinishReason::kLength}}};
      };
      SessionCoordinator::Config cfg{.model = "len-m", .provider = "gw"};
      cfg.compaction.enabled = true;
      cfg.compaction.keep_recent_tokens = 10;
      cfg.recovery.max_compactions = 1;
      SessionTestFixture::Run run{
          loop,
          pipe,
          {.turns = {TextTurn("ans 1"), make_len(), TextTurn("BOUNDED-SUM"),
                     make_len()},
           .models = {{.id = "len-m",
                       .provider = "gw",
                       .context_window = 100'000,
                       .max_output_tokens = 8192}}},
          "s-bounded-length",
          cfg};
      REQUIRE(PromptSync(loop, run.coordinator, "req 1").has_value());
      REQUIRE(PromptSync(loop, run.coordinator, "req 2").has_value());
      CHECK(Boundaries(run.coordinator.Snapshot()).size() == 1U);
      CHECK(LastAssistantText(run.coordinator.Snapshot()) == "still cut");
    }

    // 3. Non-recoverable kLength (output >= max_output_tokens) does NOT trigger
    //    overflow compaction.
    {
      MockTurn full_length{
          .events = {
              TextDelta{"maxed out"},
              TokenUsage{
                  .input = 10'000, .output = 8192, .total_tokens = 18'192},
              StreamFinished{.reason = FinishReason::kLength}}};
      SessionCoordinator::Config cfg{.model = "len-m", .provider = "gw"};
      cfg.compaction.enabled = true;
      cfg.compaction.keep_recent_tokens = 10;
      SessionTestFixture::Run run{
          loop,
          pipe,
          {.turns = {TextTurn("ans 1"), std::move(full_length)},
           .models = {{.id = "len-m",
                       .provider = "gw",
                       .context_window = 100'000,
                       .max_output_tokens = 8192}}},
          "s-full-length",
          cfg};
      REQUIRE(PromptSync(loop, run.coordinator, "req 1").has_value());
      REQUIRE(PromptSync(loop, run.coordinator, "req 2").has_value());
      CHECK(Boundaries(run.coordinator.Snapshot()).empty());
      CHECK(LastAssistantText(run.coordinator.Snapshot()) == "maxed out");
    }
  }
}
