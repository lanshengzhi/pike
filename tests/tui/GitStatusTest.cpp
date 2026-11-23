#include <doctest/doctest.h>

#include "GitStatus.hpp"
#include "pike/support/EventLoop.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {

class TempDir {
 public:
  explicit TempDir(const char* tmpl = "/tmp/pike-git-status-XXXXXX") {
    std::string buf{tmpl};
    if (char* created = ::mkdtemp(buf.data()); created != nullptr) {
      path_ = created;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] const std::string& Path() const noexcept { return path_; }

 private:
  std::string path_{};
};

bool WriteFile(const std::string& path, std::string_view content) {
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) {
    return false;
  }
  const std::size_t n = std::fwrite(content.data(), 1, content.size(), f);
  const int rc = std::fclose(f);
  return n == content.size() && rc == 0;
}

bool AtomicReplaceHead(const std::string& head_path, std::string_view content) {
  const std::string tmp = head_path + ".lock";
  if (!WriteFile(tmp, content)) {
    return false;
  }
  std::error_code ec;
  std::filesystem::rename(tmp, head_path, ec);
  return !ec;
}

}  // namespace

TEST_CASE(
    "GitStatus: FindGitPaths and ReadGitHeadBranch handle repos, worktrees, "
    "detached, reftable, and non-git") {
  TempDir root;
  REQUIRE(!root.Path().empty());

  SUBCASE("non-git directory returns nullopt") {
    const std::string plain = root.Path() + "/plain/sub";
    std::error_code ec;
    REQUIRE(std::filesystem::create_directories(plain, ec));
    CHECK_FALSE(pike::tui::FindGitPaths(plain).has_value());
  }

  SUBCASE("regular .git/HEAD branch and nested subdirectory walk") {
    const std::string repo = root.Path() + "/repo";
    const std::string nested = repo + "/a/b/c";
    std::error_code ec;
    REQUIRE(std::filesystem::create_directories(repo + "/.git", ec));
    REQUIRE(std::filesystem::create_directories(nested, ec));
    REQUIRE(WriteFile(repo + "/.git/HEAD", "ref: refs/heads/feat/slice-6\n"));

    const auto paths = pike::tui::FindGitPaths(nested);
    REQUIRE(paths.has_value());
    CHECK(paths->repo_dir == repo);
    CHECK(paths->common_git_dir == repo + "/.git");
    CHECK(paths->head_path == repo + "/.git/HEAD");

    const auto branch = pike::tui::ReadGitHeadBranch(*paths);
    REQUIRE(branch.has_value());
    CHECK(*branch == "feat/slice-6");
  }

  SUBCASE("detached HEAD resolves to 'detached'") {
    const std::string repo = root.Path() + "/detached";
    std::error_code ec;
    REQUIRE(std::filesystem::create_directories(repo + "/.git", ec));
    REQUIRE(WriteFile(repo + "/.git/HEAD",
                      "0123456789abcdef0123456789abcdef01234567\n"));

    const auto paths = pike::tui::FindGitPaths(repo);
    REQUIRE(paths.has_value());
    const auto branch = pike::tui::ReadGitHeadBranch(*paths);
    REQUIRE(branch.has_value());
    CHECK(*branch == "detached");
  }

  SUBCASE("worktree .git file resolves gitdir and commondir") {
    const std::string main_git = root.Path() + "/main-repo/.git";
    const std::string wt_gitdir = main_git + "/worktrees/wt-1";
    const std::string wt_dir = root.Path() + "/wt-1";
    std::error_code ec;
    REQUIRE(std::filesystem::create_directories(wt_gitdir, ec));
    REQUIRE(std::filesystem::create_directories(wt_dir + "/src", ec));
    REQUIRE(WriteFile(wt_gitdir + "/HEAD", "ref: refs/heads/wt-branch\n"));
    REQUIRE(WriteFile(wt_gitdir + "/commondir", "../..\n"));
    REQUIRE(WriteFile(wt_dir + "/.git", "gitdir: " + wt_gitdir + "\n"));

    const auto paths = pike::tui::FindGitPaths(wt_dir + "/src");
    REQUIRE(paths.has_value());
    CHECK(paths->repo_dir == wt_dir);
    CHECK(paths->common_git_dir == main_git);
    CHECK(paths->head_path == wt_gitdir + "/HEAD");

    const auto branch = pike::tui::ReadGitHeadBranch(*paths);
    REQUIRE(branch.has_value());
    CHECK(*branch == "wt-branch");
  }

  SUBCASE("reftable .invalid sentinel requests git fallback") {
    const std::string repo = root.Path() + "/reftable";
    std::error_code ec;
    REQUIRE(std::filesystem::create_directories(repo + "/.git", ec));
    REQUIRE(WriteFile(repo + "/.git/HEAD", "ref: refs/heads/.invalid\n"));

    const auto paths = pike::tui::FindGitPaths(repo);
    REQUIRE(paths.has_value());
    const pike::tui::GitHeadRead head = pike::tui::InspectGitHead(*paths);
    CHECK(head.kind == pike::tui::GitHeadReadKind::kNeedsGitFallback);
    CHECK_FALSE(head.branch.has_value());
    CHECK_FALSE(pike::tui::ReadGitHeadBranch(*paths).has_value());
  }
}

TEST_CASE(
    "GitStatusWatcher: watches HEAD changes with 500ms debounce, switches "
    "cwds, and cleans up EventLoop descriptors") {
  using namespace std::chrono_literals;

  TempDir root;
  REQUIRE(!root.Path().empty());
  const std::string repo_a = root.Path() + "/repo-a";
  const std::string repo_b = root.Path() + "/repo-b";
  const std::string non_git = root.Path() + "/plain";
  std::error_code ec;
  REQUIRE(std::filesystem::create_directories(repo_a + "/.git", ec));
  REQUIRE(std::filesystem::create_directories(repo_b + "/.git", ec));
  REQUIRE(std::filesystem::create_directories(non_git, ec));
  REQUIRE(WriteFile(repo_a + "/.git/HEAD", "ref: refs/heads/main\n"));
  REQUIRE(WriteFile(repo_b + "/.git/HEAD", "ref: refs/heads/other\n"));

  pike::EventLoop loop;
  int notifications = 0;
  {
    pike::tui::GitStatusWatcher watcher(loop);
    watcher.Start(repo_a, [&notifications]() { ++notifications; });
    REQUIRE(watcher.Branch().has_value());
    CHECK(*watcher.Branch() == "main");
    CHECK(notifications == 0);

    // Atomic git-style HEAD replacement triggers inotify + 500ms debounce.
    REQUIRE(AtomicReplaceHead(repo_a + "/.git/HEAD",
                              "ref: refs/heads/topic/watch\n"));

    const auto deadline = pike::EventLoop::Now() + 3s;
    const pike::OpId done_op = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(1500ms, [&]() {
      if (!loop.IsComplete(done_op)) {
        loop.Complete(done_op);
      }
    });
    const pike::OpId poll_op = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(650ms, [&]() { loop.Complete(poll_op); });
    (void)loop.RunUntil(poll_op, deadline);
    // Pump briefly more if the 500ms debounce fired slightly after 650ms.
    while (notifications == 0 && pike::EventLoop::Now() < deadline) {
      const pike::OpId step = loop.CreateOp();
      (void)loop.ScheduleTimerAfter(50ms, [&]() { loop.Complete(step); });
      (void)loop.RunUntil(step, deadline);
    }

    CHECK(notifications == 1);
    REQUIRE(watcher.Branch().has_value());
    CHECK(*watcher.Branch() == "topic/watch");

    // Switching cwd updates branch immediately and clears on non-git.
    watcher.SetCwd(repo_b);
    REQUIRE(watcher.Branch().has_value());
    CHECK(*watcher.Branch() == "other");

    watcher.SetCwd(non_git);
    CHECK_FALSE(watcher.Branch().has_value());

    watcher.Stop();
  }

  // Drain any pending test deadline timer before inspecting reactor state.
  const std::string pending = loop.DescribePending();
  CHECK(pending.find("watched fds (0)") != std::string::npos);
}
