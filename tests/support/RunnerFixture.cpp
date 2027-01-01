// Deliberately failing fixture suite for TestRunnerTest.cpp. Built as the
// standalone pike_runner_fixture executable (never linked into pike_tests) and
// driven through scripts/check.sh to verify REQUIRE process termination,
// restart of remaining cases, CHECK continuation, and runner cleanup.
#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "TestRunnerSupport.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/types.h>
#include <unistd.h>

namespace {

std::string ObserveDir() {
  const char* dir = std::getenv("PIKE_RUNNER_FIXTURE_OBSERVE_DIR");
  return dir != nullptr && *dir != '\0' ? dir : "/tmp";
}

void WriteObserved(const std::string& name, const std::string& content) {
  const std::string path = ObserveDir() + "/" + name;
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) return;
  std::fwrite(content.data(), 1, content.size(), f);
  std::fclose(f);
}

void RecordPid(const std::string& case_key) {
  const std::string pid = std::to_string(static_cast<long long>(::getpid()));
  WriteObserved(case_key + "_pid", pid);
  WriteObserved(case_key + "_ran", "1");
  std::printf("FIXTURE-RAN: %s pid=%s\n", case_key.c_str(), pid.c_str());
  std::fflush(stdout);
}

}  // namespace

TEST_CASE("runner fixture 01 before") {
  RecordPid("case_01");
  CHECK(1 + 1 == 2);
}

TEST_CASE("runner fixture 02 check") {
  RecordPid("case_02");
  CHECK(3 == 4);
  // A failed CHECK must let this code run and keep the same process alive.
  WriteObserved("check_continued", "yes");
  CHECK_EQ(2 + 2, 4);
}

TEST_CASE("runner fixture 03 require") {
  RecordPid("case_03");

  std::string base = "/tmp";
  if (const char* tmp = std::getenv("TMPDIR"); tmp != nullptr && *tmp != '\0')
    base = tmp;
  std::string pattern = base + "/fixture-leaked-tmp-XXXXXX";
  const char* made = ::mkdtemp(pattern.data());

  ::pid_t child = ::fork();
  if (child == 0) {
    ::execl("/bin/sleep", "sleep", "300", static_cast<char*>(nullptr));
    _exit(127);
  }

  const int two_plus_two = 2 + 2;
  std::string state = "temp_dir=" + std::string(made != nullptr ? made : "") +
                      "\n" + "tmp_env=" + base + "\n" + "child_pid=" +
                      std::to_string(static_cast<long long>(child)) + "\n" +
                      "require_file=" + __FILE__ + "\n";
  WriteObserved("ended_state", state);
  std::fflush(nullptr);

  WriteObserved("require_line", std::to_string(__LINE__ + 1));
  REQUIRE(two_plus_two == 5);

  // Broken-state code that must never run once REQUIRE ends the process. The
  // signal reproduces the L6 trial symptom (process dies, later cases unrun).
  WriteObserved("after_require", "reached");
  std::raise(SIGSEGV);
}

TEST_CASE("runner fixture 04 after one") {
  RecordPid("case_04");
  CHECK(4 > 3);
}

TEST_CASE("runner fixture 05 after two") {
  RecordPid("case_05");
  CHECK(std::string{"after"} == "after");
}

int main(int argc, char** argv) {
  const pike::test::ProcessTempDir process_tmp =
      pike::test::SetupProcessTempDir();
  doctest::Context context;
  context.setAssertHandler(&pike::test::HandleOutOfTestAssert);
  context.applyCommandLine(argc, argv);
  const int rc = context.run();
  pike::test::CleanupProcessTempDir(process_tmp);
  return rc;
}
