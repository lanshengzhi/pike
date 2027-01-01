#include "ProcTestHelpers.hpp"
#include "TestPaths.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"

#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;

std::map<std::string, std::string> ReadKeyValues(const std::string& path) {
  std::map<std::string, std::string> out;
  const std::string text = ReadFileOrEmpty(path);
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    const std::string line = text.substr(
        pos, nl == std::string::npos ? std::string::npos : nl - pos);
    pos = nl == std::string::npos ? text.size() : nl + 1;
    const std::size_t eq = line.find('=');
    if (eq != std::string::npos) out[line.substr(0, eq)] = line.substr(eq + 1);
  }
  return out;
}

long ReadLong(const std::string& s) {
  return std::strtol(s.c_str(), nullptr, 10);
}

bool ProcessTerminated(long pid) {
  if (pid <= 1) return false;
  const std::string stat =
      ReadFileOrEmpty("/proc/" + std::to_string(pid) + "/stat");
  if (stat.empty()) return true;
  // Zombie means terminated and awaiting reaping by init; no longer running.
  const std::size_t rp = stat.rfind(')');
  return rp != std::string::npos && rp + 2 < stat.size() && stat[rp + 2] == 'Z';
}

bool RunnerPathExists(const std::string& path) {
  std::error_code ec;
  return std::filesystem::exists(path, ec) && !ec;
}

bool HasStatusLine(const std::string& output, const std::string& status,
                   const std::string& case_name) {
  const std::string expected = status + ": " + case_name;
  std::size_t pos = 0;
  while (pos <= output.size()) {
    const std::size_t nl = output.find('\n', pos);
    const std::string line = output.substr(
        pos, nl == std::string::npos ? std::string::npos : nl - pos);
    if (line == expected) return true;
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return false;
}

struct FixtureRun {
  std::unique_ptr<TempDir> sandbox;
  ProcDriver::Outcome outcome;

  [[nodiscard]] std::string ObserveDir() const {
    return sandbox->Path() + "/observe";
  }
  [[nodiscard]] std::string Observe(const std::string& name) const {
    return ReadFileOrEmpty(ObserveDir() + "/" + name);
  }
  [[nodiscard]] bool ObservedExists(const std::string& name) const {
    return RunnerPathExists(ObserveDir() + "/" + name);
  }
  [[nodiscard]] std::string CombinedOutput() const {
    return outcome.stdout_data + "\n" + outcome.stderr_data;
  }
};

FixtureRun RunCheckOnFixture(
    const std::string& jobs, const std::vector<std::string>& extra_args,
    const std::vector<std::pair<std::string, std::string>>& extra_env = {}) {
  EventLoop loop;
  ProcDriver driver{loop};

  auto sandbox = std::make_unique<TempDir>();
  const std::string root = sandbox->Path();
  const std::string observe = root + "/observe";
  const std::string tmp = root + "/tmp";
  std::error_code ec;
  std::filesystem::create_directories(root + "/scripts", ec);
  std::filesystem::create_directories(root + "/bin", ec);
  std::filesystem::create_directories(root + "/build", ec);
  std::filesystem::create_directories(observe, ec);
  std::filesystem::create_directories(tmp, ec);

  WriteFile(root + "/scripts/check.sh", ReadFileOrEmpty(CheckScriptPath()));
  WriteFile(root + "/bin/cmake", "#!/usr/bin/env bash\nexit 0\n");
  WriteFile(root + "/build/build.ninja", "");
  REQUIRE(::chmod((root + "/scripts/check.sh").c_str(), 0755) == 0);
  REQUIRE(::chmod((root + "/bin/cmake").c_str(), 0755) == 0);
  std::filesystem::create_symlink(RunnerFixtureBin(),
                                  root + "/build/pike_tests", ec);
  REQUIRE_FALSE(ec);

  const char* path_env = std::getenv("PATH");
  ProcDriver::SpawnConfig cfg;
  cfg.working_directory = root;
  cfg.deadline = EventLoop::Now() + 60s;
  cfg.termination_grace = 500ms;
  cfg.max_output_bytes = 8u << 20;
  cfg.env_set = {
      {"PATH",
       root + "/bin:" + (path_env != nullptr ? path_env : "/usr/bin:/bin")},
      {"PIKE_BUILD_DIR", root + "/build"},
      {"PIKE_SKIP_LINT", "1"},
      {"PIKE_TEST_JOBS", jobs},
      {"PIKE_RUNNER_FIXTURE_OBSERVE_DIR", observe},
      {"TMPDIR", tmp},
  };
  for (const auto& [k, v] : extra_env) cfg.env_set.emplace_back(k, v);
  cfg.env_unset = {"PIKE_TEST_TMPDIR", "PIKE_TEST_STATS_FILE",
                   "PIKE_TEST_JOURNAL_FILE", "PIKE_TEST_CASE_LIST_FILE",
                   "PIKE_TEST_CLEANUP_DIRS_FILE"};

  std::vector<std::string> argv{root + "/scripts/check.sh"};
  for (const auto& a : extra_args) argv.push_back(a);
  FixtureRun run{std::move(sandbox), RunCmd(loop, driver, std::move(argv),
                                            std::move(cfg), {}, 90s)};
  return run;
}

void VerifyRequireRestarts(const std::string& jobs) {
  FixtureRun run = RunCheckOnFixture(jobs, {});
  const std::string output = run.CombinedOutput();
  INFO(output);

  // The suite contains real failures (CHECK in 02, REQUIRE in 03), so check.sh
  // must still exit non-zero after running the later cases.
  REQUIRE(run.outcome.reason == ProcDriver::ExitReason::kExited);
  CHECK(run.outcome.exit_code != 0);

  // Every case is named with its status; later cases ran and passed.
  CHECK(HasStatusLine(output, "passed", "runner fixture 01 before"));
  CHECK(HasStatusLine(output, "failed", "runner fixture 02 check"));
  CHECK(HasStatusLine(output, "failed", "runner fixture 03 require"));
  CHECK(HasStatusLine(output, "passed", "runner fixture 04 after one"));
  CHECK(HasStatusLine(output, "passed", "runner fixture 05 after two"));
  CHECK_FALSE(HasStatusLine(output, "not run", "runner fixture 04 after one"));
  CHECK_FALSE(HasStatusLine(output, "not run", "runner fixture 05 after two"));

  // Failed REQUIRE reported file, line, expression, and values.
  const auto state = ReadKeyValues(run.ObserveDir() + "/ended_state");
  const std::string require_line = run.Observe("require_line");
  REQUIRE_FALSE(require_line.empty());
  CHECK(output.find("RunnerFixture.cpp") != std::string::npos);
  CHECK(output.find(require_line) != std::string::npos);
  CHECK(output.find("two_plus_two == 5") != std::string::npos);
  CHECK(output.find("4 == 5") != std::string::npos);

  // CHECK let its test continue in the original process; REQUIRE did not.
  CHECK(run.ObservedExists("check_continued"));
  CHECK_FALSE(run.ObservedExists("after_require"));
  CHECK(run.ObservedExists("case_04_ran"));
  CHECK(run.ObservedExists("case_05_ran"));

  const std::string pid1 = run.Observe("case_01_pid");
  const std::string pid2 = run.Observe("case_02_pid");
  const std::string pid3 = run.Observe("case_03_pid");
  const std::string pid4 = run.Observe("case_04_pid");
  const std::string pid5 = run.Observe("case_05_pid");
  CHECK_FALSE(pid1.empty());
  CHECK(pid1 == pid2);
  CHECK(pid2 == pid3);
  CHECK_FALSE(pid4.empty());
  CHECK(pid4 == pid5);
  CHECK(pid4 != pid3);

  // Runner removed the ended test's temporary directories (including read-only
  // subdirs and explicit external dirs) and all descendant processes (including
  // orphaned setsid() grandchildren).
  CHECK_FALSE(run.ObservedExists("chmod_failed"));
  CHECK(state.count("temp_dir") == 1);
  CHECK(state.count("ext_temp_dir") == 1);
  CHECK(state.count("child_pid") == 1);
  CHECK(state.count("grandchild_pid") == 1);
  if (state.count("temp_dir") == 1)
    CHECK_FALSE(RunnerPathExists(state.at("temp_dir")));
  if (state.count("ext_temp_dir") == 1)
    CHECK_FALSE(RunnerPathExists(state.at("ext_temp_dir")));
  if (state.count("tmp_env") == 1)
    CHECK_FALSE(RunnerPathExists(state.at("tmp_env")));
  if (state.count("child_pid") == 1)
    CHECK(ProcessTerminated(ReadLong(state.at("child_pid"))));
  if (state.count("grandchild_pid") == 1)
    CHECK(ProcessTerminated(ReadLong(state.at("grandchild_pid"))));
}

}  // namespace

TEST_CASE("Check script runs remaining cases after a failed REQUIRE") {
  SUBCASE("single test process at a time") { VerifyRequireRestarts("1"); }
  SUBCASE("parallel job pool") { VerifyRequireRestarts("4"); }
}

TEST_CASE("Check script keeps a failed CHECK non-fatal in one process") {
  FixtureRun run = RunCheckOnFixture(
      "1", {"-tc=runner fixture 01*,runner fixture 02*,runner fixture 04*"});
  const std::string output = run.CombinedOutput();
  INFO(output);

  REQUIRE(run.outcome.reason == ProcDriver::ExitReason::kExited);
  CHECK(run.outcome.exit_code != 0);

  CHECK(HasStatusLine(output, "passed", "runner fixture 01 before"));
  CHECK(HasStatusLine(output, "failed", "runner fixture 02 check"));
  CHECK(HasStatusLine(output, "passed", "runner fixture 04 after one"));
  CHECK(output.find("runner fixture 03 require") == std::string::npos);

  CHECK(run.ObservedExists("check_continued"));
  CHECK_FALSE(run.ObservedExists("after_require"));
  const std::string pid1 = run.Observe("case_01_pid");
  const std::string pid2 = run.Observe("case_02_pid");
  const std::string pid4 = run.Observe("case_04_pid");
  CHECK_FALSE(pid1.empty());
  CHECK(pid1 == pid2);
  CHECK(pid2 == pid4);
}

TEST_CASE("Check script reports the same cases on a clean suite") {
  FixtureRun run = RunCheckOnFixture(
      "1", {"-tc=runner fixture 01*,runner fixture 04*,runner fixture 05*"});
  const std::string output = run.CombinedOutput();
  INFO(output);

  REQUIRE(run.outcome.reason == ProcDriver::ExitReason::kExited);
  CHECK(run.outcome.exit_code == 0);
  CHECK(run.outcome.stdout_data.find(
            "PASS: pike_tests (3/3 test cases, 3/3 assertions)") !=
        std::string::npos);

  // Clean suites stay quiet: no per-case status dump on stderr.
  CHECK(run.outcome.stderr_data.find("Test case statuses:") ==
        std::string::npos);
  CHECK(run.outcome.stderr_data.find("passed: runner fixture") ==
        std::string::npos);

  const std::string pid1 = run.Observe("case_01_pid");
  const std::string pid4 = run.Observe("case_04_pid");
  const std::string pid5 = run.Observe("case_05_pid");
  CHECK_FALSE(pid1.empty());
  CHECK(pid1 == pid4);
  CHECK(pid4 == pid5);
}

TEST_CASE("TempDir registers only paths outside PIKE_TEST_TMPDIR") {
  TempDir root;
  const std::string sidecar = root.Path() + "/cleanup-dirs";
  ScopedEnv env_tmp("PIKE_TEST_TMPDIR", root.Path());
  ScopedEnv env_cleanup("PIKE_TEST_CLEANUP_DIRS_FILE", sidecar);
  ScopedEnv env_tmpdir("TMPDIR", root.Path());

  std::string ext_path;
  {
    TempDir inside;
    TempDir outside{"/var/tmp/pike-ext-reg-XXXXXX"};
    REQUIRE_FALSE(inside.Path().empty());
    REQUIRE_FALSE(outside.Path().empty());
    ext_path = outside.Path();
  }
  const std::string recorded = ReadFileOrEmpty(sidecar);
  CHECK(recorded == ext_path + "\n");
}

TEST_CASE("Out-of-test REQUIRE reports file, line, values and exits 86") {
  FixtureRun run = RunCheckOnFixture(
      "1", {}, {{"PIKE_RUNNER_FIXTURE_OUT_OF_TEST_REQUIRE", "1"}});
  const std::string output = run.CombinedOutput();
  INFO(output);

  REQUIRE(run.outcome.reason == ProcDriver::ExitReason::kExited);
  CHECK(run.outcome.exit_code == 86);
  const std::string line = run.Observe("oot_require_line");
  REQUIRE_FALSE(line.empty());
  CHECK(output.find("RunnerFixture.cpp:" + line) != std::string::npos);
  CHECK(output.find("oot_lhs == 7") != std::string::npos);
  CHECK(output.find("6 == 7") != std::string::npos);
}
