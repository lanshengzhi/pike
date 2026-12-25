#include "McpServerRequests.hpp"

#include "pike/support/Json.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pike::tools {

namespace {

struct RequestId {
  McpIdKind kind{McpIdKind::kNone};
  std::string id{};
};

std::optional<RequestId> WithdrawnRequest(const McpIncoming& withdrawal) {
  const auto params = pike::json::ParseDoc(withdrawal.params_json);
  if (!params.has_value()) return std::nullopt;
  const auto id = params->Root().Find("requestId");
  if (!id || id.IsNull()) return std::nullopt;
  if (const auto text = id.AsString()) {
    return RequestId{.kind = McpIdKind::kString, .id = std::string{*text}};
  }
  return RequestId{.kind = McpIdKind::kNumber,
                   .id = std::string{id.AsRawJson()}};
}

}  // namespace

std::uint64_t McpRequestClock::Start(
    std::chrono::milliseconds timeout,
    std::move_only_function<void()> on_timeout) {
  const std::uint64_t key = next_key_++;
  Request& request = requests_[key];
  request.timeout = timeout;
  request.on_timeout = std::move(on_timeout);
  if (!paused_) Arm(key, request);
  return key;
}

void McpRequestClock::SetPaused(bool paused) {
  if (std::exchange(paused_, paused) == paused) return;
  for (auto& [key, request] : requests_) {
    if (paused) {
      request.timer.Cancel();
    } else {
      Arm(key, request);
    }
  }
}

void McpRequestClock::Arm(std::uint64_t key, Request& request) {
  request.timer.ScheduleAfter(loop_, request.timeout, [this, key]() {
    const auto it = requests_.find(key);
    if (it == requests_.end()) return;
    auto on_timeout = std::move(it->second.on_timeout);
    requests_.erase(it);
    on_timeout();  // May destroy the clock.
  });
}

std::uint64_t McpServerRequests::Handle(McpIncoming request,
                                        std::string tool_call_id, Send send) {
  const std::uint64_t key = next_key_++;
  Open open{.id_kind = request.id_kind,
            .id = request.id,
            .settled = std::make_shared<bool>(false)};
  const auto weak = lifetime_.Weak();
  open.op = peer_.HandleServerRequest(
      std::move(request), std::move(tool_call_id),
      [weak, key, settled = open.settled,
       send = std::move(send)](McpResult<std::string> reply) mutable {
        if (std::exchange(*settled, true)) return;
        // Keeps the operation alive until its own callback has returned.
        Open answered{};
        if (McpServerRequests* self = weak.Get()) answered = self->Take(key);
        send(std::move(reply));
      });
  if (*open.settled) return 0;
  // Asking the operator can end the session, and the client with it.
  if (!weak.Alive() || peer_.Ended()) {
    *open.settled = true;
    open.op.Cancel();
    return 0;
  }
  open_.emplace(key, std::move(open));
  clock_.SetPaused(true);
  return key;
}

McpServerRequests::Open McpServerRequests::Take(std::uint64_t key) {
  const auto it = open_.find(key);
  if (it == open_.end()) return {};
  Open open = std::move(it->second);
  open_.erase(it);
  if (open_.empty()) clock_.SetPaused(false);
  return open;
}

void McpServerRequests::Cancel(const std::vector<std::uint64_t>& keys) {
  std::vector<Open> taken;
  taken.reserve(keys.size());
  for (const std::uint64_t key : keys) taken.push_back(Take(key));
  for (Open& open : taken) {
    if (open.settled != nullptr) *open.settled = true;
  }
  for (Open& open : taken) open.op.Cancel();
}

void McpServerRequests::CancelAll() {
  auto all = std::exchange(open_, {});
  clock_.SetPaused(false);
  for (auto& [key, open] : all) *open.settled = true;
  for (auto& [key, open] : all) open.op.Cancel();
}

void McpServerRequests::Withdraw(const McpIncoming& withdrawal) {
  const auto target = WithdrawnRequest(withdrawal);
  if (!target.has_value()) return;
  const auto it = std::ranges::find_if(open_, [&](const auto& entry) {
    return entry.second.id_kind == target->kind &&
           entry.second.id == target->id;
  });
  if (it != open_.end()) Cancel({it->first});
}

bool McpServerRequests::Withdraw(std::vector<McpIncoming>& queued,
                                 const McpIncoming& withdrawal) {
  const auto target = WithdrawnRequest(withdrawal);
  return target.has_value() &&
         std::erase_if(queued, [&](const McpIncoming& request) {
           return request.id_kind == target->kind && request.id == target->id;
         }) > 0;
}

}  // namespace pike::tools
