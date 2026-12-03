#include "LoopbackHttpServer.hpp"
#include "SessionTestFixture.hpp"
#include "TempSessionDir.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/ModelRouter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/config/Settings.hpp>
#include <pike/session/ConversationRecord.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/session/SessionDirectory.hpp>
#include <pike/session/SessionMcpAttachment.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/support/HttpClient.hpp>
#include <pike/support/OffloadPool.hpp>
#include <pike/tools/McpConfig.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::session::ApplyReadModelPatches;
using pike::session::BranchSummaryRecord;
using pike::session::CloseSession;
using pike::session::InterruptRun;
using pike::session::ReadModelBase;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::RunOutcome;
using pike::session::RunUserBash;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionOpenSpec;
using pike::session::SessionStatus;
using pike::session::SubmitPrompt;
using pike::session::SwitchBranch;
using pike::session::SwitchModel;
using pike::session::UserBashRecord;
using pike::session::UserPromptRecord;
using pike::test::BashCall;
using pike::test::CapturedStream;
using pike::test::ManualStreamAdapter;
using pike::test::ReadFile;
using pike::test::SessionTestFixture;
using pike::test::StreamRecorder;
using pike::test::TempDir;
using pike::test::TextTurn;
using pike::test::ToolTurn;
using pike::test::WriteFile;

pike::testing::HttpResponseScript OpenAiReply(std::string_view text) {
  return {
      .status = 200,
      .headers = {{"Content-Type", "text/event-stream"}},
      .chunks = {"data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"" +
                 std::string{text} +
                 "\"},\"finish_reason\":null}]}\n\n"
                 "data: {\"choices\":[{\"index\":0,\"delta\":{},"
                 "\"finish_reason\":\"stop\"}]}\n\n"}};
}

}  // namespace

TEST_CASE(
    "SessionCoordinator: patch stream, interrupts, and "
    "shared adapter isolation") {
  SUBCASE("patches replay operator shell output and session close") {
    SessionTestFixture fixture;
    auto& [loop, workspace, pipeline] = fixture;
    MockScript script;
    script.turns = {ToolTurn({BashCall("c1", "echo hi")}), TextTurn("done")};
    SessionTestFixture::Run run{
        loop,
        pipeline,
        std::move(script),
        "s-stream",
        {.model = "mock-model",
         .user_bash_working_directory = workspace.Path()}};
    StreamRecorder full_sub{run.coordinator};

    REQUIRE(pike::test::SubmitPromptAndWait(loop, run.coordinator,
                                            SubmitPrompt{"run"})
                .has_value());
    REQUIRE(pike::test::SubmitUserBashAndWait(loop, run.coordinator,
                                              RunUserBash{.command = "echo ub"})
                .has_value());
    REQUIRE(run.coordinator.Submit(SessionCommand{CloseSession{}}).has_value());
    CHECK(run.coordinator.Snapshot().status == SessionStatus::kClosed);

    const CapturedStream& full = full_sub.Captured();
    CHECK(full.saw_base);
    const auto replayed = ApplyReadModelPatches(full.initial, full.patches);
    REQUIRE(replayed.has_value());
    CHECK(*replayed == run.coordinator.Snapshot());
  }

  SUBCASE(
      "Interrupt stops model and operator shell commands and isolates sessions "
      "sharing a "
      "ProviderAdapter") {
    pike::EventLoop loop;
    TempDir ws_a;
    TempDir ws_b;
    pike::tools::ToolPipeline pipe_a{loop, {.workspace_root = ws_a.Path()}};
    pike::tools::ToolPipeline pipe_b{loop, {.workspace_root = ws_b.Path()}};

    // 1. Interrupting session A leaves the other stream active.
    ManualStreamAdapter shared{101};
    auto ca_owned = pike::test::OpenInMemorySession(
        loop, shared, pipe_a, "sess-a", {.model = "mock-model"});
    auto cb_owned = pike::test::OpenInMemorySession(
        loop, shared, pipe_b, "sess-b", {.model = "mock-model"});
    auto& ca = *ca_owned;
    auto& cb = *cb_owned;
    REQUIRE(ca.Submit(SessionCommand{SubmitPrompt{"a"}}).has_value());
    REQUIRE(cb.Submit(SessionCommand{SubmitPrompt{"b"}}).has_value());
    const pike::OpId op_a = shared.streams[0].op;
    const pike::OpId op_b = shared.streams[1].op;
    REQUIRE(ca.Submit(SessionCommand{InterruptRun{}}).has_value());
    CHECK(shared.cancelled_ops == std::vector<pike::OpId>{op_a});
    CHECK(ca.Snapshot().last_outcome == RunOutcome::kAborted);
    CHECK(cb.HasActiveWork());
    shared.CompleteStream(op_b, "b survived");
    CHECK(cb.Snapshot().last_outcome == RunOutcome::kCompleted);

    // 2. Interrupt stops the slow model and operator shell commands promptly.
    auto wait_for_idle = [&](SessionCoordinator& coord) {
      if (!coord.HasActiveWork()) {
        return;
      }
      const pike::OpId done = loop.CreateOp();
      auto sub = coord.Subscribe([&](const ReadModelEvent&) {
        if (!coord.HasActiveWork()) {
          loop.Complete(done);
        }
      });
      if (!coord.HasActiveWork()) {
        loop.Complete(done);
      }
      (void)loop.RunUntil(done,
                          pike::EventLoop::Now() + std::chrono::seconds{2});
    };
    MockScript slow_script;
    slow_script.turns = {ToolTurn({BashCall("slow", "sleep 20")})};
    SessionTestFixture::Run slow_run{
        loop,
        pipe_a,
        std::move(slow_script),
        "s-bash-int",
        {.user_bash_working_directory = ws_a.Path()}};
    REQUIRE(slow_run.coordinator.Submit(SessionCommand{SubmitPrompt{"go"}})
                .has_value());
    CHECK(slow_run.coordinator.HasActiveWork());
    REQUIRE(slow_run.coordinator.Submit(SessionCommand{InterruptRun{}})
                .has_value());
    wait_for_idle(slow_run.coordinator);
    CHECK_FALSE(slow_run.coordinator.HasActiveWork());
    CHECK(slow_run.coordinator.Snapshot().last_outcome == RunOutcome::kAborted);

    REQUIRE(slow_run.coordinator
                .Submit(SessionCommand{RunUserBash{.command = "sleep 20"}})
                .has_value());
    CHECK(slow_run.coordinator.HasActiveWork());
    REQUIRE(slow_run.coordinator.Submit(SessionCommand{InterruptRun{}})
                .has_value());
    wait_for_idle(slow_run.coordinator);
    CHECK_FALSE(slow_run.coordinator.HasActiveWork());
  }
}

TEST_CASE(
    "SessionCoordinator: inference keeps session affinity when switching "
    "models") {
  pike::EventLoop loop;
  TempDir workspace;
  std::vector<std::string> requests;
  pike::testing::LoopbackHttpServer server{loop, [&](std::string_view req) {
                                             requests.emplace_back(req);
                                             return OpenAiReply("answer");
                                           }};
  REQUIRE(server.ok());
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  pike::ai::ModelRouter::Config rcfg;
  rcfg.providers["local"] = {
      .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl() + "/v1",
  };
  rcfg.declared_models["local"] = {
      {.id = "model-a", .context_window = 100000},
      {.id = "model-b", .context_window = 200000},
  };
  rcfg.default_model = "local/model-a";
  pike::ai::ModelRouter router{*http, std::move(rcfg)};
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  auto owned_coord = pike::test::OpenInMemorySession(
      loop, router, pipeline, "s-router",
      {.model = "local/model-a", .thinking = pike::ai::ThinkingLevel::kHigh});
  auto& coord = *owned_coord;

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"first"})
              .has_value());
  REQUIRE(coord.Submit(SessionCommand{SwitchModel{.model = "local/model-b"}})
              .has_value());
  REQUIRE(coord.CurrentModelInfo().has_value());
  CHECK(coord.CurrentModelInfo()->context_window == 200000);
  REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"second"})
              .has_value());

  REQUIRE(requests.size() == 2);
  CHECK(requests[0].find("\"model\":\"model-a\"") != std::string::npos);
  CHECK(requests[0].find("\"prompt_cache_key\":\"s-router\"") !=
        std::string::npos);
  CHECK(requests[1].find("\"model\":\"model-b\"") != std::string::npos);
  CHECK_FALSE(coord.Submit(SessionCommand{SwitchModel{.model = "missing/m"}})
                  .has_value());
  // Failed switch preserves previous model and metadata.
  CHECK(coord.Snapshot().model == "local/model-b");
}

TEST_CASE(
    "SessionCoordinator: Open modes, lifecycle commands, cwd re-rooting, and "
    "external resume safety") {
  SUBCASE(
      "opening sessions supports in-memory, exact session ID, continue, and "
      "fork modes") {
    pike::test::TempSessionDir session_dir;
    SessionTestFixture fixture;
    auto& [loop, workspace, pipeline] = fixture;
    auto mk = [] { return MockAdapter{MockScript{.turns = {TextTurn("ok")}}}; };

    {
      auto a = mk();
      auto mem =
          SessionCoordinator::Open(loop, a, pipeline, {.model = "mock-model"},
                                   SessionOpenSpec::InMemory("mem-1"));
      REQUIRE(mem.has_value());
      CHECK_FALSE((*mem)->Snapshot().persisted);
      REQUIRE(
          pike::test::SubmitPromptAndWait(loop, **mem, SubmitPrompt{"ephem"})
              .has_value());
      CHECK(pike::session::ListPersistedSessions(session_dir.path())->empty());
    }
    {
      auto a = mk();
      auto s = SessionCoordinator::Open(
          loop, a, pipeline, {.model = "mock-model"},
          SessionOpenSpec::WithSessionId("prefixXabc", session_dir.path()));
      REQUIRE(s.has_value());
      REQUIRE(pike::test::SubmitPromptAndWait(loop, **s, SubmitPrompt{"first"})
                  .has_value());
    }
    // Exact session-id never resumes a prefix match.
    {
      auto a = mk();
      auto distinct = SessionCoordinator::Open(
          loop, a, pipeline, {.model = "mock-model"},
          SessionOpenSpec::WithSessionId("prefix_ab", session_dir.path()));
      REQUIRE(distinct.has_value());
      CHECK((*distinct)->Snapshot().records.empty());
    }
    // kContinue resumes most recent; kFork points parentSession to source.
    {
      auto a = mk();
      auto cont = SessionCoordinator::Open(
          loop, a, pipeline, {.model = "mock-model"},
          SessionOpenSpec::Continue(session_dir.path()));
      REQUIRE(cont.has_value());
      CHECK((*cont)->Snapshot().session_id == "prefixXabc");

      auto forked = SessionCoordinator::Open(
          loop, a, pipeline, {.model = "mock-model"},
          SessionOpenSpec::Fork("prefixXabc", session_dir.path()));
      REQUIRE(forked.has_value());
      CHECK((*forked)->Snapshot().session_id != "prefixXabc");
      CHECK((*forked)->Snapshot().parent_session.find("prefixXabc") !=
            std::string::npos);

      auto missing_session = SessionCoordinator::Open(
          loop, a, pipeline, {.model = "mock-model"},
          SessionOpenSpec::Open("no-such-session", session_dir.path()));
      REQUIRE_FALSE(missing_session.has_value());
      CHECK(missing_session.error().code == pike::ErrorCode::kNotFound);

      const auto missing_branch = (*cont)->Submit(
          SessionCommand{SwitchBranch{.record_id = "r-missing"}});
      REQUIRE_FALSE(missing_branch.has_value());
      CHECK(missing_branch.error().code == pike::ErrorCode::kNotFound);
    }
  }

  SUBCASE(
      "session commands preserve a replayable view of conversation history") {
    pike::test::TempSessionDir session_dir;
    SessionTestFixture fixture;
    auto& [loop, workspace, pipeline] = fixture;
    MockAdapter adapter{MockScript{.turns = {TextTurn("r1"), TextTurn("r2")}}};

    auto opened = SessionCoordinator::Open(
        loop, adapter, pipeline, {.model = "mock-model"},
        SessionOpenSpec::New("", session_dir.path()));
    REQUIRE(opened.has_value());
    SessionCoordinator& coord = **opened;
    StreamRecorder stream{coord};

    const auto before_prompt =
        pike::session::ListPersistedSessions(session_dir.path());
    REQUIRE(before_prompt.has_value());
    CHECK(before_prompt->empty());
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"t1"})
                .has_value());
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"t2"})
                .has_value());
    const std::string first_id = coord.Snapshot().session_id;
    const std::string first_file = coord.Snapshot().session_locator;
    REQUIRE_FALSE(first_file.empty());

    SUBCASE("names the session") {
      REQUIRE(coord
                  .Submit(SessionCommand{
                      pike::session::SetSessionName{.name = "Sprint 3"}})
                  .has_value());
      CHECK(coord.Snapshot().session_name == "Sprint 3");
    }

    SUBCASE("labels a prompt or forks from it") {
      const auto* entry = pike::test::FindRecord<UserPromptRecord>(
          coord.Snapshot(),
          [](const auto& prompt) { return prompt.text == "t2"; });
      REQUIRE(entry != nullptr);
      const auto prompt_id = entry->id;
      SUBCASE("labels the prompt") {
        REQUIRE(coord
                    .Submit(SessionCommand{pike::session::SetEntryLabel{
                        .target_id = prompt_id, .label = "ckpt"}})
                    .has_value());
        REQUIRE(coord.Snapshot().labels.size() == 1);
        CHECK(coord.Snapshot().labels.front().target_id == prompt_id);
        CHECK(coord.Snapshot().labels.front().label == "ckpt");
      }
      SUBCASE("forking a prompt restores its text in the editor") {
        REQUIRE(coord
                    .Submit(SessionCommand{pike::session::ForkSession{
                        .entry_id = prompt_id, .at_entry = false}})
                    .has_value());
        CHECK(coord.Snapshot().parent_session == first_file);
        CHECK(coord.Snapshot().forked_editor_text == "t2");
      }
    }

    SUBCASE("cloning preserves conversation under a new session ID") {
      REQUIRE(coord.Submit(SessionCommand{pike::session::CloneSession{}})
                  .has_value());
      CHECK(coord.Snapshot().session_id != first_id);
      CHECK(pike::test::LastAssistantText(coord.Snapshot()) == "r2");
    }

    SUBCASE("starting fresh clears history and resuming restores it") {
      REQUIRE(coord.Submit(SessionCommand{pike::session::NewSession{}})
                  .has_value());
      CHECK(coord.Snapshot().records.empty());
      REQUIRE(coord
                  .Submit(SessionCommand{pike::session::ResumeSession{
                      .session_path_or_id = first_id}})
                  .has_value());
      CHECK(coord.Snapshot().session_id == first_id);
      CHECK(pike::test::LastAssistantText(coord.Snapshot()) == "r2");
    }

    SUBCASE("switching branches records the supplied summary") {
      REQUIRE(coord
                  .Submit(SessionCommand{
                      SwitchBranch{.record_id = "", .summary = "reset"}})
                  .has_value());
      CHECK(std::holds_alternative<BranchSummaryRecord>(
          coord.Snapshot().records.back().record));
    }

    SUBCASE("imports an exported conversation under a new session ID") {
      const std::string export_path = workspace.Path() + "/export.jsonl";
      REQUIRE(coord
                  .Submit(SessionCommand{
                      pike::session::ExportSession{.output_path = export_path}})
                  .has_value());
      CHECK(ReadFile(export_path).find("\"version\":3") != std::string::npos);
      REQUIRE(coord
                  .Submit(SessionCommand{
                      pike::session::ImportSession{.input_path = export_path}})
                  .has_value());
      CHECK(coord.Snapshot().session_id != first_id);
      CHECK(pike::test::LastAssistantText(coord.Snapshot()) == "r2");
    }

    const CapturedStream& cap = stream.Captured();
    const auto replayed = ApplyReadModelPatches(cap.initial, cap.patches);
    REQUIRE(replayed.has_value());
    CHECK(*replayed == coord.Snapshot());
  }

  SUBCASE(
      "cwd re-rooting on resume, fail-closed on empty cwd, and failed external "
      "resume rollback") {
    pike::test::TempSessionDir session_dir;
    pike::test::TempSessionDir ext_a;
    pike::test::TempSessionDir ext_b;
    pike::EventLoop loop;
    TempDir ws_a;
    TempDir ws_b;

    auto seed = [&](const std::string& dir, const std::string& cwd,
                    const std::string& sid, const std::string& name,
                    const std::string& prompt) {
      MockAdapter a{MockScript{.turns = {TextTurn("ok")}}};
      pike::tools::ToolPipeline p{loop, {.workspace_root = cwd}};
      auto c = pike::test::OpenDurableSession(
          loop, a, p, SessionOpenSpec::WithSessionId(sid, dir),
          {.model = "mock-model"});
      REQUIRE(c->Submit(SessionCommand{pike::session::SetSessionName{name}})
                  .has_value());
      REQUIRE(pike::test::SubmitPromptAndWait(loop, *c, SubmitPrompt{prompt})
                  .has_value());
      return c->Snapshot().session_locator;
    };
    (void)seed(session_dir.path(), ws_a.Path(), "cwd-a", "A", "a");
    (void)seed(session_dir.path(), ws_b.Path(), "cwd-b", "B", "b");

    MockAdapter adapter{MockScript{.turns = {TextTurn("alive")}}};
    pike::tools::ToolPipeline pipe{loop, {.workspace_root = ws_b.Path()}};
    auto open_b_spec =
        SessionOpenSpec::WithSessionId("cwd-b", session_dir.path());
    open_b_spec.cwd = ws_b.Path();
    auto opened = SessionCoordinator::Open(
        loop, adapter, pipe,
        {.model = "mock-model", .user_bash_working_directory = ws_b.Path()},
        std::move(open_b_spec));
    REQUIRE(opened.has_value());
    REQUIRE((*opened)
                ->Submit(SessionCommand{pike::session::ResumeSession{
                    .session_path_or_id = "cwd-a"}})
                .has_value());
    CHECK(pipe.WorkspaceRoot() == ws_a.Path());
    REQUIRE(pike::test::SubmitUserBashAndWait(loop, **opened,
                                              RunUserBash{.command = "pwd"})
                .has_value());
    const auto* ub = std::get_if<UserBashRecord>(
        &(*opened)->Snapshot().records.back().record);
    REQUIRE(ub != nullptr);
    CHECK(ub->output.find(ws_a.Path()) != std::string::npos);

    // Failed external resume leaves previous external store intact.
    const std::string ext_file =
        seed(ext_a.path(), ws_a.Path(), "ext-good", "Good", "hi");
    std::error_code ec;
    std::filesystem::create_directories(ext_b.path(), ec);
    REQUIRE(!ec);
    const std::string bad_file = ext_b.path() + "/corrupt.jsonl";
    WriteFile(bad_file, "{not-valid-json\n");
    REQUIRE((*opened)
                ->Submit(SessionCommand{pike::session::ResumeSession{
                    .session_path_or_id = ext_file}})
                .has_value());
    CHECK_FALSE((*opened)
                    ->Submit(SessionCommand{pike::session::ResumeSession{
                        .session_path_or_id = bad_file}})
                    .has_value());
    CHECK((*opened)->Snapshot().session_id == "ext-good");
    CHECK(pike::test::SubmitPromptAndWait(loop, **opened,
                                          SubmitPrompt{"still ok"})
              .has_value());

    // Resuming a session with empty cwd clears workspace root and fails tools
    // closed.
    const std::string empty_cwd_file = ext_b.path() + "/empty-cwd.jsonl";
    WriteFile(empty_cwd_file, pike::session::EncodeSessionHeaderJson(
                                  "no-cwd", "2026-01-01T00:00:00.000Z", "") +
                                  "\n");
    REQUIRE((*opened)
                ->Submit(SessionCommand{pike::session::ResumeSession{
                    .session_path_or_id = empty_cwd_file}})
                .has_value());
    CHECK(pipe.WorkspaceRoot().empty());
    std::vector<pike::tools::ToolOutcome> outcomes;
    const std::vector<pike::tools::ToolCallRequest> w_req{
        {.id = "w",
         .name = "write",
         .arguments = R"({"path":"x.txt","content":"x"})"}};
    const pike::OpId w_op =
        pipe.StartBatch(w_req, [&](std::vector<pike::tools::ToolOutcome> r) {
          outcomes = std::move(r);
        });
    REQUIRE(
        loop.RunUntil(w_op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    REQUIRE(outcomes.size() == 1);
    CHECK_FALSE(outcomes[0].success);
  }
}

TEST_CASE(
    "SessionCoordinator applies settings and interrupts asynchronous resource "
    "changes") {
  SUBCASE("MCP updates through a session attachment") {
    using pike::session::ManageMcp;
    using pike::session::McpAction;
    using pike::session::McpStateUpdated;
    using pike::session::ReloadResources;

    TempDir workspace;
    TempDir config_dir;
    pike::EventLoop loop;
    pike::tools::ToolPipeline pipeline{loop,
                                       {.workspace_root = workspace.Path()}};
    ManualStreamAdapter adapter{42, "aborted"};
    const std::string gate = workspace.Path() + "/initialize.gate";
    const std::string ready = workspace.Path() + "/initialize.pid";
    WriteFile(gate, "open");
    pike::tools::McpServerDefinition server;
    server.transport = pike::tools::McpTransport::kStdio;
    server.scope = pike::tools::McpConfigScope::kExplicit;
    server.stdio.name = "demo";
    server.stdio.argv = {PIKE_FAKE_MCP_SERVER_BIN, "gate-init", gate, ready};
    pike::session::SessionMcpAttachment mcp{
        loop,
        {.mode = pike::session::SessionMcpMode::kExplicitOnly},
        {std::move(server)}};

    SessionCoordinator::Config cfg;
    cfg.model = "mock-model";
    cfg.resources = {.cwd = workspace.Path(), .config_dir = config_dir.Path()};
    cfg.mcp_runtime = &mcp.Port();
    auto owned_coord = pike::test::OpenInMemorySession(
        loop, adapter, pipeline, "mcp-lifecycle", std::move(cfg));
    auto& coord = *owned_coord;
    StreamRecorder stream{coord};
    mcp.BindSession(coord, pipeline, workspace.Path());
    REQUIRE(
        mcp.Start(/*project_trusted=*/false, /*fail_fast=*/true).has_value());
    const auto connected = [&] {
      const auto& servers = coord.Snapshot().mcp_servers;
      return servers.size() == 1 && servers.front().name == "demo" &&
             servers.front().state == "connected" &&
             servers.front().tool_count == 2;
    };
    REQUIRE(pike::test::PumpUntil(loop, connected));
    const auto connected_servers = coord.Snapshot().mcp_servers;
    REQUIRE(::unlink(gate.c_str()) == 0);

    SUBCASE("settings can change during a prompt without reconnecting MCP") {
      const auto mcp_updates = [&] {
        return pike::test::CountPatches<McpStateUpdated>(
            stream.Captured().patches);
      };
      const auto previous_updates = mcp_updates();
      const auto original_server_pid = ReadFile(ready);
      REQUIRE_FALSE(original_server_pid.empty());
      REQUIRE(coord.Submit(SubmitPrompt{"streaming"}).has_value());
      REQUIRE(coord.Snapshot().status == SessionStatus::kRunning);
      pike::config::UserSettingsPatch patch;
      patch.hide_thinking_block = true;
      patch.steering_mode = pike::config::QueueDeliveryMode::kAll;
      REQUIRE(coord.Submit(pike::session::UpdateUserSettings{.patch = patch})
                  .has_value());
      CHECK(coord.Snapshot().resources.settings.tui.hide_thinking_block);
      CHECK(coord.Snapshot().status == SessionStatus::kRunning);
      CHECK(coord.Snapshot().mcp_servers == connected_servers);
      CHECK(mcp_updates() == previous_updates);
      CHECK_FALSE(coord.Submit(SwitchBranch{}).has_value());
      REQUIRE(coord.Submit(InterruptRun{}).has_value());
      REQUIRE(
          coord.Submit(ManageMcp{.action = McpAction::kStatus}).has_value());
      CHECK(coord.Snapshot().mcp_servers == connected_servers);
      CHECK(ReadFile(ready) == original_server_pid);
    }

    auto cancel_mcp = [&](const SessionCommand& command, bool destroy) {
      REQUIRE(::unlink(ready.c_str()) == 0);
      const auto before = coord.Snapshot();
      const auto patches_before = stream.Captured().patches.size();
      REQUIRE(coord.Submit(command).has_value());
      pid_t initializing_pid = 0;
      REQUIRE(pike::test::PumpUntil(loop, [&] {
        const auto receipt = pike::test::ReadFileOrEmpty(ready);
        const auto [end, error] = std::from_chars(
            receipt.data(), receipt.data() + receipt.size(), initializing_pid);
        return error == std::errc{} && end == receipt.data() + receipt.size() &&
               initializing_pid > 0;
      }));
      REQUIRE(coord.HasActiveWork());
      if (destroy) {
        owned_coord.reset();
      } else {
        REQUIRE(coord.Submit(InterruptRun{}).has_value());
        CHECK_FALSE(coord.HasActiveWork());
      }

      // Reap the blocked subprocess with the gate still closed.
      REQUIRE(pike::test::PumpUntil(loop, [&] {
        return ::kill(initializing_pid, 0) == -1 && errno == ESRCH;
      }));
      CHECK(stream.Captured().patches.size() == patches_before);
      if (!destroy) {
        CHECK(coord.Snapshot() == before);
        const CapturedStream& captured = stream.Captured();
        const auto replayed =
            ApplyReadModelPatches(captured.initial, captured.patches);
        REQUIRE(replayed.has_value());
        CHECK(*replayed == coord.Snapshot());

        WriteFile(gate, "open");
        REQUIRE(coord.Submit(ReloadResources{}).has_value());
        REQUIRE(pike::test::PumpUntil(loop,
                                      [&] { return !coord.HasActiveWork(); }));
        CHECK(connected());
        CHECK(pike::test::CountPatches<pike::session::ResourcesReloaded>(
                  captured.patches) > 0);
      }
    };

    SUBCASE("interrupt reaps an MCP server initializing during reload") {
      cancel_mcp(ReloadResources{}, /*destroy=*/false);
    }
    SUBCASE("interrupt reaps an MCP server initializing during reconnect") {
      cancel_mcp(ManageMcp{.action = McpAction::kReconnect, .server = "demo"},
                 /*destroy=*/false);
    }
    SUBCASE("destruction reaps an MCP server initializing during reload") {
      cancel_mcp(ReloadResources{}, /*destroy=*/true);
    }
    SUBCASE("destruction reaps an MCP server initializing during reconnect") {
      cancel_mcp(ManageMcp{.action = McpAction::kReconnect, .server = "demo"},
                 /*destroy=*/true);
    }
  }

  SUBCASE(
      "Reloading resources leaves the session responsive to Interrupt and "
      "stops "
      "cleanly") {
    pike::EventLoop loop;
    auto pool = pike::OffloadPool::Create(loop, 1);
    REQUIRE(pool.has_value());
    TempDir workspace;
    TempDir config_dir;
    std::error_code ec;
    std::filesystem::create_directories(workspace.Path() + "/.pike/prompts",
                                        ec);
    REQUIRE(!ec);
    WriteFile(workspace.Path() + "/.pike/prompts/fast.md", "body");

    pike::tools::ToolPipeline pipe{loop, {.workspace_root = workspace.Path()}};
    MockAdapter adapter{MockScript{}};
    SessionCoordinator::Config cfg;
    cfg.model = "mock-model";
    cfg.offload_pool = pool->get();
    cfg.resources = {.cwd = workspace.Path(),
                     .config_dir = config_dir.Path(),
                     .project_trust_override = false};
    auto owned_coord = pike::test::OpenInMemorySession(
        loop, adapter, pipe, "s-offload", std::move(cfg));
    auto& coord = *owned_coord;

    pike::OpId reload_op = loop.CreateOp();
    auto sub = coord.Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* p = std::get_if<ReadModelPatch>(&ev);
          p != nullptr &&
          std::holds_alternative<pike::session::ResourcesReloaded>(
              p->payload) &&
          reload_op != 0) {
        loop.Complete(reload_op);
      }
    });
    REQUIRE(coord
                .Submit(SessionCommand{pike::session::SetProjectTrust{
                    .action =
                        pike::session::ProjectTrustAction::kTrustSessionOnly}})
                .has_value());
    REQUIRE(loop.RunUntil(reload_op,
                          pike::EventLoop::Now() + std::chrono::seconds{5})
                .has_value());
    reload_op = 0;
    CHECK(coord.Snapshot().resources.project_trusted);
    CHECK(coord.Snapshot().resources.prompt_templates.size() == 1);

    REQUIRE(coord.Submit(SessionCommand{pike::session::ReloadResources{}})
                .has_value());
    REQUIRE(coord.Submit(SessionCommand{InterruptRun{}}).has_value());
    CHECK_FALSE(coord.HasActiveWork());
    sub.Reset();
  }
}

TEST_CASE(
    "SessionCoordinator: InterruptRun settles foreground bash within settle "
    "window preserving partial output per ADR-0003") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(),
       .bash = {.termination_grace = std::chrono::milliseconds{500},
                .interrupt_settle_wait = std::chrono::milliseconds{150}}}};

  MockScript script;
  script.turns = {
      MockTurn{
          .events =
              {pike::ai::ToolCall{
                   .index = 0,
                   .id = "c_trap_bash",
                   .name = "bash",
                   .arguments =
                       R"({"command":"trap '' TERM; echo partial-before-abort; exec sleep 60"})"},
               StreamFinished{.reason = FinishReason::kToolCalls}}},
  };
  MockAdapter adapter{std::move(script)};
  auto owned_coord = pike::test::OpenInMemorySession(
      loop, adapter, pipeline, "s-bash-adr0003", {.model = "mock-model"});
  auto& coordinator = *owned_coord;

  std::string observed;
  bool interrupted = false;
  std::optional<pike::EventLoop::Deadline> interrupted_at;
  auto subscription = coordinator.Subscribe([&](const ReadModelEvent& event) {
    const auto* patch = std::get_if<ReadModelPatch>(&event);
    if (patch == nullptr) {
      return;
    }
    const auto* delta =
        std::get_if<pike::session::ToolOutputDelta>(&patch->payload);
    if (delta == nullptr || delta->tool_call_id != "c_trap_bash") {
      return;
    }
    observed += delta->text;
    if (!interrupted && observed.contains("partial-before-abort\n")) {
      interrupted_at = pike::EventLoop::Now();
      interrupted = coordinator.Submit(InterruptRun{}).has_value();
    }
  });

  const auto result =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
  REQUIRE(interrupted);
  REQUIRE(interrupted_at.has_value());
  const auto settle_elapsed = pike::EventLoop::Now() - *interrupted_at;
  CHECK(settle_elapsed < std::chrono::milliseconds{450});
  REQUIRE(!result.has_value());
  CHECK(result.error().code == pike::ErrorCode::kCancelled);
  CHECK(coordinator.Snapshot().last_outcome ==
        pike::session::RunOutcome::kAborted);

  bool saw_record = false;
  for (const auto& stored : coordinator.Snapshot().records) {
    if (const auto* tool =
            std::get_if<pike::session::ToolExecutionRecord>(&stored.record)) {
      if (tool->tool_call_id == "c_trap_bash") {
        saw_record = true;
        CHECK_FALSE(tool->success);
        CHECK(tool->error_code == "Cancelled");
        CHECK(tool->content.find("Error[") == std::string::npos);
        CHECK(tool->content.find("partial-before-abort\n") !=
              std::string::npos);
        CHECK(tool->content.ends_with("Command aborted"));
        CHECK(tool->details_json.find(R"("execution_stop":"aborted")") !=
              std::string::npos);
      }
    }
  }
  CHECK(saw_record);

  const pike::OpId reap_marker = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{650},
                                [&] { loop.Complete(reap_marker); });
  REQUIRE(loop.RunUntil(reap_marker,
                        pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
}

TEST_CASE(
    "Session Coordinator maps terminal outcomes and model finish reasons to "
    "stop_reason and lets Interrupt outrank concurrent errors") {
  using pike::session::AssistantTurnRecord;
  using pike::session::RunFinished;

  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;

  SUBCASE(
      "completed, aborted, and error runs map every finish reason to its "
      "contract stop_reason") {
    struct Case {
      FinishReason finish_reason;
      RunOutcome expected_outcome;
      std::optional<pike::Error> terminal_error;
      std::string_view expected_stop_reason;
      std::string_view label;
    };

    const std::vector<Case> cases = {
        {FinishReason::kStop, RunOutcome::kCompleted, std::nullopt, "stop",
         "completed/stop"},
        {FinishReason::kLength, RunOutcome::kCompleted, std::nullopt, "length",
         "completed/length"},
        {FinishReason::kToolCalls, RunOutcome::kCompleted, std::nullopt,
         "tool_calls", "completed/tool_calls"},
        {FinishReason::kContentFilter, RunOutcome::kCompleted, std::nullopt,
         "error", "completed/content_filter"},
        {FinishReason::kStop, RunOutcome::kAborted,
         pike::MakeError(pike::ErrorCode::kCancelled, "cancelled"), "aborted",
         "aborted/stop"},
        {FinishReason::kLength, RunOutcome::kAborted,
         pike::MakeError(pike::ErrorCode::kCancelled, "cancelled"), "aborted",
         "aborted/length"},
        {FinishReason::kToolCalls, RunOutcome::kAborted,
         pike::MakeError(pike::ErrorCode::kCancelled, "cancelled"), "aborted",
         "aborted/tool_calls"},
        {FinishReason::kContentFilter, RunOutcome::kAborted,
         pike::MakeError(pike::ErrorCode::kCancelled, "cancelled"), "aborted",
         "aborted/content_filter"},
        {FinishReason::kStop, RunOutcome::kError,
         pike::MakeError(pike::ErrorCode::kUpstreamBadRequest, "bad request"),
         "error", "error/stop"},
        {FinishReason::kLength, RunOutcome::kError,
         pike::MakeError(pike::ErrorCode::kUpstreamBadRequest, "bad request"),
         "error", "error/length"},
        {FinishReason::kToolCalls, RunOutcome::kError,
         pike::MakeError(pike::ErrorCode::kUpstreamBadRequest, "bad request"),
         "error", "error/tool_calls"},
        {FinishReason::kContentFilter, RunOutcome::kError,
         pike::MakeError(pike::ErrorCode::kUpstreamBadRequest, "bad request"),
         "error", "error/content_filter"},
    };

    for (const Case& tc : cases) {
      CAPTURE(tc.label);
      MockScript script;
      script.turns = {MockTurn{
          .events = {TextDelta{.text = "partial"},
                     StreamFinished{.reason = tc.finish_reason}},
          .terminal_error = tc.terminal_error,
      }};
      SessionTestFixture::Run run{loop,
                                  pipeline,
                                  std::move(script),
                                  "s-stop-matrix",
                                  {.model = "mock-model"}};

      std::optional<RunFinished> finished;
      auto sub = run.coordinator.Subscribe([&](const ReadModelEvent& ev) {
        if (const auto* patch = std::get_if<ReadModelPatch>(&ev)) {
          if (const auto* rf = std::get_if<RunFinished>(&patch->payload)) {
            finished = *rf;
          }
        }
      });

      const auto res = pike::test::SubmitPromptAndWait(loop, run.coordinator,
                                                       SubmitPrompt{"probe"});
      sub.Reset();

      REQUIRE(finished.has_value());
      CHECK(finished->outcome == tc.expected_outcome);
      CHECK(run.coordinator.Snapshot().last_outcome == tc.expected_outcome);
      if (tc.expected_outcome == RunOutcome::kCompleted) {
        CHECK(res.has_value());
        CHECK(finished->finish_reason == tc.finish_reason);
      } else {
        CHECK_FALSE(res.has_value());
      }

      const auto* turn_entry = pike::test::FindRecord<AssistantTurnRecord>(
          run.coordinator.Snapshot(),
          [](const AssistantTurnRecord&) { return true; });
      REQUIRE(turn_entry != nullptr);
      CHECK(std::get<AssistantTurnRecord>(turn_entry->record).stop_reason ==
            tc.expected_stop_reason);
    }
  }

  SUBCASE(
      "Interrupt resolves to Aborted even when a concurrent provider error "
      "arrives") {
    ManualStreamAdapter adapter{1, "upstream 500",
                                pike::ErrorCode::kUpstreamServerError};
    auto owned = pike::test::OpenInMemorySession(loop, adapter, pipeline,
                                                 "s-interrupt-beats-error",
                                                 {.model = "mock-model"});
    auto& coord = *owned;

    std::optional<RunFinished> finished;
    auto sub = coord.Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* patch = std::get_if<ReadModelPatch>(&ev)) {
        if (const auto* rf = std::get_if<RunFinished>(&patch->payload)) {
          finished = *rf;
        }
      }
    });

    REQUIRE(coord.Submit(SessionCommand{SubmitPrompt{"go"}}).has_value());
    REQUIRE(coord.HasActiveWork());
    REQUIRE(adapter.streams.size() == 1);
    adapter.EmitEvent(adapter.streams[0].op, TextDelta{.text = "partial"});
    REQUIRE(coord.Submit(SessionCommand{InterruptRun{}}).has_value());
    sub.Reset();

    REQUIRE(finished.has_value());
    CHECK(finished->outcome == RunOutcome::kAborted);
    CHECK(finished->error_code == "UpstreamServerError");
    CHECK(finished->error_message == "upstream 500");

    const auto& snap = coord.Snapshot();
    CHECK(snap.last_outcome == RunOutcome::kAborted);
    CHECK(snap.last_error_code.empty());
    CHECK(snap.last_error_message.empty());
    REQUIRE(coord.LastRunError().has_value());
    CHECK(coord.LastRunError()->code == pike::ErrorCode::kUpstreamServerError);
    CHECK(coord.LastRunError()->message == "upstream 500");

    const auto* turn_entry = pike::test::FindRecord<AssistantTurnRecord>(
        snap, [](const AssistantTurnRecord&) { return true; });
    REQUIRE(turn_entry != nullptr);
    if (turn_entry != nullptr) {
      CHECK(std::get<AssistantTurnRecord>(turn_entry->record).stop_reason ==
            "aborted");
    }
  }

  SUBCASE(
      "a provider failure without Interrupt resolves to Error while a layer-0 "
      "cancellation resolves to Aborted") {
    MockScript err_script;
    err_script.turns = {
        MockTurn{.terminal_error = pike::MakeError(
                     pike::ErrorCode::kUpstreamServerError, "500")}};
    SessionCoordinator::Config no_retry;
    no_retry.model = "mock-model";
    no_retry.recovery.max_retries = 0;
    SessionTestFixture::Run err_run{loop, pipeline, std::move(err_script),
                                    "s-real-err", no_retry};
    const auto err_res = pike::test::SubmitPromptAndWait(
        loop, err_run.coordinator, SubmitPrompt{"fail"});
    REQUIRE_FALSE(err_res.has_value());
    CHECK(err_res.error().code == pike::ErrorCode::kUpstreamServerError);
    CHECK(err_run.coordinator.Snapshot().last_outcome == RunOutcome::kError);
    CHECK(err_run.coordinator.Snapshot().last_error_code ==
          "UpstreamServerError");

    MockScript cancel_script;
    cancel_script.turns = {
        MockTurn{.terminal_error = pike::MakeError(pike::ErrorCode::kCancelled,
                                                   "transfer cancelled")}};
    SessionTestFixture::Run cancel_run{loop, pipeline, std::move(cancel_script),
                                       "s-cancel-err", no_retry};
    const auto cancel_res = pike::test::SubmitPromptAndWait(
        loop, cancel_run.coordinator, SubmitPrompt{"cancel"});
    REQUIRE_FALSE(cancel_res.has_value());
    CHECK(cancel_res.error().code == pike::ErrorCode::kCancelled);
    CHECK(cancel_run.coordinator.Snapshot().last_outcome ==
          RunOutcome::kAborted);
    CHECK(cancel_run.coordinator.Snapshot().last_error_code.empty());
  }
}
