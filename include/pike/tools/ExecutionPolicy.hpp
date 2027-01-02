#pragma once

#include "pike/support/Result.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools {

enum class PolicyDisposition : std::uint8_t {
  kAllow = 0,
  kAsk,
  kDeny,
};

[[nodiscard]] constexpr std::string_view PolicyDispositionName(
    PolicyDisposition disposition) noexcept {
  switch (disposition) {
    case PolicyDisposition::kAllow:
      return "allow";
    case PolicyDisposition::kAsk:
      return "ask";
    case PolicyDisposition::kDeny:
      return "deny";
  }
  return "deny";
}

[[nodiscard]] constexpr std::optional<PolicyDisposition> ParsePolicyDisposition(
    std::string_view name) noexcept {
  if (name == "allow") return PolicyDisposition::kAllow;
  if (name == "ask") return PolicyDisposition::kAsk;
  if (name == "deny") return PolicyDisposition::kDeny;
  return std::nullopt;
}

enum class ToolCategory : std::uint8_t {
  kReadWorkspace = 0,
  kReadOutsideWorkspace,
  kEditWorkspace,
  kEditOutsideWorkspace,
  kBash,
  kMcpReadOnly,
  kMcpMutating,
  kOtherDynamic,
  kAutoAllowed,
};

[[nodiscard]] constexpr std::string_view ToolCategoryName(
    ToolCategory category) noexcept {
  switch (category) {
    case ToolCategory::kReadWorkspace:
      return "read_workspace";
    case ToolCategory::kReadOutsideWorkspace:
      return "read_outside_workspace";
    case ToolCategory::kEditWorkspace:
      return "edit_workspace";
    case ToolCategory::kEditOutsideWorkspace:
      return "edit_outside_workspace";
    case ToolCategory::kBash:
      return "bash";
    case ToolCategory::kMcpReadOnly:
      return "mcp_read_only";
    case ToolCategory::kMcpMutating:
      return "mcp_mutating";
    case ToolCategory::kOtherDynamic:
      return "other_dynamic";
    case ToolCategory::kAutoAllowed:
      return "auto_allowed";
  }
  return "other_dynamic";
}

// Per-tool declarative authorization override.
struct ToolPolicyRule {
  std::optional<PolicyDisposition> disposition{};

  constexpr ToolPolicyRule() = default;
  explicit constexpr ToolPolicyRule(PolicyDisposition disp) noexcept
      : disposition(disp) {}

  bool operator==(const ToolPolicyRule&) const = default;
};

// Per-MCP-server declarative authorization rule. Specific tool rules take
// precedence over server-level read_only / mutating overrides, which in turn
// take precedence over ExecutionPolicy's default mcp_read_only / mcp_mutating
// dispositions.
struct McpServerPolicyRule {
  std::optional<PolicyDisposition> read_only{};
  std::optional<PolicyDisposition> mutating{};
  // Keyed by unqualified MCP tool name (preferred) or qualified tool name.
  std::map<std::string, ToolPolicyRule> tool_rules{};

  bool operator==(const McpServerPolicyRule&) const = default;
};

// Host-neutral declarative Execution Policy governing Tool Pipeline calls
// (direct, deferred `tool_call`, and nested `codemode` calls). Strictly
// orthogonal to startup Project Trust.
struct ExecutionPolicy {
  PolicyDisposition read_workspace{PolicyDisposition::kAllow};
  PolicyDisposition read_outside_workspace{PolicyDisposition::kAllow};
  PolicyDisposition edit_workspace{PolicyDisposition::kAllow};
  PolicyDisposition edit_outside_workspace{PolicyDisposition::kAllow};
  PolicyDisposition bash{PolicyDisposition::kAllow};
  PolicyDisposition mcp_read_only{PolicyDisposition::kAllow};
  PolicyDisposition mcp_mutating{PolicyDisposition::kAllow};
  PolicyDisposition other_dynamic{PolicyDisposition::kAllow};
  // Additional allowed roots beyond the session workspace root
  // The Session Channel rejects invalid directories before publishing a policy.
  // The Tool Pipeline ignores roots it cannot resolve at use.
  std::vector<std::string> extra_roots{};
  // Additional read-only allowed roots beyond `[cwd, ...extra_roots]`.
  // Reads (`read`, `grep`, `find`, `ls`, `read_many`) targeting paths inside
  // `extra_read_roots` evaluate as `read_workspace`, while writes/edits
  // (`write`, `edit`, `edit_many`) targeting paths only in `extra_read_roots`
  // still evaluate as `edit_outside_workspace`.
  std::vector<std::string> extra_read_roots{};
  // Per-MCP-server and per-tool authorization overrides.
  std::map<std::string, McpServerPolicyRule> mcp_server_rules{};
  // Top-level per-tool overrides (e.g., qualified MCP tool names). Cannot
  // override universal auto-allowed tools (`tool_search`, `codemode`).
  std::map<std::string, ToolPolicyRule> tool_rules{};
  // Informational preset label ("full_access" | "auto_accept_edits" |
  // "approval_required" | custom). Evaluation depends solely on the
  // declarative fields above.
  std::string preset{};

  [[nodiscard]] static ExecutionPolicy FullAccess(
      std::vector<std::string> extra_roots = {},
      std::vector<std::string> extra_read_roots = {}) {
    ExecutionPolicy p{};
    p.extra_roots = std::move(extra_roots);
    p.extra_read_roots = std::move(extra_read_roots);
    p.preset = "full_access";
    return p;
  }

  [[nodiscard]] static ExecutionPolicy AutoAcceptEdits(
      std::vector<std::string> extra_roots = {},
      std::vector<std::string> extra_read_roots = {}) {
    ExecutionPolicy p{};
    p.read_workspace = PolicyDisposition::kAllow;
    p.read_outside_workspace = PolicyDisposition::kAsk;
    p.edit_workspace = PolicyDisposition::kAllow;
    p.edit_outside_workspace = PolicyDisposition::kAsk;
    p.bash = PolicyDisposition::kAsk;
    p.mcp_read_only = PolicyDisposition::kAllow;
    p.mcp_mutating = PolicyDisposition::kAsk;
    p.other_dynamic = PolicyDisposition::kAsk;
    p.extra_roots = std::move(extra_roots);
    p.extra_read_roots = std::move(extra_read_roots);
    p.preset = "auto_accept_edits";
    return p;
  }

  [[nodiscard]] static ExecutionPolicy ApprovalRequired(
      std::vector<std::string> extra_roots = {},
      std::vector<std::string> extra_read_roots = {}) {
    ExecutionPolicy p{};
    p.read_workspace = PolicyDisposition::kAllow;
    p.read_outside_workspace = PolicyDisposition::kAsk;
    p.edit_workspace = PolicyDisposition::kAsk;
    p.edit_outside_workspace = PolicyDisposition::kAsk;
    p.bash = PolicyDisposition::kAsk;
    p.mcp_read_only = PolicyDisposition::kAsk;
    p.mcp_mutating = PolicyDisposition::kAsk;
    p.other_dynamic = PolicyDisposition::kAsk;
    p.extra_roots = std::move(extra_roots);
    p.extra_read_roots = std::move(extra_read_roots);
    p.preset = "approval_required";
    return p;
  }

  bool operator==(const ExecutionPolicy&) const = default;
};

// Resolve and validate explicit authorization roots before publishing a policy.
[[nodiscard]] Status ResolvePolicyRoots(ExecutionPolicy& policy,
                                        std::string_view cwd);

// Check that tool and server rules only tighten their categories and that the
// candidate stays within the supplied preset or launch policy. Resolve roots
// against the Session cwd before comparing launch authority.
[[nodiscard]] Status ValidatePolicyReplacement(
    const ExecutionPolicy& launch, const ExecutionPolicy& candidate);

enum class SessionGrantKind : std::uint8_t {
  kWorkspaceEdits = 0,
  kOutsideReadDir,
  kOutsideEditDir,
  kBash,
  kMcpTool,
  kMcpServerReadOnly,
  kDynamicTool,
};

// Narrow, ephemeral session-scoped grant recorded by `accept_for_session` and
// automatically cleared whenever Execution Policy changes or the session
// resets.
struct SessionGrant {
  SessionGrantKind kind{SessionGrantKind::kWorkspaceEdits};
  // Canonical parent directory for kOutsideReadDir / kOutsideEditDir.
  std::string directory{};
  // MCP server name for kMcpTool / kMcpServerReadOnly.
  std::string mcp_server{};
  // Tool name for kMcpTool / kDynamicTool.
  std::string tool_name{};
  // Self-describing human-readable label for UI / External Host presentation.
  std::string label{};

  bool operator==(const SessionGrant&) const = default;
};

enum class ToolApprovalDecisionKind : std::uint8_t {
  kAccept = 0,
  kAcceptForSession,
  kDecline,
  kCancel,
};

[[nodiscard]] constexpr std::string_view ToolApprovalDecisionKindName(
    ToolApprovalDecisionKind kind) noexcept {
  switch (kind) {
    case ToolApprovalDecisionKind::kAccept:
      return "accept";
    case ToolApprovalDecisionKind::kAcceptForSession:
      return "accept_for_session";
    case ToolApprovalDecisionKind::kDecline:
      return "decline";
    case ToolApprovalDecisionKind::kCancel:
      return "cancel";
  }
  return "decline";
}

struct ToolApprovalDecision {
  ToolApprovalDecisionKind kind{ToolApprovalDecisionKind::kDecline};
  // Optional operator feedback attached when `kind == kDecline`.
  std::string feedback{};
  // Optional explicit grants for `kAcceptForSession` (defaults to the request's
  // `proposed_session_grants` when empty).
  std::vector<SessionGrant> session_grants{};

  bool operator==(const ToolApprovalDecision&) const = default;
};

struct ToolApprovalRequest {
  std::string tool_call_id{};
  // Parent `codemode` tool_call_id when `nested_in_codemode` is true.
  std::string parent_tool_call_id{};
  std::string tool_name{};
  // Single-target tools a multi-target call acts as (`read_many` -> `read`;
  // `edit_many` -> `edit` and/or `write`). `tool_rules` for each one govern the
  // call alongside rules for `tool_name`, and the strictest result wins.
  std::vector<std::string> acts_as{};
  std::string arguments_json{};
  ToolCategory category{ToolCategory::kOtherDynamic};
  bool nested_in_codemode{false};
  bool unwrapped_tool_call{false};
  // Target paths evaluated up front (canonicalized when resolvable; raw
  // resolved path when canonicalization failed closed).
  std::vector<std::string> target_paths{};
  // Subset of `target_paths` falling outside allowed roots (including symlink
  // escapes and unresolvable targets).
  std::vector<std::string> outside_root_paths{};
  // True when `target_paths` includes at least one path inside allowed roots.
  bool touches_workspace{false};
  // Command string for `bash`.
  std::string command{};
  // Resolved MCP server and raw tool name for MCP tools.
  std::optional<std::string> mcp_server{};
  std::optional<std::string> mcp_tool_name{};
  bool read_only{false};
  // Narrow self-describing session grants proposed for `accept_for_session`.
  std::vector<SessionGrant> proposed_session_grants{};
  std::string reason{};
  // Internal marker set when a `pre_tool_use` Lifecycle Hook forces `ask`:
  // bypasses `SessionGrant` and policy `allow` auto-approval, and prevents
  // session FIFO re-evaluation from auto-accepting. Not serialized on the
  // Host Protocol `ToolApprovalRequest` wire.
  bool hook_forced{false};

  bool operator==(const ToolApprovalRequest&) const = default;
};

}  // namespace pike::tools
