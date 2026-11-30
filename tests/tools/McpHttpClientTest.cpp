#include "McpHttpFixtures.hpp"
#include "TestUtils.hpp"
#include "ToolsTestHelpers.hpp"

#include <doctest/doctest.h>

#include "McpHttpClient.hpp"
#include "McpOAuth.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::EventLoop;
using pike::test::TempDir;
using pike::testing::ExtractJsonString;
using pike::testing::FakeMcpHttpServer;
using pike::testing::FakeOAuthTokenServer;
using pike::testing::LoopbackBrowser;
using pike::testing::NowUnixMillis;
using pike::testing::ReadFixtureFile;
using pike::testing::UrlQueryParam;
using pike::testing::WriteSeededCredentialStore;
using pike::tools::McpErrorKind;
using pike::tools::McpHttpClient;
using pike::tools::McpHttpServerConfig;
using pike::tools::McpOAuthConfig;
using pike::tools::McpQualifiedToolName;
using pike::tools::RegisterMcpTools;
using pike::tools::ToolCallRequest;
using pike::tools::ToolPipeline;

McpHttpServerConfig HttpConfig(const FakeMcpHttpServer& s,
                               std::string name = "remote") {
  McpHttpServerConfig c;
  c.name = std::move(name);
  c.url = s.McpUrl();
  c.initialize_timeout = 5000ms;
  c.request_timeout = 5000ms;
  return c;
}

McpOAuthConfig OAuthFor(const FakeOAuthTokenServer& s) {
  McpOAuthConfig o;
  o.client_id = "pike-http-test";
  o.authorization_endpoint = s.AuthorizationEndpoint();
  o.token_endpoint = s.TokenEndpoint();
  o.scope = "tools.read";
  o.authorize_timeout = 5000ms;
  o.token_timeout = 5000ms;
  return o;
}

}  // namespace

TEST_CASE(
    "MCP HTTP client: handshake, SSE chunking, 404 re-init, pipeline, "
    "concurrency, and DELETE") {
  SUBCASE(
      "initialize, tools/list, call, pipeline, concurrent calls, 404 re-init, "
      "and Stop DELETE") {
    EventLoop loop;
    FakeMcpHttpServer server(loop);
    auto transport = pike::HttpClient::Create(loop);
    REQUIRE(transport.has_value());

    McpHttpClient client(loop, *transport);
    REQUIRE(pike::test::StartMcpHttpSync(loop, client, HttpConfig(server))
                .has_value());
    CHECK(client.Running());
    CHECK(client.SessionId() == "session-1");
    REQUIRE(client.Tools().size() == 2);
    REQUIRE(server.requests().size() == 3);
    CHECK(server.requests()[1].Header("mcp-session-id") == "session-1");
    CHECK(server.requests()[1].Header("mcp-protocol-version") == "2025-06-18");

    // Direct calls & ToolPipeline execution.
    CHECK(pike::test::CallMcpToolSync(loop, client, "echo", R"({"text":"hi"})")
              ->content_text == R"(echo:{"text":"hi"})");
    CHECK(
        pike::test::CallMcpToolSync(loop, client, "fail_tool", "{}")->is_error);

    ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
    REQUIRE(RegisterMcpTools(pipeline, client).has_value());
    const std::vector<ToolCallRequest> calls{
        {.id = "c1",
         .name = McpQualifiedToolName("remote", "echo"),
         .arguments = R"({"text":"pipe"})"}};
    const auto out = pike::test::ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(out.size() == 1);
    CHECK(out[0].content == R"(echo:{"text":"pipe"})");

    // Concurrent calls & AsyncOp completion order.
    const pike::OpId op1 = loop.CreateOp(), op2 = loop.CreateOp();
    std::optional<pike::tools::McpResult<pike::tools::McpCallResult>> r1, r2;
    pike::OpId call1_id = 0;
    bool cb_before_op = false;
    auto c1 = client.StartCallTool("echo", R"({"text":"a"})", [&](auto r) {
      cb_before_op = call1_id != 0 && !loop.IsComplete(call1_id);
      r1 = std::move(r);
      loop.Complete(op1);
    });
    call1_id = c1.op;
    (void)client.StartCallTool("echo", R"({"text":"b"})", [&](auto r) {
      r2 = std::move(r);
      loop.Complete(op2);
    });
    REQUIRE(loop.RunUntil(op1, EventLoop::Now() + 5s).has_value());
    REQUIRE(loop.RunUntil(op2, EventLoop::Now() + 5s).has_value());
    CHECK(cb_before_op);
    CHECK((*r1)->content_text == R"(echo:{"text":"a"})");
    CHECK((*r2)->content_text == R"(echo:{"text":"b"})");

    // Expired session 404 re-initializes and retries.
    server.ExpireSession();
    CHECK(
        pike::test::CallMcpToolSync(loop, client, "echo", R"({"text":"after"})")
            ->content_text == R"(echo:{"text":"after"})");
    CHECK(client.SessionId() == "session-2");

    // Stop sends DELETE with active session id.
    client.Stop();
    CHECK_FALSE(client.Running());
    const pike::OpId drain = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(30ms, [&] { loop.Complete(drain); });
    (void)loop.RunUntil(drain, EventLoop::Now() + 2s);
    CHECK(server.CountMethod("DELETE") == 1);
  }

  SUBCASE("SSE replies decode across arbitrary chunk boundaries") {
    for (const std::size_t chunk_size :
         {std::size_t{1}, std::size_t{7}, std::size_t{0}}) {
      EventLoop loop;
      FakeMcpHttpServer server(loop, {.mode = FakeMcpHttpServer::Mode::kSse,
                                      .sse_chunk_size = chunk_size});
      auto transport = pike::HttpClient::Create(loop);
      McpHttpClient client(loop, *transport);
      REQUIRE(pike::test::StartMcpHttpSync(loop, client, HttpConfig(server))
                  .has_value());
      CHECK(pike::test::CallMcpToolSync(loop, client, "echo", R"({"n":42})")
                ->content_text == R"(echo:{"n":42})");
    }
  }
}

TEST_CASE(
    "MCP HTTP client: OAuth 401 authorization, refresh, revocation, and "
    "failure diagnostics") {
  EventLoop loop;
  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());

  SUBCASE(
      "401 without OAuth preserves full error message; with OAuth runs "
      "loopback flow and retries") {
    FakeMcpHttpServer server(loop);
    server.RequireBearer("fixture-access-token");

    McpHttpClient no_oauth(loop, *transport);
    const auto fail =
        pike::test::StartMcpHttpSync(loop, no_oauth, HttpConfig(server));
    REQUIRE_FALSE(fail.has_value());
    CHECK(fail.error().kind == McpErrorKind::kAuthRequired);
    CHECK(fail.error().server == "remote");
    CHECK(fail.error().message.find("OAuth") != std::string::npos);

    FakeOAuthTokenServer token_srv(loop);
    LoopbackBrowser browser(loop);
    TempDir dir;
    auto cfg = HttpConfig(server);
    cfg.oauth = OAuthFor(token_srv);
    cfg.credential_store_path = dir.Path() + "/creds.json";

    McpHttpClient authed(loop, *transport, [&](std::string_view url) {
      token_srv.SetAuthorizationCode("code-1");
      token_srv.SetCodeChallenge(UrlQueryParam(url, "code_challenge"));
      browser.Visit(UrlQueryParam(url, "redirect_uri") +
                    "?code=code-1&state=" + UrlQueryParam(url, "state"));
    });
    REQUIRE(pike::test::StartMcpHttpSync(loop, authed, cfg).has_value());
    CHECK(ExtractJsonString(ReadFixtureFile(cfg.credential_store_path),
                            "access_token") == "fixture-access-token");
    CHECK(pike::test::CallMcpToolSync(loop, authed, "echo", R"({"ok":1})")
              ->content_text == R"(echo:{"ok":1})");
    CHECK(browser.WaitAll(5000ms));
  }

  SUBCASE(
      "expired proactive refresh, revoked 401 refresh, and rejected refresh "
      "diagnostics") {
    FakeMcpHttpServer server(loop);
    server.RequireBearer("fresh-token");
    FakeOAuthTokenServer token_srv(loop);
    token_srv.SetAccessToken("fresh-token");
    token_srv.SetRefreshToken("rotated-ref");
    token_srv.SetExpectedRefreshToken("stored-ref");
    TempDir dir;

    auto run_with_seed = [&](const std::string& file, std::int64_t exp_ms) {
      REQUIRE(WriteSeededCredentialStore(file, server.McpUrl(), "old-tok",
                                         "stored-ref", exp_ms));
      auto cfg = HttpConfig(server);
      cfg.oauth = OAuthFor(token_srv);
      cfg.credential_store_path = file;
      McpHttpClient c(loop, *transport);
      return pike::test::StartMcpHttpSync(loop, c, cfg);
    };

    // Expired proactive refresh.
    REQUIRE(run_with_seed(dir.Path() + "/c1.json", NowUnixMillis() - 60'000)
                .has_value());
    CHECK(ExtractJsonString(ReadFixtureFile(dir.Path() + "/c1.json"),
                            "refresh_token") == "rotated-ref");

    // Revoked non-expired token refreshes on 401.
    REQUIRE(run_with_seed(dir.Path() + "/c2.json", NowUnixMillis() + 3'600'000)
                .has_value());

    // Rejected refresh surfaces kAuthRequired + authorization_url.
    token_srv.FailWith(400, "invalid_grant", "refresh expired");
    const auto fail =
        run_with_seed(dir.Path() + "/c3.json", NowUnixMillis() - 60'000);
    REQUIRE_FALSE(fail.has_value());
    CHECK(fail.error().kind == McpErrorKind::kAuthRequired);
    CHECK(fail.error().authorization_url == token_srv.AuthorizationEndpoint());
  }
}
