#pragma once

#include "pike/ai/StreamEvent.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pike::agents {

struct AgentTask {
  std::string id{};
  std::string prompt{};
  std::string cwd{};
  std::string model{};
};

enum class AgentStatus : std::uint8_t {
  kCompleted = 0,
  kError,
  kAborted,
};

struct AgentResult {
  std::string id{};
  AgentStatus status{AgentStatus::kCompleted};
  std::uint64_t turns{0};
  pike::ai::TokenUsage usage{};
  std::string text{};
  std::string error{};
};

struct AgentPoolStats {
  std::size_t warm_leaders_dispatched{0};
  std::size_t warm_groups_completed{0};
  std::size_t warm_timeouts{0};
};

struct AgentPoolOptions {
  pike::frontend::SessionChannel::Options runtime{};
  std::size_t max_concurrency{4};
  // When enabled, the first task in each effective model group runs its first
  // inference turn before sibling tasks in that group fan out, converting N
  // simultaneous cold prompt-cache writes into 1 write + (N-1) hot cache reads.
  bool warm_prefix_cache{false};
  // Upper bound on waiting for a warm leader's first turn before releasing
  // waiting siblings in the same group. Zero disables the timeout fallback.
  std::chrono::milliseconds warm_timeout{std::chrono::seconds{30}};
};

inline constexpr std::size_t kDefaultExploreSummaryMaxBranchChars = 1200;

struct ExploreTask {
  std::string id{};
  std::string prompt{};
  std::string cwd{};
  std::string model{};
};

struct ExploreOptions {
  // Optional per-fan-out concurrency cap (0 uses AgentPool's max_concurrency;
  // non-zero is clamped to [1, AgentPoolOptions::max_concurrency]).
  std::size_t max_concurrency{0};
  // Per-branch wall-clock timeout; zero disables per-branch timeouts.
  std::chrono::milliseconds branch_timeout{std::chrono::seconds{60}};
  // Optional upper bound on assistant turns per branch (0 = unlimited).
  std::uint32_t max_turns{0};
  // Additional directories allowed for read-only tools (`read`, `grep`, `find`)
  // outside the branch workspace root.
  std::vector<std::string> extra_read_roots{};
};

struct ExploreBranchResult {
  std::string id{};
  AgentStatus status{AgentStatus::kCompleted};
  std::uint64_t turns{0};
  pike::ai::TokenUsage usage{};
  std::string text{};
  std::string error{};
  std::vector<std::string> active_tools{};
};

struct ExploreReport {
  std::vector<ExploreBranchResult> branches{};
  pike::ai::TokenUsage total_usage{};
  std::size_t completed_count{0};
  std::size_t error_count{0};
  std::size_t aborted_count{0};
};

// Formats an ExploreReport into a compact, deterministic coordinator summary
// with each branch's body capped to `max_chars_per_branch` characters.
[[nodiscard]] std::string FormatExploreSummary(
    const ExploreReport& report,
    std::size_t max_chars_per_branch = kDefaultExploreSummaryMaxBranchChars);

// Runs independent Prompt Runs on one reactor, with one SessionChannel per
// task and no worker threads or subprocesses. Drain() and RunReadOnlyFanOut()
// are outer-boundary blocking waits; all session work remains on the caller's
// EventLoop thread.
class AgentPool {
 public:
  explicit AgentPool(pike::EventLoop& loop, AgentPoolOptions options = {});
  ~AgentPool();

  AgentPool(const AgentPool&) = delete;
  AgentPool& operator=(const AgentPool&) = delete;
  AgentPool(AgentPool&&) = delete;
  AgentPool& operator=(AgentPool&&) = delete;

  // Each task gets an in-memory session on the shared reactor; per-task
  // `session`, `prepare_exec_catalog` and `async_mcp_startup` settings in the
  // runtime options are intentionally replaced so tasks stay independent.
  [[nodiscard]] pike::Status Submit(AgentTask task);
  // Waits for all queued work and returns results in completion order, with
  // tasks aborted before start recorded as Aborted.
  [[nodiscard]] pike::Result<std::vector<AgentResult>> Drain();
  // Runs independent read-only exploration branches concurrently up to the
  // pool's concurrency limit with a strict read-only tool allowlist (`read`,
  // `grep`, `find`), per-branch failure/timeout isolation, and deterministic
  // output ordering matching the input task vector.
  [[nodiscard]] pike::Result<ExploreReport> RunReadOnlyFanOut(
      std::vector<ExploreTask> tasks, ExploreOptions explore_options = {});
  // Asynchronous counterpart to RunReadOnlyFanOut() that drives all branches on
  // the caller's EventLoop via callbacks without calling EventLoop::RunUntil().
  // Safe to invoke from inside an active RunUntil() pump (such as
  // ToolPipeline::ExecuteBatch) and cancellable via the returned AsyncOp.
  [[nodiscard]] pike::AsyncOp StartReadOnlyFanOut(
      std::vector<ExploreTask> tasks, ExploreOptions explore_options,
      std::move_only_function<void(pike::Result<ExploreReport>)> on_complete);
  // Interrupts active Prompt Runs and marks queued tasks Aborted.
  void CancelAll();
  [[nodiscard]] AgentPoolStats Stats() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::agents
