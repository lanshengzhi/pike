#include "pike/session/internal/InteractionQueue.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace pike::session {

namespace {

using pike::tools::PolicyDisposition;
using pike::tools::ToolApprovalDecision;
using pike::tools::ToolApprovalDecisionKind;

[[nodiscard]] auto SessionDestroyed() {
  return pike::Fail(pike::ErrorCode::kCancelled, "session destroyed");
}

}  // namespace

InteractionQueue::InteractionQueue(pike::tools::ToolPipeline& pipeline,
                                   Hooks hooks)
    : pipeline_(pipeline), hooks_(std::move(hooks)) {}

pike::AsyncOp InteractionQueue::StartToolApproval(
    pike::tools::ToolApprovalRequest request,
    std::move_only_function<void(pike::Result<ToolApprovalDecision>)>
        on_complete) {
  auto entry = std::make_shared<Entry>();
  entry->kind = Entry::Kind::kToolApproval;
  entry->tool_call_id = !request.parent_tool_call_id.empty()
                            ? request.parent_tool_call_id
                            : request.tool_call_id;
  entry->approval_request = std::move(request);
  entry->approval_complete = std::move(on_complete);
  return Enqueue(entry);
}

pike::AsyncOp InteractionQueue::StartMcpElicitation(
    pike::tools::McpElicitationRequest request,
    pike::tools::McpElicitationCallback on_complete) {
  auto entry = std::make_shared<Entry>();
  entry->kind = Entry::Kind::kMcpElicitation;
  entry->tool_call_id = request.tool_call_id;
  entry->elicitation_request = std::move(request);
  entry->elicitation_complete = std::move(on_complete);
  return Enqueue(entry);
}

pike::AsyncOp InteractionQueue::Enqueue(const std::shared_ptr<Entry>& entry) {
  entry->seq = next_seq_++;
  queue_.push_back(entry);

  const auto weak = lifetime_.Weak();
  if (queue_.size() == 1U) {
    Advance();
  }
  if (!weak.Alive() || entry->settled) {
    return {};
  }
  return pike::AsyncOp{
      .op = entry->seq,
      .cancel =
          [weak, entry]() {
            if (entry->settled) {
              return;
            }
            entry->settled = true;
            entry->approval_complete = {};
            entry->elicitation_complete = {};
            InteractionQueue* self = weak.Get();
            if (self == nullptr) {
              return;
            }
            std::erase(self->queue_, entry);
            if (entry->opened) {
              self->hooks_.publish(InteractionResolved{
                  .interaction_id = entry->interaction_id,
                  .reason = InteractionCloseReason::kInterrupted,
              });
              if (!weak.Alive()) {
                return;
              }
            }
            self->Advance();
          },
  };
}

void InteractionQueue::Open(Entry& entry, InteractionPayload payload) {
  entry.interaction_id = "int_" + std::to_string(next_interaction_id_++);
  entry.turn_id = hooks_.active_turn_id();
  entry.opened = true;
  hooks_.publish(InteractionOpened{
      .interaction =
          PendingInteraction{
              .interaction_id = entry.interaction_id,
              .turn_id = entry.turn_id,
              .tool_call_id = entry.tool_call_id,
              .payload = std::move(payload),
          },
  });
}

void InteractionQueue::Advance() {
  if (advancing_) {
    return;
  }
  advancing_ = true;
  const auto weak = lifetime_.Weak();

  while (weak.Alive() && !queue_.empty()) {
    std::shared_ptr<Entry> front = queue_.front();
    if (front->settled) {
      queue_.pop_front();
      continue;
    }
    if (front->opened) {
      break;
    }
    if (front->kind == Entry::Kind::kToolApproval) {
      const PolicyDisposition disp =
          pipeline_.EvaluateApprovalRequest(front->approval_request);
      if (disp == PolicyDisposition::kAllow) {
        queue_.pop_front();
        front->settled = true;
        if (auto cb = std::move(front->approval_complete)) {
          cb(ToolApprovalDecision{.kind = ToolApprovalDecisionKind::kAccept});
        }
        continue;
      }
      if (disp == PolicyDisposition::kDeny) {
        queue_.pop_front();
        front->settled = true;
        if (auto cb = std::move(front->approval_complete)) {
          cb(pike::Fail(pike::ErrorCode::kPermissionDenied,
                        "Tool '" + front->approval_request.tool_name +
                            "' is denied by execution policy."));
        }
        continue;
      }
      Open(*front, ToolApprovalInteraction{.request = front->approval_request});
    } else {
      // MCP elicitation/create MUST NEVER be auto-approved by Pike.
      Open(*front,
           McpElicitationInteraction{.request = front->elicitation_request});
    }
    if (!weak.Alive()) {
      return;
    }
    if (front->settled) {
      continue;
    }
    break;
  }
  if (weak.Alive()) {
    advancing_ = false;
  }
}

void InteractionQueue::ReevaluateOpenApproval() {
  const auto weak = lifetime_.Weak();
  if (!weak.Alive() || queue_.empty()) {
    return;
  }
  std::shared_ptr<Entry> front = queue_.front();
  if (front->settled || !front->opened) {
    Advance();
    return;
  }
  if (front->kind != Entry::Kind::kToolApproval) {
    // Policy changes never auto-approve or auto-resolve MCP elicitations.
    return;
  }
  const PolicyDisposition disp =
      pipeline_.EvaluateApprovalRequest(front->approval_request);
  if (disp == PolicyDisposition::kAsk) {
    return;
  }
  queue_.pop_front();
  front->settled = true;
  auto cb = std::move(front->approval_complete);
  const bool allowed = disp == PolicyDisposition::kAllow;
  std::optional<InteractionResolutionPayload> resolution{};
  if (allowed) {
    resolution = ToolApprovalResolution{
        .decision = {.kind = ToolApprovalDecisionKind::kAccept},
    };
  }
  hooks_.publish(InteractionResolved{
      .interaction_id = front->interaction_id,
      .reason = InteractionCloseReason::kPolicyChanged,
      .resolution = std::move(resolution),
  });
  if (!weak.Alive()) {
    if (cb) {
      cb(SessionDestroyed());
    }
    return;
  }
  if (cb) {
    if (allowed) {
      cb(ToolApprovalDecision{.kind = ToolApprovalDecisionKind::kAccept});
    } else {
      cb(pike::Fail(pike::ErrorCode::kPermissionDenied,
                    "Tool '" + front->approval_request.tool_name +
                        "' denied by updated execution policy."));
    }
  }
  if (weak.Alive()) {
    Advance();
  }
}

void InteractionQueue::CancelAll(InteractionCloseReason reason, bool publish) {
  const auto weak = lifetime_.Weak();
  auto pending = std::move(queue_);
  queue_.clear();
  for (std::shared_ptr<Entry>& entry : pending) {
    if (!entry || entry->settled) {
      continue;
    }
    entry->settled = true;
    auto approval_cb = std::move(entry->approval_complete);
    auto elicitation_cb = std::move(entry->elicitation_complete);
    if (publish && entry->opened && weak.Alive()) {
      hooks_.publish(InteractionResolved{
          .interaction_id = entry->interaction_id,
          .reason = reason,
      });
    }
    if (approval_cb) {
      approval_cb(
          pike::Fail(pike::ErrorCode::kCancelled, "interaction cancelled"));
    }
    if (elicitation_cb) {
      elicitation_cb(
          pike::Fail(pike::ErrorCode::kCancelled, "interaction cancelled"));
    }
  }
}

Result<void> InteractionQueue::Resolve(const ResolveInteraction& command) {
  if (command.interaction_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "interaction_id must not be empty");
  }
  // A closed queue takes no answer: it must publish nothing more, and
  // CancelAll settles what it still holds.
  if (!lifetime_.Alive() || queue_.empty() || !queue_.front()->opened ||
      queue_.front()->settled ||
      queue_.front()->interaction_id != command.interaction_id) {
    return Fail(ErrorCode::kNotFound, "no pending interaction with id '" +
                                          command.interaction_id + "'");
  }

  const std::shared_ptr<Entry> front = queue_.front();
  if (front->kind == Entry::Kind::kMcpElicitation) {
    const auto* resolution =
        std::get_if<McpElicitationResolution>(&command.resolution);
    if (resolution == nullptr) {
      return Fail(ErrorCode::kInvalidArgument,
                  "resolution payload kind does not match pending interaction");
    }
    return ResolveElicitation(front, command, *resolution);
  }
  const auto* resolution =
      std::get_if<ToolApprovalResolution>(&command.resolution);
  if (resolution == nullptr) {
    return Fail(ErrorCode::kInvalidArgument,
                "resolution payload kind does not match pending interaction");
  }
  return ResolveApproval(front, command, *resolution);
}

Result<void> InteractionQueue::ResolveElicitation(
    const std::shared_ptr<Entry>& front, const ResolveInteraction& command,
    const McpElicitationResolution& resolution) {
  const pike::tools::McpElicitationResponse response = resolution.response;
  if (response.action == pike::tools::McpElicitationAction::kAccept &&
      response.content_json.has_value() && !response.content_json->empty()) {
    auto parsed = pike::json::ParseDoc(pike::TrimAscii(*response.content_json));
    if (!parsed.has_value() || !parsed->Root().IsObject()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "mcp_elicitation content_json must be a valid JSON object");
    }
  }

  const auto weak = lifetime_.Weak();
  queue_.pop_front();
  front->settled = true;
  auto cb = std::move(front->elicitation_complete);
  hooks_.publish(InteractionResolved{
      .interaction_id = front->interaction_id,
      .reason = InteractionCloseReason::kResponded,
      .resolution = command.resolution,
  });
  if (!weak.Alive()) {
    if (cb) {
      cb(SessionDestroyed());
    }
    return Ok();
  }
  if (cb) {
    cb(response);
  }
  if (weak.Alive()) {
    Advance();
  }
  return Ok();
}

Result<void> InteractionQueue::ResolveApproval(
    const std::shared_ptr<Entry>& front, const ResolveInteraction& command,
    const ToolApprovalResolution& resolution) {
  const auto weak = lifetime_.Weak();
  queue_.pop_front();
  front->settled = true;
  auto cb = std::move(front->approval_complete);

  const ToolApprovalDecision decision = resolution.decision;
  if (decision.kind == ToolApprovalDecisionKind::kAcceptForSession) {
    if (!decision.session_grants.empty()) {
      pipeline_.AddSessionGrants(decision.session_grants);
    } else {
      pipeline_.AddSessionGrants(
          front->approval_request.proposed_session_grants);
    }
  }

  const bool cancelled = decision.kind == ToolApprovalDecisionKind::kCancel;
  hooks_.publish(InteractionResolved{
      .interaction_id = front->interaction_id,
      .reason = cancelled ? InteractionCloseReason::kInterrupted
                          : InteractionCloseReason::kResponded,
      .resolution = command.resolution,
  });
  if (!weak.Alive()) {
    if (cb) {
      cb(SessionDestroyed());
    }
    return Ok();
  }

  if (cancelled) {
    hooks_.interrupt_run();
    if (cb) {
      cb(decision);
    }
    return Ok();
  }

  if (cb) {
    cb(decision);
  }
  if (weak.Alive()) {
    Advance();
  }
  return Ok();
}

}  // namespace pike::session
