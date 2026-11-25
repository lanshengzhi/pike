#include "pike/session/PolicyGate.hpp"

#include "pike/code_intel/PatchApplier.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/LinuxSandbox.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <span>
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

// ---- Shell command text heuristics -----------------------------------------
//
// Splits shell text into command segments at control operators and grouping
// boundaries, then into whitespace-separated words with quote, escape, and
// expansion sigils stripped. Heuristic by design: quoted payloads (such as
// `sh -c "..."`) are re-scanned as plain words so nested commands stay visible.
std::vector<std::vector<std::string>> SplitShellSegments(
    std::string_view command) {
  std::vector<std::vector<std::string>> segments(1);
  std::string word;
  auto flush_word = [&]() {
    if (!word.empty()) {
      segments.back().push_back(std::move(word));
      word.clear();
    }
  };
  auto flush_segment = [&]() {
    flush_word();
    if (!segments.back().empty()) {
      segments.emplace_back();
    }
  };
  for (const char ch : command) {
    if (ch == ';' || ch == '&' || ch == '|' || ch == '\n' || ch == '(' ||
        ch == ')' || ch == '`' || ch == '{' || ch == '}') {
      flush_segment();
    } else if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
      flush_word();
    } else if (ch != '"' && ch != '\'' && ch != '\\' && ch != '$') {
      word.push_back(ch);
    }
  }
  flush_segment();
  if (segments.back().empty()) {
    segments.pop_back();
  }
  return segments;
}

std::string_view CommandBaseName(std::string_view word) noexcept {
  if (const std::size_t slash = word.rfind('/');
      slash != std::string_view::npos) {
    word.remove_prefix(slash + 1);
  }
  return word;
}

bool IsInterpreterName(std::string_view name) noexcept {
  const auto versioned = [name](std::string_view base) {
    if (!name.starts_with(base)) {
      return false;
    }
    const std::string_view rest = name.substr(base.size());
    return std::all_of(rest.begin(), rest.end(), [](char c) {
      return std::isdigit(static_cast<unsigned char>(c)) != 0 || c == '.';
    });
  };
  return versioned("python") || versioned("perl") || versioned("ruby") ||
         versioned("node") || name == "sh" || name == "bash" || name == "zsh" ||
         name == "dash" || name == "ksh";
}

// Words after which the next non-option word is itself a command.
bool IsCommandPrefixWord(std::string_view word) noexcept {
  static constexpr std::array<std::string_view, 17> kPrefixes = {
      "sudo",     "doas", "env",     "command", "exec",   "nohup",
      "nice",     "time", "timeout", "xargs",   "stdbuf", "-exec",
      "-execdir", "-ok",  "then",    "do",      "else",
  };
  return std::find(kPrefixes.begin(), kPrefixes.end(), word) !=
             kPrefixes.end() ||
         word == "!";
}

// Prefix options whose value is a separate word. Skipping only the option
// itself would misclassify its value as the wrapped command (for example,
// `env -u FOO git ...`).
bool CommandPrefixOptionTakesValue(std::string_view prefix,
                                   std::string_view option) noexcept {
  const auto contains = [option](const auto& options) {
    return std::find(options.begin(), options.end(), option) != options.end();
  };
  if (prefix == "env") {
    static constexpr std::array<std::string_view, 7> kValueOptions = {
        "-u", "--unset", "-C", "--chdir", "-S", "--split-string", "--argv0",
    };
    return contains(kValueOptions);
  }
  if (prefix == "sudo" || prefix == "doas") {
    static constexpr std::array<std::string_view, 14> kValueOptions = {
        "-u",     "--user",  "-g",       "--group",  "-h",
        "--host", "-p",      "--prompt", "-C",       "--close-from",
        "-D",     "--chdir", "-R",       "--chroot",
    };
    return contains(kValueOptions);
  }
  if (prefix == "timeout") {
    return option == "-k" || option == "--kill-after" || option == "-s" ||
           option == "--signal";
  }
  if (prefix == "time") {
    return option == "-f" || option == "--format" || option == "-o" ||
           option == "--output";
  }
  if (prefix == "stdbuf") {
    return option == "-i" || option == "--input" || option == "-o" ||
           option == "--output" || option == "-e" || option == "--error";
  }
  if (prefix == "xargs") {
    static constexpr std::array<std::string_view, 17> kValueOptions = {
        "-I",
        "--replace",
        "-E",
        "--eof",
        "-L",
        "--max-lines",
        "-n",
        "--max-args",
        "-P",
        "--max-procs",
        "-s",
        "--max-chars",
        "-a",
        "--arg-file",
        "-d",
        "--delimiter",
        "--process-slot-var",
    };
    return contains(kValueOptions);
  }
  return false;
}

// Indices of words in command position: the first word of a segment (after
// `VAR=value` assignments), the command following a prefix word such as
// `sudo`, `xargs`, or `find -exec`, and the payload of `<interpreter> -c`.
std::vector<std::size_t> CommandWordIndices(std::span<const std::string> seg) {
  std::vector<std::size_t> out;
  bool expect_command = true;
  bool after_prefix = false;
  bool skip_prefix_option_value = false;
  bool timeout_duration_pending = false;
  std::string_view prefix_name{};
  bool interpreter = false;
  for (std::size_t i = 0; i < seg.size(); ++i) {
    const std::string_view word = seg[i];
    if (expect_command) {
      if (skip_prefix_option_value) {
        skip_prefix_option_value = false;
        continue;
      }
      if (after_prefix && timeout_duration_pending && !word.starts_with('-')) {
        timeout_duration_pending = false;
        continue;
      }
      const bool assignment =
          !word.starts_with('-') && word.find('=') != std::string_view::npos;
      const bool prefix_arg =
          after_prefix &&
          (word.starts_with('-') ||
           std::all_of(word.begin(), word.end(), [](char c) {
             return std::isdigit(static_cast<unsigned char>(c)) != 0;
           }));
      if (assignment || prefix_arg) {
        if (after_prefix && word.starts_with('-') &&
            CommandPrefixOptionTakesValue(prefix_name, word)) {
          skip_prefix_option_value = true;
        }
        continue;
      }
      out.push_back(i);
      const std::string_view name = CommandBaseName(word);
      if (IsCommandPrefixWord(name)) {
        after_prefix = true;
        prefix_name = name;
        timeout_duration_pending = name == "timeout";
        continue;
      }
      expect_command = false;
      after_prefix = false;
      prefix_name = {};
      interpreter = IsInterpreterName(name);
      continue;
    }
    if (IsCommandPrefixWord(word) || (interpreter && word == "-c")) {
      expect_command = true;
      after_prefix = true;
      prefix_name = CommandBaseName(word);
      timeout_duration_pending = prefix_name == "timeout";
      interpreter = false;
    }
  }
  return out;
}

// Commands that write, link, extract, or execute arbitrary code; any of them
// in a command mentioning a protected path counts as a protected-path
// mutation.
bool IsMutatingCommandName(std::string_view name) noexcept {
  static constexpr std::array<std::string_view, 18> kMutators = {
      "rm",       "mv",    "cp",    "chmod",   "chown", "tee",
      "truncate", "dd",    "ln",    "install", "patch", "tar",
      "unzip",    "rsync", "touch", "mkdir",   "rmdir", "shred",
  };
  return std::find(kMutators.begin(), kMutators.end(), name) !=
             kMutators.end() ||
         IsInterpreterName(name);
}

bool HasProtectedPathMutator(
    std::string_view norm,
    const std::vector<std::vector<std::string>>& segments) {
  if (norm.find('>') != std::string_view::npos ||
      norm.find("sed -i") != std::string_view::npos) {
    return true;
  }
  for (const std::vector<std::string>& seg : segments) {
    for (const std::size_t idx : CommandWordIndices(seg)) {
      if (IsMutatingCommandName(CommandBaseName(seg[idx]))) {
        return true;
      }
    }
  }
  return false;
}

// Classifies the arguments following `git config` (or `git <globals> config`).
// Read-only forms: `--get`, `--get-all`, `--get-regexp`, `--get-urlmatch`,
// `--get-color(bool)`, `--list`/`-l` (optionally with `--show-origin`,
// `--show-scope`, `--name-only`, and scope/file selectors), the `get`/`list`
// subcommands, and a lone `<name>` lookup. Every other form may write.
bool IsReadOnlyGitConfig(std::span<const std::string> args) {
  static constexpr std::array<std::string_view, 8> kReadFlags = {
      "--get",       "--get-all",       "--get-regexp", "--get-urlmatch",
      "--get-color", "--get-colorbool", "--list",       "-l",
  };
  static constexpr std::array<std::string_view, 8> kWriteFlags = {
      "--add", "--replace-all",    "--unset",          "--unset-all", "--edit",
      "-e",    "--rename-section", "--remove-section",
  };
  static constexpr std::array<std::string_view, 7> kValueFlags = {
      "-f", "--file", "--blob", "--type", "--default", "--value", "--comment",
  };
  const auto contains = [](const auto& set, std::string_view arg) {
    return std::find(set.begin(), set.end(), arg) != set.end();
  };
  bool read_flag = false;
  std::vector<std::string_view> positionals;
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    if (contains(kWriteFlags, arg)) {
      return false;
    }
    if (contains(kReadFlags, arg)) {
      read_flag = true;
    } else if (contains(kValueFlags, arg)) {
      ++i;  // Skip the option's separate value.
    } else if (!arg.starts_with('-')) {
      positionals.push_back(arg);
    }
  }
  if (!positionals.empty()) {
    const std::string_view sub = positionals.front();
    if (sub == "get" || sub == "list") {
      return true;
    }
    if (sub == "set" || sub == "unset" || sub == "rename-section" ||
        sub == "remove-section" || sub == "edit") {
      return false;
    }
  }
  return read_flag || positionals.size() == 1;
}

// True when a segment runs `git -c ...`, `git --config-env ...`, or a
// non-read-only `git config ...`: these rewrite configuration (persistently or
// per invocation) that can redirect hooks, aliases, pagers, and fsmonitor to
// arbitrary commands.
bool IsGitConfigWrite(std::span<const std::string> seg) {
  for (const std::size_t idx : CommandWordIndices(seg)) {
    if (CommandBaseName(seg[idx]) != "git") {
      continue;
    }
    std::size_t j = idx + 1;
    while (j < seg.size() && seg[j].starts_with('-')) {
      const std::string_view opt = seg[j];
      if (opt.starts_with("-c") || opt.starts_with("--config-env")) {
        return true;
      }
      if (opt == "-C" || opt == "--git-dir" || opt == "--work-tree" ||
          opt == "--namespace" || opt == "--super-prefix") {
        ++j;  // Skip the option's separate value.
      }
      ++j;
    }
    if (j < seg.size() && seg[j] == "config" &&
        !IsReadOnlyGitConfig(seg.subspan(j + 1))) {
      return true;
    }
  }
  return false;
}

// `env -S` / `--split-string` stores a command line inside one word. Keep the
// original segment for ordinary option parsing, but also inspect the payload
// as nested shell segments so neither mutators nor git configuration writes
// can hide inside it.
void AppendEnvSplitStringSegments(const std::vector<std::string>& seg,
                                  std::vector<std::vector<std::string>>& out) {
  const auto append_payload = [&out, &seg](std::string_view first,
                                           std::size_t rest_begin) {
    std::string payload{first};
    for (std::size_t i = rest_begin; i < seg.size(); ++i) {
      payload.push_back(' ');
      payload += seg[i];
    }
    const auto nested = SplitShellSegments(payload);
    for (const auto& nested_seg : nested) {
      out.push_back(nested_seg);
      AppendEnvSplitStringSegments(nested_seg, out);
    }
  };
  for (std::size_t i = 0; i < seg.size(); ++i) {
    if (CommandBaseName(seg[i]) != "env") {
      continue;
    }
    for (std::size_t j = i + 1; j < seg.size(); ++j) {
      const std::string_view option = seg[j];
      if (option == "-S" || option == "--split-string") {
        if (j + 1 < seg.size()) {
          append_payload(seg[j + 1], j + 2);
        }
        break;
      }
      if (option.starts_with("--split-string=")) {
        append_payload(
            option.substr(std::string_view{"--split-string="}.size()), j + 1);
        break;
      }
      if (option.starts_with("-S") && option.size() > 2) {
        append_payload(option.substr(2), j + 1);
        break;
      }
      if (option.starts_with('-')) {
        if (CommandPrefixOptionTakesValue("env", option)) {
          ++j;
        }
        continue;
      }
      if (option.find('=') != std::string_view::npos) {
        continue;
      }
      break;
    }
  }
}

PolicyVerdict EvaluateShellCommandText(std::string_view tool_name,
                                       std::string_view command) {
  if (command.empty()) {
    return {};
  }
  const std::string norm = CollapseSpacesLower(command);
  const std::vector<std::vector<std::string>> parsed =
      SplitShellSegments(command);
  std::vector<std::vector<std::string>> segments = parsed;
  for (const auto& seg : parsed) {
    AppendEnvSplitStringSegments(seg, segments);
  }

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
  if (touches_protected && HasProtectedPathMutator(norm, segments)) {
    return PolicyVerdict{
        .action = PolicyAction::kDeny,
        .risk_category = "protected_path",
        .reason = "shell mutation targeting protected path is forbidden",
        .summary = std::string{tool_name} + ": " + TruncateSummary(command),
    };
  }

  const bool git_config_env =
      norm.find("git_config_parameters") != std::string::npos ||
      norm.find("git_config_count") != std::string::npos;
  if (git_config_env || std::any_of(segments.begin(), segments.end(),
                                    [](const std::vector<std::string>& seg) {
                                      return IsGitConfigWrite(seg);
                                    })) {
    return PolicyVerdict{
        .action = PolicyAction::kDeny,
        .risk_category = "protected_path",
        .reason =
            "git configuration writes (git config, git -c, GIT_CONFIG_*) are "
            "forbidden; read-only git config --get/--list is allowed",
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
