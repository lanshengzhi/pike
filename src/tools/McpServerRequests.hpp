#pragma once

#include "McpInternal.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/tools/internal/McpRequestClock.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace pike::tools {

// The requests of one server that Pike has not answered yet, which are its
// questions to the operator. Pauses `clock` as long as there are any: the
// server cannot finish its own work before it has the answer.
class McpServerRequests {
 public:
  // An answer the peer could not produce arrives as an error.
  using Send = std::move_only_function<void(McpResult<std::string>)>;

  McpServerRequests(McpPeer& peer, McpRequestClock& clock)
      : peer_(peer), clock_(clock) {}

  // Asking or withdrawing a question tells the frontend and the watchers of the
  // clock, who may destroy the client in response: check for that after every
  // call below that is not const.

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
  void Drop(std::vector<Open> dropped);

  McpPeer& peer_;
  McpRequestClock& clock_;
  std::uint64_t next_key_{1};
  std::unordered_map<std::uint64_t, Open> open_{};
  pike::LifetimeOwner<McpServerRequests> lifetime_{this};
};

}  // namespace pike::tools
