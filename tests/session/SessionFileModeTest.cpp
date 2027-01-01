#include "ProcTestHelpers.hpp"
#include "TestLauncher.hpp"
#include "TestUtils.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike::test;

using EnvList = std::vector<std::pair<std::string, std::string>>;

pike::ProcDriver::Outcome RunLaunchedPike(const std::vector<std::string>& args,
                                          EnvList env, const std::string& cwd) {
  pike::EventLoop loop;
  pike::ProcDriver procs{loop};
  std::vector<std::string> argv{TestLauncherBin(), "--umask-zero", PikeBin()};
  argv.insert(argv.end(), args.begin(), args.end());
  pike::ProcDriver::SpawnConfig cfg;
  cfg.working_directory = cwd;
  cfg.deadline = pike::EventLoop::Now() + 10s;
  cfg.termination_grace = 200ms;
  cfg.env_set = std::move(env);
  cfg.env_unset = {"PIKE_AGENT_DIR", "PIKE_SESSION_DIR"};
  return RunCmd(loop, procs, std::move(argv), std::move(cfg), {}, 10s);
}

void RunLaunchedOk(const std::vector<std::string>& args, const EnvList& env,
                   const std::string& cwd) {
  const auto out = RunLaunchedPike(args, env, cwd);
  CAPTURE(out.stdout_data);
  CAPTURE(out.stderr_data);
  REQUIRE(out.reason == pike::ProcDriver::ExitReason::kExited);
  REQUIRE(out.exit_code == 0);
  CHECK(out.stderr_data.empty());
}

pike::session::SessionSummary RequireSingleSession(
    const std::string& session_dir) {
  const auto listed = pike::session::ListAllPersistedSessions(session_dir);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1U);
  return listed->front();
}

void CheckPrivateMode0600(const std::string& path) {
  struct stat st{};
  REQUIRE(::stat(path.c_str(), &st) == 0);
  char octal[8]{};
  std::snprintf(octal, sizeof(octal), "%04o",
                static_cast<unsigned>(st.st_mode & 0777));
  INFO("Session path: ", path, " mode: ", octal);
  CHECK(S_ISREG(st.st_mode));
  CHECK((st.st_mode & 0777) == 0600);
}

}  // namespace

TEST_CASE("Session files are created with private mode") {
  TempDir root;
  const std::string ws = root.Path() + "/ws";
  const std::string home = root.Path() + "/home";
  const std::string config = root.Path() + "/config";
  const std::string data = root.Path() + "/data";
  const std::string state = root.Path() + "/state";
  for (const std::string& dir : {ws, home, config, data, state}) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
  }
  const EnvList base_env{
      {"HOME", home},
      {"PIKE_CONFIG_DIR", config},
      {"PIKE_DATA_DIR", data},
      {"PIKE_STATE_DIR", state},
      {"PIKE_WORKSPACE", ws},
      {"PIKE_PROVIDER", "mock"},
      {"PIKE_MOCK_SSE", HelloFixturePath()},
  };

  SUBCASE("session history file stays 0600 on create and resume append") {
    const std::string sessions = root.Path() + "/sessions";
    EnvList env = base_env;
    env.emplace_back("PIKE_SESSION_DIR", sessions);

    RunLaunchedOk({"-p", "--no-mcp", "--no-hooks", "first session prompt"}, env,
                  ws);
    const auto initial = RequireSingleSession(sessions);
    REQUIRE(!initial.path.empty());
    CheckPrivateMode0600(initial.path);

    // Ordinary append/reopen keeps working and the existing file stays private.
    RunLaunchedOk(
        {"-p", "-c", "--no-mcp", "--no-hooks", "second session prompt"}, env,
        ws);
    const auto after = RequireSingleSession(sessions);
    CHECK(after.session_id == initial.session_id);
    CHECK(after.path == initial.path);
    CHECK(after.message_count > initial.message_count);
    CheckPrivateMode0600(after.path);
  }

  SUBCASE("forked, exported, and imported session files keep 0600 mode") {
    const std::string src_dir = root.Path() + "/src-sessions";
    const std::string dst_dir = root.Path() + "/dst-sessions";

    RunLaunchedOk({"-p", "--session-dir", src_dir, "--no-mcp", "--no-hooks",
                   "prompt to fork and export"},
                  base_env, ws);
    const auto source = RequireSingleSession(src_dir);
    CheckPrivateMode0600(source.path);

    RunLaunchedOk({"-p", "--fork", source.session_id, "--session-dir", src_dir,
                   "--no-mcp", "--no-hooks", "forked prompt"},
                  base_env, ws);
    const auto after_fork = pike::session::ListAllPersistedSessions(src_dir);
    REQUIRE(after_fork.has_value());
    REQUIRE(after_fork->size() == 2U);
    for (const auto& summary : *after_fork) {
      CheckPrivateMode0600(summary.path);
    }

    const std::string exported = root.Path() + "/exports/copy.jsonl";
    RunLaunchedOk({"session", "export", source.session_id, exported,
                   "--session-dir", src_dir},
                  base_env, ws);
    CheckPrivateMode0600(exported);

    RunLaunchedOk({"session", "import", exported, "--session-dir", dst_dir},
                  base_env, ws);
    const auto imported = RequireSingleSession(dst_dir);
    CheckPrivateMode0600(imported.path);
    CHECK(imported.path != source.path);
    CHECK(imported.message_count == source.message_count);
  }
}
