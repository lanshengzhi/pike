#include "BashPrepare.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools::bash_kernel {

namespace {

constexpr std::array<std::string_view, 5> kSessionEnvKeys{{
    "PIKE_SESSION_ID",
    "PIKE_SESSION_LOCATOR",
    "PIKE_MODEL",
    "PIKE_REASONING_LEVEL",
    "PIKE_PROVIDER",
}};

constexpr std::array<std::pair<std::string_view, std::string_view>, 15>
    kHardenedEnvDefaults{{
        {"PAGER", "cat"},
        {"GIT_PAGER", "cat"},
        {"MANPAGER", "cat"},
        {"SYSTEMD_PAGER", "cat"},
        {"GH_PAGER", "cat"},
        {"EDITOR", "false"},
        {"GIT_EDITOR", "false"},
        {"GIT_SEQUENCE_EDITOR", "false"},
        {"VISUAL", "false"},
        {"GIT_TERMINAL_PROMPT", "0"},
        {"TERM", "dumb"},
        {"COLORTERM", ""},
        {"PYTHONUNBUFFERED", "1"},
        {"TQDM_DISABLE", "1"},
        {"AI_AGENT", "pike"},
    }};

bool DefaultIsExecutable(std::string_view path) noexcept {
  if (path.empty()) {
    return false;
  }
  const std::string path_str{path};
  struct stat st{};
  if (::stat(path_str.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    return false;
  }
  return ::access(path_str.c_str(), X_OK) == 0;
}

bool IsAsciiWhitespace(char ch) noexcept {
  return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\v' || ch == '\f' ||
         ch == '\r';
}

bool IsHorizontalSpace(char ch) noexcept { return ch == ' ' || ch == '\t'; }

bool HasNonWhitespace(std::string_view text) noexcept {
  for (const char ch : text) {
    if (!IsAsciiWhitespace(ch)) {
      return true;
    }
  }
  return false;
}

std::uint64_t SecondsToClampedMs(double secs) noexcept {
  constexpr double kSafeMaxSeconds = 1e14;
  if (secs >= kSafeMaxSeconds) {
    return static_cast<std::uint64_t>(kSafeMaxSeconds) * 1000ULL;
  }
  const long long ms = std::llround(secs * 1000.0);
  if (ms <= 1LL) {
    return 1U;
  }
  return static_cast<std::uint64_t>(ms);
}

void UpsertEnv(std::vector<std::pair<std::string, std::string>>& entries,
               std::string_view key, std::string_view value) {
  for (auto& [k, v] : entries) {
    if (k == key) {
      v.assign(value);
      return;
    }
  }
  entries.emplace_back(std::string{key}, std::string{value});
}

void AppendUnique(std::vector<std::string>& keys, std::string_view key) {
  for (const std::string& existing : keys) {
    if (existing == key) {
      return;
    }
  }
  keys.emplace_back(key);
}

ShellKind ClassifyShellPath(std::string_view path) noexcept {
  if (path == "/bin/sh" || path == "sh" || path.ends_with("/sh")) {
    return ShellKind::kPosixSh;
  }
  if (path == "bash" || path.ends_with("/bash")) {
    return ShellKind::kBash;
  }
  return ShellKind::kCustom;
}

std::string_view NormalizeLexicalPath(std::string_view path) noexcept {
  while (path.size() > 1U && path.back() == '/') {
    path.remove_suffix(1U);
  }
  return path;
}

bool IsUnsafeUnquotedPathChar(char ch) noexcept {
  switch (ch) {
    case '$':
    case '`':
    case '*':
    case '?':
    case '[':
    case ']':
    case '~':
    case ';':
    case '|':
    case '&':
    case '(':
    case ')':
    case '<':
    case '>':
    case '\\':
    case '\'':
    case '"':
    case '\n':
    case '\r':
    case '!':
    case '#':
      return true;
    default:
      return false;
  }
}

struct ParsedCdPrefix {
  std::string_view target{};
  std::string_view remainder{};
};

std::optional<std::pair<std::string_view, std::size_t>> ParseLiteralCdTarget(
    std::string_view text, std::size_t pos) noexcept {
  if (pos >= text.size()) {
    return std::nullopt;
  }
  const char first = text[pos];
  if (first == '\'') {
    const std::size_t close = text.find('\'', pos + 1U);
    if (close == std::string_view::npos || close == pos + 1U) {
      return std::nullopt;
    }
    const std::size_t after = close + 1U;
    if (after < text.size() && !IsHorizontalSpace(text[after]) &&
        text[after] != '&') {
      return std::nullopt;
    }
    return std::pair{text.substr(pos + 1U, close - (pos + 1U)), after};
  }
  if (first == '"') {
    std::size_t idx = pos + 1U;
    while (idx < text.size() && text[idx] != '"') {
      const char ch = text[idx];
      if (ch == '$' || ch == '`' || ch == '\\' || ch == '!') {
        return std::nullopt;
      }
      ++idx;
    }
    if (idx >= text.size() || idx == pos + 1U) {
      return std::nullopt;
    }
    const std::size_t after = idx + 1U;
    if (after < text.size() && !IsHorizontalSpace(text[after]) &&
        text[after] != '&') {
      return std::nullopt;
    }
    return std::pair{text.substr(pos + 1U, idx - (pos + 1U)), after};
  }

  std::size_t idx = pos;
  while (idx < text.size() && !IsHorizontalSpace(text[idx]) &&
         text[idx] != '&') {
    if (IsUnsafeUnquotedPathChar(text[idx])) {
      return std::nullopt;
    }
    ++idx;
  }
  if (idx == pos) {
    return std::nullopt;
  }
  const std::string_view token = text.substr(pos, idx - pos);
  if (token.front() == '-') {
    return std::nullopt;
  }
  return std::pair{token, idx};
}

std::optional<ParsedCdPrefix> MatchLeadingCdAnd(
    std::string_view text) noexcept {
  std::size_t pos = 0U;
  while (pos < text.size() && IsHorizontalSpace(text[pos])) {
    ++pos;
  }
  if (pos + 3U > text.size() || text[pos] != 'c' || text[pos + 1U] != 'd' ||
      !IsHorizontalSpace(text[pos + 2U])) {
    return std::nullopt;
  }
  pos += 2U;
  while (pos < text.size() && IsHorizontalSpace(text[pos])) {
    ++pos;
  }
  const auto parsed = ParseLiteralCdTarget(text, pos);
  if (!parsed.has_value()) {
    return std::nullopt;
  }
  const std::string_view target = parsed->first;
  pos = parsed->second;
  while (pos < text.size() && IsHorizontalSpace(text[pos])) {
    ++pos;
  }
  if (pos + 2U > text.size() || text[pos] != '&' || text[pos + 1U] != '&') {
    return std::nullopt;
  }
  if (pos + 2U < text.size() && text[pos + 2U] == '&') {
    return std::nullopt;
  }
  pos += 2U;
  while (pos < text.size() && IsHorizontalSpace(text[pos])) {
    ++pos;
  }
  if (pos >= text.size()) {
    return std::nullopt;
  }
  return ParsedCdPrefix{
      .target = target,
      .remainder = text.substr(pos),
  };
}

bool TargetMatchesWorkspaceNoOp(std::string_view target,
                                std::string_view workspace_root) noexcept {
  const std::string_view norm_target = NormalizeLexicalPath(target);
  if (norm_target == ".") {
    return true;
  }
  if (workspace_root.empty()) {
    return false;
  }
  return norm_target == NormalizeLexicalPath(workspace_root);
}

}  // namespace

pike::Status ValidateBashWireSemantics(const tool_wire::BashWire& wire) {
  if (!wire.command.has_value() || !HasNonWhitespace(*wire.command)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "bash: command must be a non-empty string");
  }
  if (wire.timeout.has_value()) {
    const double secs = *wire.timeout;
    if (!std::isfinite(secs) || secs <= 0.0) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "bash: timeout must be a finite positive number of seconds");
    }
  }
  return pike::Ok();
}

pike::Result<ShellSpec> ResolveBashShell(std::string_view configured_override,
                                         std::string_view path_env,
                                         const ExecutableCheck& is_executable) {
  auto probe = [&](std::string_view candidate) -> bool {
    if (is_executable) {
      return is_executable(candidate);
    }
    return DefaultIsExecutable(candidate);
  };

  if (!configured_override.empty()) {
    if (!probe(configured_override)) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "bash: configured shell override '" +
                            std::string{configured_override} +
                            "' is missing or not executable");
    }
    return ShellSpec{
        .executable = std::string{configured_override},
        .kind = ClassifyShellPath(configured_override),
    };
  }

  if (probe("/bin/bash")) {
    return ShellSpec{.executable = "/bin/bash", .kind = ShellKind::kBash};
  }

  std::size_t start = 0U;
  while (start <= path_env.size()) {
    const std::size_t colon = path_env.find(':', start);
    const std::string_view entry = colon == std::string_view::npos
                                       ? path_env.substr(start)
                                       : path_env.substr(start, colon - start);
    if (!entry.empty()) {
      std::string candidate{entry};
      if (candidate.back() != '/') {
        candidate.push_back('/');
      }
      candidate += "bash";
      if (probe(candidate)) {
        return ShellSpec{
            .executable = std::move(candidate),
            .kind = ShellKind::kBash,
        };
      }
    }
    if (colon == std::string_view::npos) {
      break;
    }
    start = colon + 1U;
  }

  if (probe("/bin/sh")) {
    return ShellSpec{.executable = "/bin/sh", .kind = ShellKind::kPosixSh};
  }

  return pike::Fail(
      pike::ErrorCode::kNotFound,
      "bash: no executable shell found (/bin/bash, PATH bash, or /bin/sh)");
}

pike::Result<ShellSpec> ResolveBashShell(std::string_view configured_override) {
  const char* raw_path = std::getenv("PATH");
  return ResolveBashShell(configured_override, raw_path != nullptr
                                                   ? std::string_view{raw_path}
                                                   : std::string_view{});
}

ChildEnv BuildChildEnv(const BashSessionEnv& session_env,
                       const ChildEnvPolicy& policy) {
  ChildEnv env{};
  for (const std::string_view key : kSessionEnvKeys) {
    AppendUnique(env.env_unset, key);
  }
  for (const std::string& key : policy.extra_unset) {
    AppendUnique(env.env_unset, key);
  }

  if (policy.harden_non_interactive) {
    for (const auto& [key, val] : kHardenedEnvDefaults) {
      UpsertEnv(env.env_set, key, val);
    }
  }

  if (!session_env.session_id.empty()) {
    UpsertEnv(env.env_set, "PIKE_SESSION_ID", session_env.session_id);
  }
  if (!session_env.session_locator.empty()) {
    UpsertEnv(env.env_set, "PIKE_SESSION_LOCATOR", session_env.session_locator);
  }
  if (!session_env.model.empty()) {
    UpsertEnv(env.env_set, "PIKE_MODEL", session_env.model);
  }
  if (!session_env.reasoning_level.empty()) {
    UpsertEnv(env.env_set, "PIKE_REASONING_LEVEL", session_env.reasoning_level);
  }
  if (!session_env.provider.empty()) {
    UpsertEnv(env.env_set, "PIKE_PROVIDER", session_env.provider);
  }

  for (const auto& [key, val] : policy.extra_set) {
    UpsertEnv(env.env_set, key, val);
  }
  return env;
}

std::string StripLeadingWorkspaceCdForDisplay(std::string_view command,
                                              std::string_view workspace_root) {
  std::string_view current = command;
  while (const auto match = MatchLeadingCdAnd(current)) {
    if (!TargetMatchesWorkspaceNoOp(match->target, workspace_root)) {
      break;
    }
    current = match->remainder;
  }
  return std::string{current};
}

pike::Result<BashRequest> PrepareBashRequest(
    const tool_wire::BashWire& wire, const BashPrepareConfig& config,
    const BashSessionEnv& session_env) {
  if (!config.background_tasks_enabled && wire.background.has_value()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "bash: 'background' parameter is not enabled in this "
                      "session mode");
  }
  PIKE_TRY(ValidateBashWireSemantics(wire));
  if (!wire.command.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "bash: command must be a non-empty string");
  }
  const std::string& raw_cmd = *wire.command;

  const char* env_path = std::getenv("PATH");
  const std::string_view path_env =
      config.path_env_override.has_value()
          ? std::string_view{*config.path_env_override}
          : (env_path != nullptr ? std::string_view{env_path}
                                 : std::string_view{});
  PIKE_ASSIGN_OR_RETURN(ShellSpec shell,
                        ResolveBashShell(config.shell_override, path_env,
                                         config.executable_check));

  BashRequest request{
      .raw_command = raw_cmd,
      .display_command =
          StripLeadingWorkspaceCdForDisplay(raw_cmd, config.workspace_root),
      .workspace_root = config.workspace_root,
      .shell = std::move(shell),
      .child_env = BuildChildEnv(session_env, config.env_policy),
      .background_requested = wire.background.value_or(false),
  };

  if (request.background_requested) {
    if (wire.timeout.has_value()) {
      const std::uint64_t req_ms = SecondsToClampedMs(*wire.timeout);
      if (config.background_max_timeout_ms > 0U &&
          req_ms > config.background_max_timeout_ms) {
        request.background_hard_timeout_ms = config.background_max_timeout_ms;
        request.requested_timeout_ms = req_ms;
        request.timeout_clamped = true;
      } else {
        request.background_hard_timeout_ms = req_ms;
      }
    }
  } else {
    const std::uint64_t ceiling = config.max_foreground_timeout_ms;
    if (wire.timeout.has_value()) {
      const std::uint64_t req_ms = SecondsToClampedMs(*wire.timeout);
      if (ceiling > 0U && req_ms > ceiling) {
        request.foreground_timeout_ms = ceiling;
        request.requested_timeout_ms = req_ms;
        request.timeout_clamped = true;
      } else {
        request.foreground_timeout_ms = req_ms;
      }
    } else if (config.default_foreground_timeout_ms > 0U) {
      std::uint64_t effective = config.default_foreground_timeout_ms;
      if (ceiling > 0U && effective > ceiling) {
        effective = ceiling;
      }
      request.foreground_timeout_ms = effective;
    }
  }

  if (config.execution_policy) {
    const ExecutionPolicyDecision decision = config.execution_policy(request);
    if (!decision.allowed) {
      return pike::Fail(pike::ErrorCode::kPermissionDenied,
                        decision.deny_reason.empty()
                            ? std::string{"bash: execution denied by policy"}
                            : "bash: " + decision.deny_reason);
    }
  }

  return request;
}

}  // namespace pike::tools::bash_kernel

namespace pike::tools {

std::string StripLeadingWorkspaceCdForDisplay(std::string_view command,
                                              std::string_view workspace_root) {
  return bash_kernel::StripLeadingWorkspaceCdForDisplay(command,
                                                        workspace_root);
}

}  // namespace pike::tools
