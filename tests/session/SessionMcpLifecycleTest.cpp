#include "McpHttpFixtures.hpp"
#include "TestDsl.hpp"
#include "pike/session/Interaction.hpp"
#include "pike/tools/ExecutionPolicy.hpp"

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;
using namespace std::chrono_literals;

struct McpSessionHarness {
  EventLoop loop{};
  ModelRuntime models{ModelRuntime::CreateMock({})};
  std::unique_ptr<OffloadPool> pool{*OffloadPool::CreateInline(loop)};
  std::unique_ptr<ToolPipeline> pipeline{};
  std::unique_ptr<SessionCoordinator> coordinator{};
  std::string ws{};
  explicit McpSessionHarness(std::string r) : ws(std::move(r)) {}
  Status Open(SessionOpenSpec spec, std::vector<McpServerDefinition> srvs,
              bool fail_fast, SessionMcpConfig mcp_cfg = {},
              ExecutionPolicy policy = ExecutionPolicy::FullAccess(),
              bool allow_interactions = true) {
    pipeline = std::make_unique<ToolPipeline>(
        loop,
        ToolPipeline::Config{.workspace_root = ws, .offload_pool = pool.get()});
    if (mcp_cfg.mode == SessionMcpMode::kDisabled) {
      mcp_cfg.mode = SessionMcpMode::kExplicitOnly;
    }
    mcp_cfg.explicit_servers = std::move(srvs);
    mcp_cfg.fail_fast = fail_fast;
    spec.cwd = ws;
    PIKE_ASSIGN_OR_RETURN(
        coordinator,
        SessionCoordinator::Open(loop, models, *pipeline,
                                 {.model = "mock-model",
                                  .provider = "mock",
                                  .user_bash_working_directory = ws,
                                  .mcp = std::move(mcp_cfg),
                                  .offload_pool = pool.get(),
                                  .execution_policy = std::move(policy),
                                  .allow_interactions = allow_interactions},
                                 spec));
    return Ok();
  }
  void Reset() {
    coordinator.reset();
    pipeline.reset();
  }
};

}  // namespace

TEST_CASE("SessionCoordinator owns MCP startup and teardown per session") {
  TempDir ws;
  REQUIRE_FALSE(ws.Path().empty());

  SUBCASE("hosts explicit MCP servers and tears down cleanly via RAII") {
    McpSessionHarness h{ws.Path()};
    REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-raii"),
                   {MakeFakeStdioMcpServer("demo", "normal")}, true)
                .has_value());
    CHECK(WaitForMcpStartup(h.loop, *h.coordinator, 5s).has_value());
    std::optional<Status> settled;
    CHECK(h.coordinator
              ->WatchMcpStartup([&](Status s) { settled = std::move(s); })
              .op == 0);
    REQUIRE(settled.has_value());
    CHECK(settled->has_value());
    const auto ts = h.pipeline->ActiveToolNames();
    CHECK(std::ranges::count_if(ts, [](const std::string& n) {
            return n.starts_with("mcp__demo__");
          }) == 2);
    CHECK(ContainsName(ts, "mcp__demo__echo"));
    REQUIRE(h.coordinator->Snapshot().mcp_servers.size() == 1);
    const auto& s = h.coordinator->Snapshot().mcp_servers[0];
    CHECK(s.name == "demo");
    CHECK(s.state == McpServerState::kConnected);
    CHECK(s.tool_count == 2);
    h.Reset();
  }

  SUBCASE("only initial direct declarations delay an unrelated prompt") {
    McpSessionHarness h{ws.Path()};
    h.models = ModelRuntime::CreateMock({.turns = {TextTurn("first")}});
    const auto slow =
        MakeFakeStdioMcpServer("slow", "gate-init", ToolExposure::kDeferred,
                               {ws.Path() + "/gate", ws.Path() + "/pid"});
    const auto direct =
        MakeFakeStdioMcpServer("direct", "normal", ToolExposure::kDirect);
    REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-background"), {slow, direct},
                   false)
                .has_value());
    REQUIRE(PromptSync(h.loop, *h.coordinator, "unrelated").has_value());
    const auto& requests = h.models.Inference().RecordedRequests();
    REQUIRE(requests.size() == 1);
    const auto& schemas = requests.front().tools;
    CHECK(std::ranges::find(schemas, "mcp__direct__echo", &ToolSchema::name) !=
          schemas.end());
    CHECK(std::ranges::find(schemas, "tool_search", &ToolSchema::name) !=
          schemas.end());
    CHECK(std::ranges::any_of(
        h.coordinator->Snapshot().mcp_servers, [](const auto& server) {
          return server.name == "slow" &&
                 server.state == McpServerState::kConnecting;
        }));
    h.Reset();
  }

  SUBCASE(
      "a newly reconciled direct server delays the next declaration snapshot") {
    McpSessionHarness h{ws.Path()};
    h.models = ModelRuntime::CreateMock({.turns = {TextTurn("ready")}});
    REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-reconcile-ready"), {}, false)
                .has_value());
    REQUIRE(WaitForMcpStartup(h.loop, *h.coordinator, 5s).has_value());
    const auto gate = ws.Path() + "/gate";
    const auto server =
        MakeFakeStdioMcpServer("added", "gate-init", ToolExposure::kDirect,
                               {gate, ws.Path() + "/pid"});
    REQUIRE(
        h.coordinator
            ->Submit(ReconcileMcpServers{.operations = {{.server = server}}})
            .has_value());
    REQUIRE(
        h.coordinator->Submit(SubmitPrompt{.prompt = "use the current tools"})
            .has_value());
    CHECK(h.models.Inference().RecordedRequests().empty());
    WriteFile(gate, "ready");
    REQUIRE(PumpUntil(
        h.loop,
        [&] {
          return h.coordinator->Snapshot().turn_settled() &&
                 h.coordinator->Snapshot().prompt_runs == 1;
        },
        5s));
    const auto& requests = h.models.Inference().RecordedRequests();
    REQUIRE(requests.size() == 1);
    CHECK(std::ranges::find(requests.front().tools, "mcp__added__echo",
                            &ToolSchema::name) != requests.front().tools.end());
  }

  SUBCASE("destruction cancels pending async MCP startup cleanly") {
    McpSessionHarness h{ws.Path()};
    REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-slow"),
                   {MakeFakeStdioMcpServer("hang", "slow-init")}, false)
                .has_value());
    std::optional<Status> st;
    auto w =
        h.coordinator->WatchMcpStartup([&](Status s) { st = std::move(s); });
    CHECK(w.op != 0);
    CHECK_FALSE(st.has_value());
    CHECK(std::ranges::none_of(
        h.pipeline->ActiveToolNames(),
        [](const std::string& n) { return n.starts_with("mcp__hang__"); }));
    REQUIRE(h.coordinator->Snapshot().mcp_servers.size() == 1);
    CHECK(h.coordinator->Snapshot().mcp_servers[0].name == "hang");
    CHECK(h.coordinator->Snapshot().mcp_servers[0].state ==
          McpServerState::kConnecting);
    h.Reset();
    w.Cancel();
  }

  SUBCASE("WatchMcpStartup preserves completed fail_fast errors") {
    McpSessionHarness h{ws.Path()};
    REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-fail-late"),
                   {MakeFakeStdioMcpServer("broken", "malformed-list")}, true)
                .has_value());
    const Status first = WaitForMcpStartup(h.loop, *h.coordinator, 5s);
    REQUIRE_FALSE(first.has_value());
    std::optional<Status> late;
    CHECK(h.coordinator->WatchMcpStartup([&](Status s) { late = std::move(s); })
              .op == 0);
    REQUIRE(late.has_value());
    CheckErr(*late, first.error().code);
  }

  SUBCASE("re-entrant destruction inside WatchMcpStartup and on_diagnostic") {
    {
      McpSessionHarness h{ws.Path()};
      REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-reentrant-watch"),
                     {MakeFakeStdioMcpServer("demo", "normal")}, true)
                  .has_value());
      bool cb_fired = false;
      auto watch = h.coordinator->WatchMcpStartup([&](Status s) {
        cb_fired = true;
        CHECK(s.has_value());
        h.coordinator.reset();
      });
      REQUIRE(watch.op != 0);
      REQUIRE(h.loop.RunUntil(watch.op, EventLoop::Now() + 5s).has_value());
      CHECK(cb_fired);
      CHECK(h.coordinator == nullptr);
    }

    {
      TempDir cfg_dir;
      WriteFile(cfg_dir.Path() + "/mcp.json", "{invalid json");
      McpSessionHarness h{ws.Path()};
      std::string seen_diag;
      std::string payload_after_dtor;
      std::string owned_tag(128, 'd');
      SessionMcpConfig opts{
          .mode = SessionMcpMode::kDiscoverConfig,
          .default_config_dir = cfg_dir.Path(),
          .on_diagnostic =
              [&h, &seen_diag, &payload_after_dtor,
               tag = std::move(owned_tag)](std::string msg) {
                seen_diag = std::move(msg);
                h.coordinator.reset();
                payload_after_dtor = tag;
              },
      };
      REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-reentrant-diag"), {}, false,
                     std::move(opts))
                  .has_value());
      CHECK_FALSE(seen_diag.empty());
      CHECK(payload_after_dtor.size() == 128U);
      CheckHas(h.coordinator->Snapshot().last_mcp_status,
               "MCP startup failed:");
      h.Reset();
    }

    {
      McpSessionHarness h{ws.Path()};
      REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-reentrant-state-patch"),
                     {MakeFakeStdioMcpServer("demo", "normal")}, false)
                  .has_value());
      bool destroyed_on_ready = false;
      auto sub = h.coordinator->Subscribe([&](const ReadModelEvent& ev) {
        const auto* patch = std::get_if<ReadModelPatch>(&ev);
        const auto* mcp_upd =
            patch ? std::get_if<McpStateUpdated>(&patch->payload) : nullptr;
        if (mcp_upd && !mcp_upd->servers.empty() &&
            mcp_upd->servers[0].state == McpServerState::kConnected) {
          destroyed_on_ready = true;
          h.coordinator.reset();
        }
      });
      REQUIRE(PumpUntil(h.loop, [&] { return h.coordinator == nullptr; }, 5s));
      CHECK(destroyed_on_ready);
      sub.Reset();
    }
  }

  SUBCASE("CloseSession shuts down MCP host and unregisters MCP tools") {
    McpSessionHarness h{ws.Path()};
    REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-close"),
                   {MakeFakeStdioMcpServer("demo", "normal")}, true)
                .has_value());
    REQUIRE(WaitForMcpStartup(h.loop, *h.coordinator, 5s).has_value());
    CHECK(ContainsName(h.pipeline->ActiveToolNames(), "mcp__demo__echo"));
    REQUIRE(h.coordinator->Submit(CloseSession{}).has_value());
    CHECK(std::ranges::none_of(
        h.pipeline->ActiveToolNames(),
        [](const std::string& n) { return n.starts_with("mcp__demo__"); }));
    h.Reset();
  }
}

namespace {

bool PumpUntilCoord(EventLoop& loop, SessionCoordinator& c,
                    std::function<bool()> pred,
                    std::chrono::milliseconds timeout = 5s) {
  if (pred()) return true;
  const OpId done = loop.CreateOp();
  auto sub = c.Subscribe([&](const ReadModelEvent&) {
    if (pred()) loop.Complete(done);
  });
  if (pred()) {
    loop.Complete(done);
    return true;
  }
  const Status st = loop.RunUntil(done, EventLoop::Now() + timeout);
  return st.has_value() && pred();
}

std::string FindToolResultContent(const SessionCoordinator& coord,
                                  std::string_view tool_call_id) {
  for (const auto& rec : coord.Snapshot().records) {
    if (rec.record &&
        std::holds_alternative<ToolExecutionRecord>(*rec.record)) {
      const auto& tr = std::get<ToolExecutionRecord>(*rec.record);
      if (tr.tool_call_id == tool_call_id) {
        return tr.content;
      }
    }
  }
  return {};
}

}  // namespace

TEST_CASE(
    "SessionCoordinator: MCP elicitation/create forwards through unified "
    "pending_interactions") {
  TempDir ws;
  REQUIRE_FALSE(ws.Path().empty());

  SUBCASE(
      "allow_interactions=false omits elicitation capability on stdio and "
      "HTTP") {
    McpSessionHarness h{ws.Path()};
    pike::testing::FakeMcpHttpServer http_srv{h.loop,
                                              {.elicitation_tools = true}};
    REQUIRE(http_srv.ok());

    h.models = ModelRuntime::CreateMock(
        {.turns = {
             ToolTurn({
                 ToolCall{.id = "sc",
                          .name = "mcp__stdio_srv__check_caps",
                          .arguments = "{}"},
                 ToolCall{.id = "hc",
                          .name = "mcp__http_srv__check_caps",
                          .arguments = "{}"},
                 ToolCall{.id = "sp",
                          .name = "mcp__stdio_srv__protected_action",
                          .arguments = "{}"},
                 ToolCall{.id = "hp",
                          .name = "mcp__http_srv__protected_action",
                          .arguments = "{}"},
             }),
             TextTurn("done"),
         }});

    auto stdio_def = MakeFakeStdioMcpServer("stdio_srv", "elicitation");
    stdio_def.stdio.initialize_timeout = stdio_def.stdio.request_timeout = 5s;
    auto http_def = MakeHttpMcpServer("http_srv", http_srv.McpUrl());

    REQUIRE(h.Open(SessionOpenSpec::InMemory("elic-noninteractive"),
                   {stdio_def, http_def}, true, {},
                   ExecutionPolicy::FullAccess(), /*allow_interactions=*/false)
                .has_value());
    REQUIRE(WaitForMcpStartup(h.loop, *h.coordinator, 5s).has_value());

    int opened = 0;
    auto watch = OnPatch<InteractionOpened>(
        *h.coordinator, [&](const InteractionOpened&) { ++opened; });

    REQUIRE(h.coordinator->Submit(SubmitPrompt{"check caps"}).has_value());
    REQUIRE(PumpUntilCoord(h.loop, *h.coordinator,
                           [&]() { return h.coordinator->turn_settled(); }));
    CHECK(opened == 0);
    CHECK(h.coordinator->Snapshot().pending_interactions.empty());
    CHECK(FindToolResultContent(*h.coordinator, "sc") == "elicitation=false");
    CHECK(FindToolResultContent(*h.coordinator, "hc") == "elicitation=false");
    CheckHas(FindToolResultContent(*h.coordinator, "sp"), "-32601");
    CheckHas(FindToolResultContent(*h.coordinator, "hp"), "-32601");
    h.Reset();
  }

  SUBCASE(
      "allow_interactions=true forwards stdio and HTTP POST SSE elicitation "
      "without auto-approval") {
    McpSessionHarness h{ws.Path()};
    pike::testing::FakeMcpHttpServer http_srv{h.loop,
                                              {.elicitation_tools = true}};
    REQUIRE(http_srv.ok());

    h.models = ModelRuntime::CreateMock(
        {.turns = {
             ToolTurn({
                 ToolCall{.id = "sc",
                          .name = "mcp__stdio_srv__check_caps",
                          .arguments = "{}"},
                 ToolCall{.id = "hc",
                          .name = "mcp__http_srv__check_caps",
                          .arguments = "{}"},
                 ToolCall{.id = "sp",
                          .name = "mcp__stdio_srv__protected_action",
                          .arguments = "{}"},
                 ToolCall{.id = "hp",
                          .name = "mcp__http_srv__protected_action",
                          .arguments = "{}"},
             }),
             ToolTurn({
                 ToolCall{.id = "hp2",
                          .name = "mcp__http_srv__protected_action",
                          .arguments = "{}"},
             }),
             TextTurn("all complete"),
         }});

    auto stdio_def = MakeFakeStdioMcpServer("stdio_srv", "elicitation");
    stdio_def.stdio.initialize_timeout = stdio_def.stdio.request_timeout = 5s;
    auto http_def = MakeHttpMcpServer("http_srv", http_srv.McpUrl());

    REQUIRE(h.Open(SessionOpenSpec::InMemory("elic-interactive"),
                   {stdio_def, http_def}, true, {},
                   ExecutionPolicy::FullAccess(), /*allow_interactions=*/true)
                .has_value());
    REQUIRE(WaitForMcpStartup(h.loop, *h.coordinator, 5s).has_value());

    StreamRecorder recorder{*h.coordinator};
    REQUIRE(h.coordinator->Submit(SubmitPrompt{"run protected"}).has_value());

    // 1. Stdio elicitation opens even under ExecutionPolicy::FullAccess().
    REQUIRE(PumpUntilCoord(h.loop, *h.coordinator, [&]() {
      return h.coordinator->Snapshot().pending_interactions.size() == 1U;
    }));
    const PendingInteraction first =
        h.coordinator->Snapshot().pending_interactions[0];
    CHECK(first.kind() == "mcp_elicitation");
    CHECK_FALSE(first.turn_id.empty());
    CHECK(first.tool_call_id == "sp");
    const auto* first_elic =
        std::get_if<McpElicitationInteraction>(&first.payload);
    REQUIRE(first_elic != nullptr);
    if (first_elic != nullptr) {
      CHECK(first_elic->request.server_name == "stdio_srv");
      CHECK(first_elic->request.message == "Confirm protected action?");
      CheckHas(first_elic->request.requested_schema_json, "\"confirm\"");
      CheckHas(first_elic->request.params_json,
               "\"extraField\":\"keep-verbatim\"");
    }

    // ActiveToolExecution for `sp` reports `awaiting_interaction_id`.
    bool found_awaiting = false;
    for (const auto& t : h.coordinator->Snapshot().active_tools) {
      if (t.tool_call_id == "sp") {
        found_awaiting = (t.awaiting_interaction_id ==
                          std::optional<std::string>{first.interaction_id});
      }
    }
    CHECK(found_awaiting);

    // Hot-switching ExecutionPolicy to FullAccess NEVER auto-approves an open
    // mcp_elicitation interaction.
    REQUIRE(h.coordinator
                ->Submit(
                    SetExecutionPolicy{.policy = ExecutionPolicy::FullAccess()})
                .has_value());
    REQUIRE(h.coordinator->Snapshot().pending_interactions.size() == 1U);
    CHECK(h.coordinator->Snapshot().pending_interactions[0].interaction_id ==
          first.interaction_id);

    // Wrong resolution payload kind or invalid content_json fails cleanly
    // without closing the pending interaction.
    CheckErr(h.coordinator->Submit(ResolveInteraction{
                 .interaction_id = first.interaction_id,
                 .resolution = ToolApprovalResolution{},
             }),
             ErrorCode::kInvalidArgument);
    CheckErr(h.coordinator->Submit(ResolveInteraction{
                 .interaction_id = first.interaction_id,
                 .resolution =
                     McpElicitationResolution{
                         .response = {.action = McpElicitationAction::kAccept,
                                      .content_json = "{not valid json"},
                     },
             }),
             ErrorCode::kInvalidArgument);
    CHECK(h.coordinator->Snapshot().pending_interactions.size() == 1U);

    for (const auto* content : {"{}", R"({"confirm":"yes"})"}) {
      CheckErr(h.coordinator->Submit(ResolveInteraction{
                   .interaction_id = first.interaction_id,
                   .resolution =
                       McpElicitationResolution{
                           .response = {.action = McpElicitationAction::kAccept,
                                        .content_json = content}},
               }),
               ErrorCode::kInvalidArgument);
      REQUIRE(h.coordinator->Snapshot().pending_interactions.size() == 1U);
    }
    // Resolve stdio elicitation with Accept + structured content.
    REQUIRE(
        h.coordinator
            ->Submit(ResolveInteraction{
                .interaction_id = first.interaction_id,
                .resolution =
                    McpElicitationResolution{
                        .response =
                            {.action = McpElicitationAction::kAccept,
                             .content_json =
                                 R"({"confirm":true,"note":"ok-from-host"})"},
                    },
            })
            .has_value());

    // 2. HTTP POST SSE elicitation opens next.
    REQUIRE(PumpUntilCoord(h.loop, *h.coordinator, [&]() {
      return h.coordinator->Snapshot().pending_interactions.size() == 1U &&
             h.coordinator->Snapshot().pending_interactions[0].interaction_id !=
                 first.interaction_id;
    }));
    const PendingInteraction second =
        h.coordinator->Snapshot().pending_interactions[0];
    CHECK(second.kind() == "mcp_elicitation");
    CHECK(second.tool_call_id == "hp");
    const auto* second_elic =
        std::get_if<McpElicitationInteraction>(&second.payload);
    REQUIRE(second_elic != nullptr);
    if (second_elic != nullptr) {
      CHECK(second_elic->request.server_name == "http_srv");
      CHECK(second_elic->request.message == "Confirm HTTP action?");
      CheckHas(second_elic->request.params_json,
               "\"hostMeta\":\"verbatim-http\"");
    }

    // Resolve HTTP elicitation with Decline.
    REQUIRE(
        h.coordinator
            ->Submit(ResolveInteraction{
                .interaction_id = second.interaction_id,
                .resolution =
                    McpElicitationResolution{
                        .response = {.action = McpElicitationAction::kDecline},
                    },
            })
            .has_value());

    // 3. Turn 2 HTTP elicitation opens -> resolve with Cancel (does NOT abort
    // the PromptRun, returns {"action":"cancel"} to MCP server).
    REQUIRE(PumpUntilCoord(h.loop, *h.coordinator, [&]() {
      return h.coordinator->Snapshot().pending_interactions.size() == 1U &&
             h.coordinator->Snapshot().pending_interactions[0].interaction_id !=
                 second.interaction_id;
    }));
    const PendingInteraction third =
        h.coordinator->Snapshot().pending_interactions[0];
    CHECK(third.kind() == "mcp_elicitation");
    CHECK(third.tool_call_id == "hp2");
    REQUIRE(
        h.coordinator
            ->Submit(ResolveInteraction{
                .interaction_id = third.interaction_id,
                .resolution =
                    McpElicitationResolution{
                        .response = {.action = McpElicitationAction::kCancel},
                    },
            })
            .has_value());

    REQUIRE(PumpUntilCoord(h.loop, *h.coordinator,
                           [&]() { return h.coordinator->turn_settled(); }));
    CHECK(h.coordinator->Snapshot().last_outcome == RunOutcome::kCompleted);
    CHECK(h.coordinator->Snapshot().pending_interactions.empty());
    CHECK(FindToolResultContent(*h.coordinator, "sc") == "elicitation=true");
    CHECK(FindToolResultContent(*h.coordinator, "hc") == "elicitation=true");
    CheckContainsAll(FindToolResultContent(*h.coordinator, "sp"),
                     {R"("action":"accept")", R"("note":"ok-from-host")"});
    CheckHas(FindToolResultContent(*h.coordinator, "hp"),
             R"("action":"decline")");
    CheckHas(FindToolResultContent(*h.coordinator, "hp2"),
             R"("action":"cancel")");
    VerifyPatchesMatchSnapshot(recorder, h.coordinator->Snapshot());
    h.Reset();
  }

  SUBCASE(
      "tool_approval followed by mcp_elicitation and InterruptRun cleanup") {
    McpSessionHarness h{ws.Path()};
    pike::testing::FakeMcpHttpServer http_srv{h.loop,
                                              {.elicitation_tools = true}};
    REQUIRE(http_srv.ok());

    h.models = ModelRuntime::CreateMock(
        {.turns = {
             ToolTurn({
                 ToolCall{.id = "p1",
                          .name = "mcp__http_srv__protected_action",
                          .arguments = "{}"},
             }),
             TextTurn("never reached"),
         }});

    auto http_def = MakeHttpMcpServer("http_srv", http_srv.McpUrl());
    REQUIRE(h.Open(SessionOpenSpec::InMemory("elic-approval-interrupt"),
                   {http_def}, true, {}, ExecutionPolicy::ApprovalRequired(),
                   /*allow_interactions=*/true)
                .has_value());
    REQUIRE(WaitForMcpStartup(h.loop, *h.coordinator, 5s).has_value());

    StreamRecorder recorder{*h.coordinator};
    std::vector<InteractionResolved> resolved_log;
    auto res_sub = OnPatch<InteractionResolved>(
        *h.coordinator,
        [&](const InteractionResolved& ev) { resolved_log.push_back(ev); });

    REQUIRE(h.coordinator->Submit(SubmitPrompt{"do protected"}).has_value());

    // First: ToolApprovalInteraction opens because protected_action is
    // mutating.
    REQUIRE(PumpUntilCoord(h.loop, *h.coordinator, [&]() {
      return h.coordinator->Snapshot().pending_interactions.size() == 1U;
    }));
    const PendingInteraction approval =
        h.coordinator->Snapshot().pending_interactions[0];
    CHECK(approval.kind() == "tool_approval");
    REQUIRE(
        h.coordinator
            ->Submit(ResolveInteraction{
                .interaction_id = approval.interaction_id,
                .resolution =
                    ToolApprovalResolution{
                        .decision = {.kind = ToolApprovalDecisionKind::kAccept},
                    },
            })
            .has_value());

    // Second: MCP server sends elicitation/create -> mcp_elicitation opens on
    // the same unified pending_interactions queue.
    REQUIRE(PumpUntilCoord(h.loop, *h.coordinator, [&]() {
      return h.coordinator->Snapshot().pending_interactions.size() == 1U &&
             h.coordinator->Snapshot().pending_interactions[0].interaction_id !=
                 approval.interaction_id;
    }));
    const PendingInteraction elic =
        h.coordinator->Snapshot().pending_interactions[0];
    CHECK(elic.kind() == "mcp_elicitation");

    // InterruptRun cancels open mcp_elicitation cleanly and settles Aborted.
    REQUIRE(h.coordinator->Submit(InterruptRun{}).has_value());
    REQUIRE(PumpUntilCoord(h.loop, *h.coordinator,
                           [&]() { return h.coordinator->turn_settled(); }));
    CHECK(h.coordinator->Snapshot().last_outcome == RunOutcome::kAborted);
    CHECK(h.coordinator->Snapshot().pending_interactions.empty());
    bool saw_interrupted_elic = false;
    for (const auto& r : resolved_log) {
      if (r.interaction_id == elic.interaction_id &&
          r.reason == InteractionCloseReason::kInterrupted) {
        saw_interrupted_elic = true;
      }
    }
    CHECK(saw_interrupted_elic);
    VerifyPatchesMatchSnapshot(recorder, h.coordinator->Snapshot());
    h.Reset();
  }

  SUBCASE(
      "stdio server crash mid-elicitation clears pending_interactions "
      "cleanly") {
    McpSessionHarness h{ws.Path()};
    h.models = ModelRuntime::CreateMock(
        {.turns = {
             ToolTurn({
                 ToolCall{.id = "crash1",
                          .name = "mcp__crashy__protected_action",
                          .arguments = "{}"},
             }),
             TextTurn("recovered from crashed server"),
         }});

    auto stdio_def = MakeFakeStdioMcpServer("crashy", "elicitation-crash");
    stdio_def.stdio.initialize_timeout = stdio_def.stdio.request_timeout = 5s;
    REQUIRE(h.Open(SessionOpenSpec::InMemory("elic-crash"), {stdio_def}, true,
                   {}, ExecutionPolicy::FullAccess(),
                   /*allow_interactions=*/true)
                .has_value());
    REQUIRE(WaitForMcpStartup(h.loop, *h.coordinator, 5s).has_value());

    StreamRecorder recorder{*h.coordinator};
    REQUIRE(h.coordinator->Submit(SubmitPrompt{"call crashy"}).has_value());
    REQUIRE(PumpUntilCoord(h.loop, *h.coordinator,
                           [&]() { return h.coordinator->turn_settled(); }));
    CHECK(h.coordinator->Snapshot().last_outcome == RunOutcome::kCompleted);
    CHECK(h.coordinator->Snapshot().pending_interactions.empty());
    VerifyPatchesMatchSnapshot(recorder, h.coordinator->Snapshot());
    h.Reset();
  }
}
