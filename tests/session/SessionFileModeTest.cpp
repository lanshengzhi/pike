#include "ProcTestHelpers.hpp"
#include "TestLauncher.hpp"
#include "TestUtils.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"

#include <chrono>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike::test;

pike::ProcDriver::Outcome RunLaunchedPike(const std::vector<std::string>& args,
                                          const std::vector<std::string>& env,
                                          const std::string& cwd) {
  pike::EventLoop loop;
  pike::ProcDriver procs{loop};
  std::vector<std::string> argv{TestLauncherBin(), "--umask-zero", PikeBin()};
  argv.insert(argv.end(), args.begin(), args.end());
  pike::ProcDriver::SpawnConfig cfg;
  cfg.working_directory = cwd;
  cfg.deadline = pike::EventLoop::Now() + 10s;
  cfg.termination_grace = 200ms;
  for (const std::string& entry : env) {
    const std::size_t eq = entry.find('=');
    REQUIRE(eq != std::string::npos);
    cfg.env_set.emplace_back(entry.substr(0, eq), entry.substr(eq + 1U));
  }
  return RunCmd(loop, procs, std::move(argv), std::move(cfg), {}, 10s);
}

std::vector<std::string> JsonlFiles(const std::string& dir) {
  std::vector<std::string> files;
  std::error_code ec;
  std::filesystem::recursive_directory_iterator it(std::filesystem::path{dir},
                                                   ec);
  if (ec) {
    return files;
  }
  for (const auto end = std::filesystem::recursive_directory_iterator{};
       it != end; it.increment(ec)) {
    if (ec) {
      break;
    }
    if (it->is_regular_file(ec) && !ec && it->path().extension() == ".jsonl") {
      files.push_back(it->path().string());
    }
  }
  return files;
}

mode_t ModeOf(const std::string& path) {
  struct stat st{};
  REQUIRE(::stat(path.c_str(), &st) == 0);
  return static_cast<mode_t>(st.st_mode & 0777);
}

}  // namespace

TEST_CASE("Session files are created with private mode") {
  TempDir root;
  const std::string ws = root.Path() + "/ws";
  const std::string sessions = root.Path() + "/sessions";
  const std::string home = root.Path() + "/home";
  const std::string config = root.Path() + "/config";
  const std::string data = root.Path() + "/data";
  const std::string state = root.Path() + "/state";
  for (const std::string& dir : {ws, home, config, data, state}) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
  }
  const std::vector<std::string> env{
      "HOME=" + home,
      "PIKE_CONFIG_DIR=" + config,
      "PIKE_DATA_DIR=" + data,
      "PIKE_STATE_DIR=" + state,
      "PIKE_SESSION_DIR=" + sessions,
      "PIKE_PROVIDER=mock",
      "PIKE_MOCK_SSE=" + HelloFixturePath(),
  };

  const auto first = RunLaunchedPike(
      {"-p", "--no-mcp", "--no-hooks", "first session prompt"}, env, ws);
  CAPTURE(first.stderr_data);
  REQUIRE(first.reason == pike::ProcDriver::ExitReason::kExited);
  REQUIRE(first.exit_code == 0);
  CHECK(first.stderr_data.empty());
  const auto first_files = JsonlFiles(sessions);
  REQUIRE(first_files.size() == 1U);
  CHECK(ModeOf(first_files.front()) == 0600);

  // Ordinary append/reopen keeps working and the existing file stays private.
  const auto second = RunLaunchedPike(
      {"-p", "-c", "--no-mcp", "--no-hooks", "second session prompt"}, env, ws);
  CAPTURE(second.stderr_data);
  REQUIRE(second.reason == pike::ProcDriver::ExitReason::kExited);
  REQUIRE(second.exit_code == 0);
  CHECK(second.stderr_data.empty());
  const auto second_files = JsonlFiles(sessions);
  REQUIRE(second_files.size() == 1U);
  CHECK(second_files.front() == first_files.front());
  CHECK(ModeOf(second_files.front()) == 0600);
}
