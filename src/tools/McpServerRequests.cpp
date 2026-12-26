#include "McpServerRequests.hpp"

#include "pike/support/Json.hpp"

#include <algorithm>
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
  return weak.Alive() ? key : 0;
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
  std::vector<Open> dropped;
  dropped.reserve(keys.size());
  for (const std::uint64_t key : keys) {
    if (auto node = open_.extract(key)) {
      dropped.push_back(std::move(node.mapped()));
    }
  }
  Drop(std::move(dropped));
}

void McpServerRequests::CancelAll() {
  std::vector<Open> dropped;
  dropped.reserve(open_.size());
  for (auto& [key, open] : std::exchange(open_, {})) {
    dropped.push_back(std::move(open));
  }
  Drop(std::move(dropped));
}

void McpServerRequests::Drop(std::vector<Open> dropped) {
  for (Open& open : dropped) *open.settled = true;
  // The client may be gone after any of the calls below.
  if (open_.empty()) clock_.SetPaused(false);
  for (Open& open : dropped) open.op.Cancel();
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
