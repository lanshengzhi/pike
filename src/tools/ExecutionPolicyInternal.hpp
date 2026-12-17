#pragma once

#include "ToolWireSchemas.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools::detail {

// Fail-closed canonicalization for a lexically resolved absolute path.
// Follows symlinks (including dangling symlinks and symlinked ancestor dirs)
// up to a bounded hop limit. Returns std::nullopt on symlink loops, permission
// errors, or non-absolute/malformed inputs so callers treat them as outside
// allowed roots.
[[nodiscard]] std::optional<std::string> CanonicalizePathFailClosed(
    std::string_view resolved_path);

[[nodiscard]] bool IsPathWithinCanonicalRoot(
    std::string_view canonical_path, std::string_view canonical_root) noexcept;

[[nodiscard]] std::vector<std::string> CanonicalizeAllowedRoots(
    std::string_view workspace_root, std::span<const std::string> extra_roots);

// Returns true for built-ins that auto-allow across all execution policies
// (`tool_search`, and outer `codemode` whose nested calls are gated
// individually).
[[nodiscard]] bool IsUniversallyAutoAllowedTool(std::string_view name) noexcept;

// Resolves `(mcp_server, mcp_tool_name)` from DynamicTool metadata, falling
// back to parsing `mcp__<server>__<tool>` when explicit metadata is absent.
[[nodiscard]] std::pair<std::optional<std::string>, std::optional<std::string>>
ResolveMcpToolIdentity(const DynamicTool& dyn);

// Builds a `ToolApprovalRequest` for a validated direct, unwrapped `tool_call`,
// or nested `codemode` call (after target path resolution).
[[nodiscard]] ToolApprovalRequest BuildApprovalRequestForCall(
    const ValidatedCall& call, std::span<const std::string> canonical_roots,
    bool nested_in_codemode = false, std::string parent_tool_call_id = {});

// Builds an atomic multi-path `ToolApprovalRequest` for nested `read_many` or
// `edit_many` calls, evaluating all target paths up front. `acts_as` names the
// single-target tools whose `tool_rules` also govern the call.
[[nodiscard]] ToolApprovalRequest BuildApprovalRequestForMultiPath(
    const ToolCallRequest& req, std::string parent_tool_call_id, bool is_edit,
    std::vector<std::string> acts_as,
    std::span<const std::string> resolved_paths,
    std::span<const std::string> canonical_roots);

struct PolicyEvaluation {
  PolicyDisposition disposition{PolicyDisposition::kDeny};
};

// Evaluates a `ToolApprovalRequest` against the declarative `ExecutionPolicy`
// and active ephemeral `SessionGrant`s. Session grants only satisfy `kAsk`
// and never override `kDeny`. The mutable overload also promotes read targets
// inside `policy.extra_read_roots` to `kReadWorkspace` before any approval
// prompt is emitted.
[[nodiscard]] PolicyEvaluation EvaluateToolApprovalRequestDetailed(
    const ExecutionPolicy& policy, std::span<const SessionGrant> session_grants,
    ToolApprovalRequest& request);

[[nodiscard]] PolicyEvaluation EvaluateToolApprovalRequestDetailed(
    const ExecutionPolicy& policy, std::span<const SessionGrant> session_grants,
    const ToolApprovalRequest& request);

[[nodiscard]] PolicyDisposition EvaluateToolApprovalRequest(
    const ExecutionPolicy& policy, std::span<const SessionGrant> session_grants,
    const ToolApprovalRequest& request);

// Appends unique grants into `target`.
void AppendUniqueSessionGrants(std::vector<SessionGrant>& target,
                               std::span<const SessionGrant> incoming);

// Formats structured rejection outcomes for denied, declined, or skipped calls.
[[nodiscard]] ToolOutcome DeniedByPolicyOutcome(const ToolCallRequest& req,
                                                std::string message,
                                                std::string reason_code);

[[nodiscard]] ToolOutcome DeclinedByUserOutcome(const ToolCallRequest& req,
                                                std::string_view feedback);

[[nodiscard]] ToolOutcome SkippedAfterDeclineOutcome(
    const ToolCallRequest& req);

[[nodiscard]] std::string FormatDeclinedMessage(std::string_view feedback);

}  // namespace pike::tools::detail
