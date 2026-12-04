#include "BashExecutor.hpp"

#include "BashKernelTypes.hpp"
#include "pike/support/AsyncOpAwaiter.hpp"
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

constexpr std::string_view kRightArrow = "\xE2\x86\x92";
constexpr std::string_view kEmDash = "\xE2\x80\x94";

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
  bool background_requested{false};
  std::optional<std::uint64_t> foreground_timeout_ms{};
  std::optional<std::uint64_t> requested_timeout_ms{};
  bool timeout_clamped{false};
  std::optional<std::uint64_t> background_hard_timeout_ms{};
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

pike::Result<std::string> ResolveBashShell() {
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

pike::Result<BashRequest> PrepareBashRequest(
    const BashArgs& args, std::string_view workspace_root,
    bool background_tasks_enabled, std::uint64_t default_fg_timeout_ms,
    const BashSessionEnv& session_env) {
  if (!background_tasks_enabled && args.background.has_value()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "bash: 'background' parameter is not enabled in this "
                      "session mode");
  }
  PIKE_TRY(ValidateBashSemantics(args));
  PIKE_ASSIGN_OR_RETURN(std::string shell, ResolveBashShell());

  BashRequest req{
      .raw_command = args.command,
      .display_command = pike::tools::StripLeadingWorkspaceCdForDisplay(
          args.command, workspace_root),
      .workspace_root = std::string{workspace_root},
      .shell_executable = std::move(shell),
      .background_requested = args.background.value_or(false),
  };
  req.env_unset.reserve(kSessionEnvKeys.size());
  for (const std::string_view key : kSessionEnvKeys) {
    req.env_unset.emplace_back(key);
  }
  req.env_set.reserve(kHardenedEnvDefaults.size() + 5U);
  for (const auto& [k, v] : kHardenedEnvDefaults) {
    req.env_set.emplace_back(std::string{k}, std::string{v});
  }
  const std::array<std::pair<std::string_view, std::string_view>, 5> sess{{
      {"PIKE_SESSION_ID", session_env.session_id},
      {"PIKE_SESSION_LOCATOR", session_env.session_locator},
      {"PIKE_MODEL", session_env.model},
      {"PIKE_REASONING_LEVEL", session_env.reasoning_level},
      {"PIKE_PROVIDER", session_env.provider},
  }};
  for (const auto& [k, v] : sess) {
    if (!v.empty()) req.env_set.emplace_back(std::string{k}, std::string{v});
  }

  if (req.background_requested) {
    if (args.timeout.has_value()) {
      req.background_hard_timeout_ms = SecondsToClampedMs(*args.timeout);
    }
  } else if (args.timeout.has_value()) {
    const std::uint64_t req_ms = SecondsToClampedMs(*args.timeout);
    if (req_ms > kMaxForegroundYieldMs) {
      req.foreground_timeout_ms = kMaxForegroundYieldMs;
      req.requested_timeout_ms = req_ms;
      req.timeout_clamped = true;
    } else {
      req.foreground_timeout_ms = req_ms;
    }
  } else if (default_fg_timeout_ms > 0U) {
    req.foreground_timeout_ms =
        std::min(default_fg_timeout_ms, kMaxForegroundYieldMs);
  }
  return req;
}

void AppendLine(std::string& out, std::string_view line) {
  if (line.empty()) return;
  if (!out.empty() && out.back() != '\n') out.push_back('\n');
  out.append(line);
}

std::string FormatDetachFooter(const Detached& detached,
                               const BashOutcome& outcome) {
  std::string footer = "[Detached as background job " + detached.job_id;
  if (detached.auto_backgrounded) {
    footer += " after " +
              FormatDurationSeconds(
                  outcome.foreground_timeout_ms.value_or(outcome.wall_time_ms));
  }
  if (outcome.output.spill_path.has_value() &&
      !outcome.output.spill_path->empty()) {
    footer += "; output streaming to " + *outcome.output.spill_path;
  }
  footer += ". You will be notified automatically when it finishes ";
  footer += kEmDash;
  footer += " do not poll.]";
  return footer;
}

ExecutionStop MapProcOutcomeToExecutionStop(
    const pike::ProcDriver::Outcome& outcome,
    std::optional<std::uint64_t> timeout_ms = std::nullopt,
    bool force_timed_out = false, bool force_aborted = false) {
  if (force_timed_out ||
      outcome.reason == pike::ProcDriver::ExitReason::kTimeout) {
    return TimedOut{.timeout_ms = timeout_ms.value_or(0U)};
  }
  if (force_aborted ||
      outcome.reason == pike::ProcDriver::ExitReason::kCancelled) {
    return Aborted{.still_stopping = false};
  }
  switch (outcome.reason) {
    case pike::ProcDriver::ExitReason::kExited:
      if (outcome.orphaned_pipe) {
        return OrphanedPipe{.shell_exit_code = outcome.exit_code};
      }
      return Exited{.exit_code = outcome.exit_code};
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
  if (outcome.timeout_clamped && outcome.requested_timeout_ms.has_value() &&
      outcome.foreground_timeout_ms.has_value()) {
    AppendLine(body, "[timeout clamped: " +
                         FormatDurationSeconds(*outcome.requested_timeout_ms) +
                         " " + std::string{kRightArrow} + " " +
                         FormatDurationSeconds(*outcome.foreground_timeout_ms) +
                         "]");
  }
  if (outcome.output.spill_error.has_value() &&
      !outcome.output.spill_error->empty()) {
    AppendLine(body, "[Note: full output could not be saved: " +
                         *outcome.output.spill_error + "]");
  }
  AppendLine(body, outcome.extra_note);

  BashDetailsWire details{
      .job_id = outcome.job_id,
      .wall_time_ms = outcome.wall_time_ms,
      .foreground_timeout_ms = outcome.foreground_timeout_ms,
      .requested_timeout_ms = outcome.requested_timeout_ms,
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
            res.content = body.empty() ? std::string{"(no output)"} : body;
          } else {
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
          fail_body(pike::ErrorCode::kSubprocessFailed,
                    "Command terminated by signal " + sig_name + " (" +
                        std::to_string(128 + s.signal) + ")");
        } else if constexpr (std::same_as<T, TimedOut>) {
          details.execution_stop = "timed_out";
          if (!details.foreground_timeout_ms.has_value() && s.timeout_ms > 0U) {
            details.foreground_timeout_ms = s.timeout_ms;
          }
          const std::uint64_t timeout_ms =
              s.timeout_ms > 0U ? s.timeout_ms
                                : outcome.foreground_timeout_ms.value_or(0U);
          fail_body(
              pike::ErrorCode::kTimeout,
              "Command timed out after " + FormatDurationSeconds(timeout_ms));
        } else if constexpr (std::same_as<T, OrphanedPipe>) {
          details.execution_stop = "orphaned_pipe";
          details.exit_code = s.shell_exit_code;
          details.orphaned_processes_killed = true;
          AppendLine(body, "[Note: shell exited with code " +
                               std::to_string(s.shell_exit_code) +
                               ", but background child processes kept "
                               "stdout/stderr open and were terminated]");
          if (s.shell_exit_code == 0) {
            res.success = true;
            res.content = std::move(body);
          } else {
            fail_body(pike::ErrorCode::kSubprocessFailed,
                      "Command exited with code " +
                          std::to_string(s.shell_exit_code));
          }
        } else if constexpr (std::same_as<T, Detached>) {
          details.execution_stop = "detached";
          details.job_id = s.job_id;
          AppendLine(body, FormatDetachFooter(s, outcome));
          res.success = true;
          res.content = std::move(body);
        } else if constexpr (std::same_as<T, Aborted>) {
          details.execution_stop = "aborted";
          fail_body(pike::ErrorCode::kCancelled,
                    outcome.job_id.has_value() && !outcome.job_id->empty()
                        ? ("Background job " + *outcome.job_id + " stopped")
                        : std::string{"Command aborted"});
        } else if constexpr (std::same_as<T, SpawnFailed>) {
          details.execution_stop = "spawn_failed";
          res.success = false;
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

std::string DescribeBashStopStatus(
    std::string_view execution_stop, std::optional<int> exit_code,
    std::optional<int> signal, std::optional<std::string_view> signal_name) {
  if (execution_stop == "exited" && exit_code.has_value()) {
    return "exited with code " + std::to_string(*exit_code);
  }
  if (execution_stop == "orphaned_pipe" && exit_code.has_value()) {
    return "exited with code " + std::to_string(*exit_code) +
           " (orphaned descendants terminated)";
  }
  if (execution_stop == "signaled" && signal.has_value()) {
    const std::string name = signal_name.has_value() && !signal_name->empty()
                                 ? std::string{*signal_name}
                                 : SignalName(*signal);
    return "terminated by signal " + name + " (" +
           std::to_string(128 + *signal) + ")";
  }
  if (execution_stop == "timed_out") return "timed out";
  if (execution_stop == "aborted") return "stopped";
  return execution_stop.empty() ? std::string{"finished"}
                                : std::string{execution_stop};
}

ToolOutcome RenderBashStopToolOutcome(const ToolCallRequest& request,
                                      const BackgroundJobCompleted& completed,
                                      bool already_finished) {
  const BackgroundJobSummary& summary = completed.summary;
  ToolOutcome res{
      .tool_call_id = request.id,
      .name = request.name,
      .success = true,
      .structured_json = summary.details_json.empty()
                             ? std::nullopt
                             : std::optional<std::string>{summary.details_json},
      .spilled_output_path = summary.spill_path,
  };
  if (already_finished) {
    const std::optional<std::string_view> sig_name =
        summary.signal_name.has_value()
            ? std::optional<std::string_view>{*summary.signal_name}
            : std::nullopt;
    std::string text =
        "Background job " + summary.job_id + " already finished (" +
        DescribeBashStopStatus(summary.execution_stop, summary.exit_code,
                               summary.signal, sig_name) +
        "; wall time " + FormatDurationSeconds(summary.wall_time_ms);
    if (summary.spill_path.has_value() && !summary.spill_path->empty()) {
      text += "; output: " + *summary.spill_path;
    }
    text += ")";
    res.content = std::move(text);
    return res;
  }
  res.content =
      (completed.rendered_output.empty() && summary.execution_stop == "aborted")
          ? ("Background job " + summary.job_id + " stopped")
          : completed.rendered_output;
  return res;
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

std::uint64_t CurrentEpochMs() noexcept {
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch());
  return ms.count() > 0 ? static_cast<std::uint64_t>(ms.count()) : 0U;
}

std::uint64_t ElapsedWallMs(pike::EventLoop::Deadline started_at) noexcept {
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      pike::EventLoop::Now() - started_at);
  return elapsed.count() > 0 ? static_cast<std::uint64_t>(elapsed.count()) : 0U;
}

pike::Error MakeMaxBackgroundJobsError(std::size_t max_jobs) {
  return pike::MakeError(
      pike::ErrorCode::kToolExecutionFailed,
      "too many running background jobs (max " + std::to_string(max_jobs) +
          "): stop one with bash_stop or wait for completion");
}

}  // namespace

struct BashExecutor::Impl {
  struct StopWaiter {
    std::uint64_t id{0};
    StopCallback callback{};
  };

  struct Execution {
    enum class Phase : std::uint8_t { kForeground = 0, kDetached, kFinished };

    Execution(pike::EventLoop& loop_ref, pike::EventLoop::Deadline start_time,
              std::uint64_t start_epoch_ms, std::string display_cmd,
              bash_kernel::BashBudget budget,
              bash_kernel::RollingSpillConfig spill_cfg, ToolCallRequest req,
              ToolCallback cb, RawBashCallback raw_cb, bool emit_output,
              bool bg_requested, std::optional<std::uint64_t> fg_timeout_ms,
              std::optional<std::uint64_t> req_timeout_ms,
              std::optional<std::uint64_t> bg_hard_timeout_ms, bool clamped)
        : started_at(start_time),
          started_ms(start_epoch_ms),
          display_command(std::move(display_cmd)),
          shaper(budget, std::move(spill_cfg)),
          request(std::move(req)),
          on_complete(std::move(cb)),
          on_raw_complete(std::move(raw_cb)),
          emit_output_observer(emit_output),
          background_requested(bg_requested),
          foreground_timeout_ms(fg_timeout_ms),
          requested_timeout_ms(req_timeout_ms),
          background_hard_timeout_ms(bg_hard_timeout_ms),
          timeout_clamped(clamped),
          detach_timer(loop_ref),
          settle_timer(loop_ref),
          hard_timeout_timer(loop_ref) {}

    void CancelAllTimers() noexcept {
      (void)detach_timer.Cancel();
      (void)settle_timer.Cancel();
      (void)hard_timeout_timer.Cancel();
    }

    Phase phase{Phase::kForeground};
    pike::OpId proc_op{0};
    pike::EventLoop::Deadline started_at;
    std::uint64_t started_ms{0};
    std::string display_command{};
    bash_kernel::OutputShaper shaper;
    ToolCallRequest request;
    ToolCallback on_complete;
    RawBashCallback on_raw_complete;
    bool emit_output_observer{true};
    bool background_requested{false};
    std::optional<std::uint64_t> foreground_timeout_ms{};
    std::optional<std::uint64_t> requested_timeout_ms{};
    std::optional<std::uint64_t> background_hard_timeout_ms{};
    bool timeout_clamped{false};
    pike::ScopedLoopTimer detach_timer;
    pike::ScopedLoopTimer settle_timer;
    pike::ScopedLoopTimer hard_timeout_timer;
    bool interrupt_requested{false};
    bool cap_overflow_timeout{false};
    std::size_t cap_overflow_max_jobs{0};
    bool hard_timed_out{false};
    bool stop_requested{false};
    std::string job_id{};
    std::uint64_t seq{0};
    bool auto_backgrounded{false};
    std::vector<StopWaiter> stop_waiters{};
  };

  Impl(pike::EventLoop& loop_ref, BashConfig cfg, std::string ws_root,
       std::string art_dir, ToolPipeline::OutputObserver on_output,
       ToolPipeline::BackgroundJobStartedObserver on_started_cb,
       ToolPipeline::BackgroundJobCompletedObserver on_completed_cb)
      : loop(loop_ref),
        config(std::move(cfg)),
        max_jobs(config.max_background_jobs > 0U
                     ? config.max_background_jobs
                     : bash_kernel::kDefaultMaxBackgroundJobs),
        workspace_root(std::move(ws_root)),
        artifacts_dir(std::move(art_dir)),
        output_observer(std::move(on_output)),
        on_started(std::move(on_started_cb)),
        on_completed(std::move(on_completed_cb)),
        procs(loop_ref) {}

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  ~Impl() {
    lifetime.Invalidate();
    auto foreground = std::move(foreground_executions);
    foreground_executions.clear();
    for (auto& [op, exec] : foreground) {
      (void)procs.Cancel(op);
      CompleteForeground(/*cur=*/nullptr, exec,
                         bash_kernel::Aborted{.still_stopping = true});
    }
    foreground.clear();
    (void)TerminateAllForTeardown(/*reset_ids=*/true);
    if (!fallback_spill_dir.empty()) {
      std::error_code ec;
      (void)std::filesystem::remove_all(fallback_spill_dir, ec);
      fallback_spill_dir.clear();
    }
  }

  bool CanAdopt() const noexcept { return running_jobs.size() < max_jobs; }

  static BackgroundJobSnapshot MakeSnapshot(const Execution& exec) {
    return BackgroundJobSnapshot{
        .job_id = exec.job_id,
        .tool_call_id = exec.request.id,
        .display_command = exec.display_command,
        .started_ms = exec.started_ms,
        .spill_path = exec.shaper.CurrentSpillPath(),
        .running = true,
        .auto_backgrounded = exec.auto_backgrounded,
    };
  }

  std::vector<BackgroundJobSnapshot> ActiveSnapshots() const {
    std::vector<const Execution*> ordered;
    ordered.reserve(running_jobs.size());
    for (const auto& [id, exec] : running_jobs) ordered.push_back(exec.get());
    std::sort(
        ordered.begin(), ordered.end(),
        [](const Execution* a, const Execution* b) { return a->seq < b->seq; });
    std::vector<BackgroundJobSnapshot> snapshots;
    snapshots.reserve(ordered.size());
    for (const Execution* exec : ordered) {
      snapshots.push_back(MakeSnapshot(*exec));
    }
    return snapshots;
  }

  void EmitLiveChunk(const Execution& exec, ToolOutputStream stream,
                     const std::string& text) {
    if (text.empty() || exec.shaper.IsBinary()) return;
    if (auto cb = output_observer) {
      cb(ToolOutputChunk{
          .tool_call_id = exec.request.id,
          .tool_name = exec.request.name,
          .stream = stream,
          .text = text,
      });
    }
  }

  void ScheduleHardTimeout(const std::shared_ptr<Execution>& exec,
                           std::uint64_t timeout_ms) {
    const auto weak = lifetime.Weak();
    exec->hard_timeout_timer.ScheduleAfter(
        pike::EventLoop::Milliseconds{static_cast<std::int64_t>(timeout_ms)},
        [weak, exec]() {
          if (exec->phase == Execution::Phase::kFinished ||
              exec->stop_requested || exec->hard_timed_out ||
              exec->interrupt_requested) {
            return;
          }
          if (Impl* cur = weak.Get()) {
            exec->hard_timed_out = true;
            (void)exec->detach_timer.Cancel();
            (void)cur->procs.Cancel(exec->proc_op);
          }
        });
  }

  static void HandleOutput(const pike::WeakHandle<Impl>& owner,
                           const std::shared_ptr<Execution>& exec,
                           pike::ProcDriver::Stream stream,
                           std::string_view data) {
    Impl* cur = owner.Get();
    if (cur == nullptr || exec->phase == Execution::Phase::kFinished) return;
    if (exec->phase == Execution::Phase::kDetached) {
      (void)exec->shaper.FeedRaw(data, /*capture_live=*/false);
      return;
    }
    const bool want_live =
        exec->emit_output_observer && static_cast<bool>(cur->output_observer);
    const std::string sanitized = exec->shaper.FeedRaw(data, want_live);
    if (want_live) {
      cur->EmitLiveChunk(*exec,
                         stream == pike::ProcDriver::Stream::kStdout
                             ? ToolOutputStream::kStdout
                             : ToolOutputStream::kStderr,
                         sanitized);
    }
  }

  static void HandleExit(const pike::WeakHandle<Impl>& owner,
                         const std::shared_ptr<Execution>& exec,
                         const pike::ProcDriver::Outcome& outcome) {
    Impl* cur = owner.Get();
    if (cur == nullptr || exec->phase == Execution::Phase::kFinished) return;
    if (exec->phase == Execution::Phase::kDetached) {
      cur->CompleteDetached(exec, outcome);
      return;
    }
    if (exec->cap_overflow_timeout) {
      CompleteForeground(
          cur, exec,
          bash_kernel::TimedOut{.timeout_ms =
                                    exec->foreground_timeout_ms.value_or(0U)},
          "[Note: could not auto-background because the maximum of " +
              std::to_string(exec->cap_overflow_max_jobs) +
              " running background jobs is already reached; terminated "
              "synchronously instead]");
      return;
    }
    const std::optional<std::uint64_t> eff_timeout =
        exec->background_requested ? exec->background_hard_timeout_ms
                                   : exec->foreground_timeout_ms;
    CompleteForeground(cur, exec,
                       bash_kernel::MapProcOutcomeToExecutionStop(
                           outcome, eff_timeout, exec->hard_timed_out,
                           exec->interrupt_requested));
  }

  static void RequestInterrupt(const pike::WeakHandle<Impl>& owner,
                               const std::shared_ptr<Execution>& exec) {
    if (exec->phase != Execution::Phase::kForeground ||
        exec->interrupt_requested) {
      return;
    }
    exec->interrupt_requested = true;
    exec->CancelAllTimers();
    Impl* cur = owner.Get();
    if (cur == nullptr) {
      CompleteForeground(nullptr, exec,
                         bash_kernel::Aborted{.still_stopping = false});
      return;
    }
    (void)cur->procs.Cancel(exec->proc_op);
    const pike::EventLoop::Milliseconds settle_wait = std::max(
        pike::EventLoop::Milliseconds{0}, cur->config.interrupt_settle_wait);
    exec->settle_timer.ScheduleAfter(settle_wait, [owner, exec]() {
      CompleteForeground(owner.Get(), exec,
                         bash_kernel::Aborted{.still_stopping = true});
    });
  }

  static void HandleDetachWindowExpired(
      const pike::WeakHandle<Impl>& owner,
      const std::shared_ptr<Execution>& exec) {
    if (exec->phase != Execution::Phase::kForeground ||
        exec->interrupt_requested || exec->hard_timed_out) {
      return;
    }
    Impl* cur = owner.Get();
    if (cur == nullptr) return;
    if (!cur->CanAdopt()) {
      exec->cap_overflow_max_jobs = cur->max_jobs;
      if (!exec->background_requested) {
        exec->cap_overflow_timeout = true;
        (void)cur->procs.Cancel(exec->proc_op);
        return;
      }
      exec->phase = Execution::Phase::kFinished;
      exec->CancelAllTimers();
      if (exec->proc_op != 0) {
        cur->foreground_executions.erase(exec->proc_op);
        (void)cur->procs.Cancel(exec->proc_op);
      }
      (void)exec->shaper.FlushLive(/*capture_live=*/false);
      (void)exec->shaper.Finish();
      if (auto cb = std::move(exec->on_complete)) {
        cb(FailOutcome(exec->request,
                       MakeMaxBackgroundJobsError(cur->max_jobs)));
      }
      return;
    }

    exec->shaper.MaterializeSpill();
    bash_kernel::BashOutputSummary preview = exec->shaper.Snapshot();
    const bool auto_bg = !exec->background_requested;
    const std::uint64_t seq = cur->next_job_seq++;
    std::string job_id = "bg_" + std::to_string(seq);

    if (exec->proc_op != 0) cur->foreground_executions.erase(exec->proc_op);
    (void)exec->settle_timer.Cancel();
    exec->phase = Execution::Phase::kDetached;
    exec->seq = seq;
    exec->job_id = job_id;
    exec->auto_backgrounded = auto_bg;

    const BackgroundJobSnapshot snapshot = MakeSnapshot(*exec);
    cur->running_jobs.emplace(job_id, exec);
    if (auto cb = cur->on_started) cb(snapshot);
    if (!owner.Alive()) {
      if (auto cb = std::move(exec->on_complete)) {
        cb(FailOutcome(
            exec->request,
            pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted")));
      }
      return;
    }

    const bash_kernel::BashOutcome detach_outcome{
        .stop = bash_kernel::Detached{.job_id = job_id,
                                      .auto_backgrounded = auto_bg},
        .job_id = job_id,
        .wall_time_ms = ElapsedWallMs(exec->started_at),
        .foreground_timeout_ms = exec->foreground_timeout_ms,
        .requested_timeout_ms = exec->requested_timeout_ms,
        .timeout_clamped = exec->timeout_clamped,
        .output = std::move(preview),
    };
    if (auto cb = std::move(exec->on_complete)) {
      cb(bash_kernel::RenderBashOutcomeWithDetails(exec->request,
                                                   detach_outcome)
             .tool);
    }
  }

  static void DeliverForegroundOutcome(const std::shared_ptr<Execution>& exec,
                                       bash_kernel::BashOutcome bash_outcome) {
    if (auto raw_cb = std::move(exec->on_raw_complete)) {
      raw_cb(std::move(bash_outcome));
    } else if (auto cb = std::move(exec->on_complete)) {
      cb(bash_kernel::RenderBashOutcomeWithDetails(exec->request, bash_outcome)
             .tool);
    }
  }

  static void CompleteForeground(Impl* cur,
                                 const std::shared_ptr<Execution>& exec,
                                 bash_kernel::ExecutionStop stop,
                                 std::string extra_note = {}) {
    if (exec->phase != Execution::Phase::kForeground) return;
    exec->phase = Execution::Phase::kFinished;
    exec->CancelAllTimers();
    if (cur != nullptr && exec->proc_op != 0) {
      cur->foreground_executions.erase(exec->proc_op);
    }
    const std::uint64_t wall_ms = ElapsedWallMs(exec->started_at);
    const bool want_live = cur != nullptr && exec->emit_output_observer &&
                           static_cast<bool>(cur->output_observer);
    const std::string trailing = exec->shaper.FlushLive(want_live);
    if (want_live) {
      cur->EmitLiveChunk(*exec, ToolOutputStream::kStdout, trailing);
    }
    DeliverForegroundOutcome(
        exec, bash_kernel::BashOutcome{
                  .stop = std::move(stop),
                  .wall_time_ms = wall_ms,
                  .foreground_timeout_ms = exec->foreground_timeout_ms,
                  .requested_timeout_ms = exec->requested_timeout_ms,
                  .timeout_clamped = exec->timeout_clamped,
                  .extra_note = std::move(extra_note),
                  .output = exec->shaper.Finish(),
              });
  }

  void CompleteDetached(const std::shared_ptr<Execution>& exec,
                        const pike::ProcDriver::Outcome& outcome) {
    if (exec->phase != Execution::Phase::kDetached) return;
    exec->phase = Execution::Phase::kFinished;
    exec->CancelAllTimers();
    running_jobs.erase(exec->job_id);

    const std::uint64_t wall_ms = ElapsedWallMs(exec->started_at);
    (void)exec->shaper.FlushLive(/*capture_live=*/false);
    const bash_kernel::BashOutcome bash_outcome{
        .stop = bash_kernel::MapProcOutcomeToExecutionStop(
            outcome, exec->background_hard_timeout_ms, exec->hard_timed_out,
            exec->stop_requested),
        .job_id = exec->job_id,
        .wall_time_ms = wall_ms,
        .foreground_timeout_ms = exec->foreground_timeout_ms,
        .requested_timeout_ms = exec->requested_timeout_ms,
        .timeout_clamped = exec->timeout_clamped,
        .output = exec->shaper.Finish(),
    };
    const auto rendered = bash_kernel::RenderBashOutcomeWithDetails(
        ToolCallRequest{.id = exec->request.id, .name = "bash"}, bash_outcome);

    BackgroundJobCompleted completed{
        .summary =
            BackgroundJobSummary{
                .job_id = exec->job_id,
                .tool_call_id = exec->request.id,
                .display_command = exec->display_command,
                .execution_stop = rendered.details.execution_stop,
                .exit_code = rendered.details.exit_code,
                .signal = rendered.details.signal,
                .signal_name = rendered.details.signal_name,
                .wall_time_ms = wall_ms,
                .success = rendered.tool.success,
                .truncated = rendered.details.truncated,
                .binary = rendered.details.binary,
                .orphaned_processes_killed =
                    rendered.details.orphaned_processes_killed,
                .stopped_by_request = exec->stop_requested,
                .spill_path = rendered.details.spill_path,
                .details_json =
                    rendered.tool.structured_json.value_or(std::string{}),
            },
        .rendered_output = rendered.tool.content,
    };
    finished_jobs.insert_or_assign(exec->job_id, completed);

    const auto weak = lifetime.Weak();
    auto waiters = std::move(exec->stop_waiters);
    for (StopWaiter& waiter : waiters) {
      if (waiter.callback) {
        waiter.callback(
            StopResult{.already_finished = false, .completed = completed});
      }
    }
    if (Impl* cur = weak.Get()) {
      if (auto cb = cur->on_completed) cb(completed);
    }
  }

  pike::AsyncOp StartBashInternal(
      const ToolCallRequest& request, const BashArgs& args,
      const BashSessionEnv& bash_env, bool allow_background,
      bool emit_output_observer, bash_kernel::BashBudget budget,
      ToolCallback on_complete, RawBashCallback on_raw_complete) {
    auto fail_early = [&](pike::Error err) -> pike::AsyncOp {
      if (on_raw_complete) {
        on_raw_complete(std::unexpected(std::move(err)));
      } else if (on_complete) {
        on_complete(FailOutcome(request, std::move(err)));
      }
      return {};
    };

    const std::uint64_t default_fg_ms =
        config.default_timeout.count() > 0
            ? static_cast<std::uint64_t>(config.default_timeout.count())
            : 0U;
    auto prepared = bash_kernel::PrepareBashRequest(
        args, workspace_root, allow_background, default_fg_ms, bash_env);
    if (!prepared.has_value()) return fail_early(std::move(prepared.error()));
    if (prepared->background_requested && !CanAdopt()) {
      return fail_early(MakeMaxBackgroundJobsError(max_jobs));
    }

    pike::ProcDriver::SpawnConfig spawn_cfg{
        .retain_output = false,
        .merge_stderr = true,
        .termination_grace = std::max(pike::EventLoop::Milliseconds{0},
                                      config.termination_grace),
        .orphan_pipe_drain_window = std::max(pike::EventLoop::Milliseconds{0},
                                             config.orphan_pipe_drain),
        .working_directory = prepared->workspace_root,
        .env_set = prepared->env_set,
        .env_unset = prepared->env_unset,
    };
    const bash_kernel::RollingSpillConfig spill_cfg{
        .spill_dir = bash_kernel::ResolveSessionSpillDir(
            artifacts_dir, workspace_root, bash_env.session_id,
            "pike-bash-spill", fallback_spill_dir),
        .file_stem = request.id,
        .compact_watermark_bytes = config.spill_compact_watermark_bytes,
        .head_bytes = config.spill_head_bytes,
        .tail_bytes = config.spill_tail_bytes,
    };

    auto exec = std::make_shared<Execution>(
        loop, pike::EventLoop::Now(), CurrentEpochMs(),
        prepared->display_command, budget, spill_cfg, request,
        std::move(on_complete), std::move(on_raw_complete),
        emit_output_observer, prepared->background_requested,
        prepared->foreground_timeout_ms, prepared->requested_timeout_ms,
        prepared->background_hard_timeout_ms, prepared->timeout_clamped);
    const auto owner = lifetime.Weak();
    auto spawned = procs.Spawn(
        {prepared->shell_executable, "-c", prepared->raw_command},
        std::move(spawn_cfg),
        [owner, exec](pike::ProcDriver::Stream stream, std::string_view data) {
          HandleOutput(owner, exec, stream, data);
        },
        [owner, exec](pike::OpId, const pike::ProcDriver::Outcome& outcome) {
          HandleExit(owner, exec, outcome);
        });
    if (!spawned.has_value()) {
      exec->phase = Execution::Phase::kFinished;
      DeliverForegroundOutcome(
          exec, bash_kernel::BashOutcome{
                    .stop =
                        bash_kernel::SpawnFailed{
                            .err_no = static_cast<int>(
                                spawned.error().sys_or_http_code),
                            .detail = spawned.error().message,
                        },
                    .foreground_timeout_ms = exec->foreground_timeout_ms,
                    .requested_timeout_ms = exec->requested_timeout_ms,
                    .timeout_clamped = exec->timeout_clamped,
                });
      return {};
    }

    exec->proc_op = *spawned;
    foreground_executions.emplace(exec->proc_op, exec);

    if (!allow_background) {
      if (const auto ms = prepared->foreground_timeout_ms;
          ms.has_value() && *ms > 0U) {
        ScheduleHardTimeout(exec, *ms);
      }
    } else {
      if (prepared->background_requested) {
        if (const auto ms = prepared->background_hard_timeout_ms;
            ms.has_value() && *ms > 0U) {
          ScheduleHardTimeout(exec, *ms);
        }
      }
      std::optional<pike::EventLoop::Milliseconds> detach_delay{};
      if (prepared->background_requested) {
        detach_delay = std::max(pike::EventLoop::Milliseconds{0},
                                config.background_launch_window);
      } else if (prepared->foreground_timeout_ms.has_value()) {
        detach_delay = pike::EventLoop::Milliseconds{
            static_cast<std::int64_t>(*prepared->foreground_timeout_ms)};
      }
      if (detach_delay.has_value()) {
        exec->detach_timer.ScheduleAfter(*detach_delay, [owner, exec]() {
          HandleDetachWindowExpired(owner, exec);
        });
      }
    }

    return pike::AsyncOp{
        .op = exec->proc_op,
        .cancel = [owner, exec]() { RequestInterrupt(owner, exec); },
    };
  }

  pike::AsyncOp StartStopJob(std::string_view job_id, StopCallback cb) {
    const std::string key{job_id};
    if (const auto fin = finished_jobs.find(key); fin != finished_jobs.end()) {
      if (cb) {
        cb(StopResult{.already_finished = true, .completed = fin->second});
      }
      return {};
    }
    const auto it = running_jobs.find(key);
    if (it == running_jobs.end()) {
      if (cb) {
        cb(pike::Fail(pike::ErrorCode::kNotFound,
                      "bash_stop: unknown background job '" + key + "'"));
      }
      return {};
    }

    Execution& job = *it->second;
    const std::uint64_t waiter_id = next_waiter_id++;
    job.stop_waiters.push_back(
        StopWaiter{.id = waiter_id, .callback = std::move(cb)});
    if (!job.stop_requested && !job.hard_timed_out) {
      job.stop_requested = true;
      (void)job.hard_timeout_timer.Cancel();
      (void)procs.Cancel(job.proc_op);
    }

    const auto weak = lifetime.Weak();
    return pike::AsyncOp{
        .op = job.proc_op,
        .cancel =
            [weak, key, waiter_id]() {
              if (Impl* cur = weak.Get()) {
                if (const auto found = cur->running_jobs.find(key);
                    found != cur->running_jobs.end()) {
                  std::erase_if(found->second->stop_waiters,
                                [waiter_id](const StopWaiter& w) {
                                  return w.id == waiter_id;
                                });
                }
              }
            },
    };
  }

  static pike::Task<pike::Result<BackgroundJobCompleted>> StopJobCoroutine(
      pike::WeakHandle<Impl> owner, std::string job_id) {
    co_return co_await pike::AwaitAsyncOp<pike::Result<BackgroundJobCompleted>>(
        std::move(owner),
        [job_id = std::move(job_id)](Impl& exec,
                                     auto done) mutable -> pike::AsyncOp {
          return exec.StartStopJob(
              job_id, [done = std::move(done)](
                          pike::Result<BashExecutor::StopResult> res) mutable {
                if (res.has_value()) {
                  done(std::move(res->completed));
                } else {
                  done(std::unexpected(std::move(res.error())));
                }
              });
        },
        [](pike::AsyncAbortReason reason)
            -> pike::Result<BackgroundJobCompleted> {
          return pike::Fail(pike::ErrorCode::kCancelled,
                            reason == pike::AsyncAbortReason::kOwnerDestroyed
                                ? "bash executor destroyed"
                                : "stop cancelled");
        });
  }

  static pike::Task<std::vector<BackgroundJobCompleted>> StopAllJobsCoroutine(
      pike::WeakHandle<Impl> owner) {
    Impl* exec = owner.Get();
    if (exec == nullptr) co_return std::vector<BackgroundJobCompleted>{};
    const auto snapshots = exec->ActiveSnapshots();
    if (snapshots.empty()) co_return std::vector<BackgroundJobCompleted>{};
    std::vector<pike::Task<pike::Result<BackgroundJobCompleted>>> tasks;
    tasks.reserve(snapshots.size());
    for (const auto& snap : snapshots) {
      tasks.push_back(StopJobCoroutine(owner, snap.job_id));
    }
    auto results = co_await pike::WhenAll(std::move(tasks));
    std::vector<BackgroundJobCompleted> completed;
    completed.reserve(results.size());
    for (auto& res : results) {
      if (res.has_value()) completed.push_back(std::move(*res));
    }
    co_return completed;
  }

  std::vector<BackgroundJobSnapshot> TerminateAllForTeardown(bool reset_ids) {
    std::vector<BackgroundJobSnapshot> terminated = ActiveSnapshots();
    auto jobs = std::move(running_jobs);
    running_jobs.clear();
    finished_jobs.clear();
    if (reset_ids) next_job_seq = 1U;

    std::vector<StopWaiter> waiters;
    for (auto& [id, job] : jobs) {
      job->phase = Execution::Phase::kFinished;
      job->CancelAllTimers();
      (void)procs.Cancel(job->proc_op);
      (void)job->shaper.FlushLive(/*capture_live=*/false);
      (void)job->shaper.Finish();
      for (StopWaiter& w : job->stop_waiters) waiters.push_back(std::move(w));
      job->stop_waiters.clear();
    }
    jobs.clear();
    for (StopWaiter& w : waiters) {
      if (w.callback) {
        w.callback(pike::Fail(pike::ErrorCode::kCancelled,
                              "background job terminated during teardown"));
      }
    }
    return terminated;
  }

  pike::EventLoop& loop;
  BashConfig config{};
  std::size_t max_jobs{bash_kernel::kDefaultMaxBackgroundJobs};
  std::string workspace_root{};
  std::string artifacts_dir{};
  std::string fallback_spill_dir{};
  std::uint64_t next_job_seq{1U};
  std::uint64_t next_waiter_id{1U};
  ToolPipeline::OutputObserver output_observer{};
  ToolPipeline::BackgroundJobStartedObserver on_started{};
  ToolPipeline::BackgroundJobCompletedObserver on_completed{};
  std::unordered_map<pike::OpId, std::shared_ptr<Execution>>
      foreground_executions{};
  std::unordered_map<std::string, std::shared_ptr<Execution>> running_jobs{};
  std::unordered_map<std::string, BackgroundJobCompleted> finished_jobs{};
  pike::ProcDriver procs;
  // Declared last so LifetimeOwner invalidates before procs_/timers tear down.
  pike::LifetimeOwner<Impl> lifetime{this};
};

BashExecutor::BashExecutor(
    pike::EventLoop& loop, BashConfig config, std::string workspace_root,
    std::string artifacts_dir, ToolPipeline::OutputObserver on_output,
    ToolPipeline::BackgroundJobStartedObserver on_started,
    ToolPipeline::BackgroundJobCompletedObserver on_completed)
    : impl_(std::make_unique<Impl>(
          loop, std::move(config), std::move(workspace_root),
          std::move(artifacts_dir), std::move(on_output), std::move(on_started),
          std::move(on_completed))) {}

BashExecutor::~BashExecutor() = default;

void BashExecutor::UpdateWorkspaceRoot(std::string workspace_root) {
  impl_->workspace_root = std::move(workspace_root);
}
void BashExecutor::SetOutputObserver(ToolPipeline::OutputObserver observer) {
  impl_->output_observer = std::move(observer);
}
void BashExecutor::SetStartedObserver(
    ToolPipeline::BackgroundJobStartedObserver observer) {
  impl_->on_started = std::move(observer);
}
void BashExecutor::SetCompletedObserver(
    ToolPipeline::BackgroundJobCompletedObserver observer) {
  impl_->on_completed = std::move(observer);
}
bool BashExecutor::HasActiveJobs() const noexcept {
  return !impl_->running_jobs.empty();
}
std::vector<BackgroundJobSnapshot> BashExecutor::ActiveSnapshots() const {
  return impl_->ActiveSnapshots();
}

pike::AsyncOp BashExecutor::StartBash(const ToolCallRequest& request,
                                      const BashArgs& args,
                                      const BashSessionEnv& bash_env,
                                      ToolCallback on_complete) {
  return impl_->StartBashInternal(
      request, args, bash_env, impl_->config.background_tasks_enabled,
      /*emit_output_observer=*/true,
      bash_kernel::BashBudget{
          .max_lines = impl_->config.max_output_lines,
          .max_chars = impl_->config.max_output_chars,
          .max_est_tokens = impl_->config.max_output_est_tokens,
          .per_line_cap = bash_kernel::kDefaultPerLineCap,
      },
      std::move(on_complete), {});
}

pike::AsyncOp BashExecutor::StartBashForScript(const ToolCallRequest& request,
                                               const BashArgs& args,
                                               const BashSessionEnv& bash_env,
                                               bash_kernel::BashBudget budget,
                                               RawBashCallback on_complete) {
  return impl_->StartBashInternal(request, args, bash_env,
                                  /*allow_background=*/false,
                                  /*emit_output_observer=*/false, budget, {},
                                  std::move(on_complete));
}

pike::AsyncOp BashExecutor::StartStopJob(std::string_view job_id,
                                         StopCallback cb) {
  return impl_->StartStopJob(job_id, std::move(cb));
}

pike::Task<pike::Result<BackgroundJobCompleted>> BashExecutor::StopJob(
    std::string job_id) {
  return Impl::StopJobCoroutine(impl_->lifetime.Weak(), std::move(job_id));
}

pike::Task<std::vector<BackgroundJobCompleted>> BashExecutor::StopAllJobs() {
  return Impl::StopAllJobsCoroutine(impl_->lifetime.Weak());
}

std::vector<BackgroundJobSnapshot> BashExecutor::TerminateAllForTeardown(
    bool reset_ids) {
  return impl_->TerminateAllForTeardown(reset_ids);
}

}  // namespace pike::tools::detail
