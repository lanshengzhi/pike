#include <doctest/doctest.h>

#include "pike/ai/MockAdapter.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/WorkspaceEngine.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/tools/McpConfig.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

namespace {

using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::session::McpRuntimePort;
using pike::session::ReadMcpServer;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionOpenSpec;
using pike::session::WorkspaceEngine;
using pike::session::WorkspaceMcpMode;

class TempWorkspaceDir {
 public:
  TempWorkspaceDir() {
    static std::atomic<int> seq{0};
    std::error_code ec;
    auto base = std::filesystem::temp_directory_path(ec);
    if (ec || base.empty()) {
      base = "/tmp";
    }
    path_ = (base / ("pike-engine-mcp-test-" + std::to_string(::getpid()) +
                     "-" + std::to_string(++seq)))
                .string();
    std::filesystem::create_directories(path_, ec);
  }

  ~TempWorkspaceDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }

  TempWorkspaceDir(const TempWorkspaceDir&) = delete;
  TempWorkspaceDir& operator=(const TempWorkspaceDir&) = delete;

  [[nodiscard]] const std::string& Path() const noexcept { return path_; }

 private:
  std::string path_{};
};

struct McpTestHarness {
  pike::EventLoop loop{};
  std::unique_ptr<pike::OffloadPool> pool{};
  MockAdapter adapter{MockScript{}};
  std::unique_ptr<WorkspaceEngine> engine{};

  explicit McpTestHarness(
      const std::string& ws,
      WorkspaceMcpMode mode = WorkspaceMcpMode::kExplicitOnly) {
    auto created_pool = pike::OffloadPool::CreateInline(loop);
    REQUIRE(created_pool.has_value());
    pool = std::move(*created_pool);

    WorkspaceEngine::Config cfg;
    cfg.default_workspace_root = ws;
    cfg.in_memory_store = true;
    cfg.base_session_config.model = "mock-model";
    cfg.base_session_config.provider = "mock";
    cfg.mcp.mode = mode;

    auto created_engine =
        WorkspaceEngine::Create(loop, adapter, *pool, std::move(cfg));
    REQUIRE(created_engine.has_value());
    engine = std::move(*created_engine);
  }
};

class FakeMcpPort final : public McpRuntimePort {
 public:
  std::vector<ReadMcpServer> SnapshotServers() const override {
    return {ReadMcpServer{
        .name = "fake-injected",
        .scope = "explicit",
        .transport = "stdio",
        .enabled = true,
        .exposure = "direct",
        .state = "connected",
        .tool_count = 1,
    }};
  }

  std::string RenderServersSection() const override {
    return "MCP Servers:\n- fake-injected";
  }

  bool HasTools() const noexcept override { return true; }

  std::move_only_function<void()> StartReload(bool /*project_trusted*/,
                                              ReloadCallback done) override {
    done(std::size_t{1});
    return {};
  }

  std::move_only_function<void()> StartManage(
      const pike::session::ManageMcp& /*command*/,
      ManageCallback done) override {
    done(std::string{"fake ok"});
    return {};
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

pike::Status WaitForStartup(pike::EventLoop& loop, WorkspaceEngine& engine,
                            SessionCoordinator* coord) {
  std::optional<pike::Status> startup_status;
  pike::AsyncOp watch = engine.WatchSessionMcpStartup(
      coord,
      [&startup_status](pike::Status st) { startup_status = std::move(st); });
  if (!startup_status.has_value() && watch.op != 0) {
    PIKE_TRY(loop.RunUntil(watch.op,
                           pike::EventLoop::Now() + std::chrono::seconds{5}));
  }
  REQUIRE(startup_status.has_value());
  return *startup_status;
}

}  // namespace

TEST_CASE(
    "WorkspaceEngine: RAII per-session MCP hosting and fake port override") {
  TempWorkspaceDir ws;
  REQUIRE(!ws.Path().empty());

  SUBCASE("hosts explicit MCP servers and tears down cleanly via RAII") {
    McpTestHarness h{ws.Path()};

    auto opened = h.engine->OpenSession(
        SessionOpenSpec::InMemory("mcp-raii"), std::nullopt, std::nullopt,
        WorkspaceEngine::McpOpenOptions{
            .explicit_servers = {MakeFakeStdioServer("demo", "normal")},
            .fail_fast = true,
        });
    REQUIRE(opened.has_value());
    SessionCoordinator* coord = *opened;

    CHECK(WaitForStartup(h.loop, *h.engine, coord).has_value());
    CHECK_FALSE(h.engine->McpStartupPending());
    CHECK(h.engine->McpToolCount() == 2);

    auto* pipe = h.engine->GetSessionPipeline(coord);
    REQUIRE(pipe != nullptr);
    const auto tools = pipe->ActiveToolNames();
    CHECK(std::find(tools.begin(), tools.end(), "mcp__demo__echo") !=
          tools.end());
    REQUIRE(coord->Snapshot().mcp_servers.size() == 1);
    CHECK(coord->Snapshot().mcp_servers[0].name == "demo");

    // Direct RAII destruction without any external shutdown choreography.
    h.engine.reset();
  }

  SUBCASE("engine destruction cancels pending async MCP startup cleanly") {
    McpTestHarness h{ws.Path()};

    auto opened = h.engine->OpenSession(
        SessionOpenSpec::InMemory("mcp-slow"), std::nullopt, std::nullopt,
        WorkspaceEngine::McpOpenOptions{
            .explicit_servers = {MakeFakeStdioServer("hang", "slow-init")},
            .fail_fast = false,
        });
    REQUIRE(opened.has_value());
    CHECK(h.engine->McpStartupPending());
    CHECK(h.engine->McpToolCount() == 0);

    // Destroying engine while MCP startup is still in flight must unwind
    // cleanly without manual ShutdownAll / Clear calls.
    h.engine.reset();
  }

  SUBCASE(
      "WatchSessionMcpStartup preserves completed fail_fast errors for late "
      "watchers") {
    McpTestHarness h{ws.Path()};

    auto opened = h.engine->OpenSession(
        SessionOpenSpec::InMemory("mcp-fail-late"), std::nullopt, std::nullopt,
        WorkspaceEngine::McpOpenOptions{
            .explicit_servers = {MakeFakeStdioServer("broken",
                                                     "malformed-list")},
            .fail_fast = true,
        });
    REQUIRE(opened.has_value());
    SessionCoordinator* coord = *opened;

    // Pump until async fail_fast startup settles before registering a watcher.
    const auto deadline = pike::EventLoop::Now() + std::chrono::seconds{5};
    while (h.engine->McpStartupPending() && pike::EventLoop::Now() < deadline) {
      const pike::OpId tick = h.loop.CreateOp();
      (void)h.loop.ScheduleTimerAfter(std::chrono::milliseconds{5},
                                      [&h, tick]() { h.loop.Complete(tick); });
      (void)h.loop.RunUntil(tick, deadline);
    }
    REQUIRE_FALSE(h.engine->McpStartupPending());

    const pike::Status late_status = WaitForStartup(h.loop, *h.engine, coord);
    CHECK_FALSE(late_status.has_value());
  }

  SUBCASE("caller-injected fake McpRuntimePort is preserved over engine MCP") {
    McpTestHarness h{ws.Path()};

    FakeMcpPort fake_port;
    SessionCoordinator::Config override_cfg = h.engine->BaseSessionConfig();
    override_cfg.mcp_runtime = &fake_port;

    auto opened = h.engine->OpenSession(
        SessionOpenSpec::InMemory("fake-mcp"), std::move(override_cfg),
        std::nullopt,
        WorkspaceEngine::McpOpenOptions{
            .explicit_servers = {MakeFakeStdioServer("ignored", "normal")},
            .fail_fast = true,
        });
    REQUIRE(opened.has_value());
    CHECK_FALSE(h.engine->McpStartupPending());
    CHECK(h.engine->McpToolCount() == 0);
    REQUIRE((*opened)->Snapshot().mcp_servers.size() == 1);
    CHECK((*opened)->Snapshot().mcp_servers[0].name == "fake-injected");

    h.engine.reset();
  }
}
