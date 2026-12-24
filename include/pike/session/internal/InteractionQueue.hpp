#pragma once

#include "pike/session/Interaction.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>

namespace pike::session {

// One session's Pending Interactions: tool approvals and MCP elicitations,
// opened to the frontend one at a time in arrival order. Tool approvals the
// execution policy already allows or denies settle without opening.
//
// Every Read Model patch goes through `Hooks::publish`, and a subscriber may
// close the session from inside it; after `Close()` the queue publishes
// nothing more and settles callbacks it still holds as kCancelled.
class InteractionQueue {
 public:
  struct Hooks {
    std::move_only_function<void(ReadModelPatchPayload)> publish;
    std::move_only_function<std::string()> active_turn_id;
    // Runs when the user cancels a tool approval, before its callback.
    std::move_only_function<void()> interrupt_run;
  };

  InteractionQueue(pike::tools::ToolPipeline& pipeline, Hooks hooks);

  InteractionQueue(const InteractionQueue&) = delete;
  InteractionQueue& operator=(const InteractionQueue&) = delete;
  InteractionQueue(InteractionQueue&&) = delete;
  InteractionQueue& operator=(InteractionQueue&&) = delete;
  ~InteractionQueue() = default;

  pike::AsyncOp StartToolApproval(
      pike::tools::ToolApprovalRequest request,
      std::move_only_function<
          void(pike::Result<pike::tools::ToolApprovalDecision>)>
          on_complete);
  pike::AsyncOp StartMcpElicitation(
      pike::tools::McpElicitationRequest request,
      pike::tools::McpElicitationCallback on_complete);

  // Settles the open interaction with the frontend's answer.
  Result<void> Resolve(const ResolveInteraction& command);
  // Settles the open tool approval when the execution policy now allows or
  // denies it. MCP elicitations always wait for the user.
  void ReevaluateOpenApproval();
  // Settles every queued interaction as kCancelled. `publish` reports the
  // open one as resolved with `reason`.
  void CancelAll(InteractionCloseReason reason, bool publish);
  // Marks the owning session closed; see the class comment.
  void Close() noexcept { lifetime_.Invalidate(); }

 private:
  struct Entry {
    enum class Kind : std::uint8_t {
      kToolApproval = 0,
      kMcpElicitation,
    };

    Kind kind{Kind::kToolApproval};
    std::uint64_t seq{0};
    std::string interaction_id{};
    std::string turn_id{};
    std::string tool_call_id{};
    pike::tools::ToolApprovalRequest approval_request{};
    std::move_only_function<void(
        pike::Result<pike::tools::ToolApprovalDecision>)>
        approval_complete{};
    pike::tools::McpElicitationRequest elicitation_request{};
    pike::tools::McpElicitationCallback elicitation_complete{};
    bool opened{false};
    bool settled{false};
  };

  pike::AsyncOp Enqueue(const std::shared_ptr<Entry>& entry);
  void Advance();
  void Open(Entry& entry, InteractionPayload payload);
  Result<void> ResolveElicitation(const std::shared_ptr<Entry>& front,
                                  const ResolveInteraction& command,
                                  const McpElicitationResolution& resolution);
  Result<void> ResolveApproval(const std::shared_ptr<Entry>& front,
                               const ResolveInteraction& command,
                               const ToolApprovalResolution& resolution);

  pike::tools::ToolPipeline& pipeline_;
  Hooks hooks_;
  std::uint64_t next_seq_{1};
  std::uint64_t next_interaction_id_{1};
  std::deque<std::shared_ptr<Entry>> queue_{};
  bool advancing_{false};
  pike::LifetimeOwner<InteractionQueue> lifetime_{this};
};

}  // namespace pike::session
