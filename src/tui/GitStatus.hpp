#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/UniqueFd.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace pike::tui {

struct GitPaths {
  std::string repo_dir{};
  std::string common_git_dir{};
  std::string head_path{};

  bool operator==(const GitPaths&) const = default;
};

enum class GitHeadReadKind : std::uint8_t {
  kResolved = 0,
  kNeedsGitFallback,
  kUnavailable,
};

struct GitHeadRead {
  GitHeadReadKind kind{GitHeadReadKind::kUnavailable};
  std::optional<std::string> branch{};

  bool operator==(const GitHeadRead&) const = default;
};

// Walks upward from `cwd` looking for a `.git` directory or worktree `.git`
// file (`gitdir: ...`, resolving `commondir`).
[[nodiscard]] std::optional<GitPaths> FindGitPaths(std::string_view cwd);

// Reads `<gitdir>/HEAD` directly without spawning subprocesses. Returns
// `kNeedsGitFallback` when `HEAD` points to `ref: refs/heads/.invalid`
// (reftable backend).
[[nodiscard]] GitHeadRead InspectGitHead(const GitPaths& paths);

// Returns the resolved branch (or `"detached"`) when `HEAD` can be parsed
// directly, or `std::nullopt` when unavailable or reftable fallback is needed.
[[nodiscard]] std::optional<std::string> ReadGitHeadBranch(
    const GitPaths& paths);

// Watches git metadata (`dirname(head_path)` plus `<common_git_dir>/reftable`)
// using Linux `inotify` on `EventLoop` with a 500ms debounce and asynchronous
// `ProcDriver` fallback for reftable repositories.
class GitStatusWatcher {
 public:
  using ChangeCallback = std::move_only_function<void()>;

  explicit GitStatusWatcher(pike::EventLoop& loop);
  ~GitStatusWatcher() noexcept;

  GitStatusWatcher(const GitStatusWatcher&) = delete;
  GitStatusWatcher& operator=(const GitStatusWatcher&) = delete;
  GitStatusWatcher(GitStatusWatcher&&) = delete;
  GitStatusWatcher& operator=(GitStatusWatcher&&) = delete;

  void Start(std::string_view cwd, ChangeCallback on_change);
  void SetCwd(std::string_view cwd);
  void Stop() noexcept;

  [[nodiscard]] const std::optional<std::string>& Branch() const noexcept {
    return branch_;
  }

 private:
  void ApplyCwd(std::string_view cwd);
  void ResetWatchAndPendingWork() noexcept;
  void ClearWatches() noexcept;
  void SetupWatches();
  void OnInotifyReadable();
  void ScheduleRefresh();
  void RefreshNow(bool notify_on_change);
  void SpawnGitFallback();
  void UpdateBranch(std::optional<std::string> next_branch,
                    bool notify_on_change);

  pike::EventLoop& loop_;
  pike::ProcDriver proc_driver_;
  std::string cwd_{};
  std::optional<GitPaths> git_paths_{};
  std::optional<std::string> branch_{};
  ChangeCallback on_change_{};
  pike::UniqueFd inotify_fd_{};
  int head_wd_{-1};
  int reftable_wd_{-1};
  std::optional<pike::OpId> debounce_timer_{};
  std::optional<pike::OpId> fallback_proc_op_{};
  std::uint64_t epoch_{0};
  bool started_{false};
  bool refresh_pending_{false};
  pike::LifetimeOwner<GitStatusWatcher> lifetime_{this};
};

}  // namespace pike::tui
