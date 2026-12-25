#pragma once

#include "McpInternal.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ScopedLoopTimer.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace pike::tools {

// The time limits of the requests sent to one server. While the clock is
// paused no request times out; afterwards each has its full time again.
class McpRequestClock {
 public:
  explicit McpRequestClock(pike::EventLoop& loop) : loop_(loop) {}

  // Returns the key for `Stop`. `on_timeout` runs at most once.
  [[nodiscard]] std::uint64_t Start(std::chrono::milliseconds timeout,
                                    std::move_only_function<void()> on_timeout);
  void Stop(std::uint64_t key) { requests_.erase(key); }
  void SetPaused(bool paused);

 private:
  struct Request {
    std::chrono::milliseconds timeout{0};
    std::move_only_function<void()> on_timeout{};
    pike::ScopedLoopTimer timer{};
  };
  void Arm(std::uint64_t key, Request& request);

  pike::EventLoop& loop_;
  bool paused_{false};
  std::uint64_t next_key_{1};
  std::unordered_map<std::uint64_t, Request> requests_{};
};

// The requests of one server that Pike has not answered yet, which are its
// questions to the operator. Pauses `clock` as long as there are any: the
// server cannot finish its own work before it has the answer.
class McpServerRequests {
 public:
  // An answer the peer could not produce arrives as an error.
  using Send = std::move_only_function<void(McpResult<std::string>)>;

  McpServerRequests(McpPeer& peer, McpRequestClock& clock)
      : peer_(peer), clock_(clock) {}

  // Withdrawing a question tells the frontend, which may destroy the client in
  // response: check for that after every call below that is not const.

  // Answers through `send`, now or later. Returns the key for `Cancel`, or 0
  // when nothing is left to cancel.
  std::uint64_t Handle(McpIncoming request, std::string tool_call_id,
                       Send send);
  void Cancel(const std::vector<std::uint64_t>& keys);
  void CancelAll();

  // True for the notification with which a server takes a request back.
  [[nodiscard]] static bool IsWithdrawal(const McpIncoming& notification) {
    return notification.method == "notifications/cancelled";
  }
  // Drops the request `withdrawal` names, unanswered as MCP demands.
  void Withdraw(const McpIncoming& withdrawal);
  // The same for requests that have not reached `Handle` yet. True if found.
  static bool Withdraw(std::vector<McpIncoming>& queued,
                       const McpIncoming& withdrawal);

 private:
  struct Open {
    McpIdKind id_kind{McpIdKind::kNone};
    std::string id{};
    std::shared_ptr<bool> settled{};
    pike::AsyncOp op{};
  };
  Open Take(std::uint64_t key);

  McpPeer& peer_;
  McpRequestClock& clock_;
  std::uint64_t next_key_{1};
  std::unordered_map<std::uint64_t, Open> open_{};
  pike::LifetimeOwner<McpServerRequests> lifetime_{this};
};

}  // namespace pike::tools
