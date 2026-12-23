#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "TestPaths.hpp"
#include "TestUtils.hpp"
#include "pike/tools/CodemodeWorker.hpp"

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
      "XDG_CONFIG_HOME",
      "XDG_DATA_HOME",
      "XDG_STATE_HOME",
  };
  for (const char* v : kVars) ::unsetenv(v);
}

// Reports what a test run actually verified to scripts/check.sh, which fails on
// zero cases or zero assertions. doctest itself exits 0 for both, and its
// console output depends on flags such as -q and --reporters. Doctest only
// calls test_run_end for real runs, never for --count or --list-* queries.
struct RunStatsListener : doctest::IReporter {
  explicit RunStatsListener(const doctest::ContextOptions&) {}

  // doctest counts filter matches before applying --first/--last. Count
  // started cases instead, excluding re-entry for additional subcases.
  unsigned started{0};
  void test_case_start(const doctest::TestCaseData&) override { ++started; }

  void test_run_end(const doctest::TestRunStats& stats) override {
    const char* path = std::getenv("PIKE_TEST_STATS_FILE");
    if (path == nullptr) return;
    // Appended because check.sh shards one run across several processes.
    std::FILE* file = std::fopen(path, "a");
    if (file == nullptr) return;
    std::fprintf(file, "%u %u %d %d\n", started, stats.numTestCasesFailed,
                 stats.numAsserts, stats.numAssertsFailed);
    std::fclose(file);
  }

  void report_query(const doctest::QueryData&) override {}
  void test_run_start() override {}
  void test_case_reenter(const doctest::TestCaseData&) override {}
  void test_case_end(const doctest::CurrentTestCaseStats&) override {}
  void test_case_exception(const doctest::TestCaseException&) override {}
  void subcase_start(const doctest::SubcaseSignature&) override {}
  void subcase_end() override {}
  void log_assert(const doctest::AssertData&) override {}
  void log_message(const doctest::MessageData&) override {}
  void test_case_skipped(const doctest::TestCaseData&) override {}
};

DOCTEST_REGISTER_LISTENER("pike-run-stats", 1, RunStatsListener);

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
  // A test that sets no HOME of its own must not read the developer's
  // ~/.config/pike.
  const pike::test::TempDir home{"/tmp/pike-test-home-XXXXXX"};
  ::setenv("HOME", home.Path().c_str(), 1);
  // Non-interactive subshells (e.g. agent runners) often inherit SIGHUP as
  // SIG_IGN; restore SIG_DFL so PTY hangup E2E tests observe normal delivery.
  std::signal(SIGHUP, SIG_DFL);
  doctest::Context context;
  context.applyCommandLine(argc, argv);
  return context.run();
}
