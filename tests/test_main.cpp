#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "TestPaths.hpp"
#include "TestRunnerSupport.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/tools/CodemodeWorker.hpp"

#include <unistd.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>

namespace {

// Ambient provider/session environment (e.g. a developer's exported
// PIKE_PROVIDER) must never leak into in-process tests: the daemon and
// ModelRuntime resolve these variables against each test's isolated config,
// which makes tests fail on any machine whose shell exports them. Mirrors
// the env_unset list PikeE2ERunner applies to spawned pike processes.
void ScrubAmbientEnv() {
  static constexpr const char* kVars[] = {
      "ANTHROPIC_API_KEY",
      "OPENAI_API_KEY",
      "GEMINI_API_KEY",
      "GOOGLE_API_KEY",
      "OPENROUTER_API_KEY",
      "PIKE_PROVIDER",
      "PIKE_MODEL",
      "PIKE_OFFLINE",
      "PIKE_MCP_CONFIG",
      "PIKE_WORKSPACE",
      "PIKE_CONFIG_DIR",
      "PIKE_DATA_DIR",
      "PIKE_STATE_DIR",
      "PIKE_SESSION_DIR",
      "PIKE_MOCK_SSE",
      "PIKE_MOCK_SSE_DIR",
      "PIKE_MOCK_CAPTURE_DIR",
      "PIKE_MOCK_MODELS",
      "PIKE_MOCK_ERROR",
      "PIKE_RECOVERY_MAX_RETRIES",
      "PIKE_TEST_WORKER_FRAMES",
      "PIKE_TEST_WORKER_LINGER",
      "XDG_CONFIG_HOME",
      "XDG_DATA_HOME",
      "XDG_STATE_HOME",
  };
  for (const char* v : kVars) ::unsetenv(v);
}

}  // namespace

namespace pike::test {

const char* PikeBin() noexcept { return PIKE_E2E_PIKE_BIN; }
const char* TestFixtureDir() noexcept { return PIKE_TEST_FIXTURE_DIR; }
const char* FakeMcpServerBin() noexcept { return PIKE_FAKE_MCP_SERVER_BIN; }
const char* RunnerFixtureBin() noexcept { return PIKE_RUNNER_FIXTURE_BIN; }
const char* CheckScriptPath() noexcept { return PIKE_CHECK_SH_PATH; }

}  // namespace pike::test

int main(int argc, char** argv) {
  if (pike::tools::IsCodemodeWorkerInvocation(argc, argv)) {
    if (const char* path = std::getenv("PIKE_TEST_WORKER_FRAMES")) {
      const auto frames = pike::ReadFileToString(path);
      if (!frames) return 1;
      // Consume the start frame before sending the scripted Worker transcript.
      int byte = std::getchar();
      while (byte != '\n' && byte != EOF) byte = std::getchar();
      if (byte == EOF || !pike::WriteAllFd(STDOUT_FILENO, *frames)) return 1;
      while (std::getchar() != EOF) {
      }
      // A completed Worker can remain alive after the parent closes stdin.
      if (std::getenv("PIKE_TEST_WORKER_LINGER")) (void)::sleep(3);
      return 0;
    }
    return pike::tools::RunCodemodeWorkerProcess();
  }
  ScrubAmbientEnv();
  // Per-process TMPDIR and HOME: a test that sets no HOME of its own must not
  // read the developer's ~/.config/pike, and when a failed REQUIRE ends this
  // process without unwinding, check.sh removes this whole temp root.
  const pike::test::ProcessTempDir process_tmp =
      pike::test::SetupProcessTempDir();
  // Non-interactive subshells (e.g. agent runners) often inherit SIGHUP as
  // SIG_IGN; restore SIG_DFL so PTY hangup E2E tests observe normal delivery.
  std::signal(SIGHUP, SIG_DFL);
  doctest::Context context;
  context.setAssertHandler(&pike::test::HandleOutOfTestAssert);
  context.setAsDefaultForAssertsOutOfTestCases();
  context.applyCommandLine(argc, argv);
  const int rc = context.run();
  pike::test::CleanupProcessTempDir(process_tmp);
  return rc;
}
