#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestPaths.hpp"
#include "TestUtils.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"

#include <doctest/doctest.h>

#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace daemon_print_parity_test {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;

// One prompt, answered by the same mock reply, with and without a daemon.
struct Rig {
  IsolatedCliEnv cli{};
  std::string sock{cli.Root() + "/daemon.sock"};
  std::string reply{cli.Root() + "/reply.sse"};
  EventLoop loop{};
  ProcDriver procs{loop};
  bool exited{false};
  std::vector<std::string> env{cli.Env()};

  Rig() {
    env.push_back("PIKE_PROVIDER=mock");
    env.push_back("PIKE_MOCK_SSE=" + reply);
  }

  ~Rig() {
    (void)Pike({"daemon", "stop", "--socket", sock});
    CHECK(PumpUntil(loop, [&] { return exited; }));
  }

  void StartDaemon() {
    ProcDriver::SpawnConfig config{};
    config.working_directory = cli.Root();
    config.retain_output = false;
    for (const std::string& pair : env) {
      const auto eq = pair.find('=');
      config.env_set.emplace_back(pair.substr(0, eq), pair.substr(eq + 1));
    }
    REQUIRE(
        procs
            .Spawn(
                {PikeBin(), "daemon", "start", "--socket", sock, "--offline"},
                std::move(config), [](ProcDriver::Stream, std::string_view) {},
                [this](OpId, const ProcDriver::Outcome&) { exited = true; })
            .has_value());
    REQUIRE(PumpUntil(loop, [&] {
      return Pike({"daemon", "status", "--socket", sock}).exit_code == 0;
    }));
  }

  RunResult Pike(const std::vector<std::string>& args) {
    return RunPike(args, env, cli.Root());
  }
};

TEST_CASE("Daemon print parity: piped /reload reaches the model as text") {
  Rig rig;
  WriteFile(rig.reply, sse::ChatTurn("answered"));
  rig.StartDaemon();
  const auto result = RunPikeOnLoop(
      rig.loop,
      {"-p", "--no-session", "--daemon=on", "--daemon-socket", rig.sock},
      rig.env, rig.cli.Root(), "/reload\n");
  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text == "answered\n");
}

TEST_CASE("Daemon print parity: a broken mcp.json stops the run") {
  Rig rig;
  WriteFile(rig.reply, sse::ChatTurn("answered without MCP"));
  WriteFileWithParents(rig.cli.ConfigDir() + "/mcp.json", "{ not json");
  rig.StartDaemon();

  const RunResult direct = rig.Pike({"-p", "hi"});
  const RunResult daemon =
      rig.Pike({"-p", "--daemon=on", "--daemon-socket", rig.sock, "hi"});
  CHECK(direct.exit_code != 0);
  CheckHas(direct.stderr_text, "mcp.json");
  CHECK(daemon.exit_code == direct.exit_code);
  CHECK(daemon.stdout_text == direct.stdout_text);
  CheckHas(daemon.stderr_text, "mcp.json");
}

TEST_CASE("Daemon print parity: exec reports a truncated answer") {
  Rig rig;
  WriteFile(rig.reply, sse::ChatTurn("partial ans", {}, "length"));
  rig.StartDaemon();

  const RunResult direct = rig.Pike({"-p", "hi"});
  const RunResult exec =
      rig.Pike({"daemon", "exec", "--socket", rig.sock, "hi"});
  CHECK(direct.exit_code == 1);
  CHECK(exec.exit_code == direct.exit_code);
  CHECK(exec.stdout_text == direct.stdout_text);
  CHECK(exec.stderr_text == direct.stderr_text);
}

}  // namespace daemon_print_parity_test
