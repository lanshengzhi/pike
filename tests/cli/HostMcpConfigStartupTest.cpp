#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace stdio_host_mcp_startup_test {

using pike::test::IsolatedCliEnv;
using pike::test::ParseJsonLines;
using pike::test::RunPike;
using pike::test::RunResult;
using pike::test::WriteFileWithParents;

constexpr std::string_view kInitializeFrame =
    R"({"type":"request","id":"init-1","command":"initialize","params":{"protocol_version":1}})"
    "\n";

struct StdioHostRig {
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

void CheckRefusedLikePrint(const StdioHostRig& rig,
                           const std::vector<std::string>& extra_args) {
  const RunResult print = rig.RunPrint(extra_args);
  const RunResult host = rig.RunHost(extra_args);
  CHECK(print.exit_code == 2);
  CHECK(host.exit_code == 2);
  CHECK(host.stdout_text.empty());
  CHECK_FALSE(host.stderr_text.empty());
  CHECK(FirstLine(host.stderr_text) == FirstLine(print.stderr_text));
}

void CheckStarts(const RunResult& host) {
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

TEST_CASE("pike --mode host refuses to start with malformed mcp.json") {
  StdioHostRig rig;

  SUBCASE("user mcp.json has broken JSON syntax") {
    WriteFileWithParents(rig.UserMcpPath(), "{ not json");
    CheckRefusedLikePrint(rig, {});
  }

  SUBCASE("trusted project .pike/mcp.json has broken JSON syntax") {
    WriteFileWithParents(rig.ProjectMcpPath(), "{\"mcp_servers\":");
    CheckRefusedLikePrint(rig, {"--approve"});
  }

  SUBCASE("explicit mcp.json from PIKE_MCP_CONFIG has broken JSON syntax") {
    const std::string custom = rig.cli.Root() + "/explicit-mcp.json";
    WriteFileWithParents(custom, "{broken");
    rig.env.push_back("PIKE_MCP_CONFIG=" + custom);
    CheckRefusedLikePrint(rig, {});
  }
}

TEST_CASE("pike --mode host refuses to start with invalid mcp.json content") {
  StdioHostRig rig;

  SUBCASE("user mcp.json is not a JSON object") {
    WriteFileWithParents(rig.UserMcpPath(), "[1, 2]");
    CheckRefusedLikePrint(rig, {});
  }

  SUBCASE("user mcp.json mcp_servers field is not an object") {
    WriteFileWithParents(rig.UserMcpPath(), R"({"mcp_servers":[]})");
    CheckRefusedLikePrint(rig, {});
  }

  SUBCASE("user mcp.json server entry is invalid") {
    WriteFileWithParents(rig.UserMcpPath(), R"({"mcp_servers":{"broken":{}}})");
    CheckRefusedLikePrint(rig, {});
  }

  SUBCASE("trusted project .pike/mcp.json server entry is invalid") {
    WriteFileWithParents(rig.ProjectMcpPath(),
                         R"({"mcp_servers":{"broken":{}}})");
    CheckRefusedLikePrint(rig, {"--approve"});
  }
}

TEST_CASE("pike --mode host starts with a missing mcp.json") {
  StdioHostRig rig;
  CheckStarts(rig.RunHost());
  CheckStarts(rig.RunHost({"--approve"}));
}

TEST_CASE("pike --mode host starts with --no-mcp despite broken mcp.json") {
  StdioHostRig rig;

  SUBCASE("malformed user mcp.json") {
    WriteFileWithParents(rig.UserMcpPath(), "{ not json");
    CheckStarts(rig.RunHost({"--no-mcp"}));
  }

  SUBCASE("invalid user mcp.json") {
    WriteFileWithParents(rig.UserMcpPath(), R"({"mcp_servers":42})");
    CheckStarts(rig.RunHost({"--no-mcp"}));
  }

  SUBCASE("malformed trusted project mcp.json") {
    WriteFileWithParents(rig.ProjectMcpPath(), "{ not json");
    CheckStarts(rig.RunHost({"--no-mcp", "--approve"}));
  }
}

TEST_CASE(
    "pike --mode host starts when a configured MCP server is unreachable") {
  StdioHostRig rig;
  WriteFileWithParents(
      rig.UserMcpPath(),
      R"({"mcp_servers":{"broken":{"command":"/nonexistent/pike-mcp"}}})");
  CheckStarts(rig.RunHost());
}

}  // namespace stdio_host_mcp_startup_test
