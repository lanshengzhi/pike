#include "ExecutionPolicyInternal.hpp"
#include "McpInternal.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/PathUtils.hpp"
#include "pike/support/StringUtils.hpp"

#include <limits.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tools::detail {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxSymlinkHops = 40U;

std::string StripTrailingSlash(std::string s) {
  while (s.size() > 1U && s.back() == '/') {
    s.pop_back();
  }
  return s;
}

std::string NormalizeLexicalPath(const fs::path& p) {
  return StripTrailingSlash(p.lexically_normal().generic_string());
}

bool IsMissingFileError(const std::error_code& ec) noexcept {
  return ec == std::errc::no_such_file_or_directory ||
         ec == std::errc::not_a_directory;
}

std::string ParentDirectoryOf(std::string_view canonical_or_raw) {
  const fs::path p{canonical_or_raw};
  const fs::path parent = p.parent_path();
  if (parent.empty()) {
    return std::string{canonical_or_raw};
  }
  return StripTrailingSlash(parent.generic_string());
}

bool IsInsideAnyRoot(std::string_view canonical_path,
                     std::span<const std::string> canonical_roots) noexcept {
  for (const std::string& root : canonical_roots) {
    if (IsPathWithinCanonicalRoot(canonical_path, root)) {
      return true;
    }
  }
  return false;
}

bool IsCoveredByOutsideDirGrant(std::span<const SessionGrant> grants,
                                SessionGrantKind expected_kind,
                                std::string_view target_path) {
  const std::optional<std::string> canon =
      CanonicalizePathFailClosed(target_path);
  if (!canon.has_value()) {
    // Fail closed: unresolvable/cyclic targets are never auto-granted by a
    // directory grant.
    return false;
  }
  for (const SessionGrant& g : grants) {
    if (g.kind == expected_kind && !g.directory.empty() &&
        IsPathWithinCanonicalRoot(*canon, g.directory)) {
      return true;
    }
  }
  return false;
}

bool HasGrantKind(std::span<const SessionGrant> grants,
                  SessionGrantKind kind) noexcept {
  return std::any_of(grants.begin(), grants.end(),
                     [kind](const SessionGrant& g) { return g.kind == kind; });
}

void PushUniqueGrant(std::vector<SessionGrant>& out, SessionGrant grant) {
  if (std::find(out.begin(), out.end(), grant) == out.end()) {
    out.push_back(std::move(grant));
  }
}

std::optional<PolicyDisposition> FindToolRuleDisposition(
    const std::map<std::string, ToolPolicyRule>& rules,
    const std::string& key) {
  if (const auto it = rules.find(key); it != rules.end()) {
    return it->second.disposition;
  }
  return std::nullopt;
}

const McpServerPolicyRule* FindMcpServerRule(const ExecutionPolicy& policy,
                                             const ToolApprovalRequest& req) {
  if (!req.mcp_server.has_value()) {
    return nullptr;
  }
  if (const auto it = policy.mcp_server_rules.find(*req.mcp_server);
      it != policy.mcp_server_rules.end()) {
    return &it->second;
  }
  return nullptr;
}

template <typename Fn>
auto LookupToolPolicyRule(const ExecutionPolicy& policy,
                          const McpServerPolicyRule* server_rule,
                          const ToolApprovalRequest& req, const Fn& extract) {
  using ResultT = std::invoke_result_t<Fn, const ToolPolicyRule&>;
  auto probe = [&](const std::map<std::string, ToolPolicyRule>& rules,
                   const std::string& key) -> ResultT {
    if (const auto it = rules.find(key); it != rules.end()) {
      return extract(it->second);
    }
    return ResultT{};
  };
  if (server_rule != nullptr) {
    if (req.mcp_tool_name.has_value()) {
      if (auto res = probe(server_rule->tool_rules, *req.mcp_tool_name)) {
        return res;
      }
    }
    if (auto res = probe(server_rule->tool_rules, req.tool_name)) {
      return res;
    }
  }
  return probe(policy.tool_rules, req.tool_name);
}

PolicyDisposition BaseMcpDisposition(const ExecutionPolicy& policy,
                                     const ToolApprovalRequest& req) {
  const McpServerPolicyRule* server_rule = FindMcpServerRule(policy, req);
  if (const auto d = LookupToolPolicyRule(
          policy, server_rule, req,
          [](const ToolPolicyRule& r) { return r.disposition; });
      d.has_value()) {
    return *d;
  }
  if (server_rule != nullptr) {
    if (req.read_only && server_rule->read_only.has_value()) {
      return *server_rule->read_only;
    }
    if (!req.read_only && server_rule->mutating.has_value()) {
      return *server_rule->mutating;
    }
  }
  return req.read_only ? policy.mcp_read_only : policy.mcp_mutating;
}

bool IsMcpResourceTool(std::string_view name) noexcept {
  return name == "list_mcp_resources" ||
         name == "list_mcp_resource_templates" || name == "read_mcp_resource";
}

}  // namespace

std::optional<std::string> CanonicalizePathFailClosed(
    std::string_view resolved_path) {
  if (resolved_path.empty() || resolved_path.front() != '/' ||
      resolved_path.find('\0') != std::string_view::npos) {
    return std::nullopt;
  }

  fs::path current = NormalizeLexicalPath(fs::path{resolved_path});
  for (std::size_t hops = 0U; hops <= kMaxSymlinkHops; ++hops) {
    std::error_code ec;
    fs::path canon = fs::canonical(current, ec);
    if (!ec && !canon.empty()) {
      return StripTrailingSlash(canon.generic_string());
    }
    if (ec && !IsMissingFileError(ec)) {
      // ELOOP, EACCES, ENAMETOOLONG, etc.: fail closed.
      return std::nullopt;
    }

    // Peel components from the right until we reach an existing entry (or a
    // symlink, including dangling symlinks).
    std::vector<fs::path> suffix;
    fs::path probe = current;
    bool restarted_for_symlink = false;
    while (!probe.empty()) {
      std::error_code st_ec;
      const fs::file_status st = fs::symlink_status(probe, st_ec);
      if (st_ec) {
        if (!IsMissingFileError(st_ec)) {
          return std::nullopt;
        }
      } else if (st.type() == fs::file_type::symlink) {
        if (hops == kMaxSymlinkHops) {
          return std::nullopt;
        }
        std::error_code rl_ec;
        fs::path target = fs::read_symlink(probe, rl_ec);
        if (rl_ec || target.empty()) {
          return std::nullopt;
        }
        fs::path next =
            target.is_absolute() ? target : (probe.parent_path() / target);
        for (auto it = suffix.rbegin(); it != suffix.rend(); ++it) {
          next /= *it;
        }
        current = NormalizeLexicalPath(next);
        if (current.empty() || current.generic_string().front() != '/') {
          return std::nullopt;
        }
        restarted_for_symlink = true;
        break;
      } else if (st.type() != fs::file_type::not_found) {
        // Existing non-symlink ancestor: canonicalize it and re-attach suffix.
        std::error_code anc_ec;
        fs::path anc_canon = fs::canonical(probe, anc_ec);
        if (anc_ec || anc_canon.empty()) {
          return std::nullopt;
        }
        for (auto it = suffix.rbegin(); it != suffix.rend(); ++it) {
          anc_canon /= *it;
        }
        return NormalizeLexicalPath(anc_canon);
      }

      const fs::path parent = probe.parent_path();
      if (parent == probe) {
        // Reached "/" and couldn't canonicalize it: fail closed.
        return std::nullopt;
      }
      suffix.push_back(probe.filename());
      probe = parent;
    }
    if (!restarted_for_symlink) {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

bool IsPathWithinCanonicalRoot(std::string_view canonical_path,
                               std::string_view canonical_root) noexcept {
  if (canonical_path.empty() || canonical_root.empty()) {
    return false;
  }
  if (canonical_root == "/") {
    return canonical_path.front() == '/';
  }
  if (canonical_path == canonical_root) {
    return true;
  }
  return canonical_path.size() > canonical_root.size() &&
         canonical_path.starts_with(canonical_root) &&
         canonical_path[canonical_root.size()] == '/';
}

void AppendCanonicalRoot(std::vector<std::string>& roots, std::string root) {
  if (std::ranges::find(roots, root) == roots.end()) {
    roots.push_back(std::move(root));
  }
}

std::vector<std::string> CanonicalizeAllowedRoots(
    std::string_view workspace_root, std::span<const std::string> extra_roots) {
  std::vector<std::string> roots;
  auto add_root = [&](std::string_view raw) {
    if (raw.empty()) {
      return;
    }
    std::string resolved;
    if (auto res = pike::ResolvePathToCwd(raw, workspace_root);
        res.has_value()) {
      resolved = std::move(*res);
    } else {
      return;
    }
    std::array<char, PATH_MAX> buf{};
    if (::realpath(resolved.c_str(), buf.data()) == nullptr) {
      return;
    }
    AppendCanonicalRoot(roots, StripTrailingSlash(std::string{buf.data()}));
  };
  add_root(workspace_root);
  for (const std::string& extra : extra_roots) {
    add_root(extra);
  }
  return roots;
}

bool IsUniversallyAutoAllowedTool(std::string_view name) noexcept {
  return name == "tool_search" || name == "codemode";
}

std::pair<std::optional<std::string>, std::optional<std::string>>
ResolveMcpToolIdentity(const DynamicTool& dyn) {
  if (dyn.mcp_server.has_value() && !dyn.mcp_server->empty()) {
    return {dyn.mcp_server,
            dyn.mcp_tool_name.has_value() && !dyn.mcp_tool_name->empty()
                ? dyn.mcp_tool_name
                : std::optional<std::string>{dyn.schema.name}};
  }
  const std::string_view name = dyn.schema.name;
  if (name.starts_with("mcp__")) {
    const std::string_view rest = name.substr(5U);
    if (const std::size_t sep = rest.find("__");
        sep != std::string_view::npos && sep > 0U && sep + 2U < rest.size()) {
      return {std::string{rest.substr(0U, sep)},
              std::string{rest.substr(sep + 2U)}};
    }
  }
  return {std::nullopt, std::nullopt};
}

namespace {

// Builds one atomic request covering every target of a multi-file call.
// `acts_as` names the single-target tools whose `tool_rules` also govern it.
ToolApprovalRequest BuildApprovalRequestForMultiPath(
    const ToolCallRequest& raw_req, std::string parent_tool_call_id,
    bool is_edit, std::vector<std::string> acts_as,
    std::span<const std::string> resolved_paths,
    std::span<const std::string> canonical_roots) {
  ToolApprovalRequest req{
      .tool_call_id = raw_req.id,
      .parent_tool_call_id = std::move(parent_tool_call_id),
      .tool_name = raw_req.name,
      .acts_as = std::move(acts_as),
      .arguments_json = raw_req.arguments,
      .nested_in_codemode = true,
      .read_only = !is_edit,
  };
  bool any_inside = false;
  bool any_outside = false;
  for (const std::string& resolved : resolved_paths) {
    const std::optional<std::string> canon =
        CanonicalizePathFailClosed(resolved);
    const std::string recorded = canon.has_value() ? *canon : resolved;
    req.target_paths.push_back(recorded);
    if (canon.has_value() && IsInsideAnyRoot(*canon, canonical_roots)) {
      any_inside = true;
    } else {
      any_outside = true;
      req.outside_root_paths.push_back(recorded);
      if (canon.has_value()) {
        const std::string dir = ParentDirectoryOf(*canon);
        PushUniqueGrant(
            req.proposed_session_grants,
            SessionGrant{
                .kind = is_edit ? SessionGrantKind::kOutsideEditDir
                                : SessionGrantKind::kOutsideReadDir,
                .directory = dir,
                .label = std::string{is_edit ? "Allow edits under "
                                             : "Allow reads under "} +
                         dir + " for this session",
            });
      }
    }
  }
  req.touches_workspace = any_inside;
  if (is_edit && any_inside) {
    PushUniqueGrant(req.proposed_session_grants,
                    SessionGrant{
                        .kind = SessionGrantKind::kWorkspaceEdits,
                        .label = "Allow workspace edits for this session",
                    });
  }
  if (is_edit) {
    req.category = any_outside ? ToolCategory::kEditOutsideWorkspace
                               : ToolCategory::kEditWorkspace;
    req.reason = any_outside
                     ? ("Edit " + std::to_string(req.target_paths.size()) +
                        " files (including outside allowed roots)")
                     : ("Edit " + std::to_string(req.target_paths.size()) +
                        " workspace files");
  } else {
    req.category = any_outside ? ToolCategory::kReadOutsideWorkspace
                               : ToolCategory::kReadWorkspace;
    req.reason = any_outside
                     ? ("Read " + std::to_string(req.target_paths.size()) +
                        " files (including outside allowed roots)")
                     : ("Read " + std::to_string(req.target_paths.size()) +
                        " workspace files");
  }
  return req;
}

}  // namespace

ToolApprovalRequest BuildApprovalRequestForCall(
    const ValidatedCall& call, std::span<const std::string> canonical_roots,
    bool nested_in_codemode, std::string parent_tool_call_id) {
  if (std::holds_alternative<ReadManyArgs>(call.args)) {
    return BuildApprovalRequestForMultiPath(
        call.request, std::move(parent_tool_call_id), /*is_edit=*/false,
        {"read"}, call.read_many_paths, canonical_roots);
  }
  if (const auto* edit_many = std::get_if<EditManyArgs>(&call.args)) {
    std::vector<std::string> acts_as;
    std::vector<std::string> paths;
    for (const EditManyFileEntry& file : edit_many->files) {
      const std::string_view tool = file.content.has_value() ? "write" : "edit";
      if (!std::ranges::contains(acts_as, tool)) acts_as.emplace_back(tool);
    }
    for (const ApprovedTarget& target : call.edit_many_targets) {
      paths.push_back(target.resolved_path);
    }
    return BuildApprovalRequestForMultiPath(
        call.request, std::move(parent_tool_call_id), /*is_edit=*/true,
        std::move(acts_as), paths, canonical_roots);
  }
  ToolApprovalRequest req{
      .tool_call_id = call.request.id,
      .parent_tool_call_id = std::move(parent_tool_call_id),
      .tool_name = call.request.name,
      .arguments_json = call.request.arguments,
      .nested_in_codemode = nested_in_codemode,
      .unwrapped_tool_call = call.is_unwrapped_tool_call,
  };

  if (IsUniversallyAutoAllowedTool(call.request.name)) {
    req.category = ToolCategory::kAutoAllowed;
    req.read_only = (call.spec != nullptr && call.spec->read_only);
    return req;
  }

  if (call.spec != nullptr) {
    req.read_only = call.spec->read_only;
    switch (call.spec->kind) {
      case ToolKind::kRead:
      case ToolKind::kGrep:
      case ToolKind::kFind:
      case ToolKind::kLs: {
        const std::optional<std::string> canon =
            CanonicalizePathFailClosed(call.resolved_path);
        const std::string recorded =
            canon.has_value() ? *canon : call.resolved_path;
        req.target_paths.push_back(recorded);
        const bool inside =
            canon.has_value() && IsInsideAnyRoot(*canon, canonical_roots);
        req.touches_workspace = inside;
        if (inside) {
          req.category = ToolCategory::kReadWorkspace;
          req.reason = "Read inside allowed roots";
        } else {
          req.category = ToolCategory::kReadOutsideWorkspace;
          req.outside_root_paths.push_back(recorded);
          if (canon.has_value()) {
            const std::string dir = ParentDirectoryOf(*canon);
            PushUniqueGrant(
                req.proposed_session_grants,
                SessionGrant{
                    .kind = SessionGrantKind::kOutsideReadDir,
                    .directory = dir,
                    .label = "Allow reads under " + dir + " for this session",
                });
          }
          req.reason = "Read outside allowed roots: " + recorded;
        }
        return req;
      }
      case ToolKind::kWrite:
      case ToolKind::kEdit: {
        const std::optional<std::string> canon =
            CanonicalizePathFailClosed(call.resolved_path);
        const std::string recorded =
            canon.has_value() ? *canon : call.resolved_path;
        req.target_paths.push_back(recorded);
        const bool inside =
            canon.has_value() && IsInsideAnyRoot(*canon, canonical_roots);
        req.touches_workspace = inside;
        if (inside) {
          req.category = ToolCategory::kEditWorkspace;
          PushUniqueGrant(req.proposed_session_grants,
                          SessionGrant{
                              .kind = SessionGrantKind::kWorkspaceEdits,
                              .label = "Allow workspace edits for this session",
                          });
          req.reason = "Edit inside allowed roots: " + recorded;
        } else {
          req.category = ToolCategory::kEditOutsideWorkspace;
          req.outside_root_paths.push_back(recorded);
          if (canon.has_value()) {
            const std::string dir = ParentDirectoryOf(*canon);
            PushUniqueGrant(
                req.proposed_session_grants,
                SessionGrant{
                    .kind = SessionGrantKind::kOutsideEditDir,
                    .directory = dir,
                    .label = "Allow edits under " + dir + " for this session",
                });
          }
          req.reason = "Edit outside allowed roots: " + recorded;
        }
        return req;
      }
      case ToolKind::kBash: {
        req.category = ToolCategory::kBash;
        req.command = std::get<BashArgs>(call.args).command;
        PushUniqueGrant(req.proposed_session_grants,
                        SessionGrant{
                            .kind = SessionGrantKind::kBash,
                            .label = "Allow bash commands for this session",
                        });
        req.reason = "Execute shell command";
        return req;
      }
      case ToolKind::kToolSearch:
      case ToolKind::kCodemode:
      case ToolKind::kToolCall:
      case ToolKind::kReadMany:
      case ToolKind::kEditMany:
        req.category = ToolCategory::kAutoAllowed;
        return req;
    }
  }

  if (call.dynamic != nullptr) {
    req.read_only =
        call.dynamic->read_only || IsMcpResourceTool(call.dynamic->schema.name);
    auto [srv, raw_tool] = ResolveMcpToolIdentity(*call.dynamic);
    if (srv.has_value() || IsMcpResourceTool(call.dynamic->schema.name)) {
      req.mcp_server = std::move(srv);
      req.mcp_tool_name = std::move(raw_tool);
      req.category = req.read_only ? ToolCategory::kMcpReadOnly
                                   : ToolCategory::kMcpMutating;
      if (req.read_only && req.mcp_server.has_value()) {
        PushUniqueGrant(req.proposed_session_grants,
                        SessionGrant{
                            .kind = SessionGrantKind::kMcpServerReadOnly,
                            .mcp_server = *req.mcp_server,
                            .label = "Allow read-only tools on MCP server '" +
                                     *req.mcp_server + "' for this session",
                        });
      } else {
        PushUniqueGrant(
            req.proposed_session_grants,
            SessionGrant{
                .kind = SessionGrantKind::kMcpTool,
                .mcp_server = req.mcp_server.value_or(std::string{}),
                .tool_name = req.tool_name,
                .label =
                    "Allow MCP tool '" + req.tool_name + "' for this session",
            });
      }
      req.reason =
          (req.read_only ? "Run read-only MCP tool '" : "Run MCP tool '") +
          req.tool_name + "'";
      return req;
    }

    req.category = ToolCategory::kOtherDynamic;
    PushUniqueGrant(
        req.proposed_session_grants,
        SessionGrant{
            .kind = SessionGrantKind::kDynamicTool,
            .tool_name = req.tool_name,
            .label = "Allow tool '" + req.tool_name + "' for this session",
        });
    req.reason = "Run dynamic tool '" + req.tool_name + "'";
  }
  return req;
}

namespace {

bool AllOutsidePathsCovered(std::span<const std::string> outside_paths,
                            std::span<const SessionGrant> session_grants,
                            SessionGrantKind grant_kind) {
  return std::all_of(
      outside_paths.begin(), outside_paths.end(), [&](const std::string& p) {
        return IsCoveredByOutsideDirGrant(session_grants, grant_kind, p);
      });
}

constexpr PolicyDisposition Strictest(PolicyDisposition a,
                                      PolicyDisposition b) noexcept {
  if (a == PolicyDisposition::kDeny || b == PolicyDisposition::kDeny) {
    return PolicyDisposition::kDeny;
  }
  if (a == PolicyDisposition::kAsk || b == PolicyDisposition::kAsk) {
    return PolicyDisposition::kAsk;
  }
  return PolicyDisposition::kAllow;
}

// Evaluates path dispositions under an optional explicit tool rule.
PolicyDisposition EvaluatePathsUnderRule(
    std::optional<PolicyDisposition> rule_opt,
    std::span<const SessionGrant> session_grants,
    const ToolApprovalRequest& request, PolicyDisposition inside_disp,
    PolicyDisposition outside_disp, SessionGrantKind outside_grant_kind,
    std::optional<SessionGrantKind> inside_grant_kind) {
  bool tool_rule_asks = false;
  if (rule_opt.has_value()) {
    const PolicyDisposition rule = *rule_opt;
    if (rule == PolicyDisposition::kDeny || rule == PolicyDisposition::kAllow) {
      return rule;
    }
    tool_rule_asks = true;
    inside_disp = PolicyDisposition::kAsk;
    outside_disp = PolicyDisposition::kAsk;
  }
  const bool has_inside = request.touches_workspace;
  const bool has_outside = !request.outside_root_paths.empty();
  if ((has_inside && inside_disp == PolicyDisposition::kDeny) ||
      (has_outside && outside_disp == PolicyDisposition::kDeny)) {
    return PolicyDisposition::kDeny;
  }
  const bool inside_uncovered =
      has_inside && inside_disp == PolicyDisposition::kAsk &&
      (!inside_grant_kind.has_value() ||
       !HasGrantKind(session_grants, *inside_grant_kind));
  const bool outside_uncovered =
      has_outside && outside_disp == PolicyDisposition::kAsk &&
      !AllOutsidePathsCovered(request.outside_root_paths, session_grants,
                              outside_grant_kind);
  if (tool_rule_asks && !has_inside && !has_outside) {
    return PolicyDisposition::kAsk;
  }
  return (inside_uncovered || outside_uncovered) ? PolicyDisposition::kAsk
                                                 : PolicyDisposition::kAllow;
}

PolicyDisposition EvaluatePathRequest(
    const ExecutionPolicy& policy, std::span<const SessionGrant> session_grants,
    const ToolApprovalRequest& request, PolicyDisposition inside_disp,
    PolicyDisposition outside_disp, SessionGrantKind outside_grant_kind,
    std::optional<SessionGrantKind> inside_grant_kind) {
  const std::optional<PolicyDisposition> own_rule =
      FindToolRuleDisposition(policy.tool_rules, request.tool_name);
  auto evaluate = [&](std::optional<PolicyDisposition> rule) {
    return EvaluatePathsUnderRule(rule, session_grants, request, inside_disp,
                                  outside_disp, outside_grant_kind,
                                  inside_grant_kind);
  };
  if (request.acts_as.empty()) {
    return evaluate(own_rule);
  }
  // Each acted-as tool is judged by the stricter of its own rule and the
  // call's rule, falling back to category dispositions only when neither
  // exists, so a rule for `edit` never relaxes a `write`.
  PolicyDisposition result = PolicyDisposition::kAllow;
  for (const std::string& name : request.acts_as) {
    std::optional<PolicyDisposition> rule =
        FindToolRuleDisposition(policy.tool_rules, name);
    if (rule.has_value() && own_rule.has_value()) {
      rule = Strictest(*rule, *own_rule);
    } else if (!rule.has_value()) {
      rule = own_rule;
    }
    result = Strictest(result, evaluate(rule));
  }
  return result;
}

PolicyDisposition EvaluateMcpRequest(
    const ExecutionPolicy& policy, std::span<const SessionGrant> session_grants,
    const ToolApprovalRequest& request) {
  const PolicyDisposition base = BaseMcpDisposition(policy, request);
  if (base != PolicyDisposition::kAsk) {
    return base;
  }
  const bool granted = std::any_of(
      session_grants.begin(), session_grants.end(), [&](const SessionGrant& g) {
        const bool server_ro = g.kind == SessionGrantKind::kMcpServerReadOnly &&
                               request.read_only &&
                               request.mcp_server.has_value() &&
                               g.mcp_server == *request.mcp_server;
        const bool exact_tool = g.kind == SessionGrantKind::kMcpTool &&
                                g.tool_name == request.tool_name;
        return server_ro || exact_tool;
      });
  return granted ? PolicyDisposition::kAllow : PolicyDisposition::kAsk;
}

PolicyDisposition EvaluateDynamicRequest(
    const ExecutionPolicy& policy, std::span<const SessionGrant> session_grants,
    const ToolApprovalRequest& request) {
  PolicyDisposition base = policy.other_dynamic;
  if (const auto d =
          FindToolRuleDisposition(policy.tool_rules, request.tool_name);
      d.has_value()) {
    base = *d;
  }
  if (base != PolicyDisposition::kAsk) {
    return base;
  }
  const bool granted = std::any_of(
      session_grants.begin(), session_grants.end(), [&](const SessionGrant& g) {
        return g.kind == SessionGrantKind::kDynamicTool &&
               g.tool_name == request.tool_name;
      });
  return granted ? PolicyDisposition::kAllow : PolicyDisposition::kAsk;
}

void ApplyExtraReadRootsToRequest(const ExecutionPolicy& policy,
                                  ToolApprovalRequest& request) {
  if ((request.category != ToolCategory::kReadOutsideWorkspace &&
       request.category != ToolCategory::kReadWorkspace) ||
      policy.extra_read_roots.empty() || request.outside_root_paths.empty()) {
    return;
  }
  const std::vector<std::string> canonical_read_roots =
      CanonicalizeAllowedRoots({}, policy.extra_read_roots);
  if (canonical_read_roots.empty()) {
    return;
  }

  std::vector<std::string> remaining_outside;
  remaining_outside.reserve(request.outside_root_paths.size());
  bool promoted_any = false;
  for (const std::string& path : request.outside_root_paths) {
    const std::optional<std::string> canon = CanonicalizePathFailClosed(path);
    if (canon.has_value() && IsInsideAnyRoot(*canon, canonical_read_roots)) {
      promoted_any = true;
    } else {
      remaining_outside.push_back(path);
    }
  }
  if (!promoted_any) {
    return;
  }

  request.touches_workspace = true;
  request.outside_root_paths = std::move(remaining_outside);
  std::erase_if(request.proposed_session_grants, [](const SessionGrant& g) {
    return g.kind == SessionGrantKind::kOutsideReadDir;
  });
  for (const std::string& outside : request.outside_root_paths) {
    if (const std::optional<std::string> canon =
            CanonicalizePathFailClosed(outside);
        canon.has_value()) {
      const std::string dir = ParentDirectoryOf(*canon);
      PushUniqueGrant(
          request.proposed_session_grants,
          SessionGrant{
              .kind = SessionGrantKind::kOutsideReadDir,
              .directory = dir,
              .label = "Allow reads under " + dir + " for this session",
          });
    }
  }
  if (request.outside_root_paths.empty()) {
    request.category = ToolCategory::kReadWorkspace;
    request.reason = "Read inside allowed roots";
  }
}

PolicyEvaluation EvaluateNormalizedRequest(
    const ExecutionPolicy& policy, std::span<const SessionGrant> session_grants,
    const ToolApprovalRequest& request) {
  if (request.category == ToolCategory::kAutoAllowed ||
      IsUniversallyAutoAllowedTool(request.tool_name)) {
    return {.disposition = PolicyDisposition::kAllow};
  }
  switch (request.category) {
    case ToolCategory::kReadWorkspace:
    case ToolCategory::kReadOutsideWorkspace:
      return {.disposition = EvaluatePathRequest(
                  policy, session_grants, request, policy.read_workspace,
                  policy.read_outside_workspace,
                  SessionGrantKind::kOutsideReadDir, std::nullopt)};
    case ToolCategory::kEditWorkspace:
    case ToolCategory::kEditOutsideWorkspace:
      return {.disposition = EvaluatePathRequest(
                  policy, session_grants, request, policy.edit_workspace,
                  policy.edit_outside_workspace,
                  SessionGrantKind::kOutsideEditDir,
                  SessionGrantKind::kWorkspaceEdits)};
    case ToolCategory::kBash: {
      PolicyDisposition base = policy.bash;
      if (const auto d =
              FindToolRuleDisposition(policy.tool_rules, request.tool_name);
          d.has_value()) {
        base = *d;
      }
      if (base == PolicyDisposition::kAsk &&
          HasGrantKind(session_grants, SessionGrantKind::kBash)) {
        return {.disposition = PolicyDisposition::kAllow};
      }
      return {.disposition = base};
    }
    case ToolCategory::kMcpReadOnly:
    case ToolCategory::kMcpMutating:
      return {.disposition =
                  EvaluateMcpRequest(policy, session_grants, request)};
    case ToolCategory::kOtherDynamic:
      return {.disposition =
                  EvaluateDynamicRequest(policy, session_grants, request)};
    case ToolCategory::kAutoAllowed:
      return {.disposition = PolicyDisposition::kAllow};
  }
  return {.disposition = PolicyDisposition::kDeny};
}

}  // namespace

PolicyEvaluation EvaluateToolApprovalRequestDetailed(
    const ExecutionPolicy& policy, std::span<const SessionGrant> session_grants,
    ToolApprovalRequest& request) {
  ApplyExtraReadRootsToRequest(policy, request);
  return EvaluateNormalizedRequest(policy, session_grants, request);
}

PolicyEvaluation EvaluateToolApprovalRequestDetailed(
    const ExecutionPolicy& policy, std::span<const SessionGrant> session_grants,
    const ToolApprovalRequest& request) {
  if ((request.category == ToolCategory::kReadOutsideWorkspace ||
       request.category == ToolCategory::kReadWorkspace) &&
      !policy.extra_read_roots.empty() && !request.outside_root_paths.empty()) {
    ToolApprovalRequest normalized = request;
    ApplyExtraReadRootsToRequest(policy, normalized);
    return EvaluateNormalizedRequest(policy, session_grants, normalized);
  }
  return EvaluateNormalizedRequest(policy, session_grants, request);
}

PolicyDisposition EvaluateToolApprovalRequest(
    const ExecutionPolicy& policy, std::span<const SessionGrant> session_grants,
    const ToolApprovalRequest& request) {
  return EvaluateToolApprovalRequestDetailed(policy, session_grants, request)
      .disposition;
}

void AppendUniqueSessionGrants(std::vector<SessionGrant>& target,
                               std::span<const SessionGrant> incoming) {
  for (const SessionGrant& g : incoming) {
    PushUniqueGrant(target, g);
  }
}

std::string FormatDeclinedMessage(std::string_view feedback) {
  const std::string_view trimmed = pike::TrimAscii(feedback);
  if (trimmed.empty()) {
    return "Tool execution declined by user.";
  }
  return "Tool execution declined by user. Feedback: " + std::string{trimmed};
}

ToolOutcome DeniedByPolicyOutcome(const ToolCallRequest& req,
                                  std::string message,
                                  std::string reason_code) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("decision", "denied");
  w.Field("reason", reason_code);
  w.Field("message", message);
  w.EndObject();
  ToolOutcome out = FailOutcome(
      req,
      pike::MakeError(pike::ErrorCode::kPermissionDenied, std::move(message)),
      {}, pike::ai::ToolEffect::kNotStarted);
  out.structured_json = w.Finish();
  return out;
}

ToolOutcome DeclinedByUserOutcome(const ToolCallRequest& req,
                                  std::string_view feedback) {
  std::string message = FormatDeclinedMessage(feedback);
  const std::string_view trimmed = pike::TrimAscii(feedback);
  pike::json::Writer w;
  w.BeginObject();
  w.Field("decision", "declined");
  if (!trimmed.empty()) {
    w.Field("feedback", trimmed);
  }
  w.Field("message", message);
  w.EndObject();
  ToolOutcome out = FailOutcome(
      req,
      pike::MakeError(pike::ErrorCode::kPermissionDenied, std::move(message)),
      {}, pike::ai::ToolEffect::kNotStarted);
  out.structured_json = w.Finish();
  return out;
}

ToolOutcome SkippedAfterDeclineOutcome(const ToolCallRequest& req) {
  std::string message =
      "Skipped because an earlier tool call in the batch was declined by user.";
  pike::json::Writer w;
  w.BeginObject();
  w.Field("decision", "skipped");
  w.Field("reason", "batch_declined");
  w.Field("message", message);
  w.EndObject();
  ToolOutcome out = FailOutcome(
      req,
      pike::MakeError(pike::ErrorCode::kPermissionDenied, std::move(message)),
      {}, pike::ai::ToolEffect::kNotStarted);
  out.structured_json = w.Finish();
  return out;
}

}  // namespace pike::tools::detail

namespace pike::tools {
namespace {

std::pair<PolicyDisposition, PolicyDisposition> ToolCategories(
    const ExecutionPolicy& policy, std::string_view name) {
  if (detail::IsMcpToolName(name)) {
    return {policy.mcp_read_only, policy.mcp_mutating};
  }
  const auto* spec = detail::FindScriptTool(name);
  if (spec == nullptr) return {policy.other_dynamic, policy.other_dynamic};
  if (spec->kind == detail::ToolKind::kBash) return {policy.bash, policy.bash};
  if (spec->read_only) {
    return {policy.read_workspace, policy.read_outside_workspace};
  }
  return {policy.edit_workspace, policy.edit_outside_workspace};
}

bool KeepsToolRestrictions(const ExecutionPolicy& launch,
                           const ExecutionPolicy& candidate) {
  for (const auto& [name, rule] : launch.tool_rules) {
    const auto [first, second] = ToolCategories(candidate, name);
    const auto effective =
        detail::FindToolRuleDisposition(candidate.tool_rules, name)
            .value_or(std::min(first, second));
    if (rule.disposition && effective < *rule.disposition) return false;
  }
  return true;
}

bool KeepsServerRestrictions(const ExecutionPolicy& launch,
                             const ExecutionPolicy& candidate) {
  for (const auto& [name, rule] : launch.mcp_server_rules) {
    const auto it = candidate.mcp_server_rules.find(name);
    const auto& server = it == candidate.mcp_server_rules.end()
                             ? McpServerPolicyRule{}
                             : it->second;
    const auto read = server.read_only.value_or(candidate.mcp_read_only);
    const auto write = server.mutating.value_or(candidate.mcp_mutating);
    if (read < rule.read_only || write < rule.mutating) return false;
    for (const auto& [tool, limit] : rule.tool_rules) {
      const auto effective =
          detail::FindToolRuleDisposition(server.tool_rules, tool)
              .value_or(std::min(read, write));
      if (limit.disposition && effective < *limit.disposition) return false;
    }
  }
  return true;
}

bool KeepsRootRestrictions(const ExecutionPolicy& launch,
                           const ExecutionPolicy& candidate) {
  // A change in classification can widen access in either direction.
  const auto covered = [](const auto& roots, const auto& allowed) {
    return std::ranges::all_of(roots, [&](const auto& root) {
      return detail::IsInsideAnyRoot(root, allowed);
    });
  };
  const auto within = [&](PolicyDisposition inside, PolicyDisposition outside,
                          PolicyDisposition original_inside,
                          PolicyDisposition original_outside, const auto& roots,
                          const auto& original_roots) {
    return (inside >= original_outside || covered(roots, original_roots)) &&
           (outside >= original_inside || covered(original_roots, roots));
  };
  const auto read_roots = [](const ExecutionPolicy& policy) {
    auto roots = policy.extra_roots;
    roots.insert(roots.end(), policy.extra_read_roots.begin(),
                 policy.extra_read_roots.end());
    return roots;
  };
  return within(candidate.edit_workspace, candidate.edit_outside_workspace,
                launch.edit_workspace, launch.edit_outside_workspace,
                candidate.extra_roots, launch.extra_roots) &&
         within(candidate.read_workspace, candidate.read_outside_workspace,
                launch.read_workspace, launch.read_outside_workspace,
                read_roots(candidate), read_roots(launch));
}

}  // namespace

Status ResolvePolicyRoots(ExecutionPolicy& policy, std::string_view cwd) {
  for (auto* roots : {&policy.extra_roots, &policy.extra_read_roots}) {
    std::vector<std::string> resolved;
    for (const auto& root : *roots) {
      PIKE_ASSIGN_OR_RETURN(auto canonical, ResolveDirectoryToCwd(root, cwd));
      detail::AppendCanonicalRoot(resolved, std::move(canonical));
    }
    *roots = std::move(resolved);
  }
  return Ok();
}

Status ValidatePolicyReplacement(const ExecutionPolicy& launch,
                                 const ExecutionPolicy& candidate) {
  if (candidate.read_workspace < launch.read_workspace ||
      candidate.read_outside_workspace < launch.read_outside_workspace ||
      candidate.edit_workspace < launch.edit_workspace ||
      candidate.edit_outside_workspace < launch.edit_outside_workspace ||
      candidate.bash < launch.bash ||
      candidate.mcp_read_only < launch.mcp_read_only ||
      candidate.mcp_mutating < launch.mcp_mutating ||
      candidate.other_dynamic < launch.other_dynamic ||
      !KeepsToolRestrictions(launch, candidate) ||
      !KeepsServerRestrictions(launch, candidate) ||
      !KeepsRootRestrictions(launch, candidate)) {
    return Fail(ErrorCode::kInvalidArgument,
                "execution_policy exceeds launch authority");
  }
  for (const auto& [name, rule] : candidate.tool_rules) {
    const auto [first, second] = ToolCategories(candidate, name);
    if (!rule.disposition || *rule.disposition < std::max(first, second)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "tool policy rule relaxes a category for '" + name + "'");
    }
  }
  for (const auto& [name, server] : candidate.mcp_server_rules) {
    const auto read = server.read_only.value_or(candidate.mcp_read_only);
    const auto write = server.mutating.value_or(candidate.mcp_mutating);
    if (read < candidate.mcp_read_only || write < candidate.mcp_mutating) {
      return Fail(ErrorCode::kInvalidArgument,
                  "MCP server rule relaxes a category for '" + name + "'");
    }
    const auto prefix = McpNamespace(name) + "__";
    for (const auto& [tool, rule] : candidate.tool_rules) {
      if (tool.starts_with(prefix) &&
          rule.disposition < std::max(read, write)) {
        return Fail(
            ErrorCode::kInvalidArgument,
            "tool rule relaxes an MCP server policy for '" + tool + "'");
      }
    }
    for (const auto& [tool, rule] : server.tool_rules) {
      const auto qualified =
          tool.starts_with(prefix) ? tool : McpQualifiedToolName(name, tool);
      const auto global =
          detail::FindToolRuleDisposition(candidate.tool_rules, qualified);
      if (!rule.disposition || *rule.disposition < std::max(read, write) ||
          rule.disposition < global) {
        return Fail(ErrorCode::kInvalidArgument,
                    "MCP tool rule relaxes a server policy for '" + tool + "'");
      }
    }
  }
  return Ok();
}

}  // namespace pike::tools
