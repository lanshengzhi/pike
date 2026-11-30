#include "McpHttpFixtures.hpp"
#include "TestUtils.hpp"
#include "ToolsTestHelpers.hpp"

#include <doctest/doctest.h>

#include "McpOAuth.hpp"
#include <pike/support/EventLoop.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>

namespace {

using namespace std::chrono_literals;
using pike::EventLoop;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::testing::ExtractJsonString;
using pike::testing::FakeOAuthTokenServer;
using pike::testing::FixturePkceS256Challenge;
using pike::testing::FormValue;
using pike::testing::LoopbackBrowser;
using pike::testing::NowUnixMillis;
using pike::testing::ParseFormBody;
using pike::testing::ReadFixtureFile;
using pike::testing::UrlQueryParam;
using pike::testing::WriteFixtureFile;
using pike::testing::WriteSeededCredentialStore;
using pike::tools::McpErrorKind;
using pike::tools::McpOAuthConfig;

mode_t FileMode(const std::string& path) {
  struct stat info{};
  REQUIRE(::stat(path.c_str(), &info) == 0);
  return info.st_mode & 0777;
}

McpOAuthConfig ConfigFor(const FakeOAuthTokenServer& s) {
  McpOAuthConfig c;
  c.client_id = "pike-test-client";
  c.authorization_endpoint = s.AuthorizationEndpoint();
  c.token_endpoint = s.TokenEndpoint();
  c.scope = "tools.read tools.write";
  c.authorize_timeout = 5000ms;
  c.token_timeout = 5000ms;
  return c;
}

}  // namespace

TEST_CASE(
    "McpOAuthSession: PKCE S256 flow, 0600 store, sibling isolation, and token "
    "refresh") {
  REQUIRE(
      FixturePkceS256Challenge("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk") ==
      "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");

  SUBCASE(
      "full loopback PKCE S256 flow persists 0600 credentials and closes "
      "listener") {
    EventLoop loop;
    FakeOAuthTokenServer srv(loop);
    LoopbackBrowser browser(loop);
    TempDir dir;
    const std::string store = dir.Path() + "/nested/dir/creds.json";

    std::string auth_url, redirect_uri, state;
    auto sess = pike::test::OpenMcpOAuthSync(
        loop, "remote", "https://mcp.example.test/mcp", ConfigFor(srv), store,
        [&](std::string_view url) {
          auth_url = url;
          redirect_uri = UrlQueryParam(url, "redirect_uri");
          state = UrlQueryParam(url, "state");
          srv.SetAuthorizationCode("auth-code-1");
          srv.SetCodeChallenge(UrlQueryParam(url, "code_challenge"));
          browser.Visit(redirect_uri.substr(0, redirect_uri.rfind('/')) +
                        "/favicon.ico");
          browser.Visit(redirect_uri + "?code=auth-code-1&state=" + state);
        });
    REQUIRE(sess.has_value());
    CHECK(pike::test::PrepareBearerSync(loop, **sess)->empty());
    REQUIRE(pike::test::RecoverUnauthorizedSync(loop, **sess).has_value());
    CHECK((*sess)->CurrentBearerHeader() == "Bearer fixture-access-token");

    CHECK(UrlQueryParam(auth_url, "code_challenge_method") == "S256");
    CHECK(UrlQueryParam(auth_url, "resource") ==
          "https://mcp.example.test/mcp");
    CHECK(state.size() == 32);

    REQUIRE(srv.requests().size() == 1);
    const auto f = ParseFormBody(srv.requests()[0].body);
    CHECK(FormValue(f, "grant_type") == "authorization_code");
    CHECK(FormValue(f, "code_verifier").size() == 43);

    CHECK(browser.WaitAll(5000ms));
    REQUIRE(browser.responses().size() == 2);
    CHECK(browser.responses()[0].status == 404);
    CHECK(browser.responses()[1].status == 200);

    // Listener closed immediately after callback.
    browser.Visit(redirect_uri + "?code=x&state=y");
    CHECK(browser.WaitAll(5000ms));
    CHECK(browser.responses()[2].error.code != pike::ErrorCode::kUnknown);

    CHECK(FileMode(store) == 0600);
    CHECK(FileMode(dir.Path() + "/nested/dir") == 0700);

    // Sibling session sharing the same store preserves both entries with
    // distinct PKCE.
    FakeOAuthTokenServer srv2(loop);
    srv2.SetAccessToken("token-two");
    std::string state2;
    auto sess2 = pike::test::OpenMcpOAuthSync(
        loop, "two", "https://two.test/mcp", ConfigFor(srv2), store,
        [&](std::string_view url) {
          state2 = UrlQueryParam(url, "state");
          srv2.SetCodeChallenge(UrlQueryParam(url, "code_challenge"));
          browser.Visit(UrlQueryParam(url, "redirect_uri") +
                        "?code=c2&state=" + state2);
        });
    REQUIRE(sess2.has_value());
    REQUIRE(pike::test::RecoverUnauthorizedSync(loop, **sess2).has_value());
    CHECK(browser.WaitAll(5000ms));
    CHECK(state != state2);

    CHECK((*pike::test::OpenMcpOAuthSync(loop, "remote",
                                         "https://mcp.example.test/mcp",
                                         ConfigFor(srv), store))
              ->CurrentBearerHeader() == "Bearer fixture-access-token");
    CHECK((*pike::test::OpenMcpOAuthSync(loop, "two", "https://two.test/mcp",
                                         ConfigFor(srv2), store))
              ->CurrentBearerHeader() == "Bearer token-two");
  }

  SUBCASE(
      "proactive skew refresh preserves prior refresh token; no-expiry and "
      "expired-without-refresh") {
    EventLoop loop;
    FakeOAuthTokenServer srv(loop);
    srv.SetAccessToken("rotated-access");
    srv.SetRefreshToken("");
    srv.SetExpectedRefreshToken("init-refresh");
    TempDir dir;
    const std::string store = dir.Path() + "/creds.json";

    REQUIRE(WriteSeededCredentialStore(
        store, "https://mcp.example/mcp", "expiring", "init-refresh",
        NowUnixMillis() + 10'000, "pike-test-client"));
    auto s = pike::test::OpenMcpOAuthSync(loop, "r", "https://mcp.example/mcp",
                                          ConfigFor(srv), store);
    REQUIRE(s.has_value());
    CHECK((*s)->CurrentBearerHeader() == "Bearer rotated-access");
    CHECK(ExtractJsonString(ReadFixtureFile(store), "refresh_token") ==
          "init-refresh");

    // expires_at_unix_ms == 0 does not refresh.
    REQUIRE(WriteSeededCredentialStore(store, "https://mcp.example/mcp",
                                       "no-exp", "init-refresh", 0,
                                       "pike-test-client"));
    auto s2 = pike::test::OpenMcpOAuthSync(loop, "r", "https://mcp.example/mcp",
                                           ConfigFor(srv), store);
    CHECK(*pike::test::PrepareBearerSync(loop, **s2) == "Bearer no-exp");
    CHECK(srv.requests().size() == 1);

    // Expired without refresh clears bearer on Open.
    REQUIRE(WriteSeededCredentialStore(store, "https://mcp.example/mcp", "dead",
                                       "", NowUnixMillis() - 60'000));
    auto s3 = pike::test::OpenMcpOAuthSync(loop, "r", "https://mcp.example/mcp",
                                           ConfigFor(srv), store);
    CHECK((*s3)->CurrentBearerHeader().empty());
  }
}

TEST_CASE(
    "McpOAuthSession: loopback errors, rejected refresh, env path resolution, "
    "and destroy cancel") {
  EventLoop loop;
  FakeOAuthTokenServer srv(loop);

  SUBCASE(
      "mismatched state, error redirect, malformed escape, and authorize "
      "timeout") {
    TempDir dir;
    LoopbackBrowser browser(loop);
    for (const auto& [query_suffix, needle] :
         std::vector<std::pair<std::string, std::string>>{
             {"?code=c&state=attacker", "state"},
             {"?error=access_denied&error_description=user+denied%20req&state=",
              "user denied req"},
             {"?code=%zz&state=", ""},
         }) {
      auto s = pike::test::OpenMcpOAuthSync(
          loop, "r", "https://mcp.example/mcp", ConfigFor(srv),
          dir.Path() + "/c.json", [&](std::string_view url) {
            std::string q = query_suffix;
            if (q.ends_with("state=")) q += UrlQueryParam(url, "state");
            browser.Visit(UrlQueryParam(url, "redirect_uri") + q);
          });
      const auto res = pike::test::RecoverUnauthorizedSync(loop, **s);
      REQUIRE_FALSE(res.has_value());
      CHECK(res.error().kind == McpErrorKind::kAuthRequired);
      if (!needle.empty())
        CHECK(res.error().message.find(needle) != std::string::npos);
      CHECK(browser.WaitAll(5000ms));
    }

    McpOAuthConfig fast = ConfigFor(srv);
    fast.authorize_timeout = 20ms;
    std::string redirect_uri;
    auto st = pike::test::OpenMcpOAuthSync(
        loop, "r", "https://mcp.example/mcp", fast, dir.Path() + "/t.json",
        [&](std::string_view url) {
          redirect_uri = UrlQueryParam(url, "redirect_uri");
        });
    CHECK(pike::test::RecoverUnauthorizedSync(loop, **st).error().kind ==
          McpErrorKind::kTimeout);
    browser.Visit(redirect_uri + "?code=x&state=y");
    CHECK(browser.WaitAll(3000ms));
    CHECK(browser.responses().back().error.code != pike::ErrorCode::kUnknown);
  }

  SUBCASE(
      "rejected refresh, malformed store, missing config, env path precedence, "
      "and teardown cancel") {
    TempDir dir;
    // Malformed store fails Open.
    const std::string bad_store = dir.Path() + "/bad.json";
    REQUIRE(
        WriteFixtureFile(bad_store, R"({"credentials":[{"server_url":42}]})"));
    CHECK(pike::test::OpenMcpOAuthSync(loop, "r", "https://mcp.example/mcp",
                                       ConfigFor(srv), bad_store)
              .error()
              .kind == McpErrorKind::kProtocolError);

    // Missing client_id / token_endpoint fail cleanly.
    McpOAuthConfig no_cid = ConfigFor(srv);
    no_cid.client_id.clear();
    auto s1 = pike::test::OpenMcpOAuthSync(loop, "r", "https://mcp.example/mcp",
                                           no_cid, dir.Path() + "/c1.json");
    CHECK(pike::test::RecoverUnauthorizedSync(loop, **s1).error().kind ==
          McpErrorKind::kProtocolError);

    // Rejected refresh carries kAuthRequired + http_status + guidance.
    srv.FailWith(400, "invalid_grant", "refresh expired");
    const std::string rej_store = dir.Path() + "/rej.json";
    REQUIRE(WriteSeededCredentialStore(rej_store, "https://mcp.example/mcp",
                                       "stale", "bad-ref",
                                       NowUnixMillis() - 60'000));
    const auto rej = pike::test::OpenMcpOAuthSync(
        loop, "r", "https://mcp.example/mcp", ConfigFor(srv), rej_store);
    REQUIRE_FALSE(rej.has_value());
    CHECK(rej.error().kind == McpErrorKind::kAuthRequired);
    CHECK(rej.error().http_status == 400);
    CHECK(rej.error().message.find("invalid_grant") != std::string::npos);

    // Env path precedence: PIKE_MCP_CREDENTIALS > PIKE_DATA_DIR > HOME.
    ScopedEnv e_cred{"PIKE_MCP_CREDENTIALS"}, e_data{"PIKE_DATA_DIR"},
        e_xdg{"XDG_DATA_HOME"}, e_home{"HOME"};
    CHECK(pike::test::OpenMcpOAuthSync(loop, "r", "https://mcp.example/mcp",
                                       ConfigFor(srv))
              .error()
              .kind == McpErrorKind::kProtocolError);

    const std::string f_exp = dir.Path() + "/exp.json";
    const std::string f_data = dir.Path() + "/data/mcp-credentials.json";
    const std::string f_home =
        dir.Path() + "/home/.local/share/pike/mcp-credentials.json";
    std::filesystem::create_directories(dir.Path() + "/data");
    std::filesystem::create_directories(dir.Path() + "/home/.local/share/pike");
    REQUIRE(WriteSeededCredentialStore(f_exp, "https://mcp.example/mcp",
                                       "t-exp", "",
                                       NowUnixMillis() + 3'600'000));
    REQUIRE(WriteSeededCredentialStore(f_data, "https://mcp.example/mcp",
                                       "t-data", "",
                                       NowUnixMillis() + 3'600'000));
    REQUIRE(WriteSeededCredentialStore(f_home, "https://mcp.example/mcp",
                                       "t-home", "",
                                       NowUnixMillis() + 3'600'000));
    e_cred.Set(f_exp);
    e_data.Set(dir.Path() + "/data");
    e_home.Set(dir.Path() + "/home");
    CHECK((*pike::test::OpenMcpOAuthSync(loop, "r", "https://mcp.example/mcp",
                                         ConfigFor(srv)))
              ->CurrentBearerHeader() == "Bearer t-exp");
    ::unsetenv("PIKE_MCP_CREDENTIALS");
    CHECK((*pike::test::OpenMcpOAuthSync(loop, "r", "https://mcp.example/mcp",
                                         ConfigFor(srv)))
              ->CurrentBearerHeader() == "Bearer t-data");
    ::unsetenv("PIKE_DATA_DIR");
    CHECK((*pike::test::OpenMcpOAuthSync(loop, "r", "https://mcp.example/mcp",
                                         ConfigFor(srv)))
              ->CurrentBearerHeader() == "Bearer t-home");

    // Destroying session mid-refresh reports explicit kCancelled.
    FakeOAuthTokenServer srv_ok(loop);
    const std::string cstore = dir.Path() + "/cancel.json";
    REQUIRE(WriteSeededCredentialStore(cstore, "https://mcp.example/mcp",
                                       "almost", "ref-1",
                                       NowUnixMillis() + 30'040));
    auto cs = pike::test::OpenMcpOAuthSync(loop, "r", "https://mcp.example/mcp",
                                           ConfigFor(srv_ok), cstore);
    REQUIRE(cs.has_value());
    const pike::OpId w = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(70ms, [&] { loop.Complete(w); });
    REQUIRE(loop.RunUntil(w, EventLoop::Now() + 2s).has_value());
    std::optional<pike::tools::McpResult<std::string>> obs;
    const pike::OpId done = loop.CreateOp();
    (void)(*cs)->StartPrepareBearerHeader([&](auto r) {
      obs = std::move(r);
      loop.Complete(done);
    });
    cs->reset();
    REQUIRE(loop.RunUntil(done, EventLoop::Now() + 2s).has_value());
    CHECK(obs->error().kind == McpErrorKind::kCancelled);
  }
}
