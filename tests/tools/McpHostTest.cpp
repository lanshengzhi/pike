#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include "McpHttpFixtures.hpp"
#include "ToolsTestHelpers.hpp"

#include <algorithm>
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
using pike::tools::McpServerState;
using pike::tools::McpTransport;
using pike::tools::ToolCallRequest;
using pike::tools::ToolExposure;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;

McpServerDefinition StdioServer(std::string name, std::string mode,
                                ToolExposure exposure = ToolExposure::kDirect) {
  McpServerDefinition def;
  def.transport = McpTransport::kStdio;
  def.exposure = exposure;
  def.stdio = McpServerConfig{
      .name = std::move(name),
      .argv = {PIKE_FAKE_MCP_SERVER_BIN, std::move(mode)},
      .initialize_timeout = 5000ms,
      .request_timeout = 5000ms,
  };
  return def;
}

McpServerDefinition HttpServer(std::string name,
                               const FakeMcpHttpServer& server,
                               ToolExposure exposure = ToolExposure::kDirect) {
  McpServerDefinition def;
  def.transport = McpTransport::kHttp;
  def.exposure = exposure;
  def.http = McpHttpServerConfig{
      .name = std::move(name),
      .url = server.McpUrl(),
      .initialize_timeout = 5000ms,
      .request_timeout = 5000ms,
  };
  return def;
}

bool HasActiveSchema(const ToolPipeline& pipeline, std::string_view name) {
  for (const auto& s : pipeline.ToolSchemas()) {
    if (s.name == name) return true;
  }
  return false;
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
  CHECK(pipeline.ToolSchemas().size() == 4);
}

TEST_CASE(
    "McpHost: stdio tools execute through ToolPipeline and unregister on "
    "destruction") {
  EventLoop loop;
  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
  REQUIRE(pipeline.ToolSchemas().size() == 4);

  {
    McpConfig config;
    config.servers.push_back(
        StdioServer("demo", "normal", ToolExposure::kDirect));

    auto host = pike::test::StartMcpHostSync(loop, pipeline, config);
    REQUIRE(host.has_value());
    CHECK(host->ServerCount() == 1);
    CHECK(host->ToolCount() == 2);
    CHECK(host->HasTools());
    CHECK(pipeline.HasTool("mcp__demo__echo"));
    CHECK(pipeline.HasTool("mcp__demo__fail_tool"));
    CHECK(pipeline.ToolSchemas().size() == 6);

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

  CHECK_FALSE(pipeline.HasTool("mcp__demo__echo"));
  CHECK_FALSE(pipeline.HasTool("mcp__demo__fail_tool"));
  CHECK(pipeline.ToolSchemas().size() == 4);
}

TEST_CASE(
    "McpHost: Streamable-HTTP server lazily owns HttpClient and unregisters "
    "on Stop") {
  EventLoop loop;
  FakeMcpHttpServer server{loop};

  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
  McpConfig config;
  config.servers.push_back(HttpServer("remote", server, ToolExposure::kDirect));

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
  CHECK(pipeline.ToolSchemas().size() == 4);

  host->Stop();
}

TEST_CASE(
    "McpHost: conflict on a second server rolls back every previously "
    "registered tool") {
  EventLoop loop;
  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};

  DynamicTool preexisting;
  preexisting.schema = pike::ai::ToolSchema{
      .name = "mcp__second__echo",
      .description = "pre-existing",
      .parameters_json = R"({"type":"object"})",
  };
  preexisting.start =
      [](const ToolCallRequest&,
         DynamicTool::CompletionCallback done) -> pike::AsyncOp {
    done(pike::tools::DynamicToolResult{.content = "preexisting"});
    return {};
  };
  REQUIRE(pipeline.RegisterTool(std::move(preexisting)).has_value());

  McpConfig config;
  config.servers.push_back(StdioServer("first", "normal"));
  config.servers.push_back(StdioServer("second", "normal"));

  auto host = pike::test::StartMcpHostSync(loop, pipeline, config);
  REQUIRE_FALSE(host.has_value());
  CHECK(host.error().code == pike::ErrorCode::kAlreadyExists);

  CHECK_FALSE(pipeline.HasTool("mcp__first__echo"));
  CHECK_FALSE(pipeline.HasTool("mcp__first__fail_tool"));
  CHECK_FALSE(pipeline.HasTool("mcp__second__fail_tool"));
  CHECK(pipeline.HasTool("mcp__second__echo"));
}

TEST_CASE(
    "McpHost: Tool Exposure modes, auto-activation of codemode/tool_search, "
    "MCP resources, and UI resource filtering") {
  EventLoop loop;
  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};

  McpConfig config;
  McpServerDefinition cm_srv =
      StdioServer("cm", "resources", ToolExposure::kCodemode);
  cm_srv.tool_exposure.emplace_back("fail_tool", ToolExposure::kHidden);
  config.servers.push_back(cm_srv);

  McpServerDefinition def_srv =
      StdioServer("def", "normal", ToolExposure::kDeferred);
  config.servers.push_back(def_srv);

  McpServerDefinition off_srv =
      StdioServer("off", "normal", ToolExposure::kDirect);
  off_srv.enabled = false;
  config.servers.push_back(off_srv);

  auto host = pike::test::StartMcpHostSync(loop, pipeline, config);
  REQUIRE(host.has_value());
  CHECK(host->ServerCount() == 2);  // disabled server skipped

  // Auto-activation: codemode MCP -> activates codemode; deferred MCP ->
  // activates tool_search; neither codemode nor deferred MCP tools are direct.
  CHECK(HasActiveSchema(pipeline, "codemode"));
  CHECK(HasActiveSchema(pipeline, "tool_search"));
  CHECK_FALSE(HasActiveSchema(pipeline, "mcp__cm__echo"));
  CHECK_FALSE(HasActiveSchema(pipeline, "mcp__def__echo"));
  CHECK_FALSE(HasActiveSchema(pipeline, "mcp__cm__fail_tool"));

  // MCP resource tools registered because `cm` advertised
  // capabilities.resources.
  CHECK(pipeline.HasTool("list_mcp_resources"));
  CHECK(pipeline.HasTool("list_mcp_resource_templates"));
  CHECK(pipeline.HasTool("read_mcp_resource"));

  // System prompt MCP servers section lists connected non-hidden servers and
  // uses first line of server instructions as summary.
  const std::string section = host->RenderMcpServersSection();
  CHECK(section.find("mcp__cm") != std::string::npos);
  CHECK(section.find("Fake MCP server with resources") != std::string::npos);
  CHECK(section.find("Second line ignored") == std::string::npos);

  // Calling list_mcp_resources filters out ui:// and profile=mcp-app entries.
  const auto res_outcomes = pike::test::ExecuteBatchSync(
      loop, pipeline,
      std::vector<ToolCallRequest>{
          {.id = "r1", .name = "list_mcp_resources", .arguments = "{}"},
          {.id = "r2",
           .name = "list_mcp_resource_templates",
           .arguments = "{}"},
          {.id = "r3",
           .name = "read_mcp_resource",
           .arguments = R"({"server":"cm","uri":"file:///docs/readme.txt"})"},
          {.id = "r4",
           .name = "read_mcp_resource",
           .arguments = R"({"server":"cm","uri":"ui://widget/panel"})"},
      });
  REQUIRE(res_outcomes.size() == 4);
  CHECK(res_outcomes[0].success);
  CHECK(res_outcomes[0].content.find("file:///docs/readme.txt") !=
        std::string::npos);
  CHECK(res_outcomes[0].content.find("ui://widget/panel") == std::string::npos);
  CHECK(res_outcomes[0].content.find("mcp-app") == std::string::npos);

  CHECK(res_outcomes[1].success);
  CHECK(res_outcomes[1].content.find("file:///docs/{name}") !=
        std::string::npos);
  CHECK(res_outcomes[1].content.find("ui://app/{id}") == std::string::npos);

  CHECK(res_outcomes[2].success);
  CHECK(res_outcomes[2].content.find("Hello from MCP resource!") !=
        std::string::npos);

  // Reading ui:// resource directly is rejected.
  CHECK_FALSE(res_outcomes[3].success);

  // Codemode describeNamespace() and searchTools({namespace}) resolve both raw
  // server name (`cm`) and sanitized namespace (`mcp__cm`) with instructions.
  const auto cm_outcomes = pike::test::ExecuteBatchSync(
      loop, pipeline,
      std::vector<ToolCallRequest>{
          {.id = "cm_ns",
           .name = "codemode",
           .arguments =
               R"({"code":"const byAlias = await describeNamespace('cm'); const byNs = await describeNamespace('mcp__cm'); const hits = await searchTools('echo', { namespace: 'cm' }); return JSON.stringify({ hasAlias: !!byAlias, hasInstr: (byAlias?.instructions || '').includes('Fake MCP server with resources'), sameNs: byAlias?.namespace === byNs?.namespace, hit0: hits[0]?.name });"})"},
      });
  REQUIRE(cm_outcomes.size() == 1);
  CHECK(cm_outcomes[0].success);
  CHECK(cm_outcomes[0].content.find(R"("hasAlias":true)") != std::string::npos);
  CHECK(cm_outcomes[0].content.find(R"("hasInstr":true)") != std::string::npos);
  CHECK(cm_outcomes[0].content.find(R"("sameNs":true)") != std::string::npos);
  CHECK(cm_outcomes[0].content.find(R"("hit0":"mcp__cm__echo")") !=
        std::string::npos);

  // Live exposure update promotes mcp__def__* to direct.
  REQUIRE(host->SetServerExposure("def", ToolExposure::kDirect).has_value());
  CHECK(HasActiveSchema(pipeline, "mcp__def__echo"));

  // Disabling `def` unregisters its tools live.
  REQUIRE(host->DisableServer("def").has_value());
  CHECK_FALSE(pipeline.HasTool("mcp__def__echo"));
  const auto snaps = host->ServerSnapshots();
  REQUIRE(snaps.size() == 3);
  CHECK(snaps[1].state == McpServerState::kDisabled);
  CHECK(snaps[2].state == McpServerState::kDisabled);
}

TEST_CASE(
    "McpHost: fail_fast=false tolerates synchronous validation failure and "
    "StartAuthenticateHttpServer handles synchronous failure cleanly") {
  EventLoop loop;
  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};

  McpServerDefinition broken_stdio;
  broken_stdio.transport = pike::tools::McpTransport::kStdio;
  broken_stdio.stdio.name = "broken";
  broken_stdio.stdio.argv = {};  // Fails synchronously inside Start().
  broken_stdio.enabled = true;

  McpConfig config;
  config.servers.push_back(std::move(broken_stdio));
  config.servers.push_back(StdioServer("healthy", "normal"));

  std::optional<pike::Result<McpHost>> host_result;
  pike::AsyncOp start_op = McpHost::Start(
      loop, pipeline, config,
      [&host_result](pike::Result<McpHost> res) {
        host_result = std::move(res);
      },
      McpHost::StartOptions{.fail_fast = false});
  if (!host_result.has_value()) {
    REQUIRE(
        loop.RunUntil(start_op.op, EventLoop::Now() + std::chrono::seconds{30})
            .has_value());
  }
  REQUIRE(host_result.has_value());
  REQUIRE(host_result->has_value());
  if (!host_result->has_value()) {
    return;
  }
  CHECK((*host_result)->ServerCount() == 1);
  CHECK(pipeline.HasTool("mcp__healthy__echo"));
  const auto snaps = (*host_result)->ServerSnapshots();
  REQUIRE(snaps.size() == 2);
  CHECK(snaps[0].name == "broken");
  CHECK(snaps[0].state == McpServerState::kFailed);
  CHECK_FALSE(snaps[0].error_message.empty());
  CHECK(snaps[1].name == "healthy");
  CHECK(snaps[1].state == McpServerState::kConnected);
  (*host_result)->Stop();

  // StartAuthenticateHttpServer with invalid config fails synchronously and
  // completes its EventLoop op without use-after-free.
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());
  if (!http.has_value()) {
    return;
  }
  pike::tools::McpHttpServerConfig bad_http;
  bad_http.name = "bad";
  bad_http.url = "";  // Fails ValidateStartConfig synchronously.
  std::optional<pike::Status> auth_status;
  pike::AsyncOp auth_op = McpHost::StartAuthenticateHttpServer(
      loop, *http, std::move(bad_http),
      [&auth_status](pike::Status st) { auth_status = std::move(st); });
  REQUIRE(auth_status.has_value());
  CHECK_FALSE(auth_status->has_value());
  CHECK(loop.IsComplete(auth_op.op));
}
