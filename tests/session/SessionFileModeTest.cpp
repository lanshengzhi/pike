#include "ProcTestHelpers.hpp"
#include "TestLauncher.hpp"
#include "TestUtils.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"

#include <chrono>
#include <cstdio>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike::test;

using EnvList = std::vector<std::pair<std::string, std::string>>;

pike::ProcDriver::Outcome RunLaunchedPike(const IsolatedSafetyEnv& env,
                                          const std::vector<std::string>& args,
                                          const EnvList& extra_env) {
  pike::EventLoop loop;
  pike::ProcDriver procs{loop};
  std::vector<std::string> argv{TestLauncherBin(), "--umask-zero", PikeBin()};
  argv.insert(argv.end(), args.begin(), args.end());
  auto cfg = env.SpawnConfig();
  cfg.retain_output = true;
  cfg.stdin_pipe = false;
  cfg.deadline = pike::EventLoop::Now() + 10s;
  for (const auto& kv : extra_env) {
    cfg.env_set.push_back(kv);
  }
  return RunCmd(loop, procs, std::move(argv), std::move(cfg), {}, 10s);
}

void RunLaunchedOk(const IsolatedSafetyEnv& env,
                   const std::vector<std::string>& args,
                   const EnvList& extra_env) {
  const auto out = RunLaunchedPike(env, args, extra_env);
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
  IsolatedSafetyEnv env;
  const EnvList mock_env{
      {"PIKE_PROVIDER", "mock"},
      {"PIKE_MOCK_SSE", HelloFixturePath()},
  };

  SUBCASE("session history file stays 0600 on create and resume append") {
    const std::string sessions = env.root.Path() + "/sessions";
    EnvList extra = mock_env;
    extra.emplace_back("PIKE_SESSION_DIR", sessions);

    RunLaunchedOk(env, {"-p", "--no-mcp", "--no-hooks", "first session prompt"},
                  extra);
    const auto initial = RequireSingleSession(sessions);
    REQUIRE(!initial.path.empty());
    CheckPrivateMode0600(initial.path);

    // Ordinary append/reopen keeps working and the existing file stays private.
    RunLaunchedOk(
        env, {"-p", "-c", "--no-mcp", "--no-hooks", "second session prompt"},
        extra);
    const auto after = RequireSingleSession(sessions);
    CHECK(after.session_id == initial.session_id);
    CHECK(after.path == initial.path);
    CHECK(after.message_count > initial.message_count);
    CheckPrivateMode0600(after.path);
  }

  SUBCASE("forked, exported, and imported session files keep 0600 mode") {
    const std::string src_dir = env.root.Path() + "/src-sessions";
    const std::string dst_dir = env.root.Path() + "/dst-sessions";

    RunLaunchedOk(env,
                  {"-p", "--session-dir", src_dir, "--no-mcp", "--no-hooks",
                   "prompt to fork and export"},
                  mock_env);
    const auto source = RequireSingleSession(src_dir);
    CheckPrivateMode0600(source.path);

    RunLaunchedOk(env,
                  {"-p", "--fork", source.session_id, "--session-dir", src_dir,
                   "--no-mcp", "--no-hooks", "forked prompt"},
                  mock_env);
    const auto after_fork = pike::session::ListAllPersistedSessions(src_dir);
    REQUIRE(after_fork.has_value());
    REQUIRE(after_fork->size() == 2U);
    for (const auto& summary : *after_fork) {
      CheckPrivateMode0600(summary.path);
    }

    const std::string exported = env.root.Path() + "/exports/copy.jsonl";
    RunLaunchedOk(env,
                  {"session", "export", source.session_id, exported,
                   "--session-dir", src_dir},
                  mock_env);
    CheckPrivateMode0600(exported);

    RunLaunchedOk(env,
                  {"session", "import", exported, "--session-dir", dst_dir},
                  mock_env);
    const auto imported = RequireSingleSession(dst_dir);
    CheckPrivateMode0600(imported.path);
    CHECK(imported.path != source.path);
    CHECK(imported.message_count == source.message_count);
  }
}
