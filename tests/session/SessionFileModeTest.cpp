#include "PikeE2ERunner.hpp"
#include "TestUtils.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <vector>

namespace {

using namespace pike::test;

class UmaskScope {
 public:
  explicit UmaskScope(mode_t mask) noexcept : previous_(::umask(mask)) {}
  ~UmaskScope() { (void)::umask(previous_); }
  UmaskScope(const UmaskScope&) = delete;
  UmaskScope& operator=(const UmaskScope&) = delete;

 private:
  mode_t previous_{};
};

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

  {
    const UmaskScope zero_umask{0};
    const auto first = RunPike(
        {"-p", "--no-mcp", "--no-hooks", "first session prompt"}, env, ws);
    CAPTURE(first.stderr_text);
    REQUIRE(first.exit_code == 0);
    CHECK(first.stderr_text.empty());
  }
  const auto first_files = JsonlFiles(sessions);
  REQUIRE(first_files.size() == 1U);
  CHECK(ModeOf(first_files.front()) == 0600);

  // Ordinary append/reopen keeps working and the existing file stays private.
  {
    const UmaskScope zero_umask{0};
    const auto second =
        RunPike({"-p", "-c", "--no-mcp", "--no-hooks", "second session prompt"},
                env, ws);
    CAPTURE(second.stderr_text);
    REQUIRE(second.exit_code == 0);
    CHECK(second.stderr_text.empty());
  }
  const auto second_files = JsonlFiles(sessions);
  REQUIRE(second_files.size() == 1U);
  CHECK(second_files.front() == first_files.front());
  CHECK(ModeOf(second_files.front()) == 0600);
}
