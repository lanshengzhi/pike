#include "McpHttpFixtures.hpp"
#include "TestPaths.hpp"
#include "ToolsTestHelpers.hpp"

#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::EventLoop;
using pike::testing::FakeMcpHttpServer;
using pike::tools::DynamicTool;
using pike::tools::McpConfig;
using pike::tools::McpHost;
using pike::tools::McpServerDefinition;
using pike::tools::McpServerState;
using pike::tools::McpTransport;
using pike::tools::ToolCallRequest;
using pike::tools::ToolExposure;
using pike::tools::ToolPipeline;

McpServerDefinition StdioServer(std::string name, std::string mode,
                                ToolExposure exp = ToolExposure::kDirect) {
  McpServerDefinition d;
  d.transport = McpTransport::kStdio;
  d.exposure = exp;
  d.stdio = {.name = std::move(name),
             .argv = {pike::test::FakeMcpServerBin(), std::move(mode)},
             .initialize_timeout = 5000ms,
             .request_timeout = 5000ms};
  return d;
}

McpServerDefinition HttpServer(std::string name, const FakeMcpHttpServer& s,
                               ToolExposure exp = ToolExposure::kDirect) {
  McpServerDefinition d;
  d.transport = McpTransport::kHttp;
  d.exposure = exp;
  d.http = {.name = std::move(name),
            .url = s.McpUrl(),
            .initialize_timeout = 5000ms,
            .request_timeout = 5000ms};
  return d;
}

bool HasActiveSchema(const ToolPipeline& p, std::string_view name) {
  for (const auto& s : p.ToolSchemas()) {
    if (s.name == name) return true;
  }
  return false;
}

}  // namespace

TEST_CASE(
    "McpHost: empty, stdio/HTTP lifecycle, conflict rollback, and "
    "fail_fast=false") {
  EventLoop loop;
  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};

  SUBCASE("empty configuration starts without tools") {
    auto empty = pike::test::StartMcpHostSync(loop, pipeline, McpConfig{});
    REQUIRE(empty.has_value());
    CHECK_FALSE(empty->HasTools());
  }

  SUBCASE("stdio and HTTP tools execute and unregister when the host stops") {
    const auto base = pipeline.ToolSchemas().size();
    FakeMcpHttpServer srv{loop};
    McpConfig cfg;
    cfg.servers.push_back(StdioServer("demo", "normal"));
    cfg.servers.push_back(HttpServer("remote", srv));
    auto host = pike::test::StartMcpHostSync(loop, pipeline, cfg);
    REQUIRE(host.has_value());
    CHECK(host->ServerCount() == 2);
    const std::vector<ToolCallRequest> calls{
        {.id = "c1",
         .name = "mcp__demo__echo",
         .arguments = R"({"text":"stdio"})"},
        {.id = "c2",
         .name = "mcp__remote__echo",
         .arguments = R"({"msg":"http"})"},
    };
    const auto out = pike::test::ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(out.size() == 2);
    CHECK(out[0].content == R"({"name":"echo","arguments":{"text":"stdio"}})");
    CHECK(out[1].content.find("http") != std::string::npos);
    host->Stop();
    host->Stop();
    CHECK(pipeline.ToolSchemas().size() == base);
  }

  SUBCASE("a registration conflict rolls back tools from earlier servers") {
    ToolPipeline p2{loop, {.workspace_root = "/tmp"}};
    DynamicTool pre;
    pre.schema = {.name = "mcp__second__echo",
                  .parameters_json = R"({"type":"object"})"};
    pre.start = [](const ToolCallRequest&,
                   DynamicTool::CompletionCallback done) -> pike::AsyncOp {
      done(pike::tools::DynamicToolResult{.content = "pre"});
      return {};
    };
    REQUIRE(p2.RegisterTool(std::move(pre)).has_value());
    McpConfig cfg;
    cfg.servers.push_back(StdioServer("first", "normal"));
    cfg.servers.push_back(StdioServer("second", "normal"));
    CHECK(pike::test::StartMcpHostSync(loop, p2, cfg).error().code ==
          pike::ErrorCode::kAlreadyExists);
    CHECK_FALSE(p2.HasTool("mcp__first__echo"));
    CHECK(p2.HasTool("mcp__second__echo"));
  }

  SUBCASE("permissive startup retains healthy servers after validation fails") {
    McpServerDefinition broken;
    broken.transport = McpTransport::kStdio;
    broken.stdio.name = "broken";
    McpConfig cfg;
    cfg.servers.push_back(broken);
    cfg.servers.push_back(StdioServer("healthy", "normal"));
    std::optional<pike::Result<McpHost>> res;
    auto op =
        McpHost::Start(loop, pipeline, cfg, [&](auto r) { res = std::move(r); },
                       {.fail_fast = false});
    if (!res.has_value()) {
      REQUIRE(loop.RunUntil(op.op, EventLoop::Now() + 10s).has_value());
    }
    REQUIRE(res.has_value());
    REQUIRE(res->has_value());
    CHECK((*res)->ServerCount() == 1);
    CHECK((*res)->ServerSnapshots()[0].state == McpServerState::kFailed);
    (*res)->Stop();
  }

  SUBCASE("authentication rejects an invalid URL before starting") {
    auto http = pike::HttpClient::Create(loop);
    REQUIRE(http.has_value());
    std::optional<pike::Status> auth_st;
    auto aop = McpHost::StartAuthenticateHttpServer(
        loop, *http, {.name = "bad", .url = ""},
        [&](pike::Status s) { auth_st = std::move(s); });
    REQUIRE(auth_st.has_value());
    CHECK_FALSE(auth_st->has_value());
    CHECK(loop.IsComplete(aop.op));
  }
}

TEST_CASE(
    "McpHost: exposure modes, tool_search, MCP resources, ui:// filtering, and "
    "live toggle") {
  EventLoop loop;
  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
  McpConfig cfg;
  auto cm = StdioServer("cm", "resources", ToolExposure::kDeferred);
  cm.tool_exposure.emplace_back("fail_tool", ToolExposure::kHidden);
  cfg.servers.push_back(cm);
  cfg.servers.push_back(StdioServer("def", "normal", ToolExposure::kDeferred));
  auto off = StdioServer("off", "normal", ToolExposure::kDirect);
  off.enabled = false;
  cfg.servers.push_back(off);

  auto host = pike::test::StartMcpHostSync(loop, pipeline, cfg);
  REQUIRE(host.has_value());
  CHECK(host->ServerCount() == 2);
  CHECK(HasActiveSchema(pipeline, "tool_search"));
  CHECK_FALSE(HasActiveSchema(pipeline, "mcp__cm__echo"));
  CHECK(pipeline.HasTool("list_mcp_resources"));
  CHECK(pipeline.HasTool("read_mcp_resource"));

  const std::string sec = host->RenderMcpServersSection();
  CHECK(sec.find("Fake MCP server with resources") != std::string::npos);
  CHECK(sec.find("Second line ignored") == std::string::npos);

  SUBCASE("lists and reads text resources while hiding UI resources") {
    const std::vector<ToolCallRequest> rcalls{
        {.id = "r1", .name = "list_mcp_resources", .arguments = "{}"},
        {.id = "r2", .name = "list_mcp_resource_templates", .arguments = "{}"},
        {.id = "r3",
         .name = "read_mcp_resource",
         .arguments = R"({"server":"cm","uri":"file:///docs/readme.txt"})"},
        {.id = "r4",
         .name = "read_mcp_resource",
         .arguments = R"({"server":"cm","uri":"ui://widget/panel"})"},
    };
    const auto ro = pike::test::ExecuteBatchSync(loop, pipeline, rcalls);
    REQUIRE(ro.size() == 4);
    CHECK(ro[0].content.find("file:///docs/readme.txt") != std::string::npos);
    CHECK(ro[0].content.find("ui://widget/panel") == std::string::npos);
    CHECK(ro[1].content.find("file:///docs/{name}") != std::string::npos);
    CHECK(ro[2].content.find("Hello from MCP resource!") != std::string::npos);
    CHECK_FALSE(ro[3].success);
  }

  SUBCASE("tool search exposes a matching deferred tool") {
    const std::vector<ToolCallRequest> calls{
        {.id = "ts",
         .name = "tool_search",
         .arguments = R"({"query":"mcp__cm__echo"})"}};
    const auto outcomes = pike::test::ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(outcomes.size() == 1);
    CHECK(outcomes[0].success);
    CHECK(HasActiveSchema(pipeline, "mcp__cm__echo"));
  }

  SUBCASE("changing exposure or disabling a server updates tool availability") {
    REQUIRE(host->SetServerExposure("def", ToolExposure::kDirect).has_value());
    CHECK(HasActiveSchema(pipeline, "mcp__def__echo"));
    REQUIRE(host->DisableServer("def").has_value());
    CHECK_FALSE(pipeline.HasTool("mcp__def__echo"));
  }
}

TEST_CASE(
    "McpHost: HTTP SSE framing, paged tool discovery, session recovery, and "
    "bearer auth") {
  EventLoop loop;
  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};

  SUBCASE("chunked SSE stream and paged tools execute end-to-end") {
    FakeMcpHttpServer srv{
        loop,
        {.mode = FakeMcpHttpServer::Mode::kSse,
         .sse_chunk_size = 7,
         .paged_tools = true},
    };
    REQUIRE(srv.ok());
    McpConfig cfg;
    cfg.servers.push_back(HttpServer("sse", srv));
    auto host = pike::test::StartMcpHostSync(loop, pipeline, cfg);
    REQUIRE(host.has_value());
    CHECK(pipeline.HasTool("mcp__sse__echo"));
    REQUIRE(pipeline.HasTool("mcp__sse__echo_page2"));
    CHECK(host->ToolCount() >= 2);

    const std::vector<ToolCallRequest> call1{
        {.id = "c1",
         .name = "mcp__sse__echo_page2",
         .arguments = R"({"text":"page-two payload"})"}};
    const auto out = pike::test::ExecuteBatchSync(loop, pipeline, call1);
    REQUIRE(out.size() == 1);
    CHECK(out[0].success);
    CHECK(out[0].content.find("echo_page2:") != std::string::npos);
    CHECK(out[0].content.find("page-two payload") != std::string::npos);

    // Expiring the HTTP session recovers transparently on the next tool call.
    srv.ExpireSession();
    const std::vector<ToolCallRequest> call2{
        {.id = "c2",
         .name = "mcp__sse__echo",
         .arguments = R"({"k":"after-reinit"})"}};
    const auto recovered = pike::test::ExecuteBatchSync(loop, pipeline, call2);
    REQUIRE(recovered.size() == 1);
    CHECK(recovered[0].success);
    CHECK(recovered[0].content.find("after-reinit") != std::string::npos);
    host->Stop();
  }

  SUBCASE("HTTP 401 marks server needs-auth when fail_fast is false") {
    FakeMcpHttpServer srv{loop};
    REQUIRE(srv.ok());
    srv.RequireBearer("secret-token");

    McpConfig cfg;
    cfg.servers.push_back(HttpServer("secured", srv));
    std::optional<pike::Result<McpHost>> res;
    auto op =
        McpHost::Start(loop, pipeline, cfg, [&](auto r) { res = std::move(r); },
                       {.fail_fast = false});
    if (!res.has_value()) {
      REQUIRE(loop.RunUntil(op.op, EventLoop::Now() + 10s).has_value());
    }
    REQUIRE(res->has_value());
    REQUIRE((*res)->ServerSnapshots().size() == 1);
    CHECK((*res)->ServerSnapshots()[0].state == McpServerState::kNeedsAuth);
    (*res)->Stop();
  }

  SUBCASE(
      "OAuth loopback PKCE S256 interactive flow persists and removes "
      "credentials") {
    pike::test::TempDir dir;
    const std::string creds = dir.Path() + "/creds.json";
    FakeMcpHttpServer srv{loop};
    REQUIRE(srv.ok());
    srv.RequireBearer("oauth-live-token");
    pike::testing::FakeOAuthTokenServer oauth{
        loop,
        {.access_token = "oauth-live-token",
         .refresh_token = "oauth-refresh-token",
         .expires_in_seconds = 3600,
         .scope = "tools.read"},
    };
    REQUIRE(oauth.ok());
    oauth.SetAuthorizationCode("auth-code-99");

    auto http = pike::HttpClient::Create(loop);
    REQUIRE(http.has_value());

    pike::tools::McpHttpServerConfig hcfg;
    hcfg.name = "oauth_srv";
    hcfg.url = srv.McpUrl();
    hcfg.initialize_timeout = 5000ms;
    hcfg.request_timeout = 5000ms;
    hcfg.credential_store_path = creds;
    hcfg.oauth = pike::tools::McpOAuthConfig{
        .client_id = "pike-test-client",
        .authorization_endpoint = oauth.AuthorizationEndpoint(),
        .token_endpoint = oauth.TokenEndpoint(),
        .scope = "tools.read",
        .authorize_timeout = 5000ms,
        .token_timeout = 5000ms,
    };

    pike::testing::LoopbackBrowser browser{loop};
    std::string presented_url;
    std::optional<pike::Status> auth_st;
    auto aop = McpHost::StartAuthenticateHttpServer(
        loop, *http, hcfg, [&](pike::Status s) { auth_st = std::move(s); },
        [&](std::string_view auth_url) {
          presented_url = std::string{auth_url};
          const std::string redirect_uri =
              pike::testing::UrlQueryParam(auth_url, "redirect_uri");
          const std::string state =
              pike::testing::UrlQueryParam(auth_url, "state");
          const std::string challenge =
              pike::testing::UrlQueryParam(auth_url, "code_challenge");
          oauth.SetCodeChallenge(challenge);
          browser.Visit(redirect_uri + "?code=auth-code-99&state=" + state);
        });
    if (!auth_st.has_value()) {
      REQUIRE(loop.RunUntil(aop.op, EventLoop::Now() + 10s).has_value());
    }
    REQUIRE(auth_st.has_value());
    REQUIRE(auth_st->has_value());
    CHECK(browser.WaitAll(2000ms));
    CHECK_FALSE(presented_url.empty());
    CHECK(oauth.requests().size() == 1);

    // Persisted credential allows connecting without prompting again.
    bool prompted_again = false;
    McpConfig cfg;
    McpServerDefinition def;
    def.transport = McpTransport::kHttp;
    def.exposure = ToolExposure::kDirect;
    def.http = hcfg;
    cfg.servers.push_back(def);
    auto host = pike::test::StartMcpHostSync(
        loop, pipeline, cfg, nullptr,
        [&](std::string_view, std::string_view) { prompted_again = true; });
    REQUIRE(host.has_value());
    CHECK_FALSE(prompted_again);
    CHECK(host->ServerCount() == 1);
    host->Stop();

    auto removed = McpHost::RemoveOAuthCredential(srv.McpUrl(), creds);
    REQUIRE(removed.has_value());
    CHECK(*removed);
    auto removed_again = McpHost::RemoveOAuthCredential(srv.McpUrl(), creds);
    REQUIRE(removed_again.has_value());
    CHECK_FALSE(*removed_again);
  }

  SUBCASE("OAuth loopback rejects mismatched state parameter") {
    pike::test::TempDir dir;
    FakeMcpHttpServer srv{loop};
    REQUIRE(srv.ok());
    srv.RequireBearer("never-issued");
    pike::testing::FakeOAuthTokenServer oauth{loop};
    REQUIRE(oauth.ok());
    auto http = pike::HttpClient::Create(loop);
    REQUIRE(http.has_value());

    pike::tools::McpHttpServerConfig hcfg;
    hcfg.name = "bad_state";
    hcfg.url = srv.McpUrl();
    hcfg.initialize_timeout = 5000ms;
    hcfg.request_timeout = 5000ms;
    hcfg.credential_store_path = dir.Path() + "/creds.json";
    hcfg.oauth = pike::tools::McpOAuthConfig{
        .client_id = "pike-test-client",
        .authorization_endpoint = oauth.AuthorizationEndpoint(),
        .token_endpoint = oauth.TokenEndpoint(),
        .authorize_timeout = 5000ms,
        .token_timeout = 5000ms,
    };

    pike::testing::LoopbackBrowser browser{loop};
    std::optional<pike::Status> auth_st;
    auto aop = McpHost::StartAuthenticateHttpServer(
        loop, *http, hcfg, [&](pike::Status s) { auth_st = std::move(s); },
        [&](std::string_view auth_url) {
          const std::string redirect_uri =
              pike::testing::UrlQueryParam(auth_url, "redirect_uri");
          browser.Visit(redirect_uri + "?code=abc&state=wrong-state");
        });
    if (!auth_st.has_value()) {
      REQUIRE(loop.RunUntil(aop.op, EventLoop::Now() + 10s).has_value());
    }
    REQUIRE(auth_st.has_value());
    REQUIRE_FALSE(auth_st->has_value());
    CHECK(auth_st->error().code == pike::ErrorCode::kAuthError);
    CHECK(browser.WaitAll(2000ms));
    CHECK(oauth.requests().empty());
  }
}

TEST_CASE(
    "McpHost: stdio paged discovery, protocol violations, multi-server "
    "resource fan-out, and reconnect") {
  EventLoop loop;
  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};

  SUBCASE("paged stdio server discovers all pages") {
    McpConfig cfg;
    cfg.servers.push_back(StdioServer("paged", "paged"));
    auto host = pike::test::StartMcpHostSync(loop, pipeline, cfg);
    REQUIRE(host.has_value());
    CHECK(host->ToolCount() >= 2);
    host->Stop();
  }

  SUBCASE("stdio server crash during tool call returns failed ToolOutcome") {
    McpConfig cfg;
    cfg.servers.push_back(StdioServer("flaky", "crash-call"));
    auto host = pike::test::StartMcpHostSync(loop, pipeline, cfg);
    REQUIRE(host.has_value());
    const std::vector<ToolCallRequest> call{
        {.id = "c1", .name = "mcp__flaky__echo", .arguments = "{}"}};
    const auto out = pike::test::ExecuteBatchSync(loop, pipeline, call);
    REQUIRE(out.size() == 1);
    CHECK_FALSE(out[0].success);
    host->Stop();
  }

  SUBCASE("stdio server crash or bad version during init fails Start cleanly") {
    McpConfig cfg;
    cfg.servers.push_back(StdioServer("dead", "crash-on-init"));
    CHECK_FALSE(pike::test::StartMcpHostSync(loop, pipeline, cfg).has_value());

    McpConfig bad_ver;
    bad_ver.servers.push_back(StdioServer("old", "bad-version"));
    auto ver_res = pike::test::StartMcpHostSync(loop, pipeline, bad_ver);
    REQUIRE_FALSE(ver_res.has_value());
    CHECK(ver_res.error().code == pike::ErrorCode::kProtocolError);
  }

  SUBCASE(
      "stdio kEnd violation policy ends conversation on malformed frame; "
      "server requests and RPC errors keep conversation alive") {
    // Malformed response frame ends the stdio conversation under kEnd policy.
    {
      McpConfig cfg;
      cfg.servers.push_back(StdioServer("badframe", "malformed-call"));
      auto host = pike::test::StartMcpHostSync(loop, pipeline, cfg);
      REQUIRE(host.has_value());
      const std::vector<ToolCallRequest> call1{
          {.id = "m1", .name = "mcp__badframe__echo", .arguments = "{}"}};
      const auto out1 = pike::test::ExecuteBatchSync(loop, pipeline, call1);
      REQUIRE(out1.size() == 1);
      CHECK_FALSE(out1[0].success);

      // Subsequent call on the same client replays the terminal failure.
      const std::vector<ToolCallRequest> call2{
          {.id = "m2", .name = "mcp__badframe__echo", .arguments = "{}"}};
      const auto out2 = pike::test::ExecuteBatchSync(loop, pipeline, call2);
      REQUIRE(out2.size() == 1);
      CHECK_FALSE(out2[0].success);
      host->Stop();
    }

    // Server-initiated request receives -32601 and does not disrupt calls.
    {
      McpConfig cfg;
      cfg.servers.push_back(StdioServer("srvreq", "server-request"));
      auto host = pike::test::StartMcpHostSync(loop, pipeline, cfg);
      REQUIRE(host.has_value());
      const std::vector<ToolCallRequest> call{
          {.id = "s1",
           .name = "mcp__srvreq__echo",
           .arguments = R"({"text":"ok"})"}};
      const auto out = pike::test::ExecuteBatchSync(loop, pipeline, call);
      REQUIRE(out.size() == 1);
      CHECK(out[0].success);
      CHECK(out[0].content.find("ok") != std::string::npos);
      host->Stop();
    }

    // JSON-RPC error object surfaces as failed ToolOutcome without tearing down
    // the connection.
    {
      McpConfig cfg;
      cfg.servers.push_back(StdioServer("rpcerr", "rpc-error"));
      auto host = pike::test::StartMcpHostSync(loop, pipeline, cfg);
      REQUIRE(host.has_value());
      const std::vector<ToolCallRequest> call{
          {.id = "e1", .name = "mcp__rpcerr__echo", .arguments = "{}"}};
      const auto out = pike::test::ExecuteBatchSync(loop, pipeline, call);
      REQUIRE(out.size() == 1);
      CHECK_FALSE(out[0].success);
      CHECK(out[0].error.code == pike::ErrorCode::kToolExecutionFailed);
      CHECK(out[0].error.message.find("Invalid params") != std::string::npos);
      host->Stop();
    }

    // Slow tool call hits request_timeout cleanly.
    {
      McpConfig cfg;
      auto slow = StdioServer("slow", "slow-call");
      slow.stdio.request_timeout = 120ms;
      cfg.servers.push_back(std::move(slow));
      auto host = pike::test::StartMcpHostSync(loop, pipeline, cfg);
      REQUIRE(host.has_value());
      const std::vector<ToolCallRequest> call{
          {.id = "t1", .name = "mcp__slow__echo", .arguments = "{}"}};
      const auto out = pike::test::ExecuteBatchSync(loop, pipeline, call);
      REQUIRE(out.size() == 1);
      CHECK_FALSE(out[0].success);
      CHECK(out[0].error.code == pike::ErrorCode::kTimeout);
      CHECK(out[0].error.message.find("timed out") != std::string::npos);
      host->Stop();
    }
  }

  SUBCASE(
      "multi-server resource fan-out aggregates across servers and reconnect "
      "re-enables a disabled server") {
    McpConfig cfg;
    cfg.servers.push_back(StdioServer("res_a", "resources"));
    cfg.servers.push_back(StdioServer("res_b", "resources"));
    auto host = pike::test::StartMcpHostSync(loop, pipeline, cfg);
    REQUIRE(host.has_value());

    const std::vector<ToolCallRequest> fanout{
        {.id = "f1", .name = "list_mcp_resources", .arguments = "{}"},
        {.id = "f2", .name = "list_mcp_resource_templates", .arguments = "{}"},
        {.id = "f3",
         .name = "list_mcp_resources",
         .arguments = R"({"server":"res_b"})"},
    };
    const auto out = pike::test::ExecuteBatchSync(loop, pipeline, fanout);
    REQUIRE(out.size() == 3);
    CHECK(out[0].success);
    CHECK(out[0].content.find("res_a: file:///docs/readme.txt") !=
          std::string::npos);
    CHECK(out[0].content.find("res_b: file:///docs/readme.txt") !=
          std::string::npos);
    CHECK(out[1].success);
    CHECK(out[1].content.find("res_a: file:///docs/{name}") !=
          std::string::npos);
    CHECK(out[1].content.find("res_b: file:///docs/{name}") !=
          std::string::npos);
    CHECK(out[2].success);
    CHECK(out[2].content.find("res_b: file:///docs/readme.txt") !=
          std::string::npos);
    CHECK(out[2].content.find("res_a:") == std::string::npos);

    REQUIRE(host->DisableServer("res_a").has_value());
    CHECK_FALSE(pipeline.HasTool("mcp__res_a__echo"));
    std::optional<pike::Status> rec_st;
    auto rop = host->StartReconnect(
        loop, "res_a", [&](pike::Status s) { rec_st = std::move(s); },
        /*enable_if_disabled=*/true);
    if (!rec_st.has_value()) {
      REQUIRE(loop.RunUntil(rop.op, EventLoop::Now() + 10s).has_value());
    }
    REQUIRE(rec_st.has_value());
    CHECK(rec_st->has_value());
    CHECK(pipeline.HasTool("mcp__res_a__echo"));
    host->Stop();
  }
}
