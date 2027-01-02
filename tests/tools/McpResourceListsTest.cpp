#include "McpHttpFixtures.hpp"
#include "TestDsl.hpp"

#include <string>
#include <vector>

namespace {
using namespace pike;
using namespace pike::test;
using namespace pike::tools;

struct ResourceLists {
  ToolHarness h{{.selection = {.cli_tools = std::vector<std::string>{
                                   "+codemode", "+tool_call"}}}};
  testing::FakeMcpHttpServer http{h.loop, {.advertise_resources = true}};
  McpConfig config{};

  void AddHttp() {
    // Advertises resources but returns a JSON-RPC error for both listings.
    config.servers.push_back(MakeHttpMcpServer("remote", http.McpUrl()));
  }
  void AddStdio(std::string name, std::string mode) {
    config.servers.push_back(
        MakeFakeStdioMcpServer(std::move(name), std::move(mode)));
  }
  Result<McpHost> Start() {
    return StartMcpHostSync(h.loop, h.pipeline, config);
  }
};
}  // namespace

TEST_CASE(
    "Tool Selection waits for selected resource helpers during discovery") {
  ToolHarness h{{.selection = {.cli_tools = std::vector<std::string>{
                                   "tool_search", "read_mcp_resource"}}}};
  auto host = McpHost::Create(h.loop, h.pipeline);
  auto startup = host.StartInitialServers(
      {.servers = {MakeFakeStdioMcpServer("docs", "resources",
                                          ToolExposure::kDeferred)}},
      [](Status) {});
  const auto result = h.Call("tool_search", R"({"query":"read_mcp_resource"})");
  REQUIRE(result.success);
  CheckHas(result.content, "read_mcp_resource");
  CHECK(h.HasActive("read_mcp_resource"));
  REQUIRE(
      h.loop.RunUntil(startup.op, EventLoop::Now() + std::chrono::seconds{5})
          .has_value());
}

TEST_CASE("MCP resource lists fail when every service fails") {
  ResourceLists lists;
  SUBCASE("stdio") { lists.AddStdio("local", "list-error"); }
  SUBCASE("HTTP") { lists.AddHttp(); }
  SUBCASE("both") {
    lists.AddStdio("local", "list-error");
    lists.AddHttp();
  }
  SUBCASE("malformed records") { lists.AddStdio("local", "bad-page"); }
  auto host = lists.Start();
  REQUIRE(host);
  for (const std::string tool :
       {"list_mcp_resources", "list_mcp_resource_templates"}) {
    CAPTURE(tool);
    const auto out = lists.h.Call(tool, "{}");
    CHECK_FALSE(out.success);
    CheckLacks(out.content, "No MCP");
    for (const auto& server : lists.config.servers) {
      CheckHas(out.content, server.Name());
    }
    REQUIRE(out.record_details_json);
    const auto record = ParseJson(*out.record_details_json);
    const auto* statuses = record.GetArray("servers");
    REQUIRE(statuses != nullptr);
    CHECK(statuses->size() == lists.config.servers.size());
    for (const auto& status : *statuses) {
      CHECK(status.GetString("status") == "error");
      CHECK(status.Contains("error"));
    }
    const auto wrapped = lists.h.Call(
        "tool_call", R"({"name":")" + tool + R"(","arguments":{}})");
    CHECK_FALSE(wrapped.success);
    const auto script = lists.h.Code("return await tools." + tool + "({});");
    CHECK_FALSE(script.success);
  }
}

TEST_CASE(
    "MCP resource lists preserve partial coverage in text and structured "
    "results") {
  ResourceLists lists;
  lists.AddHttp();
  lists.AddStdio("local", "resources");
  lists.AddStdio("empty", "empty-page");
  auto host = lists.Start();
  REQUIRE(host);
  for (const std::string tool :
       {"list_mcp_resources", "list_mcp_resource_templates"}) {
    CAPTURE(tool);
    const auto out = lists.h.Call(tool, "{}");
    REQUIRE(out.success);
    CheckContainsAll(out.content, {"empty", "local: file:///docs/", "remote",
                                   "method not found"});
    REQUIRE(out.structured_json);
    const auto result = ParseJson(*out.structured_json);
    const auto script =
        lists.h.CodeJson("return await tools." + tool + "({});");
    CHECK(json::Write(script) == json::Write(result));
    const auto* servers = result.GetArray("servers");
    REQUIRE(servers != nullptr);
    REQUIRE(servers->size() == 3U);
    CHECK(servers->at(0).GetString("server") == "empty");
    CHECK(servers->at(0).GetString("status") == "ok");
    CHECK(servers->at(1).GetString("server") == "local");
    CHECK(servers->at(1).GetString("status") == "ok");
    CHECK(servers->at(2).GetString("server") == "remote");
    CHECK(servers->at(2).GetString("status") == "error");
    CheckHas(servers->at(2).GetString("error").value_or(""),
             "method not found");
  }
}

TEST_CASE("MCP resource lists keep every status visible with long errors") {
  ResourceLists lists;
  lists.AddStdio("a", "long-error");
  lists.AddStdio("b", "list-error");
  lists.AddStdio("c", "long-error");
  SUBCASE("partial") { lists.AddStdio("d", "resources"); }
  SUBCASE("all failed") {}
  auto host = lists.Start();
  REQUIRE(host);
  const auto out = lists.h.Call("list_mcp_resources", "{}");
  CheckContainsAll(out.content, {"[error] a:", "[error] b: catalog unavailable",
                                 "[error] c:"});
}

TEST_CASE("MCP resource lists only report absence for complete empty results") {
  ResourceLists lists;
  lists.AddStdio("empty", "empty-page");
  bool partial = false;
  SUBCASE("all empty") {}
  SUBCASE("empty with failure") {
    partial = true;
    lists.AddHttp();
  }
  auto host = lists.Start();
  REQUIRE(host);
  const auto out = lists.h.Call("list_mcp_resources", "{}");
  REQUIRE(out.success);
  CHECK(out.content.contains("No MCP resources found.") == !partial);
  if (partial) CheckHas(out.content, "method not found");
}

TEST_CASE("MCP resource lists keep each continuation on its own service") {
  ResourceLists lists;
  lists.AddStdio("first", "empty-page");
  lists.AddStdio("second", "paged-resources");
  auto host = lists.Start();
  REQUIRE(host);
  for (const std::string tool :
       {"list_mcp_resources", "list_mcp_resource_templates"}) {
    const auto all = lists.h.Call(tool, "{}");
    REQUIRE(all.success);
    CheckHas(all.content, "next-page");
    CheckLacks(all.content, "No MCP");
    const auto result = ParseJson(all.structured_json.value_or(""));
    const auto* servers = result.GetArray("servers");
    REQUIRE(servers != nullptr);
    REQUIRE(servers->size() == 2U);
    CHECK_FALSE(servers->at(0).Contains("nextCursor"));
    CHECK(servers->at(1).GetString("nextCursor") == "next-page");
    CHECK_FALSE(result.Contains("nextCursor"));
    const auto single = lists.h.Call(tool, R"({"server":"second"})");
    const auto page = ParseJson(single.structured_json.value_or(""));
    CHECK(page.GetString("nextCursor") == "next-page");
    const auto last =
        lists.h.Call(tool, R"({"server":"second","cursor":"next-page"})");
    REQUIRE(last.success);
    CheckHas(last.content, "No MCP");
    CheckLacks(last.content, "next-page");
  }
}

TEST_CASE("MCP resource lists require a named service for a cursor") {
  ResourceLists lists;
  lists.AddHttp();
  lists.AddStdio("local", "resources");
  auto host = lists.Start();
  REQUIRE(host);
  for (const std::string tool :
       {"list_mcp_resources", "list_mcp_resource_templates"}) {
    const auto out = lists.h.Call(tool, R"({"cursor":"remote-page"})");
    CHECK_FALSE(out.success);
    CHECK(out.error.code == ErrorCode::kInvalidArgument);
  }
  CHECK(lists.http.CountRpcMethod("resources/list") == 0U);
  CHECK(lists.http.CountRpcMethod("resources/templates/list") == 0U);
}
