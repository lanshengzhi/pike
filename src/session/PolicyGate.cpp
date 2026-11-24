#include "pike/session/PolicyGate.hpp"

#include "pike/code_intel/PatchApplier.hpp"
#include "pike/config/AgentPaths.hpp"

#include <glaze/glaze.hpp>

#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::session {
namespace detail {

struct PathToolArgs {
  std::optional<std::string> path{};
};

struct PatchToolArgs {
  std::optional<std::string> patch{};
};

struct BashToolArgs {
  std::optional<std::string> command{};
};

struct ExecCommandToolArgs {
  std::optional<std::string> cmd{};
  std::optional<std::string> workdir{};
  std::optional<bool> sandbox_allow_network{};
};

}  // namespace detail

namespace {

using detail::BashToolArgs;
using detail::ExecCommandToolArgs;
using detail::PatchToolArgs;
using detail::PathToolArgs;

constexpr glz::opts kLenientJson{.error_on_unknown_keys = false};

std::string CollapseSpacesLower(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  bool prev_space = true;
  for (const char ch : text) {
    const auto uch = static_cast<unsigned char>(ch);
    if (std::isspace(uch) != 0) {
      if (!prev_space) {
        out.push_back(' ');
        prev_space = true;
      }
      continue;
    }
    out.push_back(static_cast<char>(std::tolower(uch)));
    prev_space = false;
  }
  if (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

std::string TruncateSummary(std::string_view text, std::size_t max_chars = 96) {
  std::string single_line;
  single_line.reserve(std::min(text.size(), max_chars + 4));
  for (const char ch : text) {
    if (ch == '\r' || ch == '\n' || ch == '\t') {
      if (!single_line.empty() && single_line.back() != ' ') {
        single_line.push_back(' ');
      }
      continue;
    }
    single_line.push_back(ch);
    if (single_line.size() > max_chars) {
      single_line.resize(max_chars);
      single_line += "...";
      break;
    }
  }
  return single_line;
}

bool IsAllowedOutsideWorkspace(const pike::LinuxSandboxSpec& spec,
                               std::string_view resolved_candidate) {
  for (const std::string& writable : spec.writable_paths) {
    if (!writable.empty() &&
        pike::config::IsPathWithin(writable, resolved_candidate)) {
      return true;
    }
  }
  return false;
}

PolicyVerdict EvaluateSingleTargetPath(const pike::LinuxSandboxSpec& spec,
                                       std::string_view raw_path,
                                       std::string_view tool_name) {
  if (raw_path.empty()) {
    return {};
  }
  const std::string resolved =
      !spec.workspace_root.empty()
          ? pike::config::ResolvePath(raw_path, spec.workspace_root)
          : pike::config::ResolvePath(raw_path);

  if (const pike::Status prot = pike::CheckProtectedPathWrite(spec, resolved);
      !prot.has_value()) {
    return PolicyVerdict{
        .action = PolicyAction::kDeny,
        .risk_category = "protected_path",
        .reason = prot.error().message,
        .summary = std::string{tool_name} + " " + std::string{raw_path},
    };
  }

  if (!spec.workspace_root.empty() &&
      !pike::config::IsPathWithin(spec.workspace_root, resolved) &&
      !IsAllowedOutsideWorkspace(spec, resolved)) {
    return PolicyVerdict{
        .action = PolicyAction::kAsk,
        .risk_category = "outside_workspace",
        .reason = "mutating path outside workspace_root: " + resolved,
        .summary = std::string{tool_name} + " " + resolved,
    };
  }
  return {};
}

PolicyVerdict EvaluatePatchTargets(const pike::LinuxSandboxSpec& spec,
                                   std::string_view arguments_json) {
  PatchToolArgs args{};
  const auto ec = glz::read<kLenientJson>(args, arguments_json);
  if (ec || !args.patch.has_value()) {
    return {};
  }
  const std::string& patch_str = *args.patch;
  const auto paths =
      pike::code_intel::PatchApplier::ExtractTargetPaths(patch_str);
  if (!paths.has_value()) {
    return {};
  }
  std::optional<PolicyVerdict> first_ask{};
  for (const std::string& path : *paths) {
    PolicyVerdict v = EvaluateSingleTargetPath(spec, path, "apply_patch");
    if (v.action == PolicyAction::kDeny) {
      return v;
    }
    if (v.action == PolicyAction::kAsk && !first_ask.has_value()) {
      first_ask = std::move(v);
    }
  }
  return first_ask.value_or(PolicyVerdict{});
}

bool HasDangerousRmTarget(std::string_view normalized) {
  std::size_t pos = 0;
  while ((pos = normalized.find("rm ", pos)) != std::string_view::npos) {
    if (pos > 0 &&
        std::isalnum(static_cast<unsigned char>(normalized[pos - 1])) != 0) {
      pos += 3;
      continue;
    }
    const std::size_t seg_end = normalized.find_first_of(";&|", pos);
    const std::string_view seg = seg_end == std::string_view::npos
                                     ? normalized.substr(pos)
                                     : normalized.substr(pos, seg_end - pos);
    const bool recursive_force =
        seg.find(" -rf ") != std::string_view::npos ||
        seg.find(" -fr ") != std::string_view::npos ||
        seg.find(" -r -f ") != std::string_view::npos ||
        seg.find(" -f -r ") != std::string_view::npos;
    if (recursive_force) {
      if (seg.ends_with(" /") || seg.ends_with(" /*") ||
          seg.find(" / ") != std::string_view::npos ||
          seg.find(" /* ") != std::string_view::npos || seg.ends_with(" ~") ||
          seg.find(" ~/") != std::string_view::npos || seg.ends_with(" ..") ||
          seg.find(" ../") != std::string_view::npos ||
          seg.find(" $home") != std::string_view::npos) {
        return true;
      }
    }
    pos += 3;
  }
  return false;
}

PolicyVerdict EvaluateShellCommandText(std::string_view tool_name,
                                       std::string_view command) {
  if (command.empty()) {
    return {};
  }
  const std::string norm = CollapseSpacesLower(command);

  // Deny direct shell writes/destructive ops against protected credential/hook
  // directories.
  const bool touches_protected = norm.find(".git/hooks") != std::string::npos ||
                                 norm.find("/.ssh/") != std::string::npos ||
                                 norm.find("~/.ssh") != std::string::npos ||
                                 norm.find("/.gnupg/") != std::string::npos ||
                                 norm.find("~/.gnupg") != std::string::npos;
  const bool mutates_shell = norm.find('>') != std::string::npos ||
                             norm.find("rm ") != std::string::npos ||
                             norm.find("mv ") != std::string::npos ||
                             norm.find("cp ") != std::string::npos ||
                             norm.find("chmod ") != std::string::npos ||
                             norm.find("tee ") != std::string::npos;
  if (touches_protected && mutates_shell) {
    return PolicyVerdict{
        .action = PolicyAction::kDeny,
        .risk_category = "protected_path",
        .reason = "shell mutation targeting protected path is forbidden",
        .summary = std::string{tool_name} + ": " + TruncateSummary(command),
    };
  }

  const bool dangerous_git =
      norm.find("git reset --hard") != std::string::npos ||
      norm.find("git push --force") != std::string::npos ||
      norm.find("git push -f") != std::string::npos ||
      norm.find("git clean -fd") != std::string::npos ||
      norm.find("git clean -xfd") != std::string::npos ||
      norm.find("git clean -df") != std::string::npos;
  if (dangerous_git || HasDangerousRmTarget(norm)) {
    return PolicyVerdict{
        .action = PolicyAction::kAsk,
        .risk_category = "dangerous_command",
        .reason = "destructive shell command requires operator approval",
        .summary = std::string{tool_name} + ": " + TruncateSummary(command),
    };
  }
  return {};
}

PolicyVerdict EvaluateRawVerdict(const pike::LinuxSandboxSpec& sandbox,
                                 std::string_view tool_name,
                                 std::string_view arguments_json) {
  if (tool_name == "write" || tool_name == "edit") {
    PathToolArgs args{};
    const auto ec = glz::read<kLenientJson>(args, arguments_json);
    if (!ec && args.path.has_value()) {
      return EvaluateSingleTargetPath(sandbox, *args.path, tool_name);
    }
    return {};
  }
  if (tool_name == "apply_patch") {
    return EvaluatePatchTargets(sandbox, arguments_json);
  }
  if (tool_name == "bash") {
    BashToolArgs args{};
    const auto ec = glz::read<kLenientJson>(args, arguments_json);
    if (!ec && args.command.has_value()) {
      return EvaluateShellCommandText(tool_name, *args.command);
    }
    return {};
  }
  if (tool_name == "exec_command") {
    ExecCommandToolArgs args{};
    if (glz::read<kLenientJson>(args, arguments_json)) {
      return {};
    }
    if (args.cmd.has_value()) {
      PolicyVerdict cmd_verdict =
          EvaluateShellCommandText(tool_name, *args.cmd);
      if (cmd_verdict.action == PolicyAction::kDeny) {
        return cmd_verdict;
      }
      if (args.sandbox_allow_network.value_or(false) &&
          !sandbox.allow_network) {
        return PolicyVerdict{
            .action = PolicyAction::kAsk,
            .risk_category = "network_escalation",
            .reason =
                "exec_command requested network access while "
                "sandbox.allow_network is false",
            .summary = "exec_command (network): " + TruncateSummary(*args.cmd),
        };
      }
      if (cmd_verdict.action != PolicyAction::kAllow) {
        return cmd_verdict;
      }
    }
    if (args.workdir.has_value() && !args.workdir->empty() &&
        !sandbox.workspace_root.empty()) {
      const std::string resolved_wd =
          pike::config::ResolvePath(*args.workdir, sandbox.workspace_root);
      if (!pike::config::IsPathWithin(sandbox.workspace_root, resolved_wd) &&
          !IsAllowedOutsideWorkspace(sandbox, resolved_wd)) {
        return PolicyVerdict{
            .action = PolicyAction::kAsk,
            .risk_category = "outside_workspace",
            .reason = "exec_command workdir is outside workspace_root: " +
                      resolved_wd,
            .summary = "exec_command in " + resolved_wd,
        };
      }
    }
  }
  return {};
}

}  // namespace

PolicyGate::PolicyGate(ApprovalPolicyMode mode, pike::LinuxSandboxSpec sandbox)
    : mode_(mode), sandbox_(std::move(sandbox)) {}

void PolicyGate::SetSandboxSpec(pike::LinuxSandboxSpec sandbox) {
  sandbox_ = std::move(sandbox);
}

PolicyVerdict PolicyGate::Evaluate(std::string_view tool_name,
                                   std::string_view arguments_json) const {
  PolicyVerdict verdict =
      EvaluateRawVerdict(sandbox_, tool_name, arguments_json);
  if (verdict.action != PolicyAction::kAsk) {
    return verdict;
  }
  if (mode_ == ApprovalPolicyMode::kAutoApprove) {
    verdict.action = PolicyAction::kAllow;
    return verdict;
  }
  if (!verdict.risk_category.empty() &&
      approved_categories_.contains(verdict.risk_category)) {
    verdict.action = PolicyAction::kAllow;
    return verdict;
  }
  if (mode_ == ApprovalPolicyMode::kFailClosedDeny) {
    verdict.action = PolicyAction::kDeny;
    if (verdict.reason.empty()) {
      verdict.reason = "denied in non-interactive fail-closed mode";
    } else {
      verdict.reason += " (non-interactive mode; pass --approve to allow)";
    }
    return verdict;
  }
  return verdict;
}

void PolicyGate::RecordDecision(std::string_view risk_category,
                                ApprovalDecision decision) {
  if (decision == ApprovalDecision::kApproveForSession &&
      !risk_category.empty()) {
    approved_categories_.emplace(risk_category);
  }
}

void PolicyGate::ResetSessionApprovals() { approved_categories_.clear(); }

}  // namespace pike::session
