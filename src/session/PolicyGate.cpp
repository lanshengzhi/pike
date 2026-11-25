#include "pike/session/PolicyGate.hpp"

#include "pike/code_intel/PatchApplier.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/LinuxSandbox.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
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

struct WriteStdinToolArgs {
  std::optional<std::string> chars{};
};

}  // namespace detail

namespace {

using detail::BashToolArgs;
using detail::ExecCommandToolArgs;
using detail::PatchToolArgs;
using detail::PathToolArgs;
using detail::WriteStdinToolArgs;

constexpr glz::opts kLenientJson{.error_on_unknown_keys = false};

std::string_view TrimAsciiWhitespaceView(std::string_view sv) noexcept {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' ||
                         sv.front() == '\r' || sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' ||
                         sv.back() == '\r' || sv.back() == '\n')) {
    sv.remove_suffix(1);
  }
  return sv;
}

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

PolicyVerdict MakeMalformedVerdict(std::string_view tool_name,
                                   std::string reason) {
  return PolicyVerdict{
      .action = PolicyAction::kDeny,
      .risk_category = "malformed_arguments",
      .reason = std::move(reason),
      .summary = std::string{tool_name} + " (malformed arguments)",
  };
}

bool IsReadPathToolName(std::string_view tool_name) noexcept {
  return tool_name == "read" || tool_name == "ls" || tool_name == "grep" ||
         tool_name == "find" || tool_name == "repo_outline" ||
         tool_name == "read_symbol";
}

std::string_view EffectiveReadBaseDir(
    const pike::LinuxSandboxSpec& spec) noexcept {
  if (!spec.workspace_root.empty()) {
    return spec.workspace_root;
  }
  if (!spec.readable_paths.empty()) {
    return spec.readable_paths.front();
  }
  return {};
}

bool IsWithinCanonicalSandboxRoot(std::string_view root_raw,
                                  std::string_view base_dir,
                                  std::string_view resolved_candidate) {
  if (root_raw.empty()) {
    return false;
  }
  const auto resolved_root = pike::ResolveSandboxPath(root_raw, base_dir);
  if (!resolved_root.has_value()) {
    return false;
  }
  return pike::config::IsPathWithinCanonical(*resolved_root,
                                             resolved_candidate);
}

bool IsAllowedOutsideWorkspace(const pike::LinuxSandboxSpec& spec,
                               std::string_view resolved_candidate) {
  for (const std::string& writable : spec.writable_paths) {
    if (IsWithinCanonicalSandboxRoot(writable, spec.workspace_root,
                                     resolved_candidate)) {
      return true;
    }
  }
  return false;
}

PolicyVerdict EvaluateSingleTargetPath(const pike::LinuxSandboxSpec& spec,
                                       std::string_view raw_path,
                                       std::string_view tool_name) {
  const auto resolved_res =
      pike::ResolveSandboxPath(raw_path, spec.workspace_root);
  if (!resolved_res.has_value()) {
    return MakeMalformedVerdict(
        tool_name, std::string{tool_name} +
                       ": invalid path: " + resolved_res.error().message);
  }
  const std::string& resolved = *resolved_res;

  if (const pike::Status prot = pike::CheckProtectedPathWrite(spec, raw_path);
      !prot.has_value()) {
    return PolicyVerdict{
        .action = PolicyAction::kDeny,
        .risk_category = "protected_path",
        .reason = prot.error().message,
        .summary = std::string{tool_name} + " " + std::string{raw_path},
    };
  }

  if (!spec.workspace_root.empty()) {
    if (!IsWithinCanonicalSandboxRoot(spec.workspace_root, {}, resolved) &&
        !IsAllowedOutsideWorkspace(spec, resolved)) {
      return PolicyVerdict{
          .action = PolicyAction::kAsk,
          .risk_category = "outside_workspace",
          .reason = "mutating path outside workspace_root: " + resolved,
          .summary = std::string{tool_name} + " " + resolved,
      };
    }
  } else if (spec.enabled) {
    if (const pike::Status access =
            pike::CheckSandboxPathAccess(spec, resolved, /*write_access=*/true);
        !access.has_value()) {
      return PolicyVerdict{
          .action = PolicyAction::kDeny,
          .risk_category = "outside_workspace",
          .reason = access.error().message,
          .summary = std::string{tool_name} + " " + resolved,
      };
    }
  }
  return {};
}

PolicyVerdict EvaluateReadTargetPath(const pike::LinuxSandboxSpec& spec,
                                     std::string_view tool_name,
                                     std::string_view effective_json) {
  PathToolArgs args{};
  if (glz::read<kLenientJson>(args, effective_json)) {
    return MakeMalformedVerdict(
        tool_name,
        std::string{tool_name} + ": malformed 'path' field in arguments");
  }
  const std::string_view raw_target =
      (args.path.has_value() && !args.path->empty())
          ? std::string_view{*args.path}
          : std::string_view{"."};
  const std::string_view base_dir = EffectiveReadBaseDir(spec);
  const auto resolved_res = pike::ResolveSandboxPath(raw_target, base_dir);
  if (!resolved_res.has_value()) {
    return MakeMalformedVerdict(
        tool_name, std::string{tool_name} +
                       ": invalid path: " + resolved_res.error().message);
  }
  if (spec.enabled && !spec.readable_paths.empty()) {
    if (const pike::Status rd = pike::CheckSandboxPathAccess(
            spec, *resolved_res, /*write_access=*/false);
        !rd.has_value()) {
      return PolicyVerdict{
          .action = PolicyAction::kDeny,
          .risk_category = "outside_readable_paths",
          .reason = rd.error().message,
          .summary = std::string{tool_name} + " " + *resolved_res,
      };
    }
  }
  return {};
}

PolicyVerdict EvaluatePatchTargets(const pike::LinuxSandboxSpec& spec,
                                   std::string_view effective_json) {
  PatchToolArgs args{};
  if (glz::read<kLenientJson>(args, effective_json)) {
    return MakeMalformedVerdict(
        "apply_patch",
        "apply_patch requires a non-empty string 'patch' argument");
  }
  if (!args.patch.has_value() || args.patch->empty()) {
    return MakeMalformedVerdict(
        "apply_patch",
        "apply_patch requires a non-empty string 'patch' argument");
  }
  const std::string& patch_text = *args.patch;
  const auto paths =
      pike::code_intel::PatchApplier::ExtractTargetPaths(patch_text);
  if (!paths.has_value()) {
    return MakeMalformedVerdict(
        "apply_patch", "apply_patch parse error: " + paths.error().message);
  }
  if (paths->empty()) {
    return MakeMalformedVerdict("apply_patch",
                                "apply_patch contains no file operations");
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

  // Deny direct shell writes/destructive ops against protected credential,
  // git config/hook, and .pike directories.
  const bool touches_protected =
      norm.find(".git/hooks") != std::string::npos ||
      norm.find(".git/config") != std::string::npos ||
      norm.find(".pike/") != std::string::npos || norm == ".pike" ||
      norm.ends_with(" .pike") || norm.find(" .pike ") != std::string::npos ||
      norm.find("/.ssh/") != std::string::npos ||
      norm.find("~/.ssh") != std::string::npos ||
      norm.find("$home/.ssh") != std::string::npos ||
      norm.find("/.gnupg/") != std::string::npos ||
      norm.find("~/.gnupg") != std::string::npos ||
      norm.find("$home/.gnupg") != std::string::npos;
  const bool mutates_shell = norm.find('>') != std::string::npos ||
                             norm.find("rm ") != std::string::npos ||
                             norm.find("mv ") != std::string::npos ||
                             norm.find("cp ") != std::string::npos ||
                             norm.find("chmod ") != std::string::npos ||
                             norm.find("tee ") != std::string::npos ||
                             norm.find("sed -i") != std::string::npos ||
                             norm.find("truncate ") != std::string::npos ||
                             norm.find("dd ") != std::string::npos;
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
  const std::string_view trimmed = TrimAsciiWhitespaceView(arguments_json);
  if (!trimmed.empty()) {
    glz::generic parsed_json{};
    if (glz::read_json(parsed_json, trimmed) || !parsed_json.is_object()) {
      return MakeMalformedVerdict(
          tool_name, std::string{tool_name} +
                         ": arguments_json must be a valid JSON object");
    }
  }
  const std::string_view effective_json =
      trimmed.empty() ? std::string_view{"{}"} : trimmed;

  if (tool_name == "write" || tool_name == "edit") {
    PathToolArgs args{};
    if (glz::read<kLenientJson>(args, effective_json)) {
      return MakeMalformedVerdict(
          tool_name,
          std::string{tool_name} + " requires a non-empty string 'path'");
    }
    if (!args.path.has_value() || args.path->empty()) {
      return MakeMalformedVerdict(
          tool_name,
          std::string{tool_name} + " requires a non-empty string 'path'");
    }
    const std::string& target_path = *args.path;
    return EvaluateSingleTargetPath(sandbox, target_path, tool_name);
  }
  if (tool_name == "apply_patch") {
    return EvaluatePatchTargets(sandbox, effective_json);
  }
  if (IsReadPathToolName(tool_name)) {
    return EvaluateReadTargetPath(sandbox, tool_name, effective_json);
  }
  if (tool_name == "bash") {
    BashToolArgs args{};
    if (glz::read<kLenientJson>(args, effective_json)) {
      return MakeMalformedVerdict("bash",
                                  "bash requires a string 'command' argument");
    }
    if (!args.command.has_value()) {
      return MakeMalformedVerdict("bash",
                                  "bash requires a string 'command' argument");
    }
    const std::string& command_text = *args.command;
    return EvaluateShellCommandText(tool_name, command_text);
  }
  if (tool_name == "exec_command") {
    ExecCommandToolArgs args{};
    if (glz::read<kLenientJson>(args, effective_json)) {
      return MakeMalformedVerdict(
          "exec_command", "exec_command requires a string 'cmd' argument");
    }
    if (!args.cmd.has_value()) {
      return MakeMalformedVerdict(
          "exec_command", "exec_command requires a string 'cmd' argument");
    }
    const std::string& cmd_text = *args.cmd;
    PolicyVerdict cmd_verdict = EvaluateShellCommandText(tool_name, cmd_text);
    if (cmd_verdict.action == PolicyAction::kDeny) {
      return cmd_verdict;
    }
    if (args.sandbox_allow_network.value_or(false) && !sandbox.allow_network) {
      return PolicyVerdict{
          .action = PolicyAction::kAsk,
          .risk_category = "network_escalation",
          .reason =
              "exec_command requested network access while "
              "sandbox.allow_network is false",
          .summary = "exec_command (network): " + TruncateSummary(cmd_text),
      };
    }
    if (cmd_verdict.action != PolicyAction::kAllow) {
      return cmd_verdict;
    }
    if (args.workdir.has_value()) {
      const std::string& workdir_text = *args.workdir;
      if (!workdir_text.empty()) {
        const std::string_view base_dir = EffectiveReadBaseDir(sandbox);
        const auto resolved_wd =
            pike::ResolveSandboxPath(workdir_text, base_dir);
        if (!resolved_wd.has_value()) {
          return MakeMalformedVerdict(
              "exec_command",
              "exec_command invalid workdir: " + resolved_wd.error().message);
        }
        if (!sandbox.workspace_root.empty() &&
            !IsWithinCanonicalSandboxRoot(sandbox.workspace_root, {},
                                          *resolved_wd) &&
            !IsAllowedOutsideWorkspace(sandbox, *resolved_wd)) {
          return PolicyVerdict{
              .action = PolicyAction::kAsk,
              .risk_category = "outside_workspace",
              .reason = "exec_command workdir is outside workspace_root: " +
                        *resolved_wd,
              .summary = "exec_command in " + *resolved_wd,
          };
        }
        if (sandbox.enabled && !sandbox.readable_paths.empty()) {
          if (const pike::Status rd = pike::CheckSandboxPathAccess(
                  sandbox, *resolved_wd, /*write_access=*/false);
              !rd.has_value()) {
            return PolicyVerdict{
                .action = PolicyAction::kDeny,
                .risk_category = "outside_readable_paths",
                .reason = rd.error().message,
                .summary = "exec_command in " + *resolved_wd,
            };
          }
        }
      }
    }
    return {};
  }
  if (tool_name == "write_stdin") {
    WriteStdinToolArgs args{};
    if (glz::read<kLenientJson>(args, effective_json)) {
      return MakeMalformedVerdict(
          "write_stdin", "write_stdin requires a string 'chars' argument");
    }
    if (!args.chars.has_value()) {
      return MakeMalformedVerdict(
          "write_stdin", "write_stdin requires a string 'chars' argument");
    }
    const std::string& chars_text = *args.chars;
    return EvaluateShellCommandText("write_stdin", chars_text);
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
