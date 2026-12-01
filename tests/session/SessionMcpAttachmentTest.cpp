#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/ai/MockAdapter.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionMcpAttachment.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using pike::test::TempDir;

using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::session::SessionCoordinator;
using pike::session::SessionMcpAttachment;
using pike::session::SessionMcpMode;
using pike::session::SessionMcpOptions;
using pike::session::SessionOpenSpec;

// Mirrors SessionChannel's RAII ownership order:
//   coordinator -> mcp -> pipeline -> pool -> adapter -> loop.
struct McpSessionHarness {
  pike::EventLoop loop{};
  std::unique_ptr<pike::OffloadPool> pool{};
  MockAdapter adapter{MockScript{}};
  std::unique_ptr<pike::tools::ToolPipeline> pipeline{};
  std::unique_ptr<SessionMcpAttachment> mcp{};
  std::unique_ptr<SessionCoordinator> coordinator{};
  std::string workspace_root{};

  explicit McpSessionHarness(std::string ws) : workspace_root(std::move(ws)) {
    auto created_pool = pike::OffloadPool::CreateInline(loop);
    REQUIRE(created_pool.has_value());
    pool = std::move(*created_pool);
  }

  pike::Status Open(
      SessionOpenSpec spec,
      std::vector<pike::tools::McpServerDefinition> explicit_servers,
      bool fail_fast) {
    pike::tools::ToolPipeline::Config pipe_cfg;
    pipe_cfg.workspace_root = workspace_root;
    pipe_cfg.offload_pool = pool.get();
    pipeline = std::make_unique<pike::tools::ToolPipeline>(loop, pipe_cfg);

    SessionCoordinator::Config sess_cfg;
    sess_cfg.model = "mock-model";
    sess_cfg.provider = "mock";
    sess_cfg.user_bash_working_directory = workspace_root;
    sess_cfg.offload_pool = pool.get();

    SessionMcpOptions mcp_opts;
    mcp_opts.mode = SessionMcpMode::kExplicitOnly;
    mcp = std::make_unique<SessionMcpAttachment>(loop, std::move(mcp_opts),
                                                 std::move(explicit_servers));
    sess_cfg.mcp_runtime = &mcp->Port();

    spec.cwd = workspace_root;
    PIKE_ASSIGN_OR_RETURN(coordinator,
                          SessionCoordinator::Open(loop, adapter, *pipeline,
                                                   std::move(sess_cfg), spec));
    mcp->BindSession(*coordinator, *pipeline, workspace_root);
    return mcp->Start(/*project_trusted=*/false, fail_fast);
  }

  void ResetSession() {
    coordinator.reset();
    mcp.reset();
    pipeline.reset();
  }
};

pike::tools::McpServerDefinition MakeFakeStdioServer(std::string name,
                                                     std::string mode) {
  pike::tools::McpServerDefinition def;
  def.transport = pike::tools::McpTransport::kStdio;
  def.scope = pike::tools::McpConfigScope::kExplicit;
  def.source_path = "test";
  def.exposure = pike::tools::ToolExposure::kDirect;
  def.stdio.name = std::move(name);
  def.stdio.argv = {PIKE_FAKE_MCP_SERVER_BIN, std::move(mode)};
  return def;
}

pike::Status WaitForStartup(pike::EventLoop& loop, SessionMcpAttachment& mcp) {
  std::optional<pike::Status> startup_status;
  pike::AsyncOp watch = mcp.WatchStartup(
      [&startup_status](pike::Status st) { startup_status = std::move(st); });
  if (!startup_status.has_value() && watch.op != 0) {
    PIKE_TRY(loop.RunUntil(watch.op,
                           pike::EventLoop::Now() + std::chrono::seconds{5}));
  }
  REQUIRE(startup_status.has_value());
  return *startup_status;
}

}  // namespace

TEST_CASE("SessionMcpAttachment owns MCP startup and teardown per session") {
  TempDir ws;
  REQUIRE(!ws.Path().empty());

  SUBCASE("hosts explicit MCP servers and tears down cleanly via RAII") {
    McpSessionHarness h{ws.Path()};
    REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-raii"),
                   {MakeFakeStdioServer("demo", "normal")}, /*fail_fast=*/true)
                .has_value());

    CHECK(WaitForStartup(h.loop, *h.mcp).has_value());
    CHECK_FALSE(h.mcp->IsStartupPending());
    CHECK(h.mcp->ToolCount() == 2);

    const auto tools = h.pipeline->ActiveToolNames();
    CHECK(std::find(tools.begin(), tools.end(), "mcp__demo__echo") !=
          tools.end());
    REQUIRE(h.coordinator->Snapshot().mcp_servers.size() == 1);
    CHECK(h.coordinator->Snapshot().mcp_servers[0].name == "demo");

    // Direct RAII destruction without any external shutdown choreography.
    h.ResetSession();
  }

  SUBCASE("destruction cancels pending async MCP startup cleanly") {
    McpSessionHarness h{ws.Path()};
    REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-slow"),
                   {MakeFakeStdioServer("hang", "slow-init")},
                   /*fail_fast=*/false)
                .has_value());
    CHECK(h.mcp->IsStartupPending());
    CHECK(h.mcp->ToolCount() == 0);

    // Destroying the session while MCP startup is still in flight must unwind
    // cleanly without manual shutdown calls.
    h.ResetSession();
  }

  SUBCASE(
      "WatchStartup preserves completed fail_fast errors for late watchers") {
    McpSessionHarness h{ws.Path()};
    REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-fail-late"),
                   {MakeFakeStdioServer("broken", "malformed-list")},
                   /*fail_fast=*/true)
                .has_value());

    // Pump until async fail_fast startup settles before registering a watcher.
    const auto deadline = pike::EventLoop::Now() + std::chrono::seconds{5};
    while (h.mcp->IsStartupPending() && pike::EventLoop::Now() < deadline) {
      const pike::OpId tick = h.loop.CreateOp();
      (void)h.loop.ScheduleTimerAfter(std::chrono::milliseconds{5},
                                      [&h, tick]() { h.loop.Complete(tick); });
      (void)h.loop.RunUntil(tick, deadline);
    }
    REQUIRE_FALSE(h.mcp->IsStartupPending());

    const pike::Status late_status = WaitForStartup(h.loop, *h.mcp);
    CHECK_FALSE(late_status.has_value());
  }
}
