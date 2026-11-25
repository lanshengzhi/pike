#pragma once

#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace pike {

class OffloadPool;

// Git shadow-index workspace snapshotter
// (`GIT_INDEX_FILE=<snapshots_dir>/<hash>/index.<pid>.<seq>`). Captures and
// restores workspace trees (including untracked non-ignored files <= 16 MiB)
// via `ProcDriver` without ever mutating `<workspace>/.git/index` or `HEAD`,
// and pins captured trees under `refs/pike/snapshots/<tree_sha>` for GC safety.
class WorkspaceSnapshotter {
 public:
  WorkspaceSnapshotter(EventLoop& loop, ProcDriver& proc_driver,
                       std::string workspace_root, std::string snapshots_dir,
                       OffloadPool* offload_pool = nullptr);

  void SetOffloadPool(OffloadPool* offload_pool) noexcept {
    offload_pool_ = offload_pool;
  }

  [[nodiscard]] const std::string& WorkspaceRoot() const noexcept {
    return workspace_root_;
  }
  [[nodiscard]] const std::string& SnapshotsDir() const noexcept {
    return snapshots_dir_;
  }

  // Returns a Git tree SHA representing the full working tree state, or
  // `std::nullopt` when `workspace_root` is outside a Git worktree or
  // `snapshots_dir` is empty.
  [[nodiscard]] Task<Result<std::optional<std::string>>> CaptureTree(
      CancelToken cancel_token = {});

  // Restores the working tree to match `tree_sha` and removes untracked
  // non-ignored files added since `tree_sha`.
  [[nodiscard]] Task<Status> RestoreTree(std::string_view tree_sha,
                                         CancelToken cancel_token = {});

 private:
  EventLoop& loop_;
  ProcDriver& proc_driver_;
  std::string workspace_root_;
  std::string snapshots_dir_;
  OffloadPool* offload_pool_{nullptr};
};

}  // namespace pike
