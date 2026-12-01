#include "ImageTestData.hpp"
#include "SessionTestFixture.hpp"
#include "TempSessionDir.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/ConversationRecord.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::MessageRole;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::ReasoningDelta;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ThinkingSignature;
using pike::ai::ToolCall;
using pike::session::AssistantTurnRecord;
using pike::session::ConversationRecord;
using pike::session::InterruptRun;
using pike::session::PromptDelivery;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::RecoveryConfig;
using pike::session::RecoveryRetryCountdown;
using pike::session::RecoveryRetryScheduled;
using pike::session::RecoveryRetryStarted;
using pike::session::RuntimeContextDeltaRecord;
using pike::session::RunUserBash;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionStatus;
using pike::session::SubmitPrompt;
using pike::session::SwitchBranch;
using pike::session::ToolExecutionRecord;
using pike::session::ToolStarted;
using pike::session::UserPromptRecord;
using pike::test::BashCall;
using pike::test::CountPatches;
using pike::test::LastAssistantText;
using pike::test::MakeMinimalPng;
using pike::test::ReadFile;
using pike::test::SessionTestFixture;
using pike::test::TempDir;
using pike::test::TextTurn;
using pike::test::ToolTurn;
using pike::test::WriteFile;

ToolCall Call(std::string id, std::string name, std::string args) {
  return {.index = 0,
          .id = std::move(id),
          .name = std::move(name),
          .arguments = std::move(args)};
}

RecoveryConfig FastRecovery(std::chrono::milliseconds base,
                            std::chrono::milliseconds tick,
                            std::uint32_t max_retries = 2,
                            std::uint32_t max_compactions = 2) {
  RecoveryConfig cfg;
  cfg.max_retries = max_retries;
  cfg.max_compactions = max_compactions;
  cfg.base_retry_delay = base;
  cfg.max_retry_delay = base * 4;
  cfg.countdown_tick = tick;
  return cfg;
}

}  // namespace

TEST_CASE(
    "PromptRun: multi-turn tool loop, error survival, max_turns, and live "
    "streaming") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  WriteFile(workspace.Path() + "/target.txt", "before\n");

  SUBCASE(
      "reads, edits, persists details_json, and completes multi-turn loop") {
    MockScript script;
    script.turns = {
        ToolTurn({TextDelta{.text = "Checking."},
                  Call("c1", "read", R"({"path":"target.txt"})")}),
        ToolTurn({Call(
            "c2", "edit",
            R"({"path":"target.txt","edits":[{"old_text":"before","new_text":"after"}]})")}),
        TextTurn("Updated target."),
    };
    SessionTestFixture::Run run{
        loop, pipeline, std::move(script), "s-loop", {}};
    std::string streamed;
    auto sub = run.coordinator.Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
        if (const auto* d =
                std::get_if<pike::session::AssistantTextDelta>(&p->payload)) {
          streamed += d->text;
        }
      }
    });
    REQUIRE(pike::test::SubmitPromptAndWait(loop, run.coordinator,
                                            SubmitPrompt{"update"})
                .has_value());
    sub.Reset();
    CHECK(ReadFile(workspace.Path() + "/target.txt") == "after\n");
    CHECK(LastAssistantText(run.coordinator.Snapshot()) == "Updated target.");
    CHECK(streamed.find("Updated target.") != std::string::npos);

    // Body-free read details_json persists in ConversationRecord.
    bool saw_read_details = false;
    for (const auto& entry : run.coordinator.Snapshot().records) {
      if (const auto* tr = std::get_if<ToolExecutionRecord>(&entry.record);
          tr != nullptr && tr->tool_name == "read") {
        saw_read_details =
            !tr->details_json.empty() &&
            tr->details_json.find("\"file_identity\"") != std::string::npos &&
            tr->details_json.find("before") == std::string::npos;
      }
    }
    CHECK(saw_read_details);
  }

  SUBCASE(
      "tool failures feed back without aborting; adapter errors & max_turns "
      "fail cleanly") {
    MockScript script;
    script.turns = {
        ToolTurn({Call("bad", "read", R"({"path":"missing.txt"})")}),
        TextTurn("handled error"),
    };
    SessionTestFixture::Run ok_run{
        loop, pipeline, std::move(script), "s-tfail", {}};
    REQUIRE(pike::test::SubmitPromptAndWait(loop, ok_run.coordinator,
                                            SubmitPrompt{"read missing"})
                .has_value());
    CHECK(LastAssistantText(ok_run.coordinator.Snapshot()) == "handled error");

    MockScript err_script;
    err_script.turns = {MockTurn{.terminal_error = pike::MakeError(
                                     pike::ErrorCode::kAuthError, "bad key")}};
    SessionTestFixture::Run err_run{
        loop, pipeline, std::move(err_script), "s-aerr", {}};
    const auto err_res = pike::test::SubmitPromptAndWait(
        loop, err_run.coordinator, SubmitPrompt{"hi"});
    REQUIRE_FALSE(err_res.has_value());
    CHECK(err_res.error().code == pike::ErrorCode::kAuthError);

    MockScript loop_script;
    for (int i = 0; i < 4; ++i) {
      loop_script.turns.push_back(ToolTurn(
          {Call("t" + std::to_string(i), "read", R"({"path":"target.txt"})")}));
    }
    SessionCoordinator::Config bound_cfg;
    bound_cfg.max_turns = 2;
    SessionTestFixture::Run bound_run{loop, pipeline, std::move(loop_script),
                                      "s-max", bound_cfg};
    const auto bound_res = pike::test::SubmitPromptAndWait(
        loop, bound_run.coordinator, SubmitPrompt{"loop"});
    REQUIRE_FALSE(bound_res.has_value());
    CHECK(bound_res.error().code == pike::ErrorCode::kInternal);
    CHECK(bound_res.error().message.find("max_turns") != std::string::npos);
  }
}

TEST_CASE(
    "PromptRun: steering and follow-up ordering at tool and settle "
    "boundaries") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  WriteFile(workspace.Path() + "/f.txt", "ok\n");

  MockScript script;
  script.turns = {
      ToolTurn({Call("c1", "read", R"({"path":"f.txt"})")}),
      TextTurn("after steer"),
      TextTurn("after followup"),
  };
  SessionTestFixture::Run run{loop, pipeline, std::move(script), "s-queue", {}};

  bool queued = false;
  auto sub = run.coordinator.Subscribe([&](const ReadModelEvent& ev) {
    if (queued) return;
    if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
      if (std::holds_alternative<ToolStarted>(p->payload)) {
        queued = true;
        // Queue follow-up first, then steering: steering must still win first!
        CHECK(run.coordinator
                  .Submit(SessionCommand{
                      SubmitPrompt{.prompt = "follow-up msg",
                                   .delivery = PromptDelivery::kFollowUp}})
                  .has_value());
        CHECK(
            run.coordinator
                .Submit(SessionCommand{SubmitPrompt{
                    .prompt = "steer msg", .delivery = PromptDelivery::kSteer}})
                .has_value());
      }
    }
  });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, run.coordinator,
                                          SubmitPrompt{"initial"})
              .has_value());
  sub.Reset();
  REQUIRE(run.adapter.Requests().size() == 3);
  // Turn 2 received steer msg (not follow-up); turn 3 received follow-up.
  auto has_user = [](const pike::ai::InferenceRequest& req,
                     std::string_view t) {
    for (const auto& m : req.messages) {
      if (m.role == MessageRole::kUser && m.content == t) return true;
    }
    return false;
  };
  CHECK(has_user(run.adapter.Requests()[1], "steer msg"));
  CHECK_FALSE(has_user(run.adapter.Requests()[1], "follow-up msg"));
  CHECK(has_user(run.adapter.Requests()[2], "follow-up msg"));
}

TEST_CASE(
    "PromptRun: interleaved thinking/text/tool_use blocks, vision gate, and "
    "user bash env") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  WriteFile(workspace.Path() + "/pic.png", MakeMinimalPng(2, 2));

  SUBCASE(
      "preserves interleaved blocks, thought signatures, and active branch "
      "lineage") {
    MockScript script;
    script.turns = {
        ToolTurn(
            {ReasoningDelta{.text = "T1"},
             ThinkingSignature{.signature = "sig1"}, TextDelta{.text = "P1"},
             pike::ai::ToolCallDelta{
                 .index = 0,
                 .id = "c1",
                 .name = "bash",
                 .arguments_fragment = R"({"command":"true"})"},
             ReasoningDelta{.text = "T2"},
             ThinkingSignature{.signature = "sig2"}, TextDelta{.text = "P2"},
             pike::ai::ToolCallDelta{
                 .index = 1,
                 .id = "c2",
                 .name = "bash",
                 .arguments_fragment = R"({"command":"true"})"},
             Call("c1", "bash", R"({"command":"true"})"),
             Call("c2", "bash", R"({"command":"true"})")}),
        TextTurn("done"),
    };
    SessionTestFixture::Run run{loop,
                                pipeline,
                                std::move(script),
                                "s-interleaved",
                                {.model = "gemini"}};
    REQUIRE(pike::test::SubmitPromptAndWait(loop, run.coordinator,
                                            SubmitPrompt{"go"})
                .has_value());
    const AssistantTurnRecord* first = nullptr;
    for (const auto& entry : run.coordinator.Snapshot().records) {
      if (const auto* a = std::get_if<AssistantTurnRecord>(&entry.record)) {
        first = a;
        break;
      }
    }
    REQUIRE(first != nullptr);
    REQUIRE(first->blocks.size() == 6);
    REQUIRE(first->tool_calls.size() == 2);
    CHECK(first->tool_calls[0].thought_signature == "sig1");
    CHECK(first->tool_calls[1].thought_signature == "sig2");
    CHECK(run.adapter.Requests()[1].messages[1].blocks == first->blocks);
  }

  SUBCASE(
      "vision gate fails closed on text-only/unknown models, allows vision, "
      "strips user bash env") {
    for (const bool known_text_only : {true, false}) {
      MockScript script;
      if (known_text_only) {
        script.models = {
            {.id = "text-only",
             .provider = "mock",
             .input_modalities = {pike::ai::InputModality::kText}}};
      }
      script.turns = {ToolTurn({Call("img", "read", R"({"path":"pic.png"})")}),
                      TextTurn("ok")};
      SessionTestFixture::Run run{
          loop,
          pipeline,
          std::move(script),
          "s-gated",
          {.model = known_text_only ? "text-only" : "unknown"}};
      REQUIRE(pike::test::SubmitPromptAndWait(loop, run.coordinator,
                                              SubmitPrompt{"see"})
                  .has_value());
      CHECK(run.adapter.Requests()[1].messages[2].content.find(
                "does not support image input") != std::string::npos);
    }

    MockScript vision;
    vision.models = {{.id = "vis",
                      .provider = "mock",
                      .input_modalities = {pike::ai::InputModality::kText,
                                           pike::ai::InputModality::kImage}}};
    vision.turns = {
        ToolTurn(
            {Call("img", "read", R"({"path":"pic.png"})"),
             Call(
                 "env", "bash",
                 R"({"command":"printf '%s|%s' \"$PIKE_SESSION_ID\" \"$PIKE_MODEL\""})")}),
        TextTurn("ok"),
    };
    SessionTestFixture::Run run{
        loop,
        pipeline,
        std::move(vision),
        "s-vis",
        {.model = "vis", .user_bash_working_directory = workspace.Path()}};
    REQUIRE(pike::test::SubmitPromptAndWait(loop, run.coordinator,
                                            SubmitPrompt{"see"})
                .has_value());
    const auto& msgs = run.adapter.Requests()[1].messages;
    REQUIRE(msgs.size() >= 4);
    bool has_img = false;
    for (const auto& b : msgs[2].content_blocks) {
      if (std::holds_alternative<pike::ai::ImageBlock>(b)) has_img = true;
    }
    CHECK(has_img);
    CHECK(msgs[3].content.find("s-vis|vis") != std::string::npos);

    // Operator `!` bash must strip PIKE_SESSION_ID / PIKE_MODEL even if set in
    // env.
    ::setenv("PIKE_SESSION_ID", "leaked", 1);
    ::setenv("PIKE_MODEL", "leaked", 1);
    const pike::OpId done = loop.CreateOp();
    std::string ub_out;
    auto sub = run.coordinator.Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
        if (const auto* a =
                std::get_if<pike::session::RecordAppended>(&p->payload)) {
          if (const auto* ub =
                  std::get_if<pike::session::UserBashRecord>(&a->record)) {
            ub_out = ub->output;
            loop.Complete(done);
          }
        }
      }
    });
    REQUIRE(run.coordinator
                .Submit(SessionCommand{RunUserBash{
                    .command =
                        R"(printf '[%s|%s]' "$PIKE_SESSION_ID" "$PIKE_MODEL")",
                    .exclude_from_context = true}})
                .has_value());
    REQUIRE(
        loop.RunUntil(done, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    sub.Reset();
    ::unsetenv("PIKE_SESSION_ID");
    ::unsetenv("PIKE_MODEL");
    CHECK(ub_out == "[|]");
  }
}

TEST_CASE(
    "PromptRun: tool_search promotion, branch scoping, and compact reload "
    "section diffs") {
  pike::EventLoop loop;
  TempDir workspace;
  TempDir config_dir;
  REQUIRE(::mkdir((workspace.Path() + "/.pike").c_str(), 0755) == 0);
  WriteFile(workspace.Path() + "/AGENTS.md", "STABLE_RULES_DO_NOT_REDUMP\n");
  WriteFile(workspace.Path() + "/.pike/APPEND_SYSTEM.md", "APPEND_V1\n");

  auto make_order_tool = []() {
    return pike::tools::DynamicTool{
        .schema = {.name = "mcp__crm__lookup_order",
                   .description = "Look up a customer order by ID",
                   .parameters_json = R"({"type":"object"})"},
        .exposure = pike::tools::ToolExposure::kDeferred,
        .start = [](const pike::tools::ToolCallRequest&,
                    pike::tools::DynamicTool::CompletionCallback done)
            -> pike::AsyncOp {
          done(pike::tools::DynamicToolResult{.content = "order #42"});
          return {};
        },
    };
  };
  auto has_tool = [](const std::vector<pike::ai::ToolSchema>& tools,
                     std::string_view name) {
    for (const auto& t : tools) {
      if (t.name == name) return true;
    }
    return false;
  };

  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  REQUIRE(pipeline.RegisterTool(make_order_tool()).has_value());
  pipeline.SetActiveTools({"read", "bash", "tool_search"});

  MockScript script;
  script.turns = {
      ToolTurn({Call("ts", "tool_search", R"({"query":"customer order"})")}),
      ToolTurn({Call("ord", "mcp__crm__lookup_order", "{}")}),
      TextTurn("done 1"),
      TextTurn("done 2"),
      TextTurn("done 3"),
  };
  pike::test::TempSessionDir db;
  MockAdapter adapter{std::move(script)};
  SessionCoordinator::Config cfg;
  cfg.model = "mock-model";
  cfg.resources = {.cwd = workspace.Path(),
                   .config_dir = config_dir.Path(),
                   .project_trust_override = true};
  auto owned_coord = pike::test::OpenDurableSession(
      loop, adapter, pipeline,
      pike::session::SessionOpenSpec::New("ctx-delta", db.path()), cfg);
  auto& coord = *owned_coord;

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"find"})
              .has_value());
  CHECK_FALSE(has_tool(adapter.Requests()[0].tools, "mcp__crm__lookup_order"));
  CHECK(has_tool(adapter.Requests()[1].tools, "mcp__crm__lookup_order"));
  const std::string promoted_tip = coord.Snapshot().active_cursor;

  // ReloadResources emits compact diff without re-dumping unchanged AGENTS.md.
  pipeline.SetActiveTools({"read", "bash"});
  WriteFile(workspace.Path() + "/.pike/APPEND_SYSTEM.md", "APPEND_V2\n");
  REQUIRE(coord.Submit(SessionCommand{pike::session::ReloadResources{}})
              .has_value());
  REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"t2"})
              .has_value());

  REQUIRE(::unlink((workspace.Path() + "/.pike/APPEND_SYSTEM.md").c_str()) ==
          0);
  REQUIRE(coord.Submit(SessionCommand{pike::session::ReloadResources{}})
              .has_value());
  REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"t3"})
              .has_value());

  bool saw_v2 = false;
  bool saw_removed_section = false;
  for (const auto& entry : coord.Snapshot().records) {
    if (const auto* d = std::get_if<RuntimeContextDeltaRecord>(&entry.record);
        d != nullptr && d->kind == "resources_reload") {
      CHECK(d->content.find("STABLE_RULES_DO_NOT_REDUMP") == std::string::npos);
      if (d->content.find("APPEND_V2") != std::string::npos) saw_v2 = true;
      if (d->content.find("Removed system prompt sections:") !=
          std::string::npos) {
        saw_removed_section = true;
      }
    }
  }
  CHECK(saw_v2);
  CHECK(saw_removed_section);

  // A fresh pipeline restores promoted tools on resume and branch switches.
  const std::string locator = coord.Snapshot().session_locator;
  owned_coord.reset();
  pike::tools::ToolPipeline resumed_pipe{loop,
                                         {.workspace_root = workspace.Path()}};
  REQUIRE(resumed_pipe.RegisterTool(make_order_tool()).has_value());
  MockAdapter resumed_adapter{MockScript{
      .turns = {TextTurn("resumed"), TextTurn("root"), TextTurn("restored")}}};
  auto resumed_coord = pike::test::OpenDurableSession(
      loop, resumed_adapter, resumed_pipe,
      pike::session::SessionOpenSpec::Open(locator, db.path(), promoted_tip));
  REQUIRE(pike::test::SubmitPromptAndWait(loop, *resumed_coord,
                                          SubmitPrompt{"on the resumed branch"})
              .has_value());
  CHECK(has_tool(resumed_adapter.Requests().back().tools,
                 "mcp__crm__lookup_order"));
  REQUIRE(resumed_coord->Submit(SessionCommand{SwitchBranch{.record_id = ""}})
              .has_value());
  REQUIRE(pike::test::SubmitPromptAndWait(loop, *resumed_coord,
                                          SubmitPrompt{"on a new branch"})
              .has_value());
  CHECK_FALSE(has_tool(resumed_adapter.Requests().back().tools,
                       "mcp__crm__lookup_order"));
  REQUIRE(resumed_coord
              ->Submit(SessionCommand{SwitchBranch{.record_id = promoted_tip}})
              .has_value());
  REQUIRE(pike::test::SubmitPromptAndWait(
              loop, *resumed_coord, SubmitPrompt{"back on the original branch"})
              .has_value());
  CHECK(has_tool(resumed_adapter.Requests().back().tools,
                 "mcp__crm__lookup_order"));
}

TEST_CASE(
    "PromptRun recovery: retry backoff, transient codes, overflow, and backoff "
    "interrupt") {
  SUBCASE(
      "rate-limit retry does not rerun tools and projects countdown; partial "
      "output does not retry") {
    SessionTestFixture fixture;
    auto& [loop, workspace, pipeline] = fixture;

    pike::Error rl =
        pike::MakeError(pike::ErrorCode::kRateLimited, "slow down");
    rl.retry_after_ms = 25;
    MockScript script;
    script.turns = {
        ToolTurn({BashCall("c1", "printf x >> side.txt")}),
        MockTurn{.terminal_error = rl},
        TextTurn("recovered"),
    };
    MockAdapter adapter{std::move(script)};
    SessionCoordinator::Config cfg;
    cfg.model = "mock-model";
    cfg.recovery = FastRecovery(std::chrono::milliseconds{1},
                                std::chrono::milliseconds{5});
    auto owned_coord = pike::test::OpenInMemorySession(loop, adapter, pipeline,
                                                       "s-retry", cfg);
    auto& coord = *owned_coord;

    std::vector<ReadModelPatch> patches;
    auto sub = coord.Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* p = std::get_if<ReadModelPatch>(&ev))
        patches.push_back(*p);
    });
    const auto t0 = pike::EventLoop::Now();
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"})
                .has_value());
    sub.Reset();
    CHECK(pike::EventLoop::Now() - t0 >= std::chrono::milliseconds{25});
    CHECK(ReadFile(workspace.Path() + "/side.txt") == "x");
    CHECK(LastAssistantText(coord.Snapshot()) == "recovered");
    CHECK(CountPatches<RecoveryRetryScheduled>(patches) == 1);
    CHECK(CountPatches<RecoveryRetryCountdown>(patches) >= 1);
    CHECK(CountPatches<RecoveryRetryStarted>(patches) == 1);

    // Partial output emitted before a transient error is never
    // replayed/retried.
    MockScript partial_script;
    partial_script.turns = {
        MockTurn{.events = {TextDelta{.text = "partial"}},
                 .terminal_error = rl},
        TextTurn("must not run"),
    };
    SessionTestFixture::Run partial_run{
        loop, pipeline, std::move(partial_script), "s-partial", cfg};
    CHECK_FALSE(pike::test::SubmitPromptAndWait(loop, partial_run.coordinator,
                                                SubmitPrompt{"go"})
                    .has_value());
    CHECK(partial_run.adapter.Requests().size() == 1);
  }

  SUBCASE(
      "exponential backoff clamps to max_retry_delay; transient vs "
      "non-transient codes") {
    SessionTestFixture fixture;
    auto& [loop, workspace, pipeline] = fixture;
    MockScript script;
    for (int i = 0; i < 4; ++i) {
      script.turns.push_back(
          MockTurn{.terminal_error = pike::MakeError(
                       pike::ErrorCode::kUpstreamServerError, "503")});
    }
    MockAdapter adapter{std::move(script)};
    SessionCoordinator::Config cfg;
    cfg.recovery.max_retries = 3;
    cfg.recovery.base_retry_delay = std::chrono::milliseconds{4};
    cfg.recovery.max_retry_delay = std::chrono::milliseconds{12};
    cfg.recovery.countdown_tick = std::chrono::milliseconds{2};
    auto owned_coord =
        pike::test::OpenInMemorySession(loop, adapter, pipeline, "s-exp", cfg);
    auto& coord = *owned_coord;

    std::vector<std::uint64_t> delays;
    auto sub = coord.Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
        if (const auto* s = std::get_if<RecoveryRetryScheduled>(&p->payload)) {
          delays.push_back(s->delay_ms);
        }
      }
    });
    const auto res =
        pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"});
    sub.Reset();
    REQUIRE_FALSE(res.has_value());
    CHECK(delays == std::vector<std::uint64_t>{4, 8, 12});

    // Transient codes retry; non-transient fail immediately.
    for (const auto code :
         {pike::ErrorCode::kNetworkError, pike::ErrorCode::kTimeout,
          pike::ErrorCode::kRateLimited}) {
      MockScript s;
      s.turns = {MockTurn{.terminal_error = pike::MakeError(code, "t")},
                 TextTurn("ok")};
      SessionTestFixture::Run r{
          loop,
          pipeline,
          std::move(s),
          "s-tr",
          {.recovery = FastRecovery(std::chrono::milliseconds{1},
                                    std::chrono::milliseconds{1}, 1)}};
      CHECK(pike::test::SubmitPromptAndWait(loop, r.coordinator,
                                            SubmitPrompt{"g"})
                .has_value());
    }
    for (const auto code :
         {pike::ErrorCode::kAuthError, pike::ErrorCode::kUpstreamBadRequest,
          pike::ErrorCode::kCancelled}) {
      MockScript s;
      s.turns = {MockTurn{.terminal_error = pike::MakeError(code, "nt")},
                 TextTurn("nope")};
      SessionTestFixture::Run r{
          loop,
          pipeline,
          std::move(s),
          "s-nt",
          {.recovery = FastRecovery(std::chrono::milliseconds{1},
                                    std::chrono::milliseconds{1}, 2)}};
      CHECK_FALSE(pike::test::SubmitPromptAndWait(loop, r.coordinator,
                                                  SubmitPrompt{"g"})
                      .has_value());
      CHECK(r.adapter.Requests().size() == 1);
    }
  }

  SUBCASE("interrupt during retry backoff ends immediately without waiting") {
    SessionTestFixture fixture;
    auto& [loop, workspace, pipeline] = fixture;
    MockScript script;
    script.turns = {
        MockTurn{.terminal_error =
                     pike::MakeError(pike::ErrorCode::kRateLimited, "429")},
        TextTurn("should not run"),
    };
    SessionCoordinator::Config cfg;
    cfg.recovery = FastRecovery(std::chrono::milliseconds{5000},
                                std::chrono::milliseconds{500}, 2);
    SessionTestFixture::Run run{loop, pipeline, std::move(script), "s-int",
                                cfg};
    auto sub = run.coordinator.Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
        if (std::holds_alternative<RecoveryRetryScheduled>(p->payload)) {
          CHECK(run.coordinator.Submit(SessionCommand{InterruptRun{}})
                    .has_value());
        }
      }
    });
    const auto t0 = pike::EventLoop::Now();
    const auto res = pike::test::SubmitPromptAndWait(loop, run.coordinator,
                                                     SubmitPrompt{"go"});
    sub.Reset();
    CHECK(pike::EventLoop::Now() - t0 < std::chrono::seconds{2});
    REQUIRE_FALSE(res.has_value());
    CHECK(run.coordinator.Snapshot().last_outcome ==
          pike::session::RunOutcome::kAborted);
  }
}

TEST_CASE(
    "PromptRun: ToolErrorPresentation omits Error prefix for tool-rendered "
    "bash failures while keeping it for framework errors") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events = {Call("sh_fail", "bash",
                               R"({"command":"echo oops; exit 3"})"),
                          Call("sh_bad", "bash", R"({"command":"   "})"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "handled"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  auto owned_coord = pike::test::OpenInMemorySession(
      loop, adapter, pipeline, "s-bash-err-pres", {.model = "mock-model"});
  auto& coordinator = *owned_coord;

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{"run bash"})
              .has_value());

  std::unordered_map<std::string, ToolExecutionRecord> tools;
  for (const auto& entry : coordinator.Snapshot().records) {
    if (const auto* tool = std::get_if<ToolExecutionRecord>(&entry.record)) {
      tools[tool->tool_call_id] = *tool;
    }
  }
  REQUIRE(tools.contains("sh_fail"));
  REQUIRE(tools.contains("sh_bad"));

  const ToolExecutionRecord& fail = tools.at("sh_fail");
  CHECK(fail.success == false);
  CHECK(fail.content == "oops\nCommand exited with code 3");
  CHECK(fail.content.find("Error[") == std::string::npos);
  CHECK(fail.error_code == "SubprocessFailed");
  CHECK(fail.details_json.find("oops") == std::string::npos);
  glz::generic_u64 fail_det{};
  REQUIRE(!glz::read_json(fail_det, fail.details_json));
  CHECK_FALSE(fail_det.contains("output"));
  CHECK(fail_det["execution_stop"].get_string() == "exited");
  CHECK(fail_det["exit_code"].as<std::int64_t>() == 3);

  const ToolExecutionRecord& bad = tools.at("sh_bad");
  CHECK(bad.success == false);
  CHECK(bad.content.starts_with("Error[InvalidArgument]: "));
  CHECK(bad.error_code == "InvalidArgument");
}
