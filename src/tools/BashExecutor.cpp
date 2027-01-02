#include "BashExecutor.hpp"

#include "BashKernelTypes.hpp"
#include "SpillDir.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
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

constexpr std::array<std::pair<int, std::string_view>, 21> kSignalNames{{
    {SIGHUP, "SIGHUP"},   {SIGINT, "SIGINT"},   {SIGQUIT, "SIGQUIT"},
    {SIGILL, "SIGILL"},   {SIGTRAP, "SIGTRAP"}, {SIGABRT, "SIGABRT"},
    {SIGBUS, "SIGBUS"},   {SIGFPE, "SIGFPE"},   {SIGKILL, "SIGKILL"},
    {SIGUSR1, "SIGUSR1"}, {SIGSEGV, "SIGSEGV"}, {SIGUSR2, "SIGUSR2"},
    {SIGPIPE, "SIGPIPE"}, {SIGALRM, "SIGALRM"}, {SIGTERM, "SIGTERM"},
    {SIGCHLD, "SIGCHLD"}, {SIGCONT, "SIGCONT"}, {SIGSTOP, "SIGSTOP"},
    {SIGTSTP, "SIGTSTP"}, {SIGXCPU, "SIGXCPU"}, {SIGXFSZ, "SIGXFSZ"},
}};

struct BashRequest {
  std::string raw_command{};
  std::string display_command{};
  std::string workspace_root{};
  std::string shell_executable{};
  std::vector<std::pair<std::string, std::string>> env_set{};
  std::vector<std::string> env_unset{};
  std::optional<std::uint64_t> timeout_ms{};
};

struct RenderedBashOutcome {
  ToolOutcome tool{};
  BashDetailsWire details{};
};

bool IsExecutableFile(std::string_view path) noexcept {
  if (path.empty()) return false;
  const std::string s{path};
  struct stat st{};
  return ::stat(s.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
         ::access(s.c_str(), X_OK) == 0;
}

constexpr bool IsHorizontalSpace(char ch) noexcept {
  return ch == ' ' || ch == '\t';
}

std::uint64_t SecondsToClampedMs(double secs) noexcept {
  constexpr double kSafeMaxSeconds = 1e14;
  if (secs >= kSafeMaxSeconds) {
    return static_cast<std::uint64_t>(kSafeMaxSeconds) * 1000ULL;
  }
  const long long ms = std::llround(secs * 1000.0);
  return ms <= 1LL ? 1U : static_cast<std::uint64_t>(ms);
}

std::string_view StripTrailingSlashes(std::string_view path) noexcept {
  while (path.size() > 1U && path.back() == '/') path.remove_suffix(1U);
  return path;
}

std::optional<std::pair<std::string_view, std::size_t>> ParseLiteralCdTarget(
    std::string_view text, std::size_t pos) noexcept {
  if (pos >= text.size()) return std::nullopt;
  const char first = text[pos];
  if (first == '\'' || first == '"') {
    std::size_t idx = pos + 1U;
    while (idx < text.size() && text[idx] != first) {
      if (first == '"' &&
          std::string_view{"$`\\!"}.find(text[idx]) != std::string_view::npos) {
        return std::nullopt;
      }
      ++idx;
    }
    if (idx >= text.size() || idx == pos + 1U) return std::nullopt;
    const std::size_t after = idx + 1U;
    if (after < text.size() && !IsHorizontalSpace(text[after]) &&
        text[after] != '&') {
      return std::nullopt;
    }
    return std::pair{text.substr(pos + 1U, idx - (pos + 1U)), after};
  }
  std::size_t idx = pos;
  constexpr std::string_view kUnsafeUnquoted = "$`*?[]~;|&()<>\\'\"\n\r!#";
  while (idx < text.size() && !IsHorizontalSpace(text[idx]) &&
         text[idx] != '&') {
    if (kUnsafeUnquoted.find(text[idx]) != std::string_view::npos) {
      return std::nullopt;
    }
    ++idx;
  }
  if (idx == pos || text[pos] == '-') return std::nullopt;
  return std::pair{text.substr(pos, idx - pos), idx};
}

std::optional<std::pair<std::string_view, std::string_view>> MatchLeadingCdAnd(
    std::string_view text) noexcept {
  auto skip_ws = [&](std::size_t& p) {
    while (p < text.size() && IsHorizontalSpace(text[p])) ++p;
  };
  std::size_t pos = 0U;
  skip_ws(pos);
  if (pos + 3U > text.size() || text[pos] != 'c' || text[pos + 1U] != 'd' ||
      !IsHorizontalSpace(text[pos + 2U])) {
    return std::nullopt;
  }
  pos += 2U;
  skip_ws(pos);
  const auto parsed = ParseLiteralCdTarget(text, pos);
  if (!parsed.has_value()) return std::nullopt;
  pos = parsed->second;
  skip_ws(pos);
  if (pos + 2U > text.size() || text[pos] != '&' || text[pos + 1U] != '&' ||
      (pos + 2U < text.size() && text[pos + 2U] == '&')) {
    return std::nullopt;
  }
  pos += 2U;
  skip_ws(pos);
  if (pos >= text.size()) return std::nullopt;
  return std::pair{parsed->first, text.substr(pos)};
}

pike::Result<std::string> ResolveBashShell(
    const std::optional<std::string>& configured_shell_path) {
  if (configured_shell_path.has_value() && !configured_shell_path->empty()) {
    const std::string& custom = *configured_shell_path;
    if (custom.find('\0') != std::string::npos) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "bash: configured shell_path contains an embedded NUL");
    }
    struct stat st{};
    if (::stat(custom.c_str(), &st) != 0) {
      return pike::Fail(
          pike::ErrorCode::kNotFound,
          "bash: configured shell_path '" + custom + "' does not exist");
    }
    if (!S_ISREG(st.st_mode) || ::access(custom.c_str(), X_OK) != 0) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "bash: configured shell_path '" + custom +
                            "' is not an executable file");
    }
    return custom;
  }
  if (IsExecutableFile("/bin/bash")) return std::string{"/bin/bash"};
  const char* raw_path = std::getenv("PATH");
  const std::string_view path_env =
      raw_path != nullptr ? std::string_view{raw_path} : std::string_view{};
  std::size_t start = 0U;
  while (start <= path_env.size()) {
    const std::size_t colon = path_env.find(':', start);
    const std::string_view entry = colon == std::string_view::npos
                                       ? path_env.substr(start)
                                       : path_env.substr(start, colon - start);
    if (!entry.empty()) {
      std::string candidate{entry};
      if (candidate.back() != '/') candidate.push_back('/');
      candidate += "bash";
      if (IsExecutableFile(candidate)) return candidate;
    }
    if (colon == std::string_view::npos) break;
    start = colon + 1U;
  }
  if (IsExecutableFile("/bin/sh")) return std::string{"/bin/sh"};
  return pike::Fail(
      pike::ErrorCode::kNotFound,
      "bash: no executable shell found (/bin/bash, PATH bash, or /bin/sh)");
}

void UpsertEnv(std::vector<std::pair<std::string, std::string>>& env_set,
               std::string_view key, std::string value) {
  for (auto& [k, v] : env_set) {
    if (k == key) {
      v = std::move(value);
      return;
    }
  }
  env_set.emplace_back(std::string{key}, std::move(value));
}

pike::Result<BashRequest> PrepareBashRequest(
    const BashArgs& args, std::string_view workspace_root,
    std::uint64_t default_timeout_ms, const BashSessionEnv& session_env,
    const ShellEnv& shell_env,
    const std::optional<std::string>& configured_shell_path,
    const std::optional<std::string>& shell_command_prefix) {
  PIKE_TRY(ValidateBashSemantics(args));
  PIKE_ASSIGN_OR_RETURN(std::string shell,
                        ResolveBashShell(configured_shell_path));

  std::string raw_command = args.command;
  if (shell_command_prefix.has_value() && !shell_command_prefix->empty()) {
    if (shell_command_prefix->find('\0') != std::string::npos) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "bash: configured shell_command_prefix contains an embedded NUL");
    }
    raw_command = *shell_command_prefix + "\n" + args.command;
  }

  BashRequest req{
      .raw_command = std::move(raw_command),
      .display_command = pike::tools::StripLeadingWorkspaceCdForDisplay(
          args.command, workspace_root),
      .workspace_root = std::string{workspace_root},
      .shell_executable = std::move(shell),
  };
  req.env_unset.reserve(kSessionEnvKeys.size());
  for (const std::string_view key : kSessionEnvKeys) {
    req.env_unset.emplace_back(key);
  }
  req.env_set.reserve(kHardenedEnvDefaults.size() + 5U +
                      shell_env.env_overrides.size() + 1U);
  for (const auto& [k, v] : kHardenedEnvDefaults) {
    UpsertEnv(req.env_set, k, std::string{v});
  }
  const std::array<std::pair<std::string_view, std::string_view>, 5> sess{{
      {"PIKE_SESSION_ID", session_env.session_id},
      {"PIKE_SESSION_LOCATOR", session_env.session_locator},
      {"PIKE_MODEL", session_env.model},
      {"PIKE_REASONING_LEVEL", session_env.reasoning_level},
      {"PIKE_PROVIDER", session_env.provider},
  }};
  for (const auto& [k, v] : sess) {
    if (!v.empty()) UpsertEnv(req.env_set, k, std::string{v});
  }
  std::optional<std::string> path_override{};
  for (const auto& [k, v] : shell_env.env_overrides) {
    if (k.empty() || k.find('=') != std::string::npos ||
        k.find('\0') != std::string::npos ||
        v.find('\0') != std::string::npos) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "bash: shell_env.env_overrides contains invalid entry");
    }
    if (k == "PATH") {
      path_override = v;
    }
    UpsertEnv(req.env_set, k, v);
  }
  if (!shell_env.path_prepend.empty()) {
    std::string combined_path;
    for (const std::string& dir : shell_env.path_prepend) {
      if (dir.find('\0') != std::string::npos) {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "bash: shell_env.path_prepend contains an embedded NUL");
      }
      if (dir.empty()) continue;
      if (!combined_path.empty()) combined_path.push_back(':');
      combined_path += dir;
    }
    if (!combined_path.empty()) {
      std::string base_path;
      if (path_override.has_value()) {
        base_path = *path_override;
      } else if (const char* inherited = std::getenv("PATH");
                 inherited != nullptr) {
        base_path = inherited;
      }
      if (!base_path.empty()) {
        combined_path.push_back(':');
        combined_path += base_path;
      }
      UpsertEnv(req.env_set, "PATH", std::move(combined_path));
    }
  }

  if (args.timeout.has_value()) {
    req.timeout_ms = SecondsToClampedMs(*args.timeout);
  } else if (default_timeout_ms > 0U) {
    req.timeout_ms = default_timeout_ms;
  }
  return req;
}

void AppendLine(std::string& out, std::string_view line) {
  if (line.empty()) return;
  if (!out.empty() && out.back() != '\n') out.push_back('\n');
  out.append(line);
}

ExecutionStop MapProcOutcomeToExecutionStop(
    const pike::ProcDriver::Outcome& outcome,
    std::optional<std::uint64_t> timeout_ms = std::nullopt,
    bool force_timed_out = false, bool force_aborted = false,
    std::string wait_channel = {}) {
  if (force_timed_out ||
      outcome.reason == pike::ProcDriver::ExitReason::kTimeout) {
    return TimedOut{.timeout_ms = timeout_ms.value_or(0U),
                    .wait_channel = std::move(wait_channel)};
  }
  if (force_aborted ||
      outcome.reason == pike::ProcDriver::ExitReason::kCancelled) {
    return Aborted{};
  }
  switch (outcome.reason) {
    case pike::ProcDriver::ExitReason::kExited:
      if (outcome.orphaned_pipe) {
        return OrphanedPipe{.shell_exit_code = outcome.exit_code,
                            .group_signaled = outcome.orphaned_group_signaled};
      }
      return Exited{.exit_code = outcome.exit_code};
    case pike::ProcDriver::ExitReason::kUnknown:
      return Unknown{};
    case pike::ProcDriver::ExitReason::kSignaled:
      return Signaled{
          .signal = outcome.term_signal,
          .signal_name = SignalName(outcome.term_signal),
      };
    case pike::ProcDriver::ExitReason::kSpawnFailed: {
      const pike::Error err =
          outcome.SpawnError("bash: failed to exec subprocess");
      return SpawnFailed{
          .err_no = static_cast<int>(err.sys_or_http_code),
          .detail = err.message,
      };
    }
    case pike::ProcDriver::ExitReason::kTimeout:
    case pike::ProcDriver::ExitReason::kCancelled:
      break;
  }
  return SpawnFailed{.detail = "bash: unreachable exit reason"};
}

RenderedBashOutcome RenderBashOutcomeWithDetails(const ToolCallRequest& request,
                                                 const BashOutcome& outcome) {
  std::string body = outcome.output.body;
  AppendLine(body, outcome.output.truncation_note);
  if (outcome.incomplete_output) {
    AppendLine(body, "[Note: output may be incomplete]");
  }
  if (outcome.output.spill_error.has_value() &&
      !outcome.output.spill_error->empty()) {
    AppendLine(body, "[Note: full output could not be saved: " +
                         *outcome.output.spill_error + "]");
  }

  BashDetailsWire details{
      .wall_time_ms = outcome.wall_time_ms,
      .timeout_ms = outcome.timeout_ms,
      .incomplete_output =
          outcome.incomplete_output ? std::optional{true} : std::nullopt,
      .truncated = outcome.output.truncated,
      .binary = outcome.output.binary,
      .lossy = outcome.output.lossy,
      .total_bytes = outcome.output.total_bytes,
      .total_lines = outcome.output.total_lines,
      .spill_elided_bytes = outcome.output.spill_elided_bytes,
      .budget_used = outcome.output.budget_used,
      .spill_path = outcome.output.spill_path,
      .spill_error = outcome.output.spill_error,
  };
  ToolOutcome res{
      .tool_call_id = request.id,
      .name = request.name,
      .spilled_output_path = outcome.output.spill_path,
      .raw_byte_size = static_cast<std::size_t>(outcome.output.total_bytes),
  };

  auto fail_body = [&](pike::ErrorCode code, const std::string& status) {
    AppendLine(body, status);
    res.success = false;
    res.error_presentation = ToolErrorPresentation::kToolRenderedBody;
    res.content = std::move(body);
    res.error = pike::MakeError(code, status);
  };

  std::visit(
      [&](const auto& s) {
        using T = std::decay_t<decltype(s)>;
        if constexpr (std::same_as<T, Exited>) {
          details.execution_stop = "exited";
          details.exit_code = s.exit_code;
          if (s.exit_code == 0) {
            res.success = true;
            res.effect = pike::ai::ToolEffect::kTookEffect;
            res.content = body.empty() ? std::string{"(no output)"} : body;
          } else {
            res.effect = pike::ai::ToolEffect::kUnknown;
            fail_body(
                pike::ErrorCode::kSubprocessFailed,
                "Command exited with code " + std::to_string(s.exit_code));
          }
        } else if constexpr (std::same_as<T, Signaled>) {
          const std::string sig_name =
              !s.signal_name.empty() ? s.signal_name : SignalName(s.signal);
          details.execution_stop = "signaled";
          details.signal = s.signal;
          details.signal_name = sig_name;
          res.effect = pike::ai::ToolEffect::kUnknown;
          fail_body(pike::ErrorCode::kSubprocessFailed,
                    "Command terminated by signal " + sig_name + " (" +
                        std::to_string(s.signal) + ")");
        } else if constexpr (std::same_as<T, Unknown>) {
          details.execution_stop = "unknown";
          res.effect = pike::ai::ToolEffect::kUnknown;
          fail_body(pike::ErrorCode::kSubprocessFailed,
                    "Command result is unknown (lost exit status)");
        } else if constexpr (std::same_as<T, TimedOut>) {
          details.execution_stop = "timed_out";
          if (!details.timeout_ms.has_value() && s.timeout_ms > 0U) {
            details.timeout_ms = s.timeout_ms;
          }
          const std::uint64_t timeout_ms =
              s.timeout_ms > 0U ? s.timeout_ms
                                : outcome.timeout_ms.value_or(0U);
          std::string msg =
              "Command timed out after " + FormatDurationSeconds(timeout_ms);
          if (!s.wait_channel.empty()) {
            msg +=
                " (process appeared to be waiting for interactive/pipe "
                "input [wchan=" +
                s.wait_channel +
                "]; pass non-interactive flags or redirect stdin from "
                "/dev/null)";
          }
          res.effect = pike::ai::ToolEffect::kUnknown;
          fail_body(pike::ErrorCode::kTimeout, msg);
        } else if constexpr (std::same_as<T, OrphanedPipe>) {
          details.execution_stop = "orphaned_pipe";
          details.exit_code = s.shell_exit_code;
          details.orphaned_processes_killed = s.group_signaled;
          AppendLine(body, "[Note: shell exited with code " +
                               std::to_string(s.shell_exit_code) +
                               ", but a background process kept an output "
                               "pipe open. Pike closed the reader]");
          if (s.shell_exit_code == 0) {
            res.success = true;
            res.effect = pike::ai::ToolEffect::kTookEffect;
            res.content = std::move(body);
          } else {
            res.effect = pike::ai::ToolEffect::kUnknown;
            fail_body(pike::ErrorCode::kSubprocessFailed,
                      "Command exited with code " +
                          std::to_string(s.shell_exit_code));
          }
        } else if constexpr (std::same_as<T, Aborted>) {
          details.execution_stop = "aborted";
          res.effect = pike::ai::ToolEffect::kUnknown;
          fail_body(pike::ErrorCode::kCancelled, "Command aborted");
        } else if constexpr (std::same_as<T, SpawnFailed>) {
          details.execution_stop = "spawn_failed";
          res.success = false;
          res.effect = pike::ai::ToolEffect::kNotStarted;
          res.error_presentation = ToolErrorPresentation::kFrameworkPrefix;
          res.content = std::move(body);
          res.error = pike::MakeError(
                          pike::ErrorCode::kIoError,
                          s.detail.empty()
                              ? std::string{"bash: failed to spawn subprocess"}
                              : s.detail)
                          .WithSysOrHttpCode(s.err_no);
        } else {
          static_assert(false, "unhandled ExecutionStop alternative");
        }
      },
      outcome.stop);

  if (std::string json = pike::json::ToJsonString(details); !json.empty()) {
    res.structured_json = std::move(json);
  }
  return RenderedBashOutcome{
      .tool = std::move(res),
      .details = std::move(details),
  };
}

}  // namespace

pike::Status ValidateBashSemantics(const BashArgs& args) {
  if (!pike::HasNonWhitespace(args.command)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "bash: command must be a non-empty string");
  }
  if (args.timeout.has_value() &&
      (!std::isfinite(*args.timeout) || *args.timeout <= 0.0)) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "bash: timeout must be a finite positive number of seconds");
  }
  return pike::Ok();
}

std::string SignalName(int sig) {
  for (const auto& [num, name] : kSignalNames) {
    if (num == sig) return std::string{name};
  }
  return "SIG" + std::to_string(sig);
}

std::string FormatDurationSeconds(std::uint64_t ms) {
  if (ms % 1000U == 0U) return std::to_string(ms / 1000U) + "s";
  return pike::FormatGeneral3(static_cast<double>(ms) / 1000.0) + "s";
}

}  // namespace pike::tools::bash_kernel

namespace pike::tools {

std::string StripLeadingWorkspaceCdForDisplay(std::string_view command,
                                              std::string_view workspace_root) {
  std::string_view current = command;
  const std::string_view norm_root =
      bash_kernel::StripTrailingSlashes(workspace_root);
  while (const auto match = bash_kernel::MatchLeadingCdAnd(current)) {
    const std::string_view norm_target =
        bash_kernel::StripTrailingSlashes(match->first);
    if (norm_target != "." && (norm_root.empty() || norm_target != norm_root)) {
      break;
    }
    current = match->second;
  }
  return std::string{current};
}

}  // namespace pike::tools

namespace pike::tools::detail {

namespace {

std::uint64_t ElapsedWallMs(pike::EventLoop::Deadline started_at) noexcept {
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      pike::EventLoop::Now() - started_at);
  return elapsed.count() > 0 ? static_cast<std::uint64_t>(elapsed.count()) : 0U;
}

}  // namespace

struct BashExecutor::Execution {
  Execution(pike::EventLoop& loop_ref, pike::EventLoop::Deadline start_time,
            std::string display_cmd, bash_kernel::BashBudget budget,
            bash_kernel::RollingSpillConfig spill_cfg, ToolCallRequest req,
            ToolCallback cb, RawBashCallback raw_cb, bool emit_output,
            std::optional<std::uint64_t> hard_timeout_ms)
      : started_at(start_time),
        display_command(std::move(display_cmd)),
        shaper(budget, std::move(spill_cfg)),
        request(std::move(req)),
        on_complete(std::move(cb)),
        on_raw_complete(std::move(raw_cb)),
        emit_output_observer(emit_output),
        timeout_ms(hard_timeout_ms),
        settle_timer(loop_ref),
        hard_timeout_timer(loop_ref) {}

  void CancelAllTimers() noexcept {
    (void)settle_timer.Cancel();
    (void)hard_timeout_timer.Cancel();
  }

  pike::OpId proc_op{0};
  pike::EventLoop::Deadline started_at;
  std::string display_command{};
  bash_kernel::OutputShaper shaper;
  ToolCallRequest request;
  ToolCallback on_complete;
  RawBashCallback on_raw_complete;
  bool emit_output_observer{true};
  std::optional<std::uint64_t> timeout_ms{};
  pike::ScopedLoopTimer settle_timer;
  pike::ScopedLoopTimer hard_timeout_timer;
  bool finished{false};
  bool incomplete_output{false};
  bool interrupt_requested{false};
  bool hard_timed_out{false};
  std::string timeout_wchan{};
};

BashExecutor::BashExecutor(pike::EventLoop& loop_ref, BashConfig cfg,
                           std::string ws_root, std::string art_dir,
                           ToolPipeline::OutputObserver on_output)
    : loop_(loop_ref),
      config_(std::move(cfg)),
      workspace_root_(std::move(ws_root)),
      artifacts_dir_(std::move(art_dir)),
      output_observer_(std::move(on_output)),
      procs_(loop_ref) {}

BashExecutor::~BashExecutor() {
  lifetime_.Invalidate();
  auto active = std::move(executions_);
  executions_.clear();
  for (auto& [op, exec] : active) {
    (void)procs_.Cancel(op);
    Complete(/*cur=*/nullptr, exec, bash_kernel::Aborted{});
  }
  active.clear();
  if (!fallback_spill_dir_.empty()) {
    std::error_code ec;
    (void)std::filesystem::remove_all(fallback_spill_dir_, ec);
    fallback_spill_dir_.clear();
  }
}

void BashExecutor::UpdateWorkspaceRoot(std::string workspace_root) {
  workspace_root_ = std::move(workspace_root);
}

void BashExecutor::SetOutputObserver(ToolPipeline::OutputObserver observer) {
  output_observer_ = std::move(observer);
}

void BashExecutor::EmitLiveChunk(const Execution& exec, ToolOutputStream stream,
                                 const std::string& text) {
  if (text.empty() || exec.shaper.IsBinary()) return;
  if (auto cb = output_observer_) {
    cb(ToolOutputChunk{
        .tool_call_id = exec.request.id,
        .tool_name = exec.request.name,
        .stream = stream,
        .text = text,
    });
  }
}

void BashExecutor::ScheduleHardTimeout(const std::shared_ptr<Execution>& exec,
                                       std::uint64_t timeout_ms) {
  const auto weak = lifetime_.Weak();
  exec->hard_timeout_timer.ScheduleAfter(
      pike::EventLoop::Milliseconds{static_cast<std::int64_t>(timeout_ms)},
      [weak, exec]() {
        if (exec->finished || exec->hard_timed_out ||
            exec->interrupt_requested) {
          return;
        }
        if (BashExecutor* cur = weak.Get()) {
          exec->hard_timed_out = true;
          if (auto wchan =
                  cur->procs_.InspectBlockingWaitChannel(exec->proc_op);
              wchan.has_value()) {
            exec->timeout_wchan = std::move(*wchan);
          }
          (void)cur->procs_.Cancel(exec->proc_op);
        }
      });
}

void BashExecutor::HandleOutput(const pike::WeakHandle<BashExecutor>& owner,
                                const std::shared_ptr<Execution>& exec,
                                pike::ProcDriver::Stream stream,
                                std::string_view data) {
  BashExecutor* cur = owner.Get();
  if (cur == nullptr || exec->finished) return;
  const bool want_live =
      exec->emit_output_observer && static_cast<bool>(cur->output_observer_);
  const std::string sanitized = exec->shaper.FeedRaw(data, want_live);
  if (want_live) {
    cur->EmitLiveChunk(*exec,
                       stream == pike::ProcDriver::Stream::kStdout
                           ? ToolOutputStream::kStdout
                           : ToolOutputStream::kStderr,
                       sanitized);
  }
}

void BashExecutor::HandleExit(const pike::WeakHandle<BashExecutor>& owner,
                              const std::shared_ptr<Execution>& exec,
                              const pike::ProcDriver::Outcome& outcome) {
  BashExecutor* cur = owner.Get();
  if (cur == nullptr || exec->finished) return;
  exec->incomplete_output = outcome.orphaned_pipe;
  Complete(cur, exec,
           bash_kernel::MapProcOutcomeToExecutionStop(
               outcome, exec->timeout_ms, exec->hard_timed_out,
               exec->interrupt_requested, exec->timeout_wchan));
}

void BashExecutor::RequestInterrupt(const pike::WeakHandle<BashExecutor>& owner,
                                    const std::shared_ptr<Execution>& exec) {
  if (exec->finished || exec->interrupt_requested) {
    return;
  }
  exec->interrupt_requested = true;
  exec->CancelAllTimers();
  BashExecutor* cur = owner.Get();
  if (cur == nullptr) {
    Complete(nullptr, exec, bash_kernel::Aborted{});
    return;
  }
  (void)cur->procs_.Cancel(exec->proc_op);
  const pike::EventLoop::Milliseconds settle_wait = std::max(
      pike::EventLoop::Milliseconds{0}, cur->config_.interrupt_settle_wait);
  exec->settle_timer.ScheduleAfter(settle_wait, [owner, exec]() {
    exec->incomplete_output = true;
    Complete(owner.Get(), exec, bash_kernel::Aborted{});
  });
}

void BashExecutor::DeliverOutcome(const std::shared_ptr<Execution>& exec,
                                  bash_kernel::BashOutcome bash_outcome) {
  if (auto raw_cb = std::move(exec->on_raw_complete)) {
    raw_cb(std::move(bash_outcome));
  } else if (auto cb = std::move(exec->on_complete)) {
    cb(bash_kernel::RenderBashOutcomeWithDetails(exec->request, bash_outcome)
           .tool);
  }
}

void BashExecutor::Complete(BashExecutor* cur,
                            const std::shared_ptr<Execution>& exec,
                            bash_kernel::ExecutionStop stop) {
  if (exec->finished) return;
  exec->finished = true;
  exec->CancelAllTimers();
  if (cur != nullptr && exec->proc_op != 0) {
    cur->executions_.erase(exec->proc_op);
  }
  const std::uint64_t wall_ms = ElapsedWallMs(exec->started_at);
  const bool want_live = cur != nullptr && exec->emit_output_observer &&
                         static_cast<bool>(cur->output_observer_);
  const std::string trailing = exec->shaper.FlushLive(want_live);
  if (want_live) {
    cur->EmitLiveChunk(*exec, ToolOutputStream::kStdout, trailing);
  }
  DeliverOutcome(exec, bash_kernel::BashOutcome{
                           .stop = std::move(stop),
                           .wall_time_ms = wall_ms,
                           .timeout_ms = exec->timeout_ms,
                           .output = exec->shaper.Finish(),
                           .incomplete_output = exec->incomplete_output,
                       });
}

pike::AsyncOp BashExecutor::StartBashInternal(const ToolCallRequest& request,
                                              const BashArgs& args,
                                              const BashSessionEnv& bash_env,
                                              bool emit_output_observer,
                                              bash_kernel::BashBudget budget,
                                              ToolCallback on_complete,
                                              RawBashCallback on_raw_complete) {
  auto fail_early = [&](pike::Error err) -> pike::AsyncOp {
    if (on_raw_complete) {
      on_raw_complete(std::unexpected(std::move(err)));
    } else if (on_complete) {
      on_complete(FailOutcome(request, std::move(err), {},
                              pike::ai::ToolEffect::kNotStarted));
    }
    return {};
  };

  const std::uint64_t default_timeout_ms =
      config_.default_timeout.count() > 0
          ? static_cast<std::uint64_t>(config_.default_timeout.count())
          : 0U;
  auto prepared = bash_kernel::PrepareBashRequest(
      args, workspace_root_, default_timeout_ms, bash_env, config_.shell_env,
      config_.shell_path, config_.shell_command_prefix);
  if (!prepared.has_value()) return fail_early(std::move(prepared.error()));

  pike::ProcDriver::SpawnConfig spawn_cfg{
      .retain_output = false,
      .merge_stderr = true,
      .termination_grace =
          std::max(pike::EventLoop::Milliseconds{0}, config_.termination_grace),
      .orphan_pipe_drain_window =
          std::max(pike::EventLoop::Milliseconds{0}, config_.orphan_pipe_drain),
      .working_directory = prepared->workspace_root,
      .env_set = prepared->env_set,
      .env_unset = prepared->env_unset,
  };
  if (config_.sandbox.enabled) {
    spawn_cfg.sandbox.enabled = true;
    spawn_cfg.sandbox.max_memory_bytes = config_.sandbox.max_memory_bytes;
    spawn_cfg.sandbox.max_processes = config_.sandbox.max_processes;
    auto add_writable = [&](const std::string& p) {
      if (!p.empty() && std::find(spawn_cfg.sandbox.writable_paths.begin(),
                                  spawn_cfg.sandbox.writable_paths.end(), p) ==
                            spawn_cfg.sandbox.writable_paths.end()) {
        spawn_cfg.sandbox.writable_paths.push_back(p);
      }
    };
    add_writable(prepared->workspace_root);
    if (config_.sandbox.allow_tmp) {
      add_writable("/tmp");
    }
    add_writable("/dev/null");
    for (const std::string& extra : config_.sandbox.writable_paths) {
      add_writable(extra);
    }
  }
  const bash_kernel::RollingSpillConfig spill_cfg{
      .spill_dir = pike::tools::spill::ResolveSessionSpillDir(
          artifacts_dir_, workspace_root_, bash_env.session_id,
          "pike-bash-spill", fallback_spill_dir_),
      .compact_watermark_bytes = config_.spill_compact_watermark_bytes,
      .head_bytes = config_.spill_head_bytes,
      .tail_bytes = config_.spill_tail_bytes,
  };

  auto exec = std::make_shared<Execution>(
      loop_, pike::EventLoop::Now(), prepared->display_command, budget,
      spill_cfg, request, std::move(on_complete), std::move(on_raw_complete),
      emit_output_observer, prepared->timeout_ms);
  const auto owner = lifetime_.Weak();
  auto spawned = procs_.Spawn(
      {prepared->shell_executable, "-c", prepared->raw_command},
      std::move(spawn_cfg),
      [owner, exec](pike::ProcDriver::Stream stream, std::string_view data) {
        HandleOutput(owner, exec, stream, data);
      },
      [owner, exec](pike::OpId, const pike::ProcDriver::Outcome& outcome) {
        HandleExit(owner, exec, outcome);
      });
  if (!spawned.has_value()) {
    exec->finished = true;
    DeliverOutcome(exec, bash_kernel::BashOutcome{
                             .stop =
                                 bash_kernel::SpawnFailed{
                                     .err_no = static_cast<int>(
                                         spawned.error().sys_or_http_code),
                                     .detail = spawned.error().message,
                                 },
                             .timeout_ms = exec->timeout_ms,
                         });
    return {};
  }

  exec->proc_op = *spawned;
  executions_.emplace(exec->proc_op, exec);
  if (const auto ms = prepared->timeout_ms; ms.has_value() && *ms > 0U) {
    ScheduleHardTimeout(exec, *ms);
  }

  return pike::AsyncOp{
      .op = exec->proc_op,
      .cancel = [owner, exec]() { RequestInterrupt(owner, exec); },
  };
}

pike::AsyncOp BashExecutor::StartBash(const ToolCallRequest& request,
                                      const BashArgs& args,
                                      const BashSessionEnv& bash_env,
                                      ToolCallback on_complete,
                                      bool include_read_hint) {
  return StartBashInternal(request, args, bash_env,
                           /*emit_output_observer=*/true,
                           bash_kernel::BashBudget{
                               .max_lines = config_.max_output_lines,
                               .max_chars = config_.max_output_chars,
                               .max_est_tokens = config_.max_output_est_tokens,
                               .per_line_cap = bash_kernel::kDefaultPerLineCap,
                               .include_read_hint = include_read_hint,
                           },
                           std::move(on_complete), {});
}

pike::AsyncOp BashExecutor::StartBashForScript(const ToolCallRequest& request,
                                               const BashArgs& args,
                                               const BashSessionEnv& bash_env,
                                               bash_kernel::BashBudget budget,
                                               RawBashCallback on_complete) {
  return StartBashInternal(request, args, bash_env,
                           /*emit_output_observer=*/false, budget, {},
                           std::move(on_complete));
}

}  // namespace pike::tools::detail
