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
#include <pike/support/EventLoop.hpp>
#include <pike/support/HttpClient.hpp>
#include <pike/support/OffloadPool.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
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

class FakeMcpPort final : public pike::session::McpRuntimePort {
 public:
  std::vector<pike::session::ReadMcpServer> servers{};
  std::string section{};
  bool has_tools{false};
  int reload_calls{0};
  int reload_cancels{0};
  int manage_calls{0};
  int manage_cancels{0};
  bool async_reload{false};
  bool async_manage{false};
  ReloadCallback pending_reload{};
  ManageCallback pending_manage{};

  std::vector<pike::session::ReadMcpServer> SnapshotServers() const override {
    return servers;
  }
  std::string RenderServersSection() const override { return section; }
  bool HasTools() const noexcept override { return has_tools; }

  std::move_only_function<void()> StartReload(bool,
                                              ReloadCallback done) override {
    ++reload_calls;
    if (!async_reload) {
      done(has_tools ? std::size_t{1} : std::size_t{0});
      return {};
    }
    pending_reload = std::move(done);
    return [this]() { ++reload_cancels; };
  }

  std::move_only_function<void()> StartManage(
      const pike::session::ManageMcp& cmd, ManageCallback done) override {
    ++manage_calls;
    if (!async_manage) {
      if (cmd.action == pike::session::McpAction::kDisable) {
        for (auto& s : servers) {
          if (s.name == cmd.server) {
            s.enabled = false;
            s.state = "disabled";
            s.tool_count = 0;
          }
        }
        has_tools = false;
      }
      done("managed");
      return {};
    }
    pending_manage = std::move(done);
    return [this]() { ++manage_cancels; };
  }
};

}  // namespace

TEST_CASE(
    "SessionCoordinator: patch stream, overflow Base recovery, interrupts, and "
    "shared adapter isolation") {
  SUBCASE(
      "patch stream convergence, queue overflow recovery, UserBash, and "
      "Close") {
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
      "InterruptRun cancels in-flight bash tool, UserBash, and isolates shared "
      "ProviderAdapter") {
    pike::EventLoop loop;
    TempDir ws_a;
    TempDir ws_b;
    pike::tools::ToolPipeline pipe_a{loop, {.workspace_root = ws_a.Path()}};
    pike::tools::ToolPipeline pipe_b{loop, {.workspace_root = ws_b.Path()}};

    // 1. Shared ProviderAdapter cancels only session A's OpId.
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

    // 2. InterruptRun cancels slow bash tool call & UserBash non-blockingly.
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
    "SessionCoordinator: ModelRouter affinity, SwitchModel, and thinking "
    "level") {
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
      "Open modes: kInMemory, kSessionId (exact, no prefix), kContinue, kFork, "
      "and errors") {
    pike::test::TempSessionDir db;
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
      CHECK(pike::session::ListPersistedSessions(db.path())->empty());
    }
    {
      auto a = mk();
      auto s = SessionCoordinator::Open(
          loop, a, pipeline, {.model = "mock-model"},
          SessionOpenSpec::WithSessionId("prefixXabc", db.path()));
      REQUIRE(s.has_value());
      REQUIRE(pike::test::SubmitPromptAndWait(loop, **s, SubmitPrompt{"first"})
                  .has_value());
    }
    // Exact session-id never resumes a prefix match.
    {
      auto a = mk();
      auto distinct = SessionCoordinator::Open(
          loop, a, pipeline, {.model = "mock-model"},
          SessionOpenSpec::WithSessionId("prefix_ab", db.path()));
      REQUIRE(distinct.has_value());
      CHECK((*distinct)->Snapshot().records.empty());
    }
    // kContinue resumes most recent; kFork points parentSession to source.
    {
      auto a = mk();
      auto cont =
          SessionCoordinator::Open(loop, a, pipeline, {.model = "mock-model"},
                                   SessionOpenSpec::Continue(db.path()));
      REQUIRE(cont.has_value());
      CHECK((*cont)->Snapshot().session_id == "prefixXabc");

      auto forked = SessionCoordinator::Open(
          loop, a, pipeline, {.model = "mock-model"},
          SessionOpenSpec::Fork("prefixXabc", db.path()));
      REQUIRE(forked.has_value());
      CHECK((*forked)->Snapshot().session_id != "prefixXabc");
      CHECK((*forked)->Snapshot().parent_session.find("prefixXabc") !=
            std::string::npos);

      auto bad_fork = SessionCoordinator::Open(
          loop, a, pipeline, {.model = "mock-model"},
          SessionOpenSpec::Open("prefixXabc", db.path(), "r-missing"));
      REQUIRE_FALSE(bad_fork.has_value());
      CHECK(bad_fork.error().code == pike::ErrorCode::kNotFound);
    }
  }

  SUBCASE(
      "lifecycle commands (/new, /resume, /name, /tree, /fork, /clone, "
      "/import, /export, label)") {
    pike::test::TempSessionDir db;
    SessionTestFixture fixture;
    auto& [loop, workspace, pipeline] = fixture;
    MockAdapter adapter{MockScript{.turns = {TextTurn("r1"), TextTurn("r2")}}};

    auto opened = SessionCoordinator::Open(loop, adapter, pipeline,
                                           {.model = "mock-model"},
                                           SessionOpenSpec::New("", db.path()));
    REQUIRE(opened.has_value());
    SessionCoordinator& coord = **opened;
    StreamRecorder stream{coord};

    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"t1"})
                .has_value());
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"t2"})
                .has_value());
    const std::string first_id = coord.Snapshot().session_id;
    const std::string first_file = coord.Snapshot().session_locator;
    const std::string second_user_id = coord.Snapshot().records[3].id;

    REQUIRE(coord
                .Submit(SessionCommand{
                    pike::session::SetSessionName{.name = "Sprint 3"}})
                .has_value());
    CHECK(coord.Snapshot().session_name == "Sprint 3");
    REQUIRE(coord
                .Submit(SessionCommand{pike::session::SetEntryLabel{
                    .target_id = second_user_id, .label = "ckpt"}})
                .has_value());
    CHECK(coord.Snapshot().labels.size() == 1);

    const std::string export_path = workspace.Path() + "/export.jsonl";
    REQUIRE(coord
                .Submit(SessionCommand{
                    pike::session::ExportSession{.output_path = export_path}})
                .has_value());
    CHECK(ReadFile(export_path).find("\"version\":3") != std::string::npos);

    REQUIRE(coord
                .Submit(SessionCommand{pike::session::ForkSession{
                    .entry_id = second_user_id, .at_entry = false}})
                .has_value());
    CHECK(coord.Snapshot().parent_session == first_file);
    CHECK(coord.Snapshot().forked_editor_text == "t2");

    REQUIRE(coord.Submit(SessionCommand{pike::session::CloneSession{}})
                .has_value());
    REQUIRE(
        coord.Submit(SessionCommand{pike::session::NewSession{}}).has_value());
    CHECK(coord.Snapshot().records.empty());

    REQUIRE(coord
                .Submit(SessionCommand{pike::session::ResumeSession{
                    .session_path_or_id = first_id}})
                .has_value());
    CHECK(coord.Snapshot().session_id == first_id);

    REQUIRE(coord
                .Submit(SessionCommand{
                    SwitchBranch{.record_id = "", .summary = "reset"}})
                .has_value());
    CHECK(std::holds_alternative<BranchSummaryRecord>(
        coord.Snapshot().records.back().record));

    REQUIRE(coord
                .Submit(SessionCommand{
                    pike::session::ImportSession{.input_path = export_path}})
                .has_value());
    CHECK(coord.Snapshot().session_id != first_id);

    const CapturedStream& cap = stream.Captured();
    const auto replayed = ApplyReadModelPatches(cap.initial, cap.patches);
    REQUIRE(replayed.has_value());
    CHECK(*replayed == coord.Snapshot());
  }

  SUBCASE(
      "cwd re-rooting on resume, fail-closed on empty cwd, and failed external "
      "resume rollback") {
    pike::test::TempSessionDir db;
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
    (void)seed(db.path(), ws_a.Path(), "cwd-a", "A", "a");
    (void)seed(db.path(), ws_b.Path(), "cwd-b", "B", "b");

    MockAdapter adapter{MockScript{.turns = {TextTurn("alive")}}};
    pike::tools::ToolPipeline pipe{loop, {.workspace_root = ws_b.Path()}};
    auto open_b_spec = SessionOpenSpec::WithSessionId("cwd-b", db.path());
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
    "SessionCoordinator: MCP runtime port, live admission, settings patch, and "
    "OffloadPool reload") {
  SUBCASE(
      "lazy session_locator, UpdateUserSettings (no MCP reload), and async MCP "
      "cancellation") {
    pike::test::TempSessionDir db;
    TempDir workspace;
    TempDir config_dir;
    pike::EventLoop loop;
    pike::tools::ToolPipeline pipe{loop, {.workspace_root = workspace.Path()}};
    ManualStreamAdapter adapter{42, "aborted"};
    FakeMcpPort mcp;
    mcp.has_tools = true;
    mcp.servers = {{.name = "demo",
                    .enabled = true,
                    .state = "connected",
                    .tool_count = 2}};

    SessionCoordinator::Config cfg;
    cfg.model = "mock-model";
    cfg.resources = {.cwd = workspace.Path(), .config_dir = config_dir.Path()};
    cfg.mcp_runtime = &mcp;

    auto opened = SessionCoordinator::Open(loop, adapter, pipe, cfg,
                                           SessionOpenSpec::New("", db.path()));
    REQUIRE(opened.has_value());
    SessionCoordinator& coord = **opened;
    StreamRecorder stream{coord};

    // Mid-PromptRun admission allows UpdateUserSettings & SetSessionName
    // without MCP reload.
    REQUIRE(
        coord.Submit(SessionCommand{SubmitPrompt{"streaming"}}).has_value());
    pike::config::UserSettingsPatch patch;
    patch.hide_thinking_block = true;
    patch.steering_mode = pike::config::QueueDeliveryMode::kAll;
    REQUIRE(coord
                .Submit(SessionCommand{
                    pike::session::UpdateUserSettings{.patch = patch}})
                .has_value());
    CHECK(mcp.reload_calls == 0);
    CHECK(coord.Snapshot().resources.settings.tui.hide_thinking_block);
    CHECK_FALSE(coord.Submit(SessionCommand{SwitchBranch{}}).has_value());
    REQUIRE(coord.Submit(SessionCommand{InterruptRun{}}).has_value());

    // Async ReloadResources and ManageMcp cancel cleanly on InterruptRun &
    // destructor.
    mcp.async_reload = true;
    mcp.async_manage = true;
    REQUIRE(coord.Submit(SessionCommand{pike::session::ReloadResources{}})
                .has_value());
    REQUIRE(coord.Submit(SessionCommand{InterruptRun{}}).has_value());
    CHECK(mcp.reload_cancels == 1);
    const std::uint64_t rev = coord.Snapshot().revision;
    if (mcp.pending_reload) {
      auto stale = std::move(mcp.pending_reload);
      stale(std::size_t{0});
    }
    CHECK(coord.Snapshot().revision == rev);

    REQUIRE(coord
                .Submit(SessionCommand{pike::session::ManageMcp{
                    .action = pike::session::McpAction::kReconnect,
                    .server = "demo"}})
                .has_value());
    REQUIRE(coord.Submit(SessionCommand{InterruptRun{}}).has_value());
    CHECK(mcp.manage_cancels == 1);

    const CapturedStream& cap = stream.Captured();
    const auto replayed = ApplyReadModelPatches(cap.initial, cap.patches);
    REQUIRE(replayed.has_value());
    CHECK(*replayed == coord.Snapshot());

    REQUIRE(coord.Submit(SessionCommand{pike::session::ReloadResources{}})
                .has_value());
    opened->reset();
    CHECK(mcp.reload_cancels == 2);
  }

  SUBCASE(
      "ReloadResources offloads onto threaded OffloadPool and cancels "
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
  pipeline.SetOutputObserver([&](const pike::tools::ToolOutputChunk& chunk) {
    observed += chunk.text;
    if (!interrupted &&
        observed.find("partial-before-abort\n") != std::string::npos) {
      interrupted_at = pike::EventLoop::Now();
      interrupted =
          coordinator.Submit(SessionCommand{InterruptRun{}}).has_value();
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
