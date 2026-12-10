#pragma once

#include "pike/session/ConversationRecord.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/StructuredQuestion.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace pike::session {

// Tool Approval interaction raised by the unified Tool Pipeline pre-execution
// gate when declarative Execution Policy evaluates to `ask`.
struct ToolApprovalInteraction {
  static constexpr std::string_view kKind = "tool_approval";
  pike::tools::ToolApprovalRequest request{};
  bool operator==(const ToolApprovalInteraction&) const = default;
};

// MCP Elicitation interaction forwarded verbatim from an MCP server's
// `elicitation/create` request without Pike-side auto-approval.
struct McpElicitationInteraction {
  static constexpr std::string_view kKind = "mcp_elicitation";
  pike::tools::McpElicitationRequest request{};
  bool operator==(const McpElicitationInteraction&) const = default;
};

// Structured Question interaction raised by the genesis-declared `ask_user`
// tool to gather structured choices or short answers from the operator.
struct StructuredQuestionInteraction {
  static constexpr std::string_view kKind = "structured_question";
  pike::tools::StructuredQuestionRequest request{};
  bool operator==(const StructuredQuestionInteraction&) const = default;
};

// Extensible sum type for mid-run Interaction Requests (Tool Approval,
// MCP Elicitation, and Structured Questions).
using InteractionPayload =
    std::variant<ToolApprovalInteraction, McpElicitationInteraction,
                 StructuredQuestionInteraction>;

inline constexpr auto kInteractionPayloadKinds =
    variant_detail::MakeVariantKinds<InteractionPayload>(
        std::make_index_sequence<std::variant_size_v<InteractionPayload>>{});
static_assert(
    variant_detail::HasUniqueNonEmptyKinds(kInteractionPayloadKinds),
    "Every InteractionPayload alternative must declare a unique non-empty "
    "kKind");

// One open Interaction Request projected in ReadModelBase::pending_interactions
// and correlated via `interaction_id`.
struct PendingInteraction {
  std::string interaction_id{};
  std::string turn_id{};
  // Associated ActiveToolExecution `tool_call_id` (direct call id, or outer
  // `codemode` call id for nested calls; empty for non-tool interactions).
  std::string tool_call_id{};
  InteractionPayload payload{};

  [[nodiscard]] std::string_view kind() const noexcept PIKE_LIFETIMEBOUND {
    return std::visit(
        [](const auto& p) noexcept -> std::string_view { return p.kKind; },
        payload);
  }

  bool operator==(const PendingInteraction&) const = default;
};

// Operator / External Host resolution payload for a ToolApprovalInteraction.
struct ToolApprovalResolution {
  static constexpr std::string_view kKind = "tool_approval";
  pike::tools::ToolApprovalDecision decision{};
  bool operator==(const ToolApprovalResolution&) const = default;
};

// Operator / External Host resolution payload for an McpElicitationInteraction.
struct McpElicitationResolution {
  static constexpr std::string_view kKind = "mcp_elicitation";
  pike::tools::McpElicitationResponse response{};
  bool operator==(const McpElicitationResolution&) const = default;
};

// Operator / External Host resolution payload for a
// StructuredQuestionInteraction.
struct StructuredQuestionResolution {
  static constexpr std::string_view kKind = "structured_question";
  pike::tools::StructuredQuestionResponse response{};
  bool operator==(const StructuredQuestionResolution&) const = default;
};

using InteractionResolutionPayload =
    std::variant<ToolApprovalResolution, McpElicitationResolution,
                 StructuredQuestionResolution>;

inline constexpr auto kInteractionResolutionKinds =
    variant_detail::MakeVariantKinds<InteractionResolutionPayload>(
        std::make_index_sequence<
            std::variant_size_v<InteractionResolutionPayload>>{});
static_assert(
    variant_detail::HasUniqueNonEmptyKinds(kInteractionResolutionKinds),
    "Every InteractionResolutionPayload alternative must declare a unique "
    "non-empty kKind");

// Why an open Interaction Request left `pending_interactions`.
enum class InteractionCloseReason : std::uint8_t {
  kResponded = 0,
  kPolicyChanged,
  kInterrupted,
  kSessionClosed,
};

[[nodiscard]] constexpr std::string_view InteractionCloseReasonName(
    InteractionCloseReason reason) noexcept {
  switch (reason) {
    case InteractionCloseReason::kResponded:
      return "responded";
    case InteractionCloseReason::kPolicyChanged:
      return "policy_changed";
    case InteractionCloseReason::kInterrupted:
      return "interrupted";
    case InteractionCloseReason::kSessionClosed:
      return "session_closed";
  }
  return "responded";
}

}  // namespace pike::session
