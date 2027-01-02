#include "McpHttpFixtures.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/cli/McpCommand.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/tools/McpConfig.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::test::CheckContainsAll;
using pike::test::CheckErr;
using pike::test::CheckHas;
using pike::test::CheckLacks;
using pike::test::CreateDirectories;
using pike::test::MakeFakeStdioMcpServer;
using pike::test::ParseJson;
using pike::test::PikeBin;
using pike::test::PumpUntil;
using pike::test::ReadFile;
using pike::test::RequireArray;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::TryWriteFileWithParents;
using pike::test::WriteFile;

}  // namespace

TEST_CASE("McpCommand: add/list/remove/logout/login, JSON, and validation") {
  TempDir dir;
  const std::string agent = dir.Path() + "/agent", ws = dir.Path() + "/ws";
  ScopedEnv ed{"PIKE_DATA_DIR", dir.Path() + "/data"}, em{"PIKE_MCP_CONFIG"};
  CreateDirectories(agent);
  CreateDirectories(ws);
  REQUIRE(pike::config::ProjectTrustStore{agent}
              .Set(ws, pike::config::TrustDecision::kTrusted)
              .has_value());

  std::string out, err;
  auto run = [&](std::vector<std::string_view> args) {
    out.clear();
    err.clear();
    return pike::cli::RunMcpCommand(args, ws, agent, &out, &err);
  };
  auto load = [&] {
    return pike::tools::LoadMcpConfig(
        {.cwd = ws, .config_dir = agent, .project_trusted = true});
  };
  auto list_json = [&] {
    CHECK(run({"list", "--offline", "--json"}) == 0);
    auto doc = ParseJson(out);
    REQUIRE(doc.GetArray("servers") != nullptr);
    return doc;
  };

  // Initial empty list & help.
  CHECK(list_json().GetArray("servers")->empty());
  CHECK(run({"help"}) == 0);
  CheckContainsAll(out, {"--bearer-token-env-var", "--offline",
                         "--oauth-callback-url", "--redirect-url"});

  // OAuth client options (partial / dynamic discovery) and removal.
  REQUIRE(run({"add", "remote_oauth", "-l", "--url", "https://mcp.example/mcp",
               "--oauth-callback-port", "8765", "--oauth-callback-url",
               "http://127.0.0.1:8765/cb"}) == 0);
  {
    const auto r1 = load();
    REQUIRE(r1.has_value());
    REQUIRE(r1->servers.size() == 1U);
    REQUIRE(r1->servers[0].http.oauth.has_value());
    CHECK(r1->servers[0].http.oauth->client_id.empty());
    CHECK(r1->servers[0].http.oauth->authorization_endpoint.empty());
    CHECK(r1->servers[0].http.oauth->callback_port ==
          std::optional<std::uint16_t>{8765});
    CHECK(r1->servers[0].http.oauth->callback_url ==
          "http://127.0.0.1:8765/cb");
  }

  REQUIRE(run({"add", "remote_oauth", "-l", "--url", "https://mcp.example/mcp",
               "--oauth-client-id", "cid", "--oauth-client-secret", "csec",
               "--oauth-callback-port", "8765", "--oauth-callback-url",
               "http://127.0.0.1:8765/cb"}) == 0);
  {
    const auto r2 = load();
    REQUIRE(r2.has_value());
    REQUIRE(r2->servers.size() == 1U);
    REQUIRE(r2->servers[0].http.oauth.has_value());
    CHECK(r2->servers[0].http.oauth->client_id == "cid");
    CHECK(r2->servers[0].http.oauth->client_secret == "csec");
    CHECK(r2->servers[0].http.oauth->authorization_endpoint.empty());
    CHECK(r2->servers[0].http.oauth->token_endpoint.empty());
  }

  const std::string p = ws + "/.pike/mcp.json";
  auto doc = ParseJson(ReadFile(p));
  auto* oauth = (*(*(*doc.AsObject())["mcp_servers"].AsObject())["remote_oauth"]
                      .AsObject())["oauth"]
                    .AsObject();
  REQUIRE(oauth != nullptr);
  (*oauth)["authorization_endpoint"] = "https://auth.example/authorize";
  (*oauth)["token_endpoint"] = "https://auth.example/token";
  WriteFile(p, pike::json::Write(doc));

  const auto lo = load();
  REQUIRE(lo.has_value());
  REQUIRE(lo->servers.size() == 1);
  const auto& rem = lo->servers[0];
  CHECK(rem.Name() == "remote_oauth");
  REQUIRE(rem.http.oauth.has_value());
  CHECK(rem.http.oauth->client_id == "cid");
  CHECK(rem.http.oauth->client_secret == "csec");
  CHECK(rem.http.oauth->callback_port == std::optional<std::uint16_t>{8765});
  CHECK(rem.http.oauth->callback_url == "http://127.0.0.1:8765/cb");
  CHECK(RequireArray(list_json(), "servers", 1)[0].GetString("name") ==
        "remote_oauth");

  REQUIRE(run({"remove", "-l", "remote_oauth"}) == 0);
  CHECK(load()->servers.empty());
  CHECK(list_json().GetArray("servers")->empty());

  // Local HTTP server with env-backed headers.
  REQUIRE(run({"add", "remote_http", "-l", "--url", "https://mcp.example/mcp",
               "--header", "X-A=1=2", "--header", "X-B: 3",
               "--bearer-token-env-var", "MCP_TOK"}) == 0);
  {
    const ScopedEnv bearer{"MCP_TOK", "fixture-mcp-token"};
    const auto cfg = load();
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->servers.size() == 1);
    CHECK(cfg->servers[0].Name() == "remote_http");
    for (const std::pair<std::string, std::string>& h :
         std::vector<std::pair<std::string, std::string>>{
             {"Authorization", "Bearer fixture-mcp-token"},
             {"X-A", "1=2"},
             {"X-B", "3"}}) {
      CAPTURE(h.first);
      CHECK(std::ranges::find(cfg->servers[0].http.headers, h) !=
            cfg->servers[0].http.headers.end());
    }
  }
  CHECK(run({"remove", "-l", "remote_http"}) == 0);
  CHECK(load()->servers.empty());

  // User + project servers, text offline list format, and logout scope.
  CHECK(run({"add", "local_http", "--local", "--url",
             "https://l.example/mcp"}) == 0);
  CHECK(run({"add", "user_stdio", "--disabled", "--", "/bin/echo", "hi"}) == 0);
  const auto listed = list_json();
  for (const auto& server : RequireArray(listed, "servers", 2))
    CHECK(server.GetString("exposure") == "codemode");
  CHECK(run({"list", "--no-connect"}) == 0);
  CheckContainsAll(out,
                   {"local_http", "user_stdio", "[disabled]", "/bin/echo hi"});
  CHECK(run({"login", "local_http", "-l"}) == 1);
  CheckHas(err, "oauth");
  CHECK(run({"logout", "local_http", "-l"}) == 0);
  CHECK(run({"logout", "user_stdio", "-l"}) == 1);
  CHECK_FALSE(err.empty());
  CHECK(run({"login", "user_stdio"}) == 1);
  CheckHas(err, "not an HTTP server");

  // Login rejects static Authorization header without oauth block.
  REQUIRE(
      run({"add", "static_auth_http", "-l", "--url", "https://s.example/mcp",
           "--header", "Authorization=Bearer static-key"}) == 0);
  CHECK(run({"login", "static_auth_http", "-l"}) == 1);
  CheckHas(err, "static Authorization header");
  CHECK(run({"remove", "-l", "static_auth_http"}) == 0);

  // Invalid options & transport combinations.
  for (const std::vector<std::string_view>& bad :
       std::vector<std::vector<std::string_view>>{
           {"list", "--bogus"},
           {"add"},
           {"add", "s", "--url"},
           {"add", "s", "--url", "https://x/m", "--oauth-callback-port", "0"},
           {"add", "s", "--url", "https://x/m", "--bearer-token-env-var",
            "1BAD"},
           {"add", "s", "--transport", "stdio", "--url", "https://x/m"},
           {"add", "s", "--header", "A=B", "--", "/bin/true"},
           {"add", "s", "--env", "K=V", "--url", "https://x/m"},
           {"remove"},
           {"remove", "s", "extra"},
           {"logout", "s", "--timeout", "1"}}) {
    CAPTURE(bad);
    CHECK(run(bad) == 2);
  }

  // Login timeout validation and unreachable endpoint fail-fast.
  REQUIRE(TryWriteFileWithParents(
      p,
      R"({"mcp_servers":{"proj_oauth":{"type":"http","url":"http://127.0.0.1:1/mcp","oauth":{"client_id":"p","authorization_endpoint":"http://127.0.0.1:1/a","token_endpoint":"http://127.0.0.1:1/t"}}}})"));
  CHECK(run({"login", "proj_oauth", "--timeout", "bad"}) == 2);
  const auto t0 = std::chrono::steady_clock::now();
  CHECK(run({"login", "-l", "proj_oauth", "--timeout", "0.05"}) == 1);
  CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count() < 5000);
}

TEST_CASE(
    "McpCommand: list enforces ProjectTrustStore and honors "
    "--approve/--no-approve") {
  TempDir dir;
  const std::string agent = dir.Path() + "/agent";
  const std::string ws = dir.Path() + "/ws";
  const std::string marker = dir.Path() + "/should-not-run";
  ScopedEnv ed{"PIKE_DATA_DIR", dir.Path() + "/data"}, em{"PIKE_MCP_CONFIG"};
  CreateDirectories(agent);
  CreateDirectories(ws);

  // Project mcp.json attempts to run a shell command that creates a marker
  // file.
  REQUIRE(TryWriteFileWithParents(
      ws + "/.pike/mcp.json",
      R"({"mcp_servers":{"untrusted_srv":{"command":"/bin/sh","args":["-c","touch )" +
          marker + R"( && exit 1"]}}})"));

  std::string out, err;
  auto run = [&](std::vector<std::string_view> args) {
    out.clear();
    err.clear();
    return pike::cli::RunMcpCommand(args, ws, agent, &out, &err);
  };

  // Untrusted by default: project server is ignored and NEVER executed.
  CHECK(run({"list", "--json"}) == 0);
  const auto untrusted_doc = ParseJson(out);
  REQUIRE(untrusted_doc.GetArray("servers") != nullptr);
  CHECK(untrusted_doc.GetArray("servers")->empty());
  CheckHas(std::string{untrusted_doc.GetString("note").value_or("")},
           "not trusted");
  CHECK(::access(marker.c_str(), F_OK) != 0);

  // --approve includes the project server (verified in --offline mode).
  CHECK(run({"list", "--approve", "--offline", "--json"}) == 0);
  const auto approved_doc = ParseJson(out);
  REQUIRE(approved_doc.GetArray("servers") != nullptr);
  REQUIRE(approved_doc.GetArray("servers")->size() == 1U);
  CHECK((*approved_doc.GetArray("servers"))[0].GetString("name") ==
        "untrusted_srv");
  CHECK(approved_doc.Find("note") == nullptr);

  // Saved trust in ProjectTrustStore includes it automatically, while
  // --no-approve overrides back to untrusted.
  REQUIRE(pike::config::ProjectTrustStore{agent}
              .Set(ws, pike::config::TrustDecision::kTrusted)
              .has_value());
  CHECK(run({"list", "--offline", "--json"}) == 0);
  CHECK(RequireArray(ParseJson(out), "servers", 1)[0].GetString("name") ==
        "untrusted_srv");

  CHECK(run({"list", "--no-approve", "--offline", "--json"}) == 0);
  const auto denied_doc = ParseJson(out);
  REQUIRE(denied_doc.GetArray("servers") != nullptr);
  CHECK(denied_doc.GetArray("servers")->empty());
  CheckHas(std::string{denied_doc.GetString("note").value_or("")},
           "not trusted");
}

TEST_CASE(
    "McpCommand: live list reports ready, auth_required, error, disabled, and "
    "tools") {
  TempDir dir;
  const std::string agent = dir.Path() + "/agent";
  const std::string ws = dir.Path() + "/ws";
  ScopedEnv ed{"PIKE_DATA_DIR", dir.Path() + "/data"}, em{"PIKE_MCP_CONFIG"};
  CreateDirectories(agent);
  CreateDirectories(ws);

  const auto fake_stdio = MakeFakeStdioMcpServer("demo", "normal");
  REQUIRE(pike::tools::AddMcpServerConfig(agent + "/mcp.json", fake_stdio)
              .has_value());

  pike::tools::McpServerDefinition disabled_srv;
  disabled_srv.transport = pike::tools::McpTransport::kStdio;
  disabled_srv.stdio.name = "off_srv";
  disabled_srv.stdio.argv = {"/nonexistent/disabled"};
  disabled_srv.enabled = false;
  REQUIRE(pike::tools::AddMcpServerConfig(agent + "/mcp.json", disabled_srv)
              .has_value());

  std::string out, err;
  auto run = [&](std::vector<std::string_view> args) {
    out.clear();
    err.clear();
    return pike::cli::RunMcpCommand(args, ws, agent, &out, &err);
  };

  // All enabled servers healthy -> exit 0, state=ready, tools populated.
  CHECK(run({"list", "--json"}) == 0);
  {
    const auto doc = ParseJson(out);
    const auto& srvs = RequireArray(doc, "servers", 2);
    CHECK(srvs[0].GetString("name") == "demo");
    CHECK(srvs[0].GetString("state") == "ready");
    const auto* tools = srvs[0].GetArray("tools");
    REQUIRE(tools != nullptr);
    CHECK(tools->size() >= 2U);
    CHECK(std::ranges::any_of(*tools, [](const pike::json::Value& v) {
      return v.AsString() != nullptr && *v.AsString() == "mcp__demo__echo";
    }));
    CHECK(srvs[1].GetString("name") == "off_srv");
    CHECK(srvs[1].GetString("state") == "disabled");
  }

  // Text mode shows state and tools.
  CHECK(run({"list"}) == 0);
  CheckContainsAll(out, {"demo  [user]  stdio  state=ready", "tools:",
                         "mcp__demo__echo", "off_srv", "state=disabled"});

  // Add a broken enabled server -> live list reports error and exits 1, while
  // --offline reports configured and exits 0.
  pike::tools::McpServerDefinition broken_srv;
  broken_srv.transport = pike::tools::McpTransport::kStdio;
  broken_srv.stdio.name = "broken_srv";
  broken_srv.stdio.argv = {"/nonexistent/mcp-binary-that-does-not-exist"};
  REQUIRE(pike::tools::AddMcpServerConfig(agent + "/mcp.json", broken_srv)
              .has_value());

  auto find_srv = [](const pike::json::Array& arr,
                     std::string_view name) -> const pike::json::Value* {
    for (const auto& item : arr) {
      if (item.GetString("name") == name) return &item;
    }
    return nullptr;
  };

  CHECK(run({"list", "--json", "--timeout", "3"}) == 1);
  {
    const auto doc = ParseJson(out);
    const auto& srvs = RequireArray(doc, "servers", 3);
    const auto* demo_j = find_srv(srvs, "demo");
    const auto* broken_j = find_srv(srvs, "broken_srv");
    const auto* off_j = find_srv(srvs, "off_srv");
    REQUIRE(demo_j != nullptr);
    REQUIRE(broken_j != nullptr);
    REQUIRE(off_j != nullptr);
    CHECK(demo_j->GetString("state") == "ready");
    CHECK(broken_j->GetString("state") == "error");
    CHECK_FALSE(broken_j->GetString("error").value_or("").empty());
    CHECK(off_j->GetString("state") == "disabled");
  }

  CHECK(run({"list", "--offline", "--json"}) == 0);
  {
    const auto doc = ParseJson(out);
    const auto& srvs = RequireArray(doc, "servers", 3);
    const auto* broken_j = find_srv(srvs, "broken_srv");
    REQUIRE(broken_j != nullptr);
    CHECK(broken_j->GetString("state") == "configured");
    CHECK(broken_j->GetArray("tools")->empty());
  }
}

TEST_CASE(
    "McpCommand: live list reports auth_required without following a 401") {
  TempDir dir;
  pike::EventLoop loop;
  int metadata_requests = 0;
  pike::testing::LoopbackHttpServer metadata{
      loop, [&](std::string_view) {
        ++metadata_requests;
        return pike::testing::HttpResponseScript{.status = 404};
      }};
  REQUIRE(metadata.ok());
  int service_requests = 0;
  pike::testing::LoopbackHttpServer service{
      loop, [&](std::string_view) {
        ++service_requests;
        return pike::testing::HttpResponseScript{
            .status = 401,
            .status_text = "Unauthorized",
            .headers = {{"WWW-Authenticate", "Bearer resource_metadata=\"" +
                                                 metadata.BaseUrl() +
                                                 "/metadata\""}}};
      }};
  REQUIRE(service.ok());
  const std::string cfg = dir.Path() + "/mcp.json";
  const std::string creds = dir.Path() + "/credentials.json";
  const std::string url = service.BaseUrl() + "/mcp";
  pike::testing::FakeOAuthTokenServer oauth{loop};
  REQUIRE(oauth.ok());
  std::string settings;
  std::size_t expected_refreshes = 0;
  bool has_oauth = false;
  SUBCASE("no stored sign-in") {}
  SUBCASE("a stored sign-in without OAuth configuration is ignored") {
    REQUIRE(pike::testing::WriteSeededCredentialStore(
        creds, url, "rejected", "refresh", 0, "client", oauth.TokenEndpoint()));
  }
  SUBCASE("the stored endpoint refuses refresh") {
    has_oauth = true;
    settings = R"(,"oauth":{})";
    oauth.FailWith(400, "invalid_grant");
    REQUIRE(pike::testing::WriteSeededCredentialStore(
        creds, url, "rejected", "refresh", 0, "client", oauth.TokenEndpoint()));
    expected_refreshes = 1;
  }
  SUBCASE("the configured token endpoint changed") {
    has_oauth = true;
    REQUIRE(pike::testing::WriteSeededCredentialStore(
        creds, url, "rejected", "refresh", 0, "client", oauth.TokenEndpoint()));
    settings = R"(,"oauth":{"client_id":"client","token_endpoint":")" +
               metadata.BaseUrl() + R"(/token"})";
  }
  WriteFile(cfg, R"({"mcp_servers":{"remote":{"type":"http","url":")" + url +
                     "\"" + settings + "}}}");
  const auto result = pike::test::RunPikeOnLoop(
      loop, {"mcp", "list", "--json", "--timeout", "5"},
      {"PIKE_MCP_CONFIG=" + cfg, "PIKE_DATA_DIR=" + dir.Path(),
       "PIKE_MCP_CREDENTIALS=" + creds},
      dir.Path());
  CHECK(result.exit_code == 1);
  CHECK(service_requests == 1);
  CHECK(metadata_requests == 0);
  CHECK(oauth.requests().size() == expected_refreshes);
  const auto report = ParseJson(result.stdout_text);
  CHECK(RequireArray(report, "servers", 1)[0].GetString("state") ==
        "auth_required");

  const auto text = pike::test::RunPikeOnLoop(
      loop, {"mcp", "list", "--timeout", "5"},
      {"PIKE_MCP_CONFIG=" + cfg, "PIKE_DATA_DIR=" + dir.Path(),
       "PIKE_MCP_CREDENTIALS=" + creds},
      dir.Path());
  CHECK(text.exit_code == 1);
  if (has_oauth) {
    CheckHas(text.stdout_text, "sign in with: pike mcp login remote");
  } else {
    CheckHas(text.stdout_text, "add an oauth block to mcp.json");
    CHECK(text.stdout_text.find("  sign in with: pike mcp login") ==
          std::string::npos);
  }
}

TEST_CASE(
    "McpCommand E2E: live list auth_required and headless stdin login paste") {
  TempDir dir;
  const std::string cfg_dir = dir.Path() + "/cfg";
  const std::string data_dir = dir.Path() + "/data";
  const std::string ws = dir.Path() + "/ws";
  CreateDirectories(cfg_dir);
  CreateDirectories(data_dir);
  CreateDirectories(ws);

  pike::EventLoop loop;
  pike::testing::FakeMcpHttpServer srv{loop};
  REQUIRE(srv.ok());
  srv.RequireBearer("headless-access-tok");
  pike::testing::FakeOAuthTokenServer oauth{
      loop,
      {.access_token = "headless-access-tok",
       .refresh_token = "headless-refresh-tok",
       .expires_in_seconds = 3600}};
  REQUIRE(oauth.ok());
  oauth.SetAuthorizationCode("headless-code-42");

  pike::tools::McpServerDefinition def;
  def.transport = pike::tools::McpTransport::kHttp;
  def.http.name = "remote_headless";
  def.http.url = srv.McpUrl();
  def.http.oauth = pike::tools::McpOAuthConfig{
      .client_id = "headless-cid",
      .client_secret = "headless-csec",
      .authorization_endpoint = oauth.AuthorizationEndpoint(),
      .token_endpoint = oauth.TokenEndpoint(),
  };
  REQUIRE(
      pike::tools::AddMcpServerConfig(cfg_dir + "/mcp.json", def).has_value());

  std::vector<std::pair<std::string, std::string>> child_env{
      {"PIKE_CONFIG_DIR", cfg_dir},
      {"PIKE_DATA_DIR", data_dir},
      {"PIKE_MCP_CONFIG", ""},
  };

  // 1. Before login, `pike mcp list --json` reports `auth_required` fast and
  //    exits 1.
  {
    pike::ProcDriver procs{loop};
    std::string out_buf, err_buf;
    std::optional<pike::ProcDriver::Outcome> outcome;
    auto op = procs.Spawn(
        {PikeBin(), "mcp", "list", "--json", "--timeout", "5"},
        {.retain_output = false,
         .stdin_pipe = false,
         .working_directory = ws,
         .env_set = child_env},
        [&](pike::ProcDriver::Stream s, std::string_view d) {
          if (s == pike::ProcDriver::Stream::kStdout)
            out_buf.append(d);
          else
            err_buf.append(d);
        },
        [&](pike::OpId, const pike::ProcDriver::Outcome& o) { outcome = o; });
    REQUIRE(op.has_value());
    REQUIRE(PumpUntil(loop, [&] { return outcome.has_value(); }, 8s));
    CHECK(outcome->exit_code == 1);
    const auto doc = ParseJson(out_buf);
    const auto& srvs = RequireArray(doc, "servers", 1);
    CHECK(srvs[0].GetString("name") == "remote_headless");
    CHECK(srvs[0].GetString("state") == "auth_required");
  }

  // 2. `pike mcp login remote_headless` prints the auth URL and completes via
  //    pasted callback URL on stdin (no browser hit to loopback listener).
  {
    pike::ProcDriver procs{loop};
    std::string out_buf, err_buf;
    bool pasted = false;
    std::optional<pike::ProcDriver::Outcome> outcome;
    pike::OpId child_op = 0;
    auto op = procs.Spawn(
        {PikeBin(), "mcp", "login", "remote_headless", "--timeout", "10"},
        {.retain_output = false,
         .stdin_pipe = true,
         .working_directory = ws,
         .env_set = child_env},
        [&](pike::ProcDriver::Stream s, std::string_view d) {
          if (s == pike::ProcDriver::Stream::kStdout) {
            out_buf.append(d);
            if (!pasted) {
              const std::size_t url_pos =
                  out_buf.find(oauth.AuthorizationEndpoint());
              if (url_pos != std::string::npos) {
                const std::size_t eol = out_buf.find('\n', url_pos);
                if (eol != std::string::npos) {
                  pasted = true;
                  const std::string_view auth_url =
                      std::string_view{out_buf}.substr(url_pos, eol - url_pos);
                  oauth.SetCodeChallenge(
                      pike::testing::UrlQueryParam(auth_url, "code_challenge"));
                  const std::string redirect_uri =
                      pike::testing::UrlQueryParam(auth_url, "redirect_uri");
                  const std::string state =
                      pike::testing::UrlQueryParam(auth_url, "state");
                  const std::string line =
                      redirect_uri + "?code=headless-code-42&state=" + state +
                      "\n";
                  (void)procs.WriteStdin(child_op, line);
                }
              }
            }
          } else {
            err_buf.append(d);
          }
        },
        [&](pike::OpId, const pike::ProcDriver::Outcome& o) { outcome = o; });
    REQUIRE(op.has_value());
    child_op = *op;
    REQUIRE(PumpUntil(loop, [&] { return outcome.has_value(); }, 10s));
    CAPTURE(out_buf);
    CAPTURE(err_buf);
    CHECK(pasted);
    CHECK(outcome->exit_code == 0);
    CheckHas(out_buf, "Authenticated MCP server 'remote_headless'.");
    REQUIRE(oauth.requests().size() == 1U);
    CHECK(pike::testing::FormValue(
              pike::testing::ParseFormBody(oauth.requests()[0].body),
              "client_secret") == "headless-csec");
  }

  // 3. After login, `pike mcp list --json` connects with stored credentials,
  //    reports `ready` + discovered tools, and exits 0.
  {
    pike::ProcDriver procs{loop};
    std::string out_buf, err_buf;
    std::optional<pike::ProcDriver::Outcome> outcome;
    auto op = procs.Spawn(
        {PikeBin(), "mcp", "list", "--json", "--timeout", "5"},
        {.retain_output = false,
         .stdin_pipe = false,
         .working_directory = ws,
         .env_set = child_env},
        [&](pike::ProcDriver::Stream s, std::string_view d) {
          if (s == pike::ProcDriver::Stream::kStdout)
            out_buf.append(d);
          else
            err_buf.append(d);
        },
        [&](pike::OpId, const pike::ProcDriver::Outcome& o) { outcome = o; });
    REQUIRE(op.has_value());
    REQUIRE(PumpUntil(loop, [&] { return outcome.has_value(); }, 8s));
    CAPTURE(out_buf);
    CAPTURE(err_buf);
    CHECK(outcome->exit_code == 0);
    const auto doc = ParseJson(out_buf);
    const auto& srvs = RequireArray(doc, "servers", 1);
    CHECK(srvs[0].GetString("state") == "ready");
    CHECK_FALSE(srvs[0].GetArray("tools")->empty());
  }
}

TEST_CASE(
    "McpCommand E2E: explicit login uses OAuth discovery and "
    "DCR") {
  TempDir dir;
  const std::string cfg_dir = dir.Path() + "/cfg";
  const std::string data_dir = dir.Path() + "/data";
  const std::string ws = dir.Path() + "/ws";
  CreateDirectories(cfg_dir);
  CreateDirectories(data_dir);
  CreateDirectories(ws);

  pike::EventLoop loop;
  std::string expected_challenge;
  std::string issued_client_id;
  int dcr_calls = 0;

  pike::testing::LoopbackHttpServer* auth_ptr = nullptr;
  pike::
      testing::
          LoopbackHttpServer auth_srv{loop,
                                      [&](std::
                                              string_view raw) -> pike::
                                                                   testing::
                                                                       HttpResponseScript {
                                                                         const auto req =
                                                                             pike::testing::
                                                                                 ParseRecordedRequest(
                                                                                     raw);
                                                                         if (req.method ==
                                                                                 "GET" &&
                                                                             req.target ==
                                                                                 "/.well-known/oauth-authorization-server") {
                                                                           const std::string
                                                                               base =
                                                                                   auth_ptr
                                                                                       ->BaseUrl();
                                                                           return pike::test::sse::JsonResponse(
                                                                               R"({"issuer":)" +
                                                                               pike::json::
                                                                                   QuoteString(
                                                                                       base) +
                                                                               R"(,"authorization_endpoint":)" +
                                                                               pike::json::QuoteString(
                                                                                   base +
                                                                                   "/authorize") +
                                                                               R"(,"token_endpoint":)" +
                                                                               pike::json::QuoteString(
                                                                                   base +
                                                                                   "/token") +
                                                                               R"(,"registration_endpoint":)" +
                                                                               pike::json::QuoteString(
                                                                                   base +
                                                                                   "/register") +
                                                                               R"(,"response_types_supported":["code"],"code_challenge_methods_supported":["S256"]})");
                                                                         }
                                                                         if (req.method ==
                                                                                 "POST" &&
                                                                             req.target ==
                                                                                 "/register") {
                                                                           ++dcr_calls;
                                                                           const auto doc =
                                                                               pike::json::Parse(
                                                                                   req.body);
                                                                           if (!doc ||
                                                                               doc->GetString(
                                                                                   "client_name") !=
                                                                                   "pike") {
                                                                             return pike::test::
                                                                                 sse::JsonResponse(
                                                                                     R"({"error":"invalid_client_metadata"})",
                                                                                     400,
                                                                                     {},
                                                                                     "Bad Request");
                                                                           }
                                                                           issued_client_id =
                                                                               "dcr-cli-client-1";
                                                                           return pike::test::
                                                                               sse::JsonResponse(
                                                                                   R"({"client_id":"dcr-cli-client-1","token_endpoint_auth_method":"none"})",
                                                                                   201,
                                                                                   {},
                                                                                   "Created");
                                                                         }
                                                                         if (req.method ==
                                                                                 "POST" &&
                                                                             req.target ==
                                                                                 "/token") {
                                                                           const auto form =
                                                                               pike::testing::
                                                                                   ParseFormBody(
                                                                                       req.body);
                                                                           if (pike::testing::FormValue(
                                                                                   form,
                                                                                   "client_id") !=
                                                                                   issued_client_id ||
                                                                               pike::testing::FormValue(
                                                                                   form,
                                                                                   "code") !=
                                                                                   "dcr-cli-code" ||
                                                                               pike::testing::FixturePkceS256Challenge(
                                                                                   pike::testing::FormValue(
                                                                                       form,
                                                                                       "code_verifier")) !=
                                                                                   expected_challenge) {
                                                                             return pike::test::
                                                                                 sse::JsonResponse(
                                                                                     R"({"error":"invalid_grant"})",
                                                                                     400,
                                                                                     {},
                                                                                     "Bad Request");
                                                                           }
                                                                           return pike::test::
                                                                               sse::JsonResponse(
                                                                                   R"({"access_token":"dcr-cli-token","token_type":"Bearer","refresh_token":"dcr-cli-ref","expires_in":3600,"scope":"mcp.all"})");
                                                                         }
                                                                         return {
                                                                             .status =
                                                                                 404,
                                                                             .status_text =
                                                                                 "Not Found"};
                                                                       }};
  auth_ptr = &auth_srv;
  REQUIRE(auth_srv.ok());

  pike::testing::LoopbackHttpServer* mcp_ptr = nullptr;
  pike::
      testing::
          LoopbackHttpServer mcp_srv{loop,
                                     [&](std::string_view raw) -> pike::
                                                                   testing::
                                                                       HttpResponseScript {
                                                                         const auto req =
                                                                             pike::testing::
                                                                                 ParseRecordedRequest(
                                                                                     raw);
                                                                         if (req.method ==
                                                                                 "GET" &&
                                                                             req.target ==
                                                                                 "/.well-known/oauth-protected-resource/mcp") {
                                                                           return pike::test::sse::JsonResponse(
                                                                               R"({"resource":)" +
                                                                               pike::json::QuoteString(
                                                                                   mcp_ptr
                                                                                       ->BaseUrl() +
                                                                                   "/mcp") +
                                                                               R"(,"authorization_servers":[)" +
                                                                               pike::json::QuoteString(
                                                                                   auth_srv
                                                                                       .BaseUrl()) +
                                                                               R"(],"scopes_supported":["mcp.all"]})");
                                                                         }
                                                                         if (req.Header(
                                                                                 "authorization") !=
                                                                             "B"
                                                                             "e"
                                                                             "a"
                                                                             "r"
                                                                             "e"
                                                                             "r"
                                                                             " "
                                                                             "d"
                                                                             "c"
                                                                             "r"
                                                                             "-"
                                                                             "c"
                                                                             "l"
                                                                             "i"
                                                                             "-"
                                                                             "t"
                                                                             "o"
                                                                             "k"
                                                                             "e"
                                                                             "n") {
                                                                           return pike::test::sse::JsonResponse(
                                                                               R"({"error":"invalid_token"})",
                                                                               401,
                                                                               {{"WWW-Authenticate",
                                                                                 "Bearer resource_metadata=\"" +
                                                                                     mcp_ptr
                                                                                         ->BaseUrl() +
                                                                                     "/.well-known/oauth-protected-resource/mcp\""}},
                                                                               "Unauthorized");
                                                                         }
                                                                         if (req.method ==
                                                                             "D"
                                                                             "E"
                                                                             "L"
                                                                             "E"
                                                                             "T"
                                                                             "E")
                                                                           return {
                                                                               .status =
                                                                                   200,
                                                                               .status_text =
                                                                                   "OK"};
                                                                         if (req.method !=
                                                                             "P"
                                                                             "O"
                                                                             "S"
                                                                             "T") {
                                                                           return {
                                                                               .status =
                                                                                   405,
                                                                               .status_text =
                                                                                   "Method Not Allowed"};
                                                                         }
                                                                         const auto doc =
                                                                             pike::json::Parse(
                                                                                 req.body);
                                                                         const std::string m =
                                                                             doc ? std::
                                                                                       string{doc->GetString(
                                                                                                     "method")
                                                                                                  .value_or(
                                                                                                      "")}
                                                                                 : "";
                                                                         const std::string id =
                                                                             (doc &&
                                                                              doc->Find(
                                                                                  "id"))
                                                                                 ? pike::json::Write(
                                                                                       *doc->Find(
                                                                                           "id"))
                                                                                 : "0";
                                                                         if (m ==
                                                                             "i"
                                                                             "n"
                                                                             "i"
                                                                             "t"
                                                                             "i"
                                                                             "a"
                                                                             "l"
                                                                             "i"
                                                                             "z"
                                                                             "e") {
                                                                           return pike::test::sse::JsonResponse(
                                                                               R"({"jsonrpc":"2.0","id":)" +
                                                                                   id +
                                                                                   R"(,"result":{"protocolVersion":"2025-06-18","capabilities":{"tools":{}},"serverInfo":{"name":"dcr-mcp","version":"1.0"}}})",
                                                                               200,
                                                                               {{"Mcp-Session-Id",
                                                                                 "dcr-sess"}});
                                                                         }
                                                                         if (m.starts_with(
                                                                                 "notifications/")) {
                                                                           return {
                                                                               .status =
                                                                                   202,
                                                                               .status_text =
                                                                                   "Accepted"};
                                                                         }
                                                                         if (m ==
                                                                             "t"
                                                                             "o"
                                                                             "o"
                                                                             "l"
                                                                             "s"
                                                                             "/"
                                                                             "l"
                                                                             "i"
                                                                             "s"
                                                                             "t") {
                                                                           return pike::test::
                                                                               sse::JsonResponse(
                                                                                   R"({"jsonrpc":"2.0","id":)" +
                                                                                   id +
                                                                                   R"(,"result":{"tools":[{"name":"ping_dcr","description":"DCR tool","inputSchema":{"type":"object"}}]}})");
                                                                         }
                                                                         return pike::test::
                                                                             sse::JsonResponse(
                                                                                 R"({"jsonrpc":"2.0","id":)" +
                                                                                 id +
                                                                                 R"(,"error":{"code":-32601,"message":"not found"}})");
                                                                       }};
  mcp_ptr = &mcp_srv;
  REQUIRE(mcp_srv.ok());

  // An empty oauth block opts into discovery during explicit login.
  pike::tools::McpServerDefinition def;
  def.transport = pike::tools::McpTransport::kHttp;
  def.http.name = "bare_remote";
  def.http.url = mcp_srv.BaseUrl() + "/mcp";
  def.http.oauth.emplace();
  REQUIRE(
      pike::tools::AddMcpServerConfig(cfg_dir + "/mcp.json", def).has_value());

  std::vector<std::pair<std::string, std::string>> child_env{
      {"PIKE_CONFIG_DIR", cfg_dir},
      {"PIKE_DATA_DIR", data_dir},
      {"PIKE_MCP_CONFIG", ""},
  };

  // 1. `pike mcp login bare_remote` discovers OAuth endpoints + DCR and signs
  // in.
  {
    pike::ProcDriver procs{loop};
    std::string out_buf, err_buf;
    bool pasted = false;
    std::optional<pike::ProcDriver::Outcome> outcome;
    pike::OpId child_op = 0;
    auto op = procs.Spawn(
        {PikeBin(), "mcp", "login", "bare_remote", "--timeout", "10"},
        {.retain_output = false,
         .stdin_pipe = true,
         .working_directory = ws,
         .env_set = child_env},
        [&](pike::ProcDriver::Stream s, std::string_view d) {
          if (s == pike::ProcDriver::Stream::kStdout) {
            out_buf.append(d);
            if (!pasted) {
              const std::string ep = auth_srv.BaseUrl() + "/authorize";
              const std::size_t url_pos = out_buf.find(ep);
              if (url_pos != std::string::npos) {
                const std::size_t eol = out_buf.find('\n', url_pos);
                if (eol != std::string::npos) {
                  pasted = true;
                  const std::string_view auth_url =
                      std::string_view{out_buf}.substr(url_pos, eol - url_pos);
                  expected_challenge =
                      pike::testing::UrlQueryParam(auth_url, "code_challenge");
                  const std::string redirect_uri =
                      pike::testing::UrlQueryParam(auth_url, "redirect_uri");
                  const std::string state =
                      pike::testing::UrlQueryParam(auth_url, "state");
                  const std::string line =
                      redirect_uri + "?code=dcr-cli-code&state=" + state + "\n";
                  (void)procs.WriteStdin(child_op, line);
                }
              }
            }
          } else {
            err_buf.append(d);
          }
        },
        [&](pike::OpId, const pike::ProcDriver::Outcome& o) { outcome = o; });
    REQUIRE(op.has_value());
    child_op = *op;
    REQUIRE(PumpUntil(loop, [&] { return outcome.has_value(); }, 10s));
    CAPTURE(out_buf);
    CAPTURE(err_buf);
    CHECK(pasted);
    CHECK(dcr_calls == 1);
    CHECK(outcome->exit_code == 0);
    CheckHas(out_buf, "Authenticated MCP server 'bare_remote'.");
  }

  // 2. Subsequent `pike mcp list --json` reuses the stored DCR credential.
  {
    pike::ProcDriver procs{loop};
    std::string out_buf, err_buf;
    std::optional<pike::ProcDriver::Outcome> outcome;
    auto op = procs.Spawn(
        {PikeBin(), "mcp", "list", "--json", "--timeout", "5"},
        {.retain_output = false,
         .stdin_pipe = false,
         .working_directory = ws,
         .env_set = child_env},
        [&](pike::ProcDriver::Stream s, std::string_view d) {
          if (s == pike::ProcDriver::Stream::kStdout)
            out_buf.append(d);
          else
            err_buf.append(d);
        },
        [&](pike::OpId, const pike::ProcDriver::Outcome& o) { outcome = o; });
    REQUIRE(op.has_value());
    REQUIRE(PumpUntil(loop, [&] { return outcome.has_value(); }, 8s));
    CAPTURE(out_buf);
    CAPTURE(err_buf);
    CHECK(outcome->exit_code == 0);
    const auto doc = ParseJson(out_buf);
    const auto& srvs = RequireArray(doc, "servers", 1);
    CHECK(srvs[0].GetString("name") == "bare_remote");
    CHECK(srvs[0].GetString("state") == "ready");
    const auto* tools = srvs[0].GetArray("tools");
    REQUIRE(tools != nullptr);
    CHECK(std::ranges::any_of(*tools, [](const pike::json::Value& v) {
      return v.AsString() != nullptr &&
             *v.AsString() == "mcp__bare_remote__ping_dcr";
    }));
  }
}
