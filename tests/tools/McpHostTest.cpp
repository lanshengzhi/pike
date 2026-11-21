#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include "McpHttpFixtures.hpp"
#include "ToolsTestHelpers.hpp"

#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

using pike::EventLoop;
using pike::testing::FakeMcpHttpServer;
using pike::tools::DynamicTool;
using pike::tools::McpConfig;
using pike::tools::McpHost;
using pike::tools::McpHttpServerConfig;
using pike::tools::McpServerConfig;
using pike::tools::McpServerDefinition;
using pike::tools::McpTransport;
using pike::tools::ToolCallRequest;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;

McpServerDefinition StdioServer(std::string name, std::string mode) {
  McpServerDefinition def;
  def.transport = McpTransport::kStdio;
  def.stdio = McpServerConfig{
      .name = std::move(name),
      .argv = {PIKE_FAKE_MCP_SERVER_BIN, std::move(mode)},
      .initialize_timeout = 5000ms,
      .request_timeout = 5000ms,
  };
  return def;
}

McpServerDefinition HttpServer(std::string name,
                               const FakeMcpHttpServer& server) {
  McpServerDefinition def;
  def.transport = McpTransport::kHttp;
  def.http = McpHttpServerConfig{
      .name = std::move(name),
      .url = server.McpUrl(),
      .initialize_timeout = 5000ms,
      .request_timeout = 5000ms,
  };
  return def;
}

}  // namespace

TEST_CASE("McpHost: empty configuration starts cleanly with zero tools") {
  EventLoop loop;
  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};

  auto host = pike::test::StartMcpHostSync(loop, pipeline, McpConfig{});
  REQUIRE(host.has_value());
  CHECK(host->ServerCount() == 0);
  CHECK(host->ToolCount() == 0);
  CHECK_FALSE(host->HasTools());
  CHECK(pipeline.ToolSchemas().size() == 5);
}

TEST_CASE(
    "McpHost: stdio tools execute through ToolPipeline and unregister on "
    "destruction") {
  EventLoop loop;
  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
  REQUIRE(pipeline.ToolSchemas().size() == 5);

  {
    McpConfig config;
    config.servers.push_back(StdioServer("demo", "normal"));

    auto host = pike::test::StartMcpHostSync(loop, pipeline, config);
    REQUIRE(host.has_value());
    CHECK(host->ServerCount() == 1);
    CHECK(host->ToolCount() == 2);
    CHECK(host->HasTools());
    CHECK(pipeline.HasTool("mcp__demo__echo"));
    CHECK(pipeline.HasTool("mcp__demo__fail_tool"));
    CHECK(pipeline.ToolSchemas().size() == 7);

    const std::vector<ToolCallRequest> calls{ToolCallRequest{
        .id = "call_1",
        .name = "mcp__demo__echo",
        .arguments = R"({"text":"via host"})",
    }};
    const std::vector<ToolOutcome> outcomes =
        pike::test::ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(outcomes.size() == 1);
    CHECK(outcomes[0].success);
    CHECK(outcomes[0].content ==
          R"({"name":"echo","arguments":{"text":"via host"}})");
  }

  // After McpHost is destroyed, every MCP tool has been unregistered from the
  // still-live ToolPipeline so no handler can dangle against a stopped client.
  CHECK_FALSE(pipeline.HasTool("mcp__demo__echo"));
  CHECK_FALSE(pipeline.HasTool("mcp__demo__fail_tool"));
  CHECK(pipeline.ToolSchemas().size() == 5);
}

TEST_CASE(
    "McpHost: Streamable-HTTP server lazily owns HttpClient and unregisters "
    "on Stop") {
  EventLoop loop;
  FakeMcpHttpServer server{loop};

  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
  McpConfig config;
  config.servers.push_back(HttpServer("remote", server));

  auto host = pike::test::StartMcpHostSync(loop, pipeline, config);
  REQUIRE(host.has_value());
  CHECK(host->ServerCount() == 1);
  CHECK(host->HasTools());
  CHECK(pipeline.HasTool("mcp__remote__echo"));

  const std::vector<ToolCallRequest> calls{ToolCallRequest{
      .id = "call_http",
      .name = "mcp__remote__echo",
      .arguments = R"({"msg":"hi"})",
  }};
  const std::vector<ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);
  REQUIRE(outcomes.size() == 1);
  CHECK(outcomes[0].success);
  CHECK(outcomes[0].content.find("hi") != std::string::npos);

  host->Stop();
  CHECK(host->ServerCount() == 0);
  CHECK(host->ToolCount() == 0);
  CHECK_FALSE(host->HasTools());
  CHECK_FALSE(pipeline.HasTool("mcp__remote__echo"));
  CHECK(pipeline.ToolSchemas().size() == 5);

  // Stop is idempotent.
  host->Stop();
}

TEST_CASE(
    "McpHost: conflict on a second server rolls back every previously "
    "registered tool") {
  EventLoop loop;
  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};

  // Pre-register one tool colliding with the second server's echo tool.
  DynamicTool preexisting;
  preexisting.schema = pike::ai::ToolSchema{
      .name = "mcp__second__echo",
      .description = "pre-existing",
      .parameters_json = R"({"type":"object"})",
  };
  preexisting.start =
      [](const ToolCallRequest&,
         DynamicTool::CompletionCallback done) -> pike::tools::AsyncToolOp {
    done(std::string{"preexisting"});
    return {};
  };
  REQUIRE(pipeline.RegisterTool(std::move(preexisting)).has_value());

  McpConfig config;
  config.servers.push_back(StdioServer("first", "normal"));
  config.servers.push_back(StdioServer("second", "normal"));

  auto host = pike::test::StartMcpHostSync(loop, pipeline, config);
  REQUIRE_FALSE(host.has_value());
  CHECK(host.error().code == pike::ErrorCode::kAlreadyExists);

  // Server "first" was rolled back completely; pre-existing tool stays intact.
  CHECK_FALSE(pipeline.HasTool("mcp__first__echo"));
  CHECK_FALSE(pipeline.HasTool("mcp__first__fail_tool"));
  CHECK_FALSE(pipeline.HasTool("mcp__second__fail_tool"));
  CHECK(pipeline.HasTool("mcp__second__echo"));
}
