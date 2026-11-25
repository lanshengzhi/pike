#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "McpHttpClient.hpp"
#include "McpOAuth.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "McpHttpFixtures.hpp"
#include "ToolsTestHelpers.hpp"

namespace {

using namespace std::chrono_literals;

using pike::EventLoop;
using pike::testing::ExtractJsonNumber;
using pike::testing::ExtractJsonString;
using pike::testing::FakeMcpHttpServer;
using pike::testing::FakeOAuthTokenServer;
using pike::testing::FormValue;
using pike::testing::LoopbackBrowser;
using pike::testing::NowUnixMillis;
using pike::testing::ParseFormBody;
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

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-mcp-http-XXXXXX";
    char* made = ::mkdtemp(tmpl);
    if (made != nullptr) {
      path_ = made;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      const std::string cmd = "rm -rf '" + path_ + "'";
      if (std::system(cmd.c_str()) != 0) {
        // Best-effort cleanup.
      }
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

McpHttpServerConfig HttpConfig(const FakeMcpHttpServer& server,
                               std::string name = "remote") {
  McpHttpServerConfig config;
  config.name = std::move(name);
  config.url = server.McpUrl();
  config.initialize_timeout = 5000ms;
  config.request_timeout = 5000ms;
  return config;
}

McpOAuthConfig OAuthConfigFor(const FakeOAuthTokenServer& token_server) {
  McpOAuthConfig oauth;
  oauth.client_id = "pike-http-test";
  oauth.authorization_endpoint = token_server.AuthorizationEndpoint();
  oauth.token_endpoint = token_server.TokenEndpoint();
  oauth.scope = "tools.read";
  oauth.authorize_timeout = 5000ms;
  oauth.token_timeout = 5000ms;
  return oauth;
}

std::string BearerHeader(const pike::testing::RecordedHttpRequest& request) {
  return request.Header("authorization");
}

}  // namespace

TEST_CASE(
    "MCP HTTP client: initialize, initialize notification, tools/list, call, "
    "and session delete") {
  EventLoop loop;
  FakeMcpHttpServer server(loop);
  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());

  McpHttpClient client(loop, *transport);
  const auto started =
      pike::test::StartMcpHttpSync(loop, client, HttpConfig(server));
  REQUIRE(started.has_value());
  CHECK(client.Running());
  CHECK(client.ServerName() == "remote");
  CHECK(client.SessionId() == "session-1");
  CHECK(client.Info().name == "fake-http-mcp");
  CHECK(client.Info().version == "9.9.9");
  CHECK(client.Info().protocol_version == "2025-06-18");
  REQUIRE(client.Tools().size() == 2);
  CHECK(client.Tools()[0].name == "echo");
  CHECK(client.Tools()[1].name == "fail_tool");

  REQUIRE(server.requests().size() == 3);
  const auto& initialize = server.requests()[0];
  CHECK(initialize.method == "POST");
  CHECK(initialize.target == "/mcp");
  CHECK(initialize.Header("content-type") == "application/json");
  CHECK(initialize.Header("accept") == "application/json, text/event-stream");
  CHECK(initialize.Header("mcp-session-id").empty());
  CHECK(initialize.Header("mcp-protocol-version").empty());
  CHECK(initialize.body.find("2025-06-18") != std::string::npos);
  CHECK(initialize.body.find("clientInfo") != std::string::npos);

  const auto& initialized = server.requests()[1];
  CHECK(initialized.body.find("notifications/initialized") !=
        std::string::npos);
  CHECK(initialized.Header("mcp-session-id") == "session-1");
  CHECK(initialized.Header("mcp-protocol-version") == "2025-06-18");

  const auto& list = server.requests()[2];
  CHECK(list.body.find("tools/list") != std::string::npos);
  CHECK(list.Header("mcp-session-id") == "session-1");
  CHECK(list.Header("mcp-protocol-version") == "2025-06-18");

  const auto echo =
      pike::test::CallMcpToolSync(loop, client, "echo", R"({"text":"hello"})");
  REQUIRE(echo.has_value());
  CHECK(!echo->is_error);
  CHECK(echo->content_text == R"(echo:{"text":"hello"})");

  const auto failure =
      pike::test::CallMcpToolSync(loop, client, "fail_tool", "{}");
  REQUIRE(failure.has_value());
  CHECK(failure->is_error);
  CHECK(failure->content_text == "boom");

  REQUIRE(server.requests().size() == 5);
  CHECK(server.requests()[3].body.find(R"("arguments":{"text":"hello"})") !=
        std::string::npos);

  client.Stop();
  CHECK(!client.Running());
  CHECK(client.SessionId().empty());
  {
    const pike::OpId drain = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(30ms,
                                  [&loop, drain] { loop.Complete(drain); });
    (void)loop.RunUntil(drain, pike::EventLoop::Now() + 2s);
  }
  CHECK(server.CountMethod("DELETE") == 1);
  CHECK(server.requests().back().Header("mcp-session-id") == "session-1");
}

TEST_CASE(
    "MCP HTTP client: returned call AsyncOp completes after the callback") {
  EventLoop loop;
  FakeMcpHttpServer server(loop);
  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());
  McpHttpClient client(loop, *transport);
  REQUIRE(pike::test::StartMcpHttpSync(loop, client, HttpConfig(server))
              .has_value());

  std::optional<pike::tools::McpResult<pike::tools::McpCallResult>> result;
  pike::OpId call_op_id = 0;
  bool callback_saw_incomplete = false;
  const pike::AsyncOp call_op = client.StartCallTool(
      "echo", R"({"text":"op-order"})",
      [&](pike::tools::McpResult<pike::tools::McpCallResult> call_result) {
        callback_saw_incomplete =
            call_op_id != 0 && !loop.IsComplete(call_op_id);
        result = std::move(call_result);
      });
  call_op_id = call_op.op;
  REQUIRE(call_op_id != 0);
  REQUIRE(loop.RunUntil(call_op_id, EventLoop::Now() + 5s).has_value());
  REQUIRE(result.has_value());
  REQUIRE(result->has_value());
  CHECK(callback_saw_incomplete);
  CHECK((*result)->content_text == R"(echo:{"text":"op-order"})");
}

TEST_CASE(
    "MCP HTTP client: SSE replies decode across arbitrary chunk boundaries") {
  for (const std::size_t chunk_size :
       {std::size_t{1}, std::size_t{7}, std::size_t{0}}) {
    CAPTURE(chunk_size);
    EventLoop loop;
    FakeMcpHttpServer::Config config;
    config.mode = FakeMcpHttpServer::Mode::kSse;
    config.sse_chunk_size = chunk_size;
    FakeMcpHttpServer server(loop, config);
    auto transport = pike::HttpClient::Create(loop);
    REQUIRE(transport.has_value());

    McpHttpClient client(loop, *transport);
    REQUIRE(pike::test::StartMcpHttpSync(loop, client, HttpConfig(server))
                .has_value());
    const auto result =
        pike::test::CallMcpToolSync(loop, client, "echo", R"({"n":42})");
    REQUIRE(result.has_value());
    CHECK(!result->is_error);
    CHECK(result->content_text == R"(echo:{"n":42})");
    CHECK(server.CountRpcMethod("tools/call") == 1);
  }
}

TEST_CASE(
    "MCP HTTP client: 401 runs the loopback OAuth flow, stores tokens, and "
    "retries") {
  EventLoop loop;
  FakeMcpHttpServer server(loop);
  server.RequireBearer("fixture-access-token");
  FakeOAuthTokenServer token_server(loop);
  LoopbackBrowser browser(loop);
  TempDir dir;
  const std::string credential_path = dir.Path() + "/credentials.json";

  McpOAuthConfig oauth = OAuthConfigFor(token_server);
  McpHttpServerConfig config = HttpConfig(server);
  config.oauth = oauth;
  config.credential_store_path = credential_path;

  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());
  McpHttpClient authed(loop, *transport, [&](std::string_view url) {
    token_server.SetAuthorizationCode("code-http-1");
    token_server.SetCodeChallenge(UrlQueryParam(url, "code_challenge"));
    const std::string redirect = UrlQueryParam(url, "redirect_uri");
    browser.Visit(redirect +
                  "?code=code-http-1&state=" + UrlQueryParam(url, "state"));
  });

  REQUIRE(pike::test::StartMcpHttpSync(loop, authed, config).has_value());
  CHECK(authed.Running());
  REQUIRE(server.requests().size() >= 4);

  // First initialize was unauthenticated and rejected; the retry carried the
  // exchanged bearer token.
  CHECK(BearerHeader(server.requests()[0]).empty());
  CHECK(BearerHeader(server.requests()[1]) == "Bearer fixture-access-token");
  CHECK(server.CountRpcMethod("initialize") == 2);
  CHECK(server.CountRpcMethod("notifications/initialized") == 1);
  CHECK(server.CountRpcMethod("tools/list") == 1);

  REQUIRE(token_server.requests().size() == 1);
  const auto fields = ParseFormBody(token_server.requests()[0].body);
  CHECK(FormValue(fields, "grant_type") == "authorization_code");
  CHECK(FormValue(fields, "code") == "code-http-1");
  CHECK(!FormValue(fields, "code_verifier").empty());

  const std::string stored_json = ReadFixtureFile(credential_path);
  CHECK(ExtractJsonString(stored_json, "server_url") == server.McpUrl());
  CHECK(ExtractJsonString(stored_json, "access_token") ==
        "fixture-access-token");
  CHECK(ExtractJsonString(stored_json, "token_type") == "Bearer");

  const auto result = pike::test::CallMcpToolSync(loop, authed, "echo",
                                                  R"({"text":"authorized"})");
  REQUIRE(result.has_value());
  CHECK(result->content_text == R"(echo:{"text":"authorized"})");
  CHECK(BearerHeader(server.requests().back()) ==
        "Bearer fixture-access-token");

  CHECK(browser.WaitAll(5000ms));
  REQUIRE(browser.responses().size() == 1);
  CHECK(browser.responses()[0].status == 200);
}

TEST_CASE(
    "MCP HTTP client: an expired stored token refreshes before the request") {
  EventLoop loop;
  FakeMcpHttpServer server(loop);
  server.RequireBearer("fresh-token");
  FakeOAuthTokenServer token_server(loop);
  token_server.SetAccessToken("fresh-token");
  token_server.SetRefreshToken("rotated-refresh-token");
  token_server.SetExpectedRefreshToken("stored-refresh-token");
  TempDir dir;
  const std::string credential_path = dir.Path() + "/credentials.json";

  REQUIRE(WriteSeededCredentialStore(credential_path, server.McpUrl(),
                                     "expired-token", "stored-refresh-token",
                                     NowUnixMillis() - 60'000));

  McpHttpServerConfig config = HttpConfig(server);
  config.oauth = OAuthConfigFor(token_server);
  config.credential_store_path = credential_path;

  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());
  bool presenter_called = false;
  McpHttpClient client(loop, *transport,
                       [&](std::string_view) { presenter_called = true; });
  REQUIRE(pike::test::StartMcpHttpSync(loop, client, config).has_value());
  CHECK(!presenter_called);
  CHECK(client.Running());

  // The refresh happened before initialize: every MCP request carried the
  // fresh token and the only token-endpoint grant was refresh_token.
  for (const auto& request : server.requests()) {
    CHECK(BearerHeader(request) == "Bearer fresh-token");
  }
  REQUIRE(token_server.requests().size() == 1);
  const auto fields = ParseFormBody(token_server.requests()[0].body);
  CHECK(FormValue(fields, "grant_type") == "refresh_token");
  CHECK(FormValue(fields, "refresh_token") == "stored-refresh-token");
  CHECK(FormValue(fields, "client_id") == "pike-http-test");

  const std::string stored_json = ReadFixtureFile(credential_path);
  CHECK(ExtractJsonString(stored_json, "access_token") == "fresh-token");
  CHECK(ExtractJsonString(stored_json, "refresh_token") ==
        "rotated-refresh-token");
  CHECK(std::stoll(ExtractJsonNumber(stored_json, "expires_at_unix_ms")) >
        NowUnixMillis());
}

TEST_CASE(
    "MCP HTTP client: a revoked non-expired token refreshes on 401 and retries "
    "once") {
  EventLoop loop;
  FakeMcpHttpServer server(loop);
  server.RequireBearer("fresh-token");
  FakeOAuthTokenServer token_server(loop);
  token_server.SetAccessToken("fresh-token");
  token_server.SetExpectedRefreshToken("stored-refresh-token");
  TempDir dir;
  const std::string credential_path = dir.Path() + "/credentials.json";

  REQUIRE(WriteSeededCredentialStore(credential_path, server.McpUrl(),
                                     "stale-token", "stored-refresh-token",
                                     NowUnixMillis() + 3'600'000));

  McpHttpServerConfig config = HttpConfig(server);
  config.oauth = OAuthConfigFor(token_server);
  config.credential_store_path = credential_path;

  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());
  McpHttpClient client(loop, *transport);
  REQUIRE(pike::test::StartMcpHttpSync(loop, client, config).has_value());
  CHECK(client.Running());

  CHECK(BearerHeader(server.requests()[0]) == "Bearer stale-token");
  CHECK(BearerHeader(server.requests()[1]) == "Bearer fresh-token");
  REQUIRE(token_server.requests().size() == 1);
  CHECK(FormValue(ParseFormBody(token_server.requests()[0].body),
                  "grant_type") == "refresh_token");
}

TEST_CASE(
    "MCP HTTP client: a failed refresh surfaces structured re-authentication "
    "guidance") {
  EventLoop loop;
  FakeMcpHttpServer server(loop);
  server.RequireBearer("never-issued");
  FakeOAuthTokenServer token_server(loop);
  token_server.FailWith(400, "invalid_grant", "refresh token expired");
  TempDir dir;
  const std::string credential_path = dir.Path() + "/credentials.json";

  REQUIRE(WriteSeededCredentialStore(credential_path, server.McpUrl(),
                                     "expired-token", "stale-refresh-token",
                                     NowUnixMillis() - 60'000));

  McpHttpServerConfig config = HttpConfig(server);
  config.oauth = OAuthConfigFor(token_server);
  config.credential_store_path = credential_path;

  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());
  McpHttpClient client(loop, *transport);
  const auto started = pike::test::StartMcpHttpSync(loop, client, config);
  REQUIRE(!started.has_value());
  CHECK(started.error().kind == McpErrorKind::kAuthRequired);
  CHECK(started.error().authorization_url ==
        token_server.AuthorizationEndpoint());
  CHECK(started.error().message.find("invalid_grant") != std::string::npos);
  CHECK(started.error().message.find(token_server.AuthorizationEndpoint()) !=
        std::string::npos);
  CHECK(started.error().ToError().code == pike::ErrorCode::kAuthError);
  CHECK(!client.Running());
  // Only the pre-flight refresh ran; no MCP request was attempted.
  CHECK(server.requests().empty());
}

TEST_CASE(
    "MCP HTTP client: an expired session 404 re-initializes and retries") {
  EventLoop loop;
  FakeMcpHttpServer server(loop);
  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());
  McpHttpClient client(loop, *transport);
  REQUIRE(pike::test::StartMcpHttpSync(loop, client, HttpConfig(server))
              .has_value());
  CHECK(client.SessionId() == "session-1");

  server.ExpireSession();
  const auto result = pike::test::CallMcpToolSync(loop, client, "echo",
                                                  R"({"text":"after-expiry"})");
  REQUIRE(result.has_value());
  CHECK(result->content_text == R"(echo:{"text":"after-expiry"})");
  CHECK(client.SessionId() == "session-2");
  CHECK(server.CountRpcMethod("initialize") == 2);
  CHECK(server.CountRpcMethod("notifications/initialized") == 2);
  CHECK(server.CountRpcMethod("tools/call") == 2);
}

TEST_CASE(
    "MCP HTTP client tools register and execute through the shared Tool "
    "Pipeline") {
  EventLoop loop;
  FakeMcpHttpServer server(loop);
  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());
  McpHttpClient client(loop, *transport);
  REQUIRE(pike::test::StartMcpHttpSync(loop, client, HttpConfig(server))
              .has_value());

  ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
  const auto registered = RegisterMcpTools(pipeline, client);
  REQUIRE(registered.has_value());
  CHECK(pipeline.HasTool(McpQualifiedToolName("remote", "echo")));

  bool advertised = false;
  for (const auto& schema : pipeline.ToolSchemas()) {
    if (schema.name == "mcp__remote__echo") {
      advertised = true;
    }
  }
  CHECK(advertised);

  const std::vector<ToolCallRequest> calls{ToolCallRequest{
      .id = "call_1",
      .name = McpQualifiedToolName("remote", "echo"),
      .arguments = R"({"text":"via-pipeline"})",
  }};
  const std::vector<pike::tools::ToolOutcome> outcomes =
      pike::test::ExecuteBatchSync(loop, pipeline, calls);
  REQUIRE(outcomes.size() == 1);
  CHECK(outcomes[0].success);
  CHECK(outcomes[0].content == R"(echo:{"text":"via-pipeline"})");
}

TEST_CASE(
    "MCP HTTP client: failed Start preserves full error message and server "
    "identity") {
  EventLoop loop;
  FakeMcpHttpServer server(loop);
  server.RequireBearer("required-token");
  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());

  // No OAuth config: initialize fails with 401 -> kAuthRequired. Regression
  // test against double std::move of handshake.error() emptying the returned
  // error's strings.
  McpHttpClient client(loop, *transport);
  const auto started =
      pike::test::StartMcpHttpSync(loop, client, HttpConfig(server));
  REQUIRE(!started.has_value());
  CHECK(started.error().kind == McpErrorKind::kAuthRequired);
  CHECK(started.error().server == "remote");
  CHECK(!started.error().message.empty());
  CHECK(started.error().message.find("OAuth") != std::string::npos);
  CHECK(!client.Running());
}

TEST_CASE(
    "MCP HTTP client: concurrent StartCallTool requests complete on one "
    "reactor") {
  EventLoop loop;
  FakeMcpHttpServer server(loop);
  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());
  McpHttpClient client(loop, *transport);
  REQUIRE(pike::test::StartMcpHttpSync(loop, client, HttpConfig(server))
              .has_value());

  const pike::OpId op1 = loop.CreateOp();
  const pike::OpId op2 = loop.CreateOp();
  std::optional<pike::tools::McpResult<pike::tools::McpCallResult>> res1;
  std::optional<pike::tools::McpResult<pike::tools::McpCallResult>> res2;

  auto call1 = client.StartCallTool(
      "echo", R"({"text":"alpha"})",
      [&loop, op1,
       &res1](pike::tools::McpResult<pike::tools::McpCallResult> r) {
        res1 = std::move(r);
        loop.Complete(op1);
      });
  auto call2 = client.StartCallTool(
      "echo", R"({"text":"beta"})",
      [&loop, op2,
       &res2](pike::tools::McpResult<pike::tools::McpCallResult> r) {
        res2 = std::move(r);
        loop.Complete(op2);
      });
  CHECK(call1.op != 0);
  CHECK(call2.op != 0);

  const auto deadline = pike::EventLoop::Now() + std::chrono::seconds{5};
  REQUIRE(loop.RunUntil(op1, deadline).has_value());
  REQUIRE(loop.RunUntil(op2, deadline).has_value());
  REQUIRE(res1.has_value());
  REQUIRE(res2.has_value());
  REQUIRE(res1->has_value());
  REQUIRE(res2->has_value());
  CHECK((*res1)->content_text == R"(echo:{"text":"alpha"})");
  CHECK((*res2)->content_text == R"(echo:{"text":"beta"})");
}
