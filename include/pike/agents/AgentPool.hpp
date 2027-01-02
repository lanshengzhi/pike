#pragma once

#include "pike/ai/StreamEvent.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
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
  kTruncated,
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

// Runs independent Prompt Runs on one reactor, with one SessionChannel per
// task and no worker threads or subprocesses. Drain() is an outer-boundary
// blocking wait; all session work remains on the caller's EventLoop thread.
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
  // Waits for all queued work and returns results in submission order, with
  // tasks aborted before start appended after the completed and failed ones.
  [[nodiscard]] pike::Result<std::vector<AgentResult>> Drain();
  // Interrupts active Prompt Runs and marks queued tasks Aborted.
  void CancelAll();
  [[nodiscard]] AgentPoolStats Stats() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::agents
