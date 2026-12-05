#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "TestPaths.hpp"
#include "pike/tools/CodemodeWorker.hpp"

#include <csignal>

namespace pike::test {

const char* PikeBin() noexcept { return PIKE_E2E_PIKE_BIN; }
const char* TestFixtureDir() noexcept { return PIKE_TEST_FIXTURE_DIR; }
const char* FakeMcpServerBin() noexcept { return PIKE_FAKE_MCP_SERVER_BIN; }

}  // namespace pike::test

int main(int argc, char** argv) {
  if (pike::tools::IsCodemodeWorkerInvocation(argc, argv)) {
    return pike::tools::RunCodemodeWorkerProcess();
  }
  // Non-interactive subshells (e.g. agent runners) often inherit SIGHUP as
  // SIG_IGN; restore SIG_DFL so PTY hangup E2E tests observe normal delivery.
  std::signal(SIGHUP, SIG_DFL);
  doctest::Context context;
  context.applyCommandLine(argc, argv);
  return context.run();
}
