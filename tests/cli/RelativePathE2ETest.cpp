#include <doctest/doctest.h>

#include "PikeE2ERunner.hpp"
#include "ProcTestHelpers.hpp"
#include "TestDsl.hpp"
#include "TestPaths.hpp"
#include "TestUtils.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"

#include <sys/stat.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;

// The operator types `--hooks hooks.json` in `ops`; the session works in
// `repo`, an untrusted checkout that ships a file of the same name.
struct TwoHooksFiles {
  IsolatedCliEnv cli{};
  EventLoop loop{};
  std::string ops{cli.Root() + "/ops"};
  std::string repo{cli.Root() + "/repo"};
  std::string hits{cli.Root() + "/hits.log"};
  std::string sse_file{cli.Root() + "/reply.sse"};

  TwoHooksFiles() {
    CreateDirectories(ops);
    CreateDirectories(repo);
    WriteFile(sse_file, sse::ChatTurn("mock reply ok"));
    WriteHooks(ops, "operator");
    WriteHooks(repo, "repo");
  }

  void WriteHooks(const std::string& dir, const std::string& tag) const {
    const std::string script = dir + "/hook.sh";
    WriteFile(script, "#!/bin/sh\nprintf '" + tag + "\\n' >> \"" + hits +
                          "\"\nexit 0\n");
    REQUIRE(::chmod(script.c_str(), 0755) == 0);
    WriteFile(dir + "/hooks.json",
              R"({"hooks":{"user_prompt_submit":[{"command":[")" + script +
                  R"("]}]}})");
  }

  std::vector<std::string> Env() const {
    return cli.Env({"PATH=/usr/bin:/bin", "PIKE_PROVIDER=mock",
                    "PIKE_MOCK_SSE=" + sse_file});
  }

  RunResult Run(const std::vector<std::string>& args, const std::string& cwd,
                std::string_view stdin_text = {}) {
    return RunPikeOnLoop(loop, args, Env(), cwd, stdin_text);
  }

  std::string Hits() const { return ReadFileOrEmpty(hits); }
};

// A `pike daemon start` process, stopped on destruction.
struct DaemonProcess {
  TwoHooksFiles& files;
  ProcDriver procs{files.loop};
  std::string sock{files.cli.Root() + "/daemon.sock"};
  bool exited{false};

  DaemonProcess(TwoHooksFiles& f, const std::string& cwd,
                const std::vector<std::string>& extra_args)
      : files(f) {
    ProcDriver::SpawnConfig cfg{};
    cfg.working_directory = cwd;
    cfg.env_unset = {"PIKE_HOOK_DEPTH", "PIKE_DAEMON", "ANTHROPIC_API_KEY",
                     "OPENAI_API_KEY"};
    for (const std::string& kv : files.Env()) {
      const auto eq = kv.find('=');
      cfg.env_set.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
    }
    std::vector<std::string> argv{PikeBin(),  "daemon", "start",
                                  "--socket", sock,     "--parent-death-exit"};
    argv.insert(argv.end(), extra_args.begin(), extra_args.end());
    REQUIRE(procs
                .Spawn(
                    std::move(argv), std::move(cfg),
                    [](ProcDriver::Stream, std::string_view) {},
                    [this](OpId, const ProcDriver::Outcome&) { exited = true; })
                .has_value());
    std::error_code ec;
    REQUIRE(PumpUntil(
        files.loop, [&] { return exited || std::filesystem::exists(sock, ec); },
        8s));
    REQUIRE_FALSE(exited);
  }

  ~DaemonProcess() {
    if (exited) return;
    (void)files.Run({"daemon", "stop", "--socket", sock}, files.ops);
    if (!PumpUntil(files.loop, [&] { return exited; }, 8s)) {
      (void)procs.CancelAll();
    }
  }

  DaemonProcess(const DaemonProcess&) = delete;
  DaemonProcess& operator=(const DaemonProcess&) = delete;
};

}  // namespace

TEST_CASE("Relative --hooks: daemon start keeps the operator's hooks file") {
  TwoHooksFiles files;
  DaemonProcess daemon{files, files.ops, {"--hooks", "hooks.json"}};

  const auto run = files.Run(
      {"daemon", "exec", "--socket", daemon.sock, "--cwd", files.repo, "hi"},
      files.repo);
  CAPTURE(run.stderr_text);
  CHECK(run.exit_code == 0);
  CHECK(files.Hits() == "operator\n");
}

TEST_CASE("Relative --hooks: an agent task's cwd does not move the file") {
  TwoHooksFiles files;

  const auto run = files.Run(
      {"--mode", "agents", "--no-mcp", "--hooks", "hooks.json"}, files.ops,
      R"({"id":"a","prompt":"hi","cwd":")" + files.repo + "\"}\n");
  CAPTURE(run.stderr_text);
  CHECK(run.exit_code == 0);
  CHECK(files.Hits() == "operator\n");
}

TEST_CASE("Relative --hooks: resuming a session from another directory") {
  TwoHooksFiles files;
  // PIKE_WORKSPACE would override the directory each run starts in.
  auto env = files.Env();
  std::erase_if(env, [](const std::string& kv) {
    return kv.starts_with("PIKE_WORKSPACE=");
  });

  const auto first = RunPikeOnLoop(
      files.loop, {"-p", "--no-mcp", "--no-hooks", "hi"}, env, files.repo);
  CAPTURE(first.stderr_text);
  REQUIRE(first.exit_code == 0);
  std::string session;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator{files.cli.Root()}) {
    if (entry.path().extension() == ".jsonl") session = entry.path().string();
  }
  REQUIRE_FALSE(session.empty());

  const auto resumed = RunPikeOnLoop(files.loop,
                                     {"-p", "--no-mcp", "--hooks", "hooks.json",
                                      "--session", session, "again"},
                                     env, files.ops);
  CAPTURE(resumed.stderr_text);
  CHECK(resumed.exit_code == 0);
  CHECK(files.Hits() == "operator\n");
}

TEST_CASE("Relative --cwd: daemon exec means the caller's directory") {
  TwoHooksFiles files;
  CreateDirectories(files.ops + "/work");
  CreateDirectories(files.repo + "/work");
  DaemonProcess daemon{files, files.repo, {}};

  const auto run = files.Run({"daemon", "exec", "--socket", daemon.sock,
                              "--key", "k", "--cwd", "work", "hi"},
                             files.ops);
  CAPTURE(run.stderr_text);
  CHECK(run.exit_code == 0);
  const auto sessions = files.Run(
      {"daemon", "sessions", "--socket", daemon.sock, "--json"}, files.ops);
  CheckHas(sessions.stdout_text, files.ops + "/work\"");
}
