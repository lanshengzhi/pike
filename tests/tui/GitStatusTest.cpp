#include <doctest/doctest.h>

#include "GitStatus.hpp"
#include "pike/support/EventLoop.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

class ScopedEnv {
 public:
  ScopedEnv(std::string name, std::optional<std::string> value)
      : name_(std::move(name)) {
    if (const char* prev = std::getenv(name_.c_str()); prev != nullptr) {
      previous_ = prev;
    }
    if (value.has_value()) {
      ::setenv(name_.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ~ScopedEnv() {
    if (previous_.has_value()) {
      ::setenv(name_.c_str(), previous_->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

 private:
  std::string name_;
  std::optional<std::string> previous_;
};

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
    while (notifications < 1 && pike::EventLoop::Now() < deadline) {
      const pike::OpId step = loop.CreateOp();
      (void)loop.ScheduleTimerAfter(20ms, [&]() { loop.Complete(step); });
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

  const std::string pending = loop.DescribePending();
  CHECK(pending.find("watched fds (0)") != std::string::npos);
  CHECK(pending.find("timers (0)") != std::string::npos);
}

TEST_CASE(
    "GitStatusWatcher: resolves reftable branches asynchronously via "
    "ProcDriver and watches reftable dir") {
  using namespace std::chrono_literals;

  TempDir root;
  REQUIRE(!root.Path().empty());
  const std::string bin_dir = root.Path() + "/bin";
  const std::string repo = root.Path() + "/reftable-repo";
  const std::string reftable_dir = repo + "/.git/reftable";
  std::error_code ec;
  REQUIRE(std::filesystem::create_directories(bin_dir, ec));
  REQUIRE(std::filesystem::create_directories(reftable_dir, ec));
  REQUIRE(WriteFile(repo + "/.git/HEAD", "ref: refs/heads/.invalid\n"));
  REQUIRE(WriteFile(reftable_dir + "/branch.txt", "reftable-main\n"));

  const std::string fake_git = bin_dir + "/git";
  const std::string script =
      "#!/bin/sh\n"
      "if [ \"$*\" != \"--no-optional-locks symbolic-ref --quiet --short "
      "HEAD\" ]; then\n"
      "  exit 2\n"
      "fi\n"
      "branch=$(cat \"" +
      reftable_dir +
      "/branch.txt\" 2>/dev/null || true)\n"
      "if [ -n \"$branch\" ]; then\n"
      "  printf '%s\\n' \"$branch\"\n"
      "  exit 0\n"
      "fi\n"
      "exit 1\n";
  REQUIRE(WriteFile(fake_git, script));
  REQUIRE(::chmod(fake_git.c_str(), 0755) == 0);

  const char* prev_path_env = std::getenv("PATH");
  const std::string new_path =
      bin_dir + (prev_path_env != nullptr ? (std::string{":"} + prev_path_env)
                                          : std::string{});
  ScopedEnv env_path{"PATH", new_path};

  pike::EventLoop loop;
  int notifications = 0;
  {
    pike::tui::GitStatusWatcher watcher(loop);
    watcher.Start(repo, [&notifications]() { ++notifications; });
    CHECK_FALSE(watcher.Branch().has_value());

    const auto deadline = pike::EventLoop::Now() + 3s;
    while (notifications < 1 && pike::EventLoop::Now() < deadline) {
      const pike::OpId step = loop.CreateOp();
      (void)loop.ScheduleTimerAfter(20ms, [&]() { loop.Complete(step); });
      (void)loop.RunUntil(step, deadline);
    }
    CHECK(notifications == 1);
    REQUIRE(watcher.Branch().has_value());
    CHECK(*watcher.Branch() == "reftable-main");

    REQUIRE(
        AtomicReplaceHead(reftable_dir + "/branch.txt", "reftable-topic\n"));
    const auto deadline2 = pike::EventLoop::Now() + 3s;
    while (notifications < 2 && pike::EventLoop::Now() < deadline2) {
      const pike::OpId step = loop.CreateOp();
      (void)loop.ScheduleTimerAfter(20ms, [&]() { loop.Complete(step); });
      (void)loop.RunUntil(step, deadline2);
    }
    CHECK(notifications == 2);
    REQUIRE(watcher.Branch().has_value());
    CHECK(*watcher.Branch() == "reftable-topic");

    watcher.Stop();
  }

  const std::string pending = loop.DescribePending();
  CHECK(pending.find("watched fds (0)") != std::string::npos);
  CHECK(pending.find("timers (0)") != std::string::npos);
}
