#pragma once

#include "pike/ai/ProviderAdapter.hpp"
#include "pike/session/PolicyGate.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LinuxSandbox.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::session {

struct ActiveSessionInfo {
  std::string session_id{};
  std::string parent_session_id{};
  std::string agent_role{"root"};
  std::string workspace_root{};
  std::string worktree_path{};
  SessionStatus status{SessionStatus::kIdle};
  std::size_t subagent_depth{0};
  bool operator==(const ActiveSessionInfo&) const = default;
};

// Multi-session runtime owner on the single-threaded EventLoop managing
// concurrent root and hierarchical subagent (`explore`, `worker`, `reviewer`)
// `SessionCoordinator` instances sharing `ProviderAdapter`, `OffloadPool`, and
// `SqliteSessionStore`, with per-session `ToolPipeline` and `LinuxSandboxSpec`
// isolation (ADR-0014).
class WorkspaceEngine {
 public:
  struct Config {
    std::string default_workspace_root{};
    std::string session_dir{};
    bool in_memory_store{false};
    std::string state_dir{};
    SessionCoordinator::Config base_session_config{};
    pike::tools::ToolPipeline::Config base_tool_config{};
    std::size_t max_subagent_depth{2};
  };

  ~WorkspaceEngine();
  WorkspaceEngine(const WorkspaceEngine&) = delete;
  WorkspaceEngine& operator=(const WorkspaceEngine&) = delete;
  WorkspaceEngine(WorkspaceEngine&&) = delete;
  WorkspaceEngine& operator=(WorkspaceEngine&&) = delete;

  [[nodiscard]] static Result<std::unique_ptr<WorkspaceEngine>> Create(
      pike::EventLoop& loop, pike::ai::ProviderAdapter& adapter,
      pike::OffloadPool& offload_pool, Config config);

  [[nodiscard]] Result<SessionCoordinator*> OpenSession(
      SessionOpenSpec spec,
      std::optional<SessionCoordinator::Config> session_config_override =
          std::nullopt,
      std::optional<pike::tools::ToolPipeline::Config> tool_config_override =
          std::nullopt);

  [[nodiscard]] SessionCoordinator* GetSession(
      std::string_view session_id) noexcept;
  [[nodiscard]] const SessionCoordinator* GetSession(
      std::string_view session_id) const noexcept;
  [[nodiscard]] pike::tools::ToolPipeline* GetSessionPipeline(
      std::string_view session_id) noexcept;

  [[nodiscard]] Status CloseSession(std::string_view session_id);
  [[nodiscard]] std::vector<ActiveSessionInfo> ListActiveSessions() const;
  [[nodiscard]] bool HasActiveRuns() const noexcept;

  // Asynchronously removes an isolated worker git worktree via ProcDriver.
  [[nodiscard]] pike::Task<Status> CleanupWorktree(
      std::string worktree_path, pike::CancelToken token = {});

  // Asynchronously removes all worker worktrees created by this engine that
  // have no uncommitted modifications or extra commits relative to their base.
  [[nodiscard]] pike::Task<Status> CleanupCleanWorktrees(
      pike::CancelToken token = {});

  [[nodiscard]] pike::EventLoop& Loop() noexcept;
  [[nodiscard]] pike::ai::ProviderAdapter& Adapter() noexcept;
  [[nodiscard]] pike::OffloadPool& OffloadPool() noexcept;

 private:
  struct Impl;
  explicit WorkspaceEngine(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::session
