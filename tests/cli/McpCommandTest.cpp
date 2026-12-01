#include "TestUtils.hpp"

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

#include "pike/cli/McpCommand.hpp"

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using pike::test::ReadFileOrEmpty;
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
  CHECK(run({"list", "--json"}, &out, &err) == 0);
  glz::generic doc{};
  REQUIRE(!glz::read_json(doc, out));
  CHECK(doc["servers"].get_array().empty());
  CHECK(run({"help"}, &out, &err) == 0);
  CHECK(out.find("--bearer-token-env-var") != std::string::npos);

  CHECK(run({"add", "remote_oauth", "-l", "--url", "https://mcp.example/mcp",
             "--header", "X-A=1=2", "--header", "X-B: 3",
             "--bearer-token-env-var", "MCP_TOK", "--oauth-client-id", "cid",
             "--oauth-callback-port", "8765", "--oauth-client-registration",
             "dcr"},
            &out, &err) == 0);
  glz::generic cfg{};
  REQUIRE(!glz::read_json(cfg, ReadFileOrEmpty(ws + "/.pike/mcp.json")));
  CHECK(cfg["mcp_servers"]["remote_oauth"]["headers"]["Authorization"]
            .get_string() == "Bearer ${MCP_TOK}");
  CHECK(cfg["mcp_servers"]["remote_oauth"]["oauth"]["callback_port"]
            .get_number() == 8765);
  CHECK(run({"remove", "-l", "remote_oauth"}, &out, &err) == 0);

  CHECK(run({"add", "local_http", "--local", "--url", "https://l.example/mcp"},
            &out, &err) == 0);
  CHECK(run({"add", "user_stdio", "--disabled", "--", "/bin/echo", "hi"}, &out,
            &err) == 0);
  CHECK(run({"list", "--json"}, &out, &err) == 0);
  REQUIRE(!glz::read_json(doc, out));
  CHECK(doc["servers"].get_array().size() == 2);
  CHECK(run({"logout", "local_http", "-l"}, &out, &err) == 0);
  CHECK(run({"logout", "user_stdio", "-l"}, &out, &err) == 1);
  CHECK(err.find("not defined in local .pike/mcp.json") != std::string::npos);

  for (const std::vector<std::string_view>& bad :
       std::vector<std::vector<std::string_view>>{
           {"list", "--bogus"},
           {"add", "s", "--url", "https://x/m", "--oauth-callback-port", "0"},
           {"add", "s", "--url", "https://x/m", "--oauth-client-registration",
            "bad"},
           {"add", "s", "--url", "https://x/m", "--bearer-token-env-var",
            "1BAD"},
           {"add", "s", "--transport", "stdio", "--url", "https://x/m"},
           {"add", "s", "--header", "A=B", "--", "/bin/true"},
           {"add", "s", "--env", "K=V", "--url", "https://x/m"},
       }) {
    CHECK(run(bad, &out, &err) == 2);
  }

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
