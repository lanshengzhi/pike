#include <doctest/doctest.h>

#include <pike/support/EventLoop.hpp>
#include "McpOAuth.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "McpHttpFixtures.hpp"
#include "ToolsTestHelpers.hpp"

namespace {

using namespace std::chrono_literals;

using pike::EventLoop;
using pike::testing::ExtractJsonNumber;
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
using pike::tools::McpOAuthSession;

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-mcp-oauth-XXXXXX";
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

class ScopedEnv {
 public:
  explicit ScopedEnv(const char* name) : name_(name) {
    if (const char* value = std::getenv(name); value != nullptr) {
      had_value_ = true;
      value_ = value;
    }
    ::unsetenv(name);
  }
  ~ScopedEnv() {
    if (had_value_) {
      ::setenv(name_.c_str(), value_.c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

  void Set(const std::string& value) {
    ::setenv(name_.c_str(), value.c_str(), 1);
  }

 private:
  std::string name_{};
  std::string value_{};
  bool had_value_{false};
};

mode_t FileMode(const std::string& path) {
  struct stat info{};
  REQUIRE(::stat(path.c_str(), &info) == 0);
  return info.st_mode & 0777;
}

bool IsBase64UrlChar(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
         (c >= '0' && c <= '9') || c == '-' || c == '_';
}

bool IsLowerHexChar(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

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

TEST_CASE(
    "McpOAuthSession: full loopback PKCE S256 flow persists 0600 credentials "
    "and closes the listener") {
  // Pin our fixture's independent S256 verifier against RFC 7636 Appendix B so
  // the token-endpoint check below cryptographically validates production PKCE.
  REQUIRE(
      FixturePkceS256Challenge("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk") ==
      "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");

  EventLoop loop;
  FakeOAuthTokenServer token_server(loop);
  LoopbackBrowser browser(loop);
  TempDir dir;
  const std::string store_path =
      dir.Path() + "/nested/dir/mcp-credentials.json";

  std::string authorization_url;
  std::string redirect_uri;
  std::string state;
  auto session = pike::test::OpenMcpOAuthSync(
      loop, "remote", "https://mcp.example.test/mcp", ConfigFor(token_server),
      store_path, [&](std::string_view url) {
        authorization_url = url;
        redirect_uri = UrlQueryParam(url, "redirect_uri");
        state = UrlQueryParam(url, "state");
        token_server.SetAuthorizationCode("authorization-code-1");
        token_server.SetCodeChallenge(UrlQueryParam(url, "code_challenge"));
        // Probe an unrelated path before the real callback: listener must
        // answer 404 and keep waiting.
        const std::size_t slash = redirect_uri.rfind('/');
        browser.Visit(redirect_uri.substr(0, slash) + "/favicon.ico");
        browser.Visit(redirect_uri +
                      "?code=authorization-code-1&state=" + state);
      });
  REQUIRE(session.has_value());
  const auto initial_header = pike::test::PrepareBearerSync(loop, **session);
  REQUIRE(initial_header.has_value());
  CHECK(initial_header->empty());

  const auto recovered = pike::test::RecoverUnauthorizedSync(loop, **session);
  REQUIRE(recovered.has_value());
  CHECK((*session)->CurrentBearerHeader() == "Bearer fixture-access-token");

  // Authorization URL carries RFC 8252 loopback redirect, PKCE S256, 32-hex
  // anti-CSRF state, and RFC 8707 resource indicator.
  CHECK(authorization_url.starts_with(token_server.AuthorizationEndpoint()));
  CHECK(UrlQueryParam(authorization_url, "response_type") == "code");
  CHECK(UrlQueryParam(authorization_url, "client_id") == "pike-test-client");
  CHECK(UrlQueryParam(authorization_url, "redirect_uri") == redirect_uri);
  CHECK(UrlQueryParam(authorization_url, "code_challenge_method") == "S256");
  CHECK(UrlQueryParam(authorization_url, "scope") == "tools.read tools.write");
  CHECK(UrlQueryParam(authorization_url, "resource") ==
        "https://mcp.example.test/mcp");
  CHECK(redirect_uri.starts_with("http://127.0.0.1:"));
  CHECK(state.size() == 32);
  for (const char c : state) {
    CHECK(IsLowerHexChar(c));
  }

  // Token exchange: form-encoded authorization_code grant with 43-char
  // base64url code_verifier independently verified against code_challenge.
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
  const std::string verifier = FormValue(fields, "code_verifier");
  CHECK(verifier.size() == 43);
  for (const char c : verifier) {
    CHECK(IsBase64UrlChar(c));
  }
  CHECK(FormValue(fields, "resource") == "https://mcp.example.test/mcp");

  // Browser received 404 for favicon and 200 completion page for callback.
  CHECK(browser.WaitAll(5000ms));
  REQUIRE(browser.responses().size() == 2);
  CHECK(browser.responses()[0].status == 404);
  CHECK(browser.responses()[1].status == 200);
  CHECK(browser.responses()[1].body.find("Authorization complete") !=
        std::string::npos);

  // Listening socket closed immediately: further connections are refused.
  browser.Visit(redirect_uri + "?code=x&state=y");
  CHECK(browser.WaitAll(5000ms));
  REQUIRE(browser.responses().size() == 3);
  CHECK(browser.responses()[2].error.code != pike::ErrorCode::kUnknown);

  // Persisted store has owner-only 0600 file permissions inside 0700 dirs.
  CHECK(FileMode(store_path) == 0600);
  CHECK(FileMode(dir.Path() + "/nested") == 0700);
  CHECK(FileMode(dir.Path() + "/nested/dir") == 0700);

  // Reopening a fresh session loads the persisted credential without another
  // network call.
  auto reopened = pike::test::OpenMcpOAuthSync(
      loop, "remote", "https://mcp.example.test/mcp", ConfigFor(token_server),
      store_path);
  REQUIRE(reopened.has_value());
  CHECK((*reopened)->CurrentBearerHeader() == "Bearer fixture-access-token");
  const std::string saved_json = ReadFixtureFile(store_path);
  CHECK(ExtractJsonString(saved_json, "refresh_token") ==
        "fixture-refresh-token");
  CHECK(ExtractJsonString(saved_json, "scope") == "tools.read");
  const std::int64_t saved_expiry =
      std::stoll(ExtractJsonNumber(saved_json, "expires_at_unix_ms"));
  const std::int64_t now = NowUnixMillis();
  CHECK(saved_expiry > now + 3500 * 1000);
  CHECK(saved_expiry <= now + 3700 * 1000);
}

TEST_CASE(
    "McpOAuthSession: sibling sessions sharing one credential file preserve "
    "each other's entries and generate distinct PKCE parameters") {
  EventLoop loop;
  FakeOAuthTokenServer server_one(loop);
  server_one.SetAccessToken("token-one");
  FakeOAuthTokenServer server_two(loop);
  server_two.SetAccessToken("token-two");
  LoopbackBrowser browser(loop);
  TempDir dir;
  const std::string store_path = dir.Path() + "/credentials.json";

  std::string state_one;
  std::string state_two;
  auto session_one = pike::test::OpenMcpOAuthSync(
      loop, "one", "https://one.test/mcp", ConfigFor(server_one), store_path,
      [&](std::string_view url) {
        state_one = UrlQueryParam(url, "state");
        server_one.SetCodeChallenge(UrlQueryParam(url, "code_challenge"));
        browser.Visit(UrlQueryParam(url, "redirect_uri") +
                      "?code=c1&state=" + state_one);
      });
  auto session_two = pike::test::OpenMcpOAuthSync(
      loop, "two", "https://two.test/mcp", ConfigFor(server_two), store_path,
      [&](std::string_view url) {
        state_two = UrlQueryParam(url, "state");
        server_two.SetCodeChallenge(UrlQueryParam(url, "code_challenge"));
        browser.Visit(UrlQueryParam(url, "redirect_uri") +
                      "?code=c2&state=" + state_two);
      });
  REQUIRE(session_one.has_value());
  REQUIRE(session_two.has_value());
  REQUIRE(pike::test::RecoverUnauthorizedSync(loop, **session_one).has_value());
  REQUIRE(pike::test::RecoverUnauthorizedSync(loop, **session_two).has_value());
  CHECK(browser.WaitAll(5000ms));

  CHECK(state_one != state_two);
  CHECK(
      FormValue(ParseFormBody(server_one.requests()[0].body),
                "code_verifier") !=
      FormValue(ParseFormBody(server_two.requests()[0].body), "code_verifier"));

  // Both servers remain independently recoverable after reopening.
  auto reloaded_one = pike::test::OpenMcpOAuthSync(
      loop, "one", "https://one.test/mcp", ConfigFor(server_one), store_path);
  auto reloaded_two = pike::test::OpenMcpOAuthSync(
      loop, "two", "https://two.test/mcp", ConfigFor(server_two), store_path);
  REQUIRE(reloaded_one.has_value());
  REQUIRE(reloaded_two.has_value());
  CHECK((*reloaded_one)->CurrentBearerHeader() == "Bearer token-one");
  CHECK((*reloaded_two)->CurrentBearerHeader() == "Bearer token-two");
}

TEST_CASE(
    "McpOAuthSession: refresh rotates access token, preserves prior refresh "
    "token when omitted, and respects expiry skew") {
  EventLoop loop;
  FakeOAuthTokenServer token_server(loop);
  token_server.SetAccessToken("rotated-access");
  token_server.SetRefreshToken("");  // Server omits refresh_token on rotation.
  token_server.SetExpectedRefreshToken("initial-refresh");
  TempDir dir;
  const std::string store_path = dir.Path() + "/credentials.json";

  // Token inside the 30s skew window triggers proactive refresh on Open().
  REQUIRE(WriteSeededCredentialStore(
      store_path, "https://mcp.example.test/mcp", "expiring-soon",
      "initial-refresh", NowUnixMillis() + 10'000, "pike-test-client"));

  auto session = pike::test::OpenMcpOAuthSync(
      loop, "remote", "https://mcp.example.test/mcp", ConfigFor(token_server),
      store_path);
  REQUIRE(session.has_value());
  CHECK((*session)->CurrentBearerHeader() == "Bearer rotated-access");
  REQUIRE(token_server.requests().size() == 1);
  const auto fields = ParseFormBody(token_server.requests()[0].body);
  CHECK(FormValue(fields, "grant_type") == "refresh_token");
  CHECK(FormValue(fields, "refresh_token") == "initial-refresh");
  CHECK(FormValue(fields, "client_id") == "pike-test-client");
  CHECK(FormValue(fields, "resource") == "https://mcp.example.test/mcp");

  // Previous refresh token was preserved on disk.
  const std::string saved = ReadFixtureFile(store_path);
  CHECK(ExtractJsonString(saved, "access_token") == "rotated-access");
  CHECK(ExtractJsonString(saved, "refresh_token") == "initial-refresh");

  // Token with expires_at_unix_ms == 0 ("no expiry") does not refresh.
  REQUIRE(WriteSeededCredentialStore(store_path, "https://mcp.example.test/mcp",
                                     "no-expiry-token", "initial-refresh", 0,
                                     "pike-test-client"));
  auto no_expiry = pike::test::OpenMcpOAuthSync(
      loop, "remote", "https://mcp.example.test/mcp", ConfigFor(token_server),
      store_path);
  REQUIRE(no_expiry.has_value());
  const auto header = pike::test::PrepareBearerSync(loop, **no_expiry);
  REQUIRE(header.has_value());
  CHECK(*header == "Bearer no-expiry-token");
  CHECK(token_server.requests().size() == 1);
}

TEST_CASE(
    "McpOAuthSession: expired stored token without refresh token clears on "
    "Open so 401 drives re-authorization") {
  EventLoop loop;
  FakeOAuthTokenServer token_server(loop);
  TempDir dir;
  const std::string store_path = dir.Path() + "/credentials.json";

  REQUIRE(WriteSeededCredentialStore(store_path, "https://mcp.example.test/mcp",
                                     "dead-token", "",
                                     NowUnixMillis() - 60'000));

  auto session = pike::test::OpenMcpOAuthSync(
      loop, "remote", "https://mcp.example.test/mcp", ConfigFor(token_server),
      store_path);
  REQUIRE(session.has_value());
  CHECK((*session)->CurrentBearerHeader().empty());
  CHECK(token_server.requests().empty());
}

TEST_CASE(
    "McpOAuthSession: loopback error cases reject mismatched state, error "
    "redirects, malformed queries, and timeouts") {
  SUBCASE("mismatched state returns kAuthRequired and 400 to browser") {
    EventLoop loop;
    FakeOAuthTokenServer token_server(loop);
    LoopbackBrowser browser(loop);
    TempDir dir;

    auto session = pike::test::OpenMcpOAuthSync(
        loop, "remote", "https://mcp.example.test/mcp", ConfigFor(token_server),
        dir.Path() + "/creds.json", [&](std::string_view url) {
          browser.Visit(UrlQueryParam(url, "redirect_uri") +
                        "?code=c&state=attacker");
        });
    REQUIRE(session.has_value());
    const auto res = pike::test::RecoverUnauthorizedSync(loop, **session);
    REQUIRE(!res.has_value());
    CHECK(res.error().kind == McpErrorKind::kAuthRequired);
    CHECK(res.error().message.find("state") != std::string::npos);
    CHECK(browser.WaitAll(5000ms));
    REQUIRE(browser.responses().size() == 1);
    CHECK(browser.responses()[0].status == 400);
  }

  SUBCASE("error redirect decodes error_description with plus and escapes") {
    EventLoop loop;
    FakeOAuthTokenServer token_server(loop);
    LoopbackBrowser browser(loop);
    TempDir dir;

    auto session = pike::test::OpenMcpOAuthSync(
        loop, "remote", "https://mcp.example.test/mcp", ConfigFor(token_server),
        dir.Path() + "/creds.json", [&](std::string_view url) {
          browser.Visit(UrlQueryParam(url, "redirect_uri") +
                        "?error=access_denied&error_description="
                        "user+denied%20the%20request&state=" +
                        UrlQueryParam(url, "state"));
        });
    REQUIRE(session.has_value());
    const auto res = pike::test::RecoverUnauthorizedSync(loop, **session);
    REQUIRE(!res.has_value());
    CHECK(res.error().kind == McpErrorKind::kAuthRequired);
    CHECK(res.error().message.find("access_denied") != std::string::npos);
    CHECK(res.error().message.find("user denied the request") !=
          std::string::npos);
    CHECK(browser.WaitAll(5000ms));
  }

  SUBCASE("malformed percent escape in redirect query fails cleanly") {
    EventLoop loop;
    FakeOAuthTokenServer token_server(loop);
    LoopbackBrowser browser(loop);
    TempDir dir;

    auto session = pike::test::OpenMcpOAuthSync(
        loop, "remote", "https://mcp.example.test/mcp", ConfigFor(token_server),
        dir.Path() + "/creds.json", [&](std::string_view url) {
          browser.Visit(UrlQueryParam(url, "redirect_uri") +
                        "?code=%zz&state=" + UrlQueryParam(url, "state"));
        });
    REQUIRE(session.has_value());
    const auto res = pike::test::RecoverUnauthorizedSync(loop, **session);
    REQUIRE(!res.has_value());
    CHECK(res.error().kind == McpErrorKind::kAuthRequired);
    CHECK(browser.WaitAll(5000ms));
  }

  SUBCASE("authorization timeout closes the loopback listener") {
    EventLoop loop;
    FakeOAuthTokenServer token_server(loop);
    McpOAuthConfig config = ConfigFor(token_server);
    config.authorize_timeout = 20ms;
    TempDir dir;

    std::string redirect_uri;
    auto session = pike::test::OpenMcpOAuthSync(
        loop, "remote", "https://mcp.example.test/mcp", config,
        dir.Path() + "/creds.json", [&](std::string_view url) {
          redirect_uri = UrlQueryParam(url, "redirect_uri");
        });
    REQUIRE(session.has_value());
    const auto res = pike::test::RecoverUnauthorizedSync(loop, **session);
    REQUIRE(!res.has_value());
    CHECK(res.error().kind == McpErrorKind::kTimeout);
    REQUIRE(!redirect_uri.empty());

    LoopbackBrowser browser(loop);
    browser.Visit(redirect_uri + "?code=x&state=y");
    CHECK(browser.WaitAll(3000ms));
    REQUIRE(browser.responses().size() == 1);
    CHECK(browser.responses()[0].error.code != pike::ErrorCode::kUnknown);
  }
}

TEST_CASE(
    "McpOAuthSession: rejected refresh, malformed store, missing config, and "
    "environment path resolution") {
  SUBCASE("rejected refresh carries kAuthRequired, http_status, and guidance") {
    EventLoop loop;
    FakeOAuthTokenServer token_server(loop);
    token_server.FailWith(400, "invalid_grant", "refresh token expired");
    TempDir dir;
    const std::string store_path = dir.Path() + "/creds.json";
    REQUIRE(WriteSeededCredentialStore(
        store_path, "https://mcp.example.test/mcp", "stale", "stale-refresh",
        NowUnixMillis() - 60'000));

    const auto opened = pike::test::OpenMcpOAuthSync(
        loop, "remote", "https://mcp.example.test/mcp", ConfigFor(token_server),
        store_path);
    REQUIRE(!opened.has_value());
    CHECK(opened.error().kind == McpErrorKind::kAuthRequired);
    CHECK(opened.error().http_status == 400);
    CHECK(opened.error().authorization_url ==
          token_server.AuthorizationEndpoint());
    CHECK(opened.error().message.find("invalid_grant") != std::string::npos);
    CHECK(opened.error().message.find("refresh token expired") !=
          std::string::npos);
  }

  SUBCASE("malformed credential file fails Open rather than overwriting") {
    EventLoop loop;
    FakeOAuthTokenServer token_server(loop);
    TempDir dir;
    const std::string store_path = dir.Path() + "/bad.json";
    REQUIRE(
        WriteFixtureFile(store_path, R"({"credentials":[{"server_url":42}]})"));

    const auto opened = pike::test::OpenMcpOAuthSync(
        loop, "remote", "https://mcp.example.test/mcp", ConfigFor(token_server),
        store_path);
    REQUIRE(!opened.has_value());
    CHECK(opened.error().kind == McpErrorKind::kProtocolError);
  }

  SUBCASE("missing OAuth config fields fail cleanly") {
    EventLoop loop;
    FakeOAuthTokenServer token_server(loop);
    TempDir dir;

    McpOAuthConfig missing_client = ConfigFor(token_server);
    missing_client.client_id.clear();
    auto s1 = pike::test::OpenMcpOAuthSync(
        loop, "remote", "https://mcp.example.test/mcp", missing_client,
        dir.Path() + "/c1.json");
    REQUIRE(s1.has_value());
    const auto r1 = pike::test::RecoverUnauthorizedSync(loop, **s1);
    REQUIRE(!r1.has_value());
    CHECK(r1.error().kind == McpErrorKind::kProtocolError);

    McpOAuthConfig missing_token = ConfigFor(token_server);
    missing_token.token_endpoint.clear();
    REQUIRE(WriteSeededCredentialStore(dir.Path() + "/c2.json",
                                       "https://mcp.example.test/mcp", "old",
                                       "refresh", NowUnixMillis() - 60'000));
    const auto s2 = pike::test::OpenMcpOAuthSync(
        loop, "remote", "https://mcp.example.test/mcp", missing_token,
        dir.Path() + "/c2.json");
    REQUIRE(!s2.has_value());
    CHECK(s2.error().kind == McpErrorKind::kProtocolError);
  }

  SUBCASE("default credential store path honours environment variables") {
    EventLoop loop;
    FakeOAuthTokenServer token_server(loop);
    TempDir dir;
    ScopedEnv explicit_path{"PIKE_MCP_CREDENTIALS"};
    ScopedEnv data_dir{"PIKE_DATA_DIR"};
    ScopedEnv xdg_data{"XDG_DATA_HOME"};
    ScopedEnv home{"HOME"};

    // No env vars set -> fails Open cleanly.
    const auto missing = pike::test::OpenMcpOAuthSync(
        loop, "remote", "https://mcp.example.test/mcp",
        ConfigFor(token_server));
    REQUIRE(!missing.has_value());
    CHECK(missing.error().kind == McpErrorKind::kProtocolError);

    // PIKE_MCP_CREDENTIALS wins over PIKE_DATA_DIR and HOME.
    const std::string explicit_file = dir.Path() + "/explicit.json";
    REQUIRE(WriteSeededCredentialStore(
        explicit_file, "https://mcp.example.test/mcp", "from-explicit", "",
        NowUnixMillis() + 3'600'000));
    explicit_path.Set(explicit_file);
    data_dir.Set(dir.Path() + "/data");
    home.Set(dir.Path() + "/home");
    auto s_explicit = pike::test::OpenMcpOAuthSync(
        loop, "remote", "https://mcp.example.test/mcp",
        ConfigFor(token_server));
    REQUIRE(s_explicit.has_value());
    CHECK((*s_explicit)->CurrentBearerHeader() == "Bearer from-explicit");

    // PIKE_DATA_DIR wins when PIKE_MCP_CREDENTIALS is unset.
    ::unsetenv("PIKE_MCP_CREDENTIALS");
    const std::string custom_data = dir.Path() + "/data";
    REQUIRE(::mkdir(custom_data.c_str(), 0700) == 0);
    REQUIRE(WriteSeededCredentialStore(
        custom_data + "/mcp-credentials.json", "https://mcp.example.test/mcp",
        "from-data-dir", "", NowUnixMillis() + 3'600'000));
    auto s_data = pike::test::OpenMcpOAuthSync(loop, "remote",
                                               "https://mcp.example.test/mcp",
                                               ConfigFor(token_server));
    REQUIRE(s_data.has_value());
    CHECK((*s_data)->CurrentBearerHeader() == "Bearer from-data-dir");

    // HOME/.local/share/pike fallback when PIKE_MCP_CREDENTIALS,
    // PIKE_DATA_DIR, and XDG_DATA_HOME are unset.
    ::unsetenv("PIKE_DATA_DIR");
    REQUIRE(::mkdir((dir.Path() + "/home").c_str(), 0700) == 0);
    REQUIRE(::mkdir((dir.Path() + "/home/.local").c_str(), 0700) == 0);
    REQUIRE(::mkdir((dir.Path() + "/home/.local/share").c_str(), 0700) == 0);
    REQUIRE(::mkdir((dir.Path() + "/home/.local/share/pike").c_str(), 0700) ==
            0);
    REQUIRE(WriteSeededCredentialStore(
        dir.Path() + "/home/.local/share/pike/mcp-credentials.json",
        "https://mcp.example.test/mcp", "from-home", "",
        NowUnixMillis() + 3'600'000));
    auto s_home = pike::test::OpenMcpOAuthSync(loop, "remote",
                                               "https://mcp.example.test/mcp",
                                               ConfigFor(token_server));
    REQUIRE(s_home.has_value());
    CHECK((*s_home)->CurrentBearerHeader() == "Bearer from-home");
  }

  SUBCASE(
      "destroying session during refresh reports explicit kCancelled error") {
    EventLoop loop;
    FakeOAuthTokenServer token_server(loop);
    TempDir dir;
    const std::string store_path = dir.Path() + "/mcp-credentials.json";
    // Seed just outside the 30s skew window so Open() does not refresh yet,
    // then advance past the boundary so StartPrepareBearerHeader triggers an
    // async refresh.
    REQUIRE(WriteSeededCredentialStore(
        store_path, "https://mcp.example.test/mcp", "almost-expired-access",
        "refresh-tok-1", NowUnixMillis() + 30'040));

    auto session = pike::test::OpenMcpOAuthSync(
        loop, "remote", "https://mcp.example.test/mcp", ConfigFor(token_server),
        store_path);
    REQUIRE(session.has_value());
    REQUIRE(token_server.requests().empty());

    const pike::OpId wait_op = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(
        80ms, [&loop, wait_op]() { loop.Complete(wait_op); });
    REQUIRE(loop.RunUntil(wait_op, EventLoop::Now() + 2000ms).has_value());

    std::optional<pike::tools::McpResult<std::string>> observed;
    const pike::OpId done_op = loop.CreateOp();
    auto op = (*session)->StartPrepareBearerHeader(
        [&loop, done_op, &observed](pike::tools::McpResult<std::string> res) {
          observed = std::move(res);
          loop.Complete(done_op);
        });
    REQUIRE(op.op != 0);
    REQUIRE(!observed.has_value());

    // Destroy owner while the HTTP token refresh is still in flight.
    session->reset();
    REQUIRE(loop.RunUntil(done_op, EventLoop::Now() + 2000ms).has_value());

    REQUIRE(observed.has_value());
    REQUIRE(!observed->has_value());
    CHECK(observed->error().kind == McpErrorKind::kCancelled);
  }
}
