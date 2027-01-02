#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace host_mcp_config_startup_test {

using pike::test::CheckHas;
using pike::test::IsolatedCliEnv;
using pike::test::ParseJsonLines;
using pike::test::RunPike;
using pike::test::RunResult;
using pike::test::WriteFileWithParents;

constexpr std::string_view kInitializeFrame =
    R"({"type":"request","id":"init-1","command":"initialize","params":{"protocol_version":1}})"
    "\n";

struct HostRig {
  IsolatedCliEnv cli{};
  std::vector<std::string> env{
      cli.Env({"PIKE_PROVIDER=mock", "PIKE_OFFLINE=1", "PATH=/usr/bin:/bin"})};

  [[nodiscard]] std::string UserMcpPath() const {
    return cli.ConfigDir() + "/mcp.json";
  }

  [[nodiscard]] std::string ProjectMcpPath() const {
    return cli.Root() + "/.pike/mcp.json";
  }

  RunResult RunHost(const std::vector<std::string>& extra_args = {}) const {
    std::vector<std::string> args{"--mode", "host", "--no-session",
                                  "--offline"};
    args.insert(args.end(), extra_args.begin(), extra_args.end());
    return RunPike(args, env, cli.Root(), std::string{kInitializeFrame});
  }

  RunResult RunPrint(const std::vector<std::string>& extra_args = {}) const {
    std::vector<std::string> args{"-p", "--no-session", "--offline"};
    args.insert(args.end(), extra_args.begin(), extra_args.end());
    args.push_back("hi");
    return RunPike(args, env, cli.Root());
  }
};

std::string_view FirstLine(std::string_view text) {
  const std::size_t nl = text.find('\n');
  return nl == std::string_view::npos ? text : text.substr(0, nl);
}

void CheckHostRefusedLikePrint(const HostRig& rig,
                               const std::vector<std::string>& extra_args,
                               std::string_view expected_error) {
  const RunResult print = rig.RunPrint(extra_args);
  const RunResult host = rig.RunHost(extra_args);
  CHECK(print.exit_code == 2);
  CHECK(host.exit_code == 2);
  CHECK(host.exit_code == print.exit_code);
  CHECK(host.stdout_text.empty());
  CHECK_FALSE(host.stderr_text.empty());
  CheckHas(host.stderr_text, expected_error);
  CHECK(FirstLine(host.stderr_text) == FirstLine(print.stderr_text));
}

void CheckHostStarts(const RunResult& host) {
  CHECK(host.exit_code == 0);
  CHECK(host.stderr_text.empty());
  const auto frames = ParseJsonLines(host.stdout_text);
  bool init_ok = false;
  bool snapshot = false;
  for (const auto& f : frames) {
    if (f.GetString("type") == std::string_view{"response"} &&
        f.GetString("command") == std::string_view{"initialize"}) {
      init_ok = f.GetBool("success").value_or(false);
    }
    if (f.GetString("event") == std::string_view{"snapshot"}) {
      snapshot = true;
    }
  }
  CHECK(init_ok);
  CHECK(snapshot);
}

TEST_CASE("Host refuses to start with malformed mcp.json") {
  HostRig rig;

  SUBCASE("malformed user mcp.json") {
    WriteFileWithParents(rig.UserMcpPath(), "{ not json");
    CheckHostRefusedLikePrint(
        rig, {}, "failed to parse MCP config " + rig.UserMcpPath());
  }

  SUBCASE("non-object user mcp.json") {
    WriteFileWithParents(rig.UserMcpPath(), "[1, 2]");
    CheckHostRefusedLikePrint(
        rig, {}, "MCP config " + rig.UserMcpPath() + " must be a JSON object");
  }

  SUBCASE("malformed trusted project .pike/mcp.json") {
    WriteFileWithParents(rig.ProjectMcpPath(), "{\"mcp_servers\":");
    CheckHostRefusedLikePrint(
        rig, {"--approve"},
        "failed to parse MCP config " + rig.ProjectMcpPath());
  }

  SUBCASE("malformed mcp.json from PIKE_MCP_CONFIG") {
    const std::string custom = rig.cli.Root() + "/custom-mcp.json";
    WriteFileWithParents(custom, "{broken");
    rig.env.push_back("PIKE_MCP_CONFIG=" + custom);
    CheckHostRefusedLikePrint(rig, {}, "failed to parse MCP config " + custom);
  }
}

TEST_CASE("Host refuses to start with invalid mcp.json content") {
  HostRig rig;

  SUBCASE("mcp_servers is not an object") {
    WriteFileWithParents(rig.UserMcpPath(), R"({"mcp_servers":[]})");
    CheckHostRefusedLikePrint(rig, {},
                              R"(field "mcp_servers" must be an object)");
  }

  SUBCASE("server entry has neither command nor url") {
    WriteFileWithParents(rig.UserMcpPath(),
                         R"({"mcp_servers":{"broken":{"args":["x"]}}})");
    CheckHostRefusedLikePrint(
        rig, {},
        R"(MCP config server 'broken' must set either "command" (stdio) or "url" (http))");
  }

  SUBCASE("server command has wrong type") {
    WriteFileWithParents(rig.UserMcpPath(),
                         R"({"mcp_servers":{"broken":{"command":123}}})");
    CheckHostRefusedLikePrint(rig, {}, R"(field "command" must be a string)");
  }

  SUBCASE("http server has invalid url") {
    WriteFileWithParents(
        rig.UserMcpPath(),
        R"({"mcp_servers":{"broken":{"type":"http","url":"not-a-url"}}})");
    CheckHostRefusedLikePrint(
        rig, {}, R"(MCP config server 'broken' needs an http(s) "url")");
  }

  SUBCASE("server name is invalid") {
    WriteFileWithParents(rig.UserMcpPath(),
                         R"({"mcp_servers":{"bad name!":{"command":"x"}}})");
    CheckHostRefusedLikePrint(rig, {}, "must match [A-Za-z0-9_-]{1,64}");
  }

  SUBCASE("invalid trusted project .pike/mcp.json") {
    WriteFileWithParents(rig.ProjectMcpPath(),
                         R"({"mcp_servers":{"broken":{}}})");
    CheckHostRefusedLikePrint(
        rig, {"--approve"},
        R"(MCP config server 'broken' must set either "command" (stdio) or "url" (http))");
  }
}

TEST_CASE("Host starts with a missing mcp.json") {
  HostRig rig;
  CheckHostStarts(rig.RunHost());
  CheckHostStarts(rig.RunHost({"--approve"}));
}

TEST_CASE("Host starts when a configured MCP server command is unreachable") {
  HostRig rig;
  WriteFileWithParents(
      rig.UserMcpPath(),
      R"({"mcp_servers":{"broken":{"command":"/nonexistent/pike-mcp"}}})");
  CheckHostStarts(rig.RunHost());
}

TEST_CASE("Host starts with --no-mcp despite broken mcp.json") {
  HostRig rig;

  SUBCASE("malformed user mcp.json") {
    WriteFileWithParents(rig.UserMcpPath(), "{ not json");
    CheckHostStarts(rig.RunHost({"--no-mcp"}));
  }

  SUBCASE("invalid user mcp.json") {
    WriteFileWithParents(rig.UserMcpPath(), R"({"mcp_servers":42})");
    CheckHostStarts(rig.RunHost({"--no-mcp"}));
  }

  SUBCASE("malformed trusted project mcp.json") {
    WriteFileWithParents(rig.ProjectMcpPath(), "{ not json");
    CheckHostStarts(rig.RunHost({"--no-mcp", "--approve"}));
  }
}

}  // namespace host_mcp_config_startup_test
