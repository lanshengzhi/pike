#include <doctest/doctest.h>

#include <pike/support/EventLoop.hpp>
#include <pike/tools/McpOAuth.hpp>
#include <pike/tools/McpCredentials.hpp>
#include <pike/tools/OAuthPkce.hpp>

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "McpHttpFixtures.hpp"

namespace {

using namespace std::chrono_literals;

using pike::EventLoop;
using pike::tools::McpCredentialStore;
using pike::tools::McpOAuthClient;
using pike::tools::McpOAuthConfig;
using pike::testing::FakeOAuthTokenServer;
using pike::testing::FormValue;
using pike::testing::LoopbackBrowser;
using pike::testing::ParseFormBody;
using pike::testing::UrlQueryParam;

McpOAuthConfig ConfigFor(const FakeOAuthTokenServer& server) {
  McpOAuthConfig config;
  config.client_id = "pike-test-client";
  config.authorization_endpoint = server.AuthorizationEndpoint();
  config.token_endpoint = server.TokenEndpoint();
  config.scope = "tools.read tools.write";
  config.authorize_timeout = 5000ms;
  config.token_timeout = 5000ms;
  return config;
}

}  // namespace

TEST_CASE("OAuth client: authorization-code flow completes the loopback redirect and exchanges PKCE") {
  EventLoop loop;
  FakeOAuthTokenServer token_server(loop);
  LoopbackBrowser browser(loop);
  std::string authorization_url;
  std::string redirect_uri;

  McpOAuthClient client(
      loop, ConfigFor(token_server),
      [&](std::string_view url) {
        authorization_url = url;
        redirect_uri = UrlQueryParam(url, "redirect_uri");
        token_server.SetAuthorizationCode("authorization-code-1");
        token_server.SetCodeChallenge(UrlQueryParam(url, "code_challenge"));
        browser.Visit(redirect_uri + "?code=authorization-code-1&state=" +
                      UrlQueryParam(url, "state"));
      });

  const auto tokens = client.Authorize("https://mcp.example.test/mcp");
  REQUIRE(tokens.has_value());
  CHECK(tokens->access_token == "fixture-access-token");
  CHECK(tokens->refresh_token == "fixture-refresh-token");
  CHECK(tokens->token_type == "Bearer");
  CHECK(tokens->scope == "tools.read");
  const std::int64_t now = McpCredentialStore::NowUnixMillis();
  CHECK(tokens->expires_at_unix_ms > now + 3500 * 1000);
  CHECK(tokens->expires_at_unix_ms <= now + 3700 * 1000);

  // The authorization request the user opens carries the loopback redirect,
  // PKCE S256, the anti-CSRF state, and the RFC 8707 resource indicator.
  CHECK(authorization_url.starts_with(token_server.AuthorizationEndpoint()));
  CHECK(UrlQueryParam(authorization_url, "response_type") == "code");
  CHECK(UrlQueryParam(authorization_url, "client_id") == "pike-test-client");
  CHECK(UrlQueryParam(authorization_url, "redirect_uri") == redirect_uri);
  CHECK(UrlQueryParam(authorization_url, "code_challenge_method") == "S256");
  CHECK(UrlQueryParam(authorization_url, "scope") == "tools.read tools.write");
  CHECK(UrlQueryParam(authorization_url, "resource") ==
        "https://mcp.example.test/mcp");
  CHECK(!UrlQueryParam(authorization_url, "state").empty());
  CHECK(redirect_uri.starts_with("http://127.0.0.1:"));

  // Token exchange: form-encoded authorization_code grant with the PKCE
  // verifier the fixture independently validates against the challenge.
  REQUIRE(token_server.requests().size() == 1);
  const auto& request = token_server.requests()[0];
  CHECK(request.method == "POST");
  CHECK(request.target == "/token");
  CHECK(request.Header("content-type") == "application/x-www-form-urlencoded");
  const auto fields = ParseFormBody(request.body);
  CHECK(FormValue(fields, "grant_type") == "authorization_code");
  CHECK(FormValue(fields, "code") == "authorization-code-1");
  CHECK(FormValue(fields, "redirect_uri") == redirect_uri);
  CHECK(FormValue(fields, "client_id") == "pike-test-client");
  CHECK(FormValue(fields, "code_verifier").size() == 43);
  CHECK(FormValue(fields, "resource") == "https://mcp.example.test/mcp");

  // The browser received the completion page.
  CHECK(browser.WaitAll(5000ms));
  REQUIRE(browser.responses().size() == 1);
  CHECK(browser.responses()[0].status == 200);
  CHECK(browser.responses()[0].body.find("Authorization complete") !=
        std::string::npos);

  // The loopback listener is closed immediately after the capture.
  browser.Visit(redirect_uri + "?code=x&state=y");
  CHECK(browser.WaitAll(5000ms));
  REQUIRE(browser.responses().size() == 2);
  CHECK(browser.responses()[1].error.code != pike::ErrorCode::kUnknown);
}

TEST_CASE("OAuth client: refresh_token grant rotates the stored access token") {
  EventLoop loop;
  FakeOAuthTokenServer token_server(loop);
  token_server.SetAccessToken("rotated-access-token");
  token_server.SetRefreshToken("rotated-refresh-token");
  token_server.SetExpectedRefreshToken("fixture-refresh-token");

  McpOAuthClient client(loop, ConfigFor(token_server));
  const auto tokens = client.Refresh("fixture-refresh-token",
                                     "https://mcp.example.test/mcp");
  REQUIRE(tokens.has_value());
  CHECK(tokens->access_token == "rotated-access-token");
  CHECK(tokens->refresh_token == "rotated-refresh-token");

  REQUIRE(token_server.requests().size() == 1);
  const auto fields = ParseFormBody(token_server.requests()[0].body);
  CHECK(FormValue(fields, "grant_type") == "refresh_token");
  CHECK(FormValue(fields, "refresh_token") == "fixture-refresh-token");
  CHECK(FormValue(fields, "client_id") == "pike-test-client");
  CHECK(FormValue(fields, "resource") == "https://mcp.example.test/mcp");
}

TEST_CASE("OAuth client: a rejected refresh surfaces the structured token-endpoint error") {
  EventLoop loop;
  FakeOAuthTokenServer token_server(loop);
  token_server.FailWith(400, "invalid_grant", "refresh token expired");

  McpOAuthClient client(loop, ConfigFor(token_server));
  const auto tokens = client.Refresh("stale-refresh-token",
                                     "https://mcp.example.test/mcp");
  REQUIRE(!tokens.has_value());
  CHECK(tokens.error().code == pike::ErrorCode::kAuthError);
  CHECK(tokens.error().sys_or_http_code == 400);
  CHECK(tokens.error().message.find("invalid_grant") != std::string::npos);
  CHECK(tokens.error().message.find("refresh token expired") !=
        std::string::npos);
}

TEST_CASE("OAuth client: an authorization timeout closes the loopback listener") {
  EventLoop loop;
  FakeOAuthTokenServer token_server(loop);
  McpOAuthConfig config = ConfigFor(token_server);
  config.authorize_timeout = 20ms;

  std::string redirect_uri;
  McpOAuthClient client(loop, config, [&](std::string_view url) {
    redirect_uri = UrlQueryParam(url, "redirect_uri");
  });
  const auto tokens = client.Authorize("https://mcp.example.test/mcp");
  REQUIRE(!tokens.has_value());
  CHECK(tokens.error().code == pike::ErrorCode::kTimeout);
  REQUIRE(!redirect_uri.empty());

  LoopbackBrowser browser(loop);
  browser.Visit(redirect_uri + "?code=x&state=y");
  CHECK(browser.WaitAll(3000ms));
  REQUIRE(browser.responses().size() == 1);
  CHECK(browser.responses()[0].error.code != pike::ErrorCode::kUnknown);
}

TEST_CASE("OAuth client: missing OAuth configuration is a typed error") {
  EventLoop loop;
  FakeOAuthTokenServer token_server(loop);

  McpOAuthConfig missing_client = ConfigFor(token_server);
  missing_client.client_id.clear();
  McpOAuthClient without_client(loop, missing_client);
  const auto first = without_client.Authorize("https://mcp.example.test/mcp");
  REQUIRE(!first.has_value());
  CHECK(first.error().code == pike::ErrorCode::kInvalidArgument);

  McpOAuthConfig missing_token = ConfigFor(token_server);
  missing_token.token_endpoint.clear();
  McpOAuthClient without_token(loop, missing_token);
  const auto second = without_token.Refresh("refresh", "https://mcp.example.test/mcp");
  REQUIRE(!second.has_value());
  CHECK(second.error().code == pike::ErrorCode::kInvalidArgument);
}
