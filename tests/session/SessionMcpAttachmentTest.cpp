#include "TestDsl.hpp"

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
  std::unique_ptr<SessionMcpAttachment> mcp{};
  std::unique_ptr<SessionCoordinator> coordinator{};
  std::string ws{};
  explicit McpSessionHarness(std::string r) : ws(std::move(r)) {}
  Status Open(SessionOpenSpec spec, std::vector<McpServerDefinition> srvs,
              bool fail_fast, SessionMcpOptions opts = {}) {
    pipeline = std::make_unique<ToolPipeline>(
        loop,
        ToolPipeline::Config{.workspace_root = ws, .offload_pool = pool.get()});
    if (opts.mode == SessionMcpMode::kDisabled) {
      opts.mode = SessionMcpMode::kExplicitOnly;
    }
    mcp = std::make_unique<SessionMcpAttachment>(loop, std::move(opts),
                                                 std::move(srvs));
    spec.cwd = ws;
    PIKE_ASSIGN_OR_RETURN(coordinator, SessionCoordinator::Open(
                                           loop, models, *pipeline,
                                           {.model = "mock-model",
                                            .provider = "mock",
                                            .user_bash_working_directory = ws,
                                            .mcp_runtime = &mcp->Port(),
                                            .offload_pool = pool.get()},
                                           spec));
    mcp->BindSession(*coordinator, *pipeline, ws);
    return mcp->Start(false, fail_fast);
  }
  void Reset() {
    coordinator.reset();
    mcp.reset();
    pipeline.reset();
  }
};

}  // namespace

TEST_CASE("SessionMcpAttachment owns MCP startup and teardown per session") {
  TempDir ws;
  REQUIRE_FALSE(ws.Path().empty());

  SUBCASE("hosts explicit MCP servers and tears down cleanly via RAII") {
    McpSessionHarness h{ws.Path()};
    REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-raii"),
                   {MakeFakeStdioMcpServer("demo", "normal")}, true)
                .has_value());
    CHECK(WaitForMcpStartup(h.loop, *h.mcp, 5s).has_value());
    std::optional<Status> settled;
    CHECK(h.mcp->WatchStartup([&](Status s) { settled = std::move(s); }).op ==
          0);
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

  SUBCASE("destruction cancels pending async MCP startup cleanly") {
    McpSessionHarness h{ws.Path()};
    REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-slow"),
                   {MakeFakeStdioMcpServer("hang", "slow-init")}, false)
                .has_value());
    std::optional<Status> st;
    auto w = h.mcp->WatchStartup([&](Status s) { st = std::move(s); });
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

  SUBCASE("WatchStartup preserves completed fail_fast errors") {
    McpSessionHarness h{ws.Path()};
    REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-fail-late"),
                   {MakeFakeStdioMcpServer("broken", "malformed-list")}, true)
                .has_value());
    const Status first = WaitForMcpStartup(h.loop, *h.mcp, 5s);
    REQUIRE_FALSE(first.has_value());
    std::optional<Status> late;
    CHECK(h.mcp->WatchStartup([&](Status s) { late = std::move(s); }).op == 0);
    REQUIRE(late.has_value());
    CheckErr(*late, first.error().code);
  }

  SUBCASE("re-entrant destruction inside WatchStartup and on_diagnostic") {
    {
      McpSessionHarness h{ws.Path()};
      REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-reentrant-watch"),
                     {MakeFakeStdioMcpServer("demo", "normal")}, true)
                  .has_value());
      bool cb_fired = false;
      auto watch = h.mcp->WatchStartup([&](Status s) {
        cb_fired = true;
        CHECK(s.has_value());
        h.coordinator.reset();
        h.mcp.reset();
      });
      REQUIRE(watch.op != 0);
      REQUIRE(h.loop.RunUntil(watch.op, EventLoop::Now() + 5s).has_value());
      CHECK(cb_fired);
      CHECK(h.mcp == nullptr);
    }

    {
      TempDir cfg_dir;
      WriteFile(cfg_dir.Path() + "/mcp.json", "{invalid json");
      McpSessionHarness h{ws.Path()};
      std::string seen_diag;
      std::string payload_after_dtor;
      std::string owned_tag(128, 'd');
      SessionMcpOptions opts{
          .mode = SessionMcpMode::kDiscoverConfig,
          .default_config_dir = cfg_dir.Path(),
          .on_diagnostic =
              [&h, &seen_diag, &payload_after_dtor,
               tag = std::move(owned_tag)](std::string msg) {
                seen_diag = std::move(msg);
                h.coordinator.reset();
                h.mcp.reset();
                payload_after_dtor = tag;
              },
      };
      REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-reentrant-diag"), {}, false,
                     std::move(opts))
                  .has_value());
      CHECK_FALSE(seen_diag.empty());
      CHECK(payload_after_dtor.size() == 128U);
      CHECK(h.mcp == nullptr);
    }
  }
}
