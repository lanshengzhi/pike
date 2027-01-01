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
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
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
  if (made != nullptr) {
    const std::string ro_dir = std::string(made) + "/ro-subdir";
    if (::mkdir(ro_dir.c_str(), 0700) == 0) {
      const std::string ro_file = ro_dir + "/locked.txt";
      if (std::FILE* rf = std::fopen(ro_file.c_str(), "wb")) {
        std::fputs("locked", rf);
        std::fclose(rf);
      }
      if (::chmod(ro_dir.c_str(), 0500) != 0)
        WriteObserved("chmod_failed", "1");
    }
  }

  std::string ext_pattern = "/var/tmp/pike-fixture-ext-XXXXXX";
  const char* ext_made = ::mkdtemp(ext_pattern.data());
  if (ext_made != nullptr) {
    if (const char* cleanup_file = std::getenv("PIKE_TEST_CLEANUP_DIRS_FILE");
        cleanup_file != nullptr && *cleanup_file != '\0') {
      const int cfd =
          ::open(cleanup_file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
      if (cfd >= 0) {
        const std::string line = std::string(ext_made) + "\n";
        pike::test::WriteFdAll(cfd, line);
        ::close(cfd);
      }
    }
  }

  ::pid_t child = ::fork();
  if (child == 0) {
    ::execl("/bin/sleep", "sleep", "300", static_cast<char*>(nullptr));
    _exit(127);
  }

  // Spawn an orphaned grandchild in its own session (setsid) so bare killpg
  // on the test process group cannot reach it.
  long long grandchild_pid = 0;
  int pfd[2]{-1, -1};
  if (::pipe(pfd) == 0) {
    const ::pid_t mid = ::fork();
    if (mid == 0) {
      ::close(pfd[0]);
      const ::pid_t gc = ::fork();
      if (gc == 0) {
        ::close(pfd[1]);
        ::setsid();
        ::execl("/bin/sleep", "sleep", "300", static_cast<char*>(nullptr));
        _exit(127);
      }
      const std::string gc_str =
          std::to_string(static_cast<long long>(gc)) + "\n";
      pike::test::WriteFdAll(pfd[1], gc_str);
      ::close(pfd[1]);
      _exit(0);
    }
    ::close(pfd[1]);
    char buf[64]{};
    const ssize_t n = ::read(pfd[0], buf, sizeof(buf) - 1);
    ::close(pfd[0]);
    (void)::waitpid(mid, nullptr, 0);
    if (n > 0) grandchild_pid = std::strtoll(buf, nullptr, 10);
  }

  const int two_plus_two = 2 + 2;
  std::string state =
      "temp_dir=" + std::string(made != nullptr ? made : "") + "\n" +
      "ext_temp_dir=" + std::string(ext_made != nullptr ? ext_made : "") +
      "\n" + "tmp_env=" + base + "\n" +
      "child_pid=" + std::to_string(static_cast<long long>(child)) + "\n" +
      "grandchild_pid=" + std::to_string(grandchild_pid) + "\n" +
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
  context.setAsDefaultForAssertsOutOfTestCases();
  context.applyCommandLine(argc, argv);
  if (const char* oot = std::getenv("PIKE_RUNNER_FIXTURE_OUT_OF_TEST_REQUIRE");
      oot != nullptr && *oot != '\0') {
    const int oot_lhs = 6;
    WriteObserved("oot_require_line", std::to_string(__LINE__ + 1));
    REQUIRE(oot_lhs == 7);
  }
  const int rc = context.run();
  pike::test::CleanupProcessTempDir(process_tmp);
  return rc;
}
