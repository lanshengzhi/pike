#include "ImageTestData.hpp"
#include "SessionTestFixture.hpp"
#include "TempSessionDir.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

#include <pike/ai/ModelRuntime.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/ConversationRecord.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::MessageRole;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::ModelRuntime;
using pike::ai::ReasoningDelta;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ThinkingSignature;
using pike::ai::ToolCall;
using pike::session::AssistantTurnRecord;
using pike::session::ConversationRecord;
using pike::session::InterruptRun;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::RecoveryConfig;
using pike::session::RecoveryRetryCountdown;
using pike::session::RecoveryRetryScheduled;
using pike::session::RecoveryRetryStarted;
using pike::session::RunUserBash;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionStatus;
using pike::session::SubmitPrompt;
using pike::session::SwitchBranch;
using pike::session::ToolExecutionRecord;
using pike::session::UserPromptRecord;
using pike::test::BashCall;
using pike::test::CountPatches;
using pike::test::FindRecord;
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
    "Prompt Run: multi-turn tool loop, error survival, and live streaming") {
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
      "tool failures feed back without aborting and provider errors fail "
      "cleanly") {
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
  }
}

TEST_CASE(
    "PromptRun: interleaved thinking/text/tool_use blocks, vision gate, and "
    "shell environment") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  WriteFile(workspace.Path() + "/pic.png", MakeMinimalPng(2, 2));

  SUBCASE("preserves interleaved blocks and thought signatures") {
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
    CHECK(run.models.Inference().RecordedRequests()[1].messages[1].blocks ==
          first->blocks);
  }

  const auto has_image = [](const pike::ai::InferenceRequest& request) {
    return std::ranges::any_of(request.messages, [](const auto& message) {
      return std::ranges::any_of(message.content_blocks, [](const auto& block) {
        return std::holds_alternative<pike::ai::ImageBlock>(block);
      });
    });
  };

  SUBCASE(
      "text-only models and models with unknown capabilities receive no "
      "images") {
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
      const auto* entry = FindRecord<ToolExecutionRecord>(
          run.coordinator.Snapshot(),
          [](const auto& tool) { return tool.tool_call_id == "img"; });
      REQUIRE(entry != nullptr);
      CHECK_FALSE(std::get<ToolExecutionRecord>(entry->record).success);
      REQUIRE(run.models.Inference().RecordedRequests().size() == 2);
      CHECK_FALSE(has_image(run.models.Inference().RecordedRequests().back()));
    }
  }

  SUBCASE("models with vision receive images from read") {
    MockScript vision;
    vision.models = {{.id = "vis",
                      .provider = "mock",
                      .input_modalities = {pike::ai::InputModality::kText,
                                           pike::ai::InputModality::kImage}}};
    vision.turns = {ToolTurn({Call("img", "read", R"({"path":"pic.png"})")}),
                    TextTurn("ok")};
    SessionTestFixture::Run run{
        loop, pipeline, std::move(vision), "s-vis", {.model = "vis"}};
    REQUIRE(pike::test::SubmitPromptAndWait(loop, run.coordinator,
                                            SubmitPrompt{"see"})
                .has_value());
    REQUIRE(run.models.Inference().RecordedRequests().size() == 2);
    CHECK(has_image(run.models.Inference().RecordedRequests().back()));
  }

  SUBCASE("model-invoked bash receives the session ID and model") {
    MockScript script{
        .turns = {
            ToolTurn({Call(
                "env", "bash",
                R"({"command":"printf '%s|%s' \"$PIKE_SESSION_ID\" \"$PIKE_MODEL\""})")}),
            TextTurn("ok")}};
    SessionTestFixture::Run run{
        loop, pipeline, std::move(script), "s-env", {.model = "mock-model"}};
    REQUIRE(pike::test::SubmitPromptAndWait(loop, run.coordinator,
                                            SubmitPrompt{"check env"})
                .has_value());
    const auto* entry = FindRecord<ToolExecutionRecord>(
        run.coordinator.Snapshot(),
        [](const auto& tool) { return tool.tool_call_id == "env"; });
    REQUIRE(entry != nullptr);
    CHECK(std::get<ToolExecutionRecord>(entry->record).content ==
          "s-env|mock-model");
  }

  SUBCASE("operator shell commands do not inherit the session ID or model") {
    const pike::test::ScopedEnv session_id_env{"PIKE_SESSION_ID", "leaked"};
    const pike::test::ScopedEnv model_env{"PIKE_MODEL", "leaked"};
    SessionTestFixture::Run run{
        loop,
        pipeline,
        MockScript{},
        "s-user-bash",
        {.model = "mock-model",
         .user_bash_working_directory = workspace.Path()}};
    REQUIRE(pike::test::SubmitUserBashAndWait(
                loop, run.coordinator,
                RunUserBash{
                    .command =
                        R"(printf '[%s|%s]' "$PIKE_SESSION_ID" "$PIKE_MODEL")",
                    .exclude_from_context = true})
                .has_value());
    CHECK(FindRecord<pike::session::UserBashRecord>(
              run.coordinator.Snapshot(), [](const auto& command) {
                return command.output == "[|]";
              }) != nullptr);
  }
}

TEST_CASE(
    "PromptRun: tools promoted by search are visible on their branch and after "
    "resume") {
  pike::EventLoop loop;
  TempDir workspace;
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
  };
  pike::test::TempSessionDir session_dir;
  auto adapter = ModelRuntime::CreateMock(std::move(script));
  SessionCoordinator::Config cfg;
  cfg.model = "mock-model";
  auto owned_coord = pike::test::OpenDurableSession(
      loop, adapter, pipeline,
      pike::session::SessionOpenSpec::New("ctx-delta", session_dir.path()),
      cfg);
  auto& coord = *owned_coord;

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"find"})
              .has_value());
  CHECK_FALSE(has_tool(adapter.Inference().RecordedRequests()[0].tools,
                       "mcp__crm__lookup_order"));
  CHECK(has_tool(adapter.Inference().RecordedRequests()[1].tools,
                 "mcp__crm__lookup_order"));
  const std::string promoted_tip = coord.Snapshot().active_cursor;

  // A fresh pipeline restores promoted tools on resume and branch switches.
  const std::string locator = coord.Snapshot().session_locator;
  owned_coord.reset();
  pike::tools::ToolPipeline resumed_pipe{loop,
                                         {.workspace_root = workspace.Path()}};
  REQUIRE(resumed_pipe.RegisterTool(make_order_tool()).has_value());
  auto resumed_adapter = ModelRuntime::CreateMock(MockScript{
      .turns = {TextTurn("resumed"), TextTurn("root"), TextTurn("restored")}});
  auto resumed_coord = pike::test::OpenDurableSession(
      loop, resumed_adapter, resumed_pipe,
      pike::session::SessionOpenSpec::Open(locator, session_dir.path()));
  REQUIRE(pike::test::SubmitPromptAndWait(loop, *resumed_coord,
                                          SubmitPrompt{"on the resumed branch"})
              .has_value());
  CHECK(has_tool(resumed_adapter.Inference().RecordedRequests().back().tools,
                 "mcp__crm__lookup_order"));
  REQUIRE(resumed_coord->Submit(SessionCommand{SwitchBranch{.record_id = ""}})
              .has_value());
  REQUIRE(pike::test::SubmitPromptAndWait(loop, *resumed_coord,
                                          SubmitPrompt{"on a new branch"})
              .has_value());
  CHECK_FALSE(
      has_tool(resumed_adapter.Inference().RecordedRequests().back().tools,
               "mcp__crm__lookup_order"));
  REQUIRE(resumed_coord
              ->Submit(SessionCommand{SwitchBranch{.record_id = promoted_tip}})
              .has_value());
  REQUIRE(pike::test::SubmitPromptAndWait(
              loop, *resumed_coord, SubmitPrompt{"back on the original branch"})
              .has_value());
  CHECK(has_tool(resumed_adapter.Inference().RecordedRequests().back().tools,
                 "mcp__crm__lookup_order"));
}

TEST_CASE(
    "Prompt Run: resource reload delivers changed and removed system prompt "
    "sections via append-only Runtime Context Delta") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  TempDir config_dir;
  REQUIRE(::mkdir((workspace.Path() + "/.pike").c_str(), 0755) == 0);
  WriteFile(workspace.Path() + "/AGENTS.md", "STABLE_RULES_DO_NOT_REDUMP\n");
  WriteFile(workspace.Path() + "/.pike/APPEND_SYSTEM.md", "APPEND_V1\n");

  SessionCoordinator::Config cfg;
  cfg.model = "mock-model";
  cfg.resources = {.cwd = workspace.Path(),
                   .config_dir = config_dir.Path(),
                   .project_trust_override = true};
  SessionTestFixture::Run run{
      loop, pipeline,
      MockScript{.turns = {TextTurn("initial"), TextTurn("updated"),
                           TextTurn("removed"), TextTurn("steady")}},
      "s-resource-reload", cfg};
  auto& coord = run.coordinator;
  REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"initial"})
              .has_value());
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

  REQUIRE(coord.Submit(SessionCommand{pike::session::ReloadResources{}})
              .has_value());
  REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"t4"})
              .has_value());

  REQUIRE(run.models.Inference().RecordedRequests().size() == 4);
  const auto& req0 = run.models.Inference().RecordedRequests()[0];
  const auto& req1 = run.models.Inference().RecordedRequests()[1];
  const auto& req2 = run.models.Inference().RecordedRequests()[2];
  const auto& req3 = run.models.Inference().RecordedRequests()[3];

  // Session Genesis freezes the initial system prompt verbatim across reloads.
  CHECK(req0.system.find("STABLE_RULES_DO_NOT_REDUMP") != std::string::npos);
  CHECK(req0.system.find("APPEND_V1") != std::string::npos);
  CHECK(req1.system == req0.system);
  CHECK(req2.system == req0.system);
  CHECK(req3.system == req0.system);

  // Turn 2 appends an update delta containing APPEND_V2 without re-dumping
  // unchanged sections.
  REQUIRE(req1.messages.size() == req0.messages.size() + 3);
  CHECK(req1.messages[0] == req0.messages[0]);
  const std::string& update_delta = req1.messages[2].content;
  CHECK(update_delta.find("APPEND_V2") != std::string::npos);
  CHECK(update_delta.find("STABLE_RULES_DO_NOT_REDUMP") == std::string::npos);

  // Turn 3 keeps the prior prefix byte-identical and appends a removal delta
  // without re-dumping unchanged sections or stale APPEND_V2 content.
  REQUIRE(req2.messages.size() == req1.messages.size() + 3);
  for (std::size_t i = 0; i < req1.messages.size(); ++i) {
    CHECK(req2.messages[i] == req1.messages[i]);
  }
  const std::string& removal_delta = req2.messages[5].content;
  CHECK_FALSE(removal_delta.empty());
  CHECK(removal_delta.find("STABLE_RULES_DO_NOT_REDUMP") == std::string::npos);
  CHECK(removal_delta.find("APPEND_V2") == std::string::npos);

  // Turn 4 after an unchanged reload appends no extra delta message.
  REQUIRE(req3.messages.size() == req2.messages.size() + 2);
  for (std::size_t i = 0; i < req2.messages.size(); ++i) {
    CHECK(req3.messages[i] == req2.messages[i]);
  }
}

TEST_CASE(
    "PromptRun recovery: retry backoff, transient codes and backoff "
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
    auto adapter = ModelRuntime::CreateMock(std::move(script));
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
    CHECK(partial_run.models.Inference().RecordedRequests().size() == 1);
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
    auto adapter = ModelRuntime::CreateMock(std::move(script));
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
      CHECK(r.models.Inference().RecordedRequests().size() == 1);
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
    "Prompt Run: tool-rendered Command Execution failures omit framework error "
    "prefix while validation errors keep it") {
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
  auto adapter = ModelRuntime::CreateMock(std::move(script));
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
