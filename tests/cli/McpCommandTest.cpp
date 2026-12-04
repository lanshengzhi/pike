#include "TestDsl.hpp"
#include "pike/cli/McpCommand.hpp"
#include "pike/support/Json.hpp"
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

using pike::test::CheckContainsAll;
using pike::test::CheckErr;
using pike::test::CheckHas;
using pike::test::CreateDirectories;
using pike::test::ParseJson;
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
    CHECK(run({"list", "--json"}) == 0);
    auto doc = ParseJson(out);
    REQUIRE(doc.GetArray("servers") != nullptr);
    return doc;
  };

  // Initial empty list & help.
  CHECK(list_json().GetArray("servers")->empty());
  CHECK(run({"help"}) == 0);
  CheckHas(out, "--bearer-token-env-var");

  // OAuth client options, config validation, and removal.
  REQUIRE(run({"add", "remote_oauth", "-l", "--url", "https://mcp.example/mcp",
               "--oauth-callback-port", "8765", "--oauth-client-registration",
               "dcr"}) == 0);
  auto r1 = load();
  CheckErr(r1, pike::ErrorCode::kInvalidArgument);
  CheckContainsAll(r1.error().message, {"remote_oauth", "client_id"});

  REQUIRE(run({"add", "remote_oauth", "-l", "--url", "https://mcp.example/mcp",
               "--oauth-client-id", "cid", "--oauth-callback-port", "8765",
               "--oauth-client-registration", "dcr"}) == 0);
  auto r2 = load();
  CheckErr(r2, pike::ErrorCode::kInvalidArgument);
  CheckContainsAll(r2.error().message,
                   {"remote_oauth", "authorization_endpoint"});
  CHECK(run({"list", "--json"}) == 1);
  CheckHas(err, "authorization_endpoint");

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
  CHECK(rem.http.oauth->callback_port == std::optional<std::uint16_t>{8765});
  CHECK(rem.http.oauth->client_registration == "dcr");
  CHECK(RequireArray(list_json(), "servers", 1)[0].GetString("name") ==
        "remote_oauth");

  REQUIRE(run({"add", "remote_oauth", "-l", "--url", "https://mcp.example/mcp",
               "--oauth-client-id", "cid", "--oauth-client-registration",
               "cimd"}) == 0);
  auto cimd = load();
  CheckErr(cimd, pike::ErrorCode::kInvalidArgument);
  CheckHas(cimd.error().message, "cimd");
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

  // User + project servers, text list format, and logout scope.
  CHECK(run({"add", "local_http", "--local", "--url",
             "https://l.example/mcp"}) == 0);
  CHECK(run({"add", "user_stdio", "--disabled", "--", "/bin/echo", "hi"}) == 0);
  CHECK(list_json().GetArray("servers")->size() == 2);
  CHECK(run({"list"}) == 0);
  CheckContainsAll(out,
                   {"local_http  [project]  http  exposure=deferred",
                    "user_stdio  [user]  stdio  exposure=deferred  [disabled]  "
                    "/bin/echo hi"});
  CHECK(run({"logout", "local_http", "-l"}) == 0);
  CHECK(run({"logout", "user_stdio", "-l"}) == 1);
  CHECK_FALSE(err.empty());

  // Invalid options & transport combinations.
  for (const std::vector<std::string_view>& bad :
       std::vector<std::vector<std::string_view>>{
           {"list", "--bogus"},
           {"add"},
           {"add", "s", "--url"},
           {"add", "s", "--url", "https://x/m", "--oauth-callback-port", "0"},
           {"add", "s", "--url", "https://x/m", "--oauth-client-registration",
            "bad"},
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
