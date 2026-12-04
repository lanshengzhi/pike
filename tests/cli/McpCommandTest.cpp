#include "JsonTestHelpers.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/cli/McpCommand.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/McpConfig.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::TryWriteFileWithParents;

}  // namespace

TEST_CASE(
    "McpCommand: add/list/remove/logout/login parity flags, JSON output, and "
    "validation") {
  TempDir dir;
  const std::string agent = dir.Path() + "/agent";
  const std::string ws = dir.Path() + "/ws";
  ScopedEnv env_data{"PIKE_DATA_DIR", dir.Path() + "/data"};
  std::error_code ec;
  REQUIRE(std::filesystem::create_directories(agent, ec));
  REQUIRE(std::filesystem::create_directories(ws, ec));
  auto run = [&](std::vector<std::string_view> args, std::string* out,
                 std::string* err) {
    out->clear();
    err->clear();
    return pike::cli::RunMcpCommand(args, ws, agent, out, err);
  };

  std::string out, err;
  const ScopedEnv mcp_config{"PIKE_MCP_CONFIG"};
  const auto load = [&] {
    return pike::tools::LoadMcpConfig(
        {.cwd = ws, .config_dir = agent, .project_trusted = true});
  };

  SUBCASE("lists no servers initially and prints CLI help") {
    CHECK(run({"list", "--json"}, &out, &err) == 0);
    const auto doc = pike::test::ParseJson(out);
    const auto* servers = doc.GetArray("servers");
    REQUIRE(servers != nullptr);
    CHECK(servers->empty());
    CHECK(run({"help"}, &out, &err) == 0);
    CHECK(out.find("--bearer-token-env-var") != std::string::npos);
  }

  SUBCASE("persists OAuth client options observable through LoadMcpConfig") {
    // Omitting --oauth-client-id still persists an oauth block that
    // LoadMcpConfig flags as missing client_id.
    REQUIRE(run({"add", "remote_oauth", "-l", "--url",
                 "https://mcp.example/mcp", "--oauth-callback-port", "8765",
                 "--oauth-client-registration", "dcr"},
                &out, &err) == 0);
    auto missing_client_id = load();
    REQUIRE_FALSE(missing_client_id.has_value());
    CHECK(missing_client_id.error().code == pike::ErrorCode::kInvalidArgument);
    CHECK(missing_client_id.error().message.find("remote_oauth") !=
          std::string::npos);
    CHECK(missing_client_id.error().message.find("client_id") !=
          std::string::npos);

    // Supplying --oauth-client-id with valid dcr registration advances past
    // client_id/registration validation to the missing authorization_endpoint
    // check in both LoadMcpConfig and `pike mcp list --json`.
    REQUIRE(
        run({"add", "remote_oauth", "-l", "--url", "https://mcp.example/mcp",
             "--oauth-client-id", "cid", "--oauth-callback-port", "8765",
             "--oauth-client-registration", "dcr"},
            &out, &err) == 0);
    auto missing_auth_ep = load();
    REQUIRE_FALSE(missing_auth_ep.has_value());
    CHECK(missing_auth_ep.error().code == pike::ErrorCode::kInvalidArgument);
    CHECK(missing_auth_ep.error().message.find("remote_oauth") !=
          std::string::npos);
    CHECK(missing_auth_ep.error().message.find("authorization_endpoint") !=
          std::string::npos);
    CHECK(run({"list", "--json"}, &out, &err) == 1);
    CHECK(err.find("authorization_endpoint") != std::string::npos);

    // Supply only the two manually-configured OAuth endpoints and verify via
    // LoadMcpConfig and `pike mcp list --json` that every CLI-supplied option
    // persisted cleanly.
    const std::string mcp_json_path = ws + "/.pike/mcp.json";
    auto cfg_doc = pike::test::ParseJson(pike::test::ReadFile(mcp_json_path));
    auto* root_obj = cfg_doc.AsObject();
    REQUIRE(root_obj != nullptr);
    auto* servers_obj = (*root_obj)["mcp_servers"].AsObject();
    REQUIRE(servers_obj != nullptr);
    auto* remote_obj = (*servers_obj)["remote_oauth"].AsObject();
    REQUIRE(remote_obj != nullptr);
    auto* oauth_obj = (*remote_obj)["oauth"].AsObject();
    REQUIRE(oauth_obj != nullptr);
    (*oauth_obj)["authorization_endpoint"] = "https://auth.example/authorize";
    (*oauth_obj)["token_endpoint"] = "https://auth.example/token";
    pike::test::WriteFile(mcp_json_path, pike::json::Write(cfg_doc));

    const auto loaded_oauth = load();
    REQUIRE(loaded_oauth.has_value());
    REQUIRE(loaded_oauth->servers.size() == 1);
    const auto& remote = loaded_oauth->servers.front();
    CHECK(remote.Name() == "remote_oauth");
    REQUIRE(remote.http.oauth.has_value());
    CHECK(remote.http.oauth->client_id == "cid");
    CHECK(remote.http.oauth->callback_port ==
          std::optional<std::uint16_t>{8765});
    CHECK(remote.http.oauth->client_registration == "dcr");

    CHECK(run({"list", "--json"}, &out, &err) == 0);
    const auto listed_doc = pike::test::ParseJson(out);
    const auto* listed_servers = listed_doc.GetArray("servers");
    REQUIRE(listed_servers != nullptr);
    REQUIRE(listed_servers->size() == 1);
    CHECK((*listed_servers)[0].GetString("name") == "remote_oauth");

    // Persisting client_registration=cimd alongside client_id surfaces the
    // specific conflict from LoadMcpConfig, confirming registration mode is
    // saved rather than dropped.
    REQUIRE(
        run({"add", "remote_oauth", "-l", "--url", "https://mcp.example/mcp",
             "--oauth-client-id", "cid", "--oauth-client-registration", "cimd"},
            &out, &err) == 0);
    auto cimd_conflict = load();
    REQUIRE_FALSE(cimd_conflict.has_value());
    CHECK(cimd_conflict.error().code == pike::ErrorCode::kInvalidArgument);
    CHECK(cimd_conflict.error().message.find("cimd") != std::string::npos);

    REQUIRE(run({"remove", "-l", "remote_oauth"}, &out, &err) == 0);
    const auto cleared = load();
    REQUIRE(cleared.has_value());
    CHECK(cleared->servers.empty());
    CHECK(run({"list", "--json"}, &out, &err) == 0);
    const auto doc = pike::test::ParseJson(out);
    const auto* servers = doc.GetArray("servers");
    REQUIRE(servers != nullptr);
    CHECK(servers->empty());
  }

  SUBCASE(
      "adds and removes a local HTTP server with environment-backed headers") {
    REQUIRE(run({"add", "remote_http", "-l", "--url", "https://mcp.example/mcp",
                 "--header", "X-A=1=2", "--header", "X-B: 3",
                 "--bearer-token-env-var", "MCP_TOK"},
                &out, &err) == 0);
    const ScopedEnv bearer{"MCP_TOK", "fixture-mcp-token"};
    const auto cfg = load();
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->servers.size() == 1);
    const auto& remote = cfg->servers.front();
    CHECK(remote.Name() == "remote_http");
    CHECK(
        std::ranges::find(remote.http.headers,
                          std::pair{std::string{"Authorization"},
                                    std::string{"Bearer fixture-mcp-token"}}) !=
        remote.http.headers.end());
    CHECK(
        std::ranges::find(remote.http.headers,
                          std::pair{std::string{"X-A"}, std::string{"1=2"}}) !=
        remote.http.headers.end());
    CHECK(std::ranges::find(remote.http.headers,
                            std::pair{std::string{"X-B"}, std::string{"3"}}) !=
          remote.http.headers.end());
    CHECK(run({"remove", "-l", "remote_http"}, &out, &err) == 0);
    const auto removed = load();
    REQUIRE(removed.has_value());
    CHECK(removed->servers.empty());
  }

  SUBCASE("lists user and project servers and checks logout scope") {
    CHECK(
        run({"add", "local_http", "--local", "--url", "https://l.example/mcp"},
            &out, &err) == 0);
    CHECK(run({"add", "user_stdio", "--disabled", "--", "/bin/echo", "hi"},
              &out, &err) == 0);
    CHECK(run({"list", "--json"}, &out, &err) == 0);
    const auto doc = pike::test::ParseJson(out);
    const auto* servers = doc.GetArray("servers");
    REQUIRE(servers != nullptr);
    CHECK(servers->size() == 2);
    CHECK(run({"list"}, &out, &err) == 0);
    CHECK(out.find("local_http  [project]  http  exposure=deferred") !=
          std::string::npos);
    CHECK(out.find("user_stdio  [user]  stdio  exposure=deferred  [disabled]  "
                   "/bin/echo hi") != std::string::npos);
    CHECK(run({"logout", "local_http", "-l"}, &out, &err) == 0);
    CHECK(run({"logout", "user_stdio", "-l"}, &out, &err) == 1);
    CHECK_FALSE(err.empty());
  }

  SUBCASE("rejects invalid options and transport combinations") {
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
             {"logout", "s", "--timeout", "1"},
         }) {
      CHECK(run(bad, &out, &err) == 2);
    }
  }

  SUBCASE(
      "validates login timeout and fails when the endpoint is unreachable") {
    // login -l scope and --timeout enforcement.
    REQUIRE(TryWriteFileWithParents(
        ws + "/.pike/mcp.json",
        R"({"mcp_servers":{"proj_oauth":{"type":"http","url":"http://127.0.0.1:1/mcp","oauth":{"client_id":"p","authorization_endpoint":"http://127.0.0.1:1/a","token_endpoint":"http://127.0.0.1:1/t"}}}})"));
    CHECK(run({"login", "proj_oauth", "--timeout", "bad"}, &out, &err) == 2);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(run({"login", "-l", "proj_oauth", "--timeout", "0.05"}, &out, &err) ==
          1);
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - t0)
              .count() < 5000);
  }
}
