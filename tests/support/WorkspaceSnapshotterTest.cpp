#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Task.hpp"
#include "pike/support/WorkspaceSnapshotter.hpp"

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>

namespace {

namespace fs = std::filesystem;

struct SnapTempDir {
  fs::path path{};
  SnapTempDir() {
    std::error_code ec;
    path = fs::temp_directory_path(ec) /
           ("pike_snap_test_" +
            std::to_string(pike::EventLoop::Now().time_since_epoch().count()));
    (void)fs::create_directories(path, ec);
  }
  ~SnapTempDir() {
    std::error_code ec;
    (void)fs::remove_all(path, ec);
  }
  SnapTempDir(const SnapTempDir&) = delete;
  SnapTempDir& operator=(const SnapTempDir&) = delete;
  SnapTempDir(SnapTempDir&&) = delete;
  SnapTempDir& operator=(SnapTempDir&&) = delete;
};

void WriteTextFile(const fs::path& p, const std::string& content) {
  std::error_code ec;
  (void)fs::create_directories(p.parent_path(), ec);
  std::ofstream out{p, std::ios::binary | std::ios::trunc};
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string ReadTextFile(const fs::path& p) {
  std::ifstream in{p, std::ios::binary};
  return std::string{std::istreambuf_iterator<char>{in},
                     std::istreambuf_iterator<char>{}};
}

std::string RunCmdSync(pike::EventLoop& loop, pike::ProcDriver& driver,
                       const fs::path& cwd, std::vector<std::string> argv) {
  pike::ProcDriver::SpawnConfig cfg{};
  cfg.working_directory = cwd.string();
  pike::ProcDriver::Outcome out{};
  auto op = driver.Spawn(
      std::move(argv), std::move(cfg), nullptr,
      [&](pike::OpId, const pike::ProcDriver::Outcome& o) { out = o; });
  REQUIRE(op.has_value());
  REQUIRE(loop.RunUntil(*op, loop.Now() + pike::EventLoop::Milliseconds{5000})
              .has_value());
  REQUIRE(out.exit_code == 0);
  return out.stdout_data;
}

template <typename T>
T RunTaskSync(pike::EventLoop& loop, pike::Task<T> task) {
  std::optional<T> holder{};
  auto wrapper = [](pike::Task<T> inner,
                    std::optional<T>& out) -> pike::Task<void> {
    out = co_await std::move(inner);
  };
  pike::AsyncOp op = pike::StartTask(loop, wrapper(std::move(task), holder));
  REQUIRE(
      loop.RunUntil(op.op, loop.Now() + pike::EventLoop::Milliseconds{10000})
          .has_value());
  REQUIRE(holder.has_value());
  return std::move(*holder);
}

}  // namespace

TEST_CASE(
    "WorkspaceSnapshotter: captures and restores workspace via shadow "
    "GIT_INDEX_FILE without touching .git/index or HEAD") {
  SnapTempDir tmp;
  const fs::path repo = tmp.path / "repo";
  const fs::path snaps = tmp.path / "snapshots";
  const fs::path non_git = tmp.path / "plain_dir";
  std::error_code ec;
  (void)fs::create_directories(repo, ec);
  (void)fs::create_directories(non_git, ec);

  pike::EventLoop loop;
  pike::ProcDriver driver{loop};

  // Outside a git worktree returns std::nullopt cleanly.
  {
    pike::WorkspaceSnapshotter plain_snap{loop, driver, non_git.string(),
                                          snaps.string()};
    auto res = RunTaskSync(loop, plain_snap.CaptureTree());
    REQUIRE(res.has_value());
    CHECK(!res->has_value());
  }

  // Initialize git repo with an initial commit AND a staged-only modification
  // in the real `.git/index` so we can prove `.git/index` and `HEAD` stay
  // untouched!
  (void)RunCmdSync(loop, driver, repo, {"git", "init"});
  (void)RunCmdSync(loop, driver, repo,
                   {"git", "config", "user.email", "test@pike.dev"});
  (void)RunCmdSync(loop, driver, repo, {"git", "config", "user.name", "Pike"});
  WriteTextFile(repo / ".gitignore", "ignored_build/\n");
  WriteTextFile(repo / "tracked.txt", "version-1\n");
  (void)RunCmdSync(loop, driver, repo,
                   {"git", "add", ".gitignore", "tracked.txt"});
  (void)RunCmdSync(loop, driver, repo, {"git", "commit", "-m", "init"});

  const std::string head_before =
      RunCmdSync(loop, driver, repo, {"git", "rev-parse", "HEAD"});
  const std::string real_index_before = ReadTextFile(repo / ".git" / "index");

  // Create an untracked non-ignored file and an ignored file before snapshot
  // T0.
  WriteTextFile(repo / "untracked_keep.txt", "keep-me\n");
  WriteTextFile(repo / "ignored_build" / "artifact.o", "binary-cache\n");

  pike::WorkspaceSnapshotter snapshotter{loop, driver, repo.string(),
                                         snaps.string()};
  auto snap0 = RunTaskSync(loop, snapshotter.CaptureTree());
  REQUIRE(snap0.has_value());
  REQUIRE(snap0->has_value());
  const std::string tree0 = **snap0;
  CHECK(tree0.size() == 40);

  // Verify `.git/index` and `HEAD` were NOT touched by CaptureTree!
  CHECK(ReadTextFile(repo / ".git" / "index") == real_index_before);
  CHECK(RunCmdSync(loop, driver, repo, {"git", "rev-parse", "HEAD"}) ==
        head_before);

  // Mutate workspace: modify tracked.txt, delete untracked_keep.txt, add new
  // untracked file.
  WriteTextFile(repo / "tracked.txt", "corrupted-version-2\n");
  (void)fs::remove(repo / "untracked_keep.txt", ec);
  WriteTextFile(repo / "new_dir" / "added_later.txt", "should-disappear\n");

  // Restore T0!
  auto restored = RunTaskSync(loop, snapshotter.RestoreTree(tree0));
  REQUIRE(restored.has_value());

  CHECK(ReadTextFile(repo / "tracked.txt") == "version-1\n");
  CHECK(ReadTextFile(repo / "untracked_keep.txt") == "keep-me\n");
  CHECK(!fs::exists(repo / "new_dir" / "added_later.txt", ec));
  CHECK(!fs::exists(repo / "new_dir", ec));
  // Gitignored build directory must survive rollback!
  CHECK(ReadTextFile(repo / "ignored_build" / "artifact.o") ==
        "binary-cache\n");
  // Real `.git/index` and `HEAD` must STILL be byte-for-byte identical!
  CHECK(ReadTextFile(repo / ".git" / "index") == real_index_before);
  CHECK(RunCmdSync(loop, driver, repo, {"git", "rev-parse", "HEAD"}) ==
        head_before);
}
