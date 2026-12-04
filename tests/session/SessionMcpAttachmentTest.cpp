#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/ai/ModelRuntime.hpp"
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

using pike::ai::MockScript;
using pike::ai::ModelRuntime;
using pike::session::SessionCoordinator;
using pike::session::SessionMcpAttachment;
using pike::session::SessionMcpMode;
using pike::session::SessionMcpOptions;
using pike::session::SessionOpenSpec;

// Mirrors SessionChannel's RAII ownership order:
//   coordinator -> mcp -> pipeline -> pool -> models -> loop.
struct McpSessionHarness {
  pike::EventLoop loop{};
  ModelRuntime models{ModelRuntime::CreateMock(MockScript{})};
  std::unique_ptr<pike::OffloadPool> pool{};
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
                          SessionCoordinator::Open(loop, models, *pipeline,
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
  def.stdio.argv = {pike::test::FakeMcpServerBin(), std::move(mode)};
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

    std::optional<pike::Status> settled_status;
    const pike::AsyncOp settled_watch = h.mcp->WatchStartup(
        [&settled_status](pike::Status st) { settled_status = std::move(st); });
    CHECK(settled_watch.op == 0);
    REQUIRE(settled_status.has_value());
    CHECK(settled_status->has_value());

    const auto tools = h.pipeline->ActiveToolNames();
    const auto demo_tool_count =
        std::ranges::count_if(tools, [](const std::string& name) {
          return name.starts_with("mcp__demo__");
        });
    CHECK(demo_tool_count == 2);
    CHECK(std::find(tools.begin(), tools.end(), "mcp__demo__echo") !=
          tools.end());
    REQUIRE(h.coordinator->Snapshot().mcp_servers.size() == 1);
    CHECK(h.coordinator->Snapshot().mcp_servers[0].name == "demo");
    CHECK(h.coordinator->Snapshot().mcp_servers[0].state == "connected");
    CHECK(h.coordinator->Snapshot().mcp_servers[0].tool_count == 2);

    // Direct RAII destruction without any external shutdown choreography.
    h.ResetSession();
  }

  SUBCASE("destruction cancels pending async MCP startup cleanly") {
    McpSessionHarness h{ws.Path()};
    REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-slow"),
                   {MakeFakeStdioServer("hang", "slow-init")},
                   /*fail_fast=*/false)
                .has_value());
    std::optional<pike::Status> startup_status;
    pike::AsyncOp pending_watch = h.mcp->WatchStartup(
        [&startup_status](pike::Status st) { startup_status = std::move(st); });
    CHECK(pending_watch.op != 0);
    CHECK_FALSE(startup_status.has_value());

    const auto tools = h.pipeline->ActiveToolNames();
    CHECK(std::ranges::none_of(tools, [](const std::string& name) {
      return name.starts_with("mcp__hang__");
    }));
    CHECK(h.coordinator->Snapshot().mcp_servers.empty());

    // Destroying the session while MCP startup is still in flight must unwind
    // cleanly without manual shutdown calls.
    h.ResetSession();
    pending_watch.Cancel();
  }

  SUBCASE(
      "WatchStartup preserves completed fail_fast errors for late watchers") {
    McpSessionHarness h{ws.Path()};
    REQUIRE(h.Open(SessionOpenSpec::InMemory("mcp-fail-late"),
                   {MakeFakeStdioServer("broken", "malformed-list")},
                   /*fail_fast=*/true)
                .has_value());

    const pike::Status first_status = WaitForStartup(h.loop, *h.mcp);
    REQUIRE_FALSE(first_status.has_value());

    std::optional<pike::Status> late_status;
    const pike::AsyncOp late_watch = h.mcp->WatchStartup(
        [&late_status](pike::Status st) { late_status = std::move(st); });
    CHECK(late_watch.op == 0);
    REQUIRE(late_status.has_value());
    REQUIRE_FALSE(late_status->has_value());
    CHECK(late_status->error().code == first_status.error().code);
  }
}
