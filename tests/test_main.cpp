#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "TestPaths.hpp"
#include "pike/tools/CodemodeWorker.hpp"

#include <csignal>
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
  };
  for (const char* v : kVars) ::unsetenv(v);
}

}  // namespace

namespace pike::test {

const char* PikeBin() noexcept { return PIKE_E2E_PIKE_BIN; }
const char* TestFixtureDir() noexcept { return PIKE_TEST_FIXTURE_DIR; }
const char* FakeMcpServerBin() noexcept { return PIKE_FAKE_MCP_SERVER_BIN; }

}  // namespace pike::test

int main(int argc, char** argv) {
  if (pike::tools::IsCodemodeWorkerInvocation(argc, argv)) {
    return pike::tools::RunCodemodeWorkerProcess();
  }
  ScrubAmbientEnv();
  // Non-interactive subshells (e.g. agent runners) often inherit SIGHUP as
  // SIG_IGN; restore SIG_DFL so PTY hangup E2E tests observe normal delivery.
  std::signal(SIGHUP, SIG_DFL);
  doctest::Context context;
  context.applyCommandLine(argc, argv);
  return context.run();
}
