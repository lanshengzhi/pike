#include "BashRender.hpp"

#include "pike/support/JsonCodec.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/StrFormat.hpp"

#include <csignal>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

namespace pike::json {

template <>
struct JsonStruct<pike::tools::bash_kernel::BudgetUsage> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::bash_kernel::BudgetUsage;
    return std::tuple{
        Field("lines", &T::lines),
        Field("chars", &T::chars),
        Field("est_tokens", &T::est_tokens),
    };
  }
};

template <>
struct JsonStruct<pike::tools::bash_kernel::BashDetailsWire> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::bash_kernel::BashDetailsWire;
    return std::tuple{
        Field("execution_stop", &T::execution_stop),
        Field("job_id", &T::job_id),
        Field("exit_code", &T::exit_code),
        Field("signal", &T::signal),
        Field("signal_name", &T::signal_name),
        Field("wall_time_ms", &T::wall_time_ms),
        Field("foreground_timeout_ms", &T::foreground_timeout_ms),
        Field("requested_timeout_ms", &T::requested_timeout_ms),
        Field("orphaned_processes_killed", &T::orphaned_processes_killed),
        Field("truncated", &T::truncated),
        Field("binary", &T::binary),
        Field("lossy", &T::lossy),
        Field("total_bytes", &T::total_bytes),
        Field("total_lines", &T::total_lines),
        Field("spill_elided_bytes", &T::spill_elided_bytes),
        Field("budget_used", &T::budget_used),
        Field("spill_path", &T::spill_path),
        Field("spill_error", &T::spill_error),
    };
  }
};

}  // namespace pike::json

namespace pike::tools::bash_kernel {

namespace {

// UTF-8 encoding of U+2192 RIGHTWARDS ARROW ('→').
constexpr std::string_view kRightArrow = "\xE2\x86\x92";
// UTF-8 encoding of U+2014 EM DASH ('—').
constexpr std::string_view kEmDash = "\xE2\x80\x94";

void AppendLine(std::string& out, std::string_view line) {
  if (line.empty()) {
    return;
  }
  if (!out.empty() && out.back() != '\n') {
    out.push_back('\n');
  }
  out.append(line);
}

std::string FormatDetachFooter(const Detached& detached,
                               const BashOutcome& outcome) {
  std::string footer = "[Detached as background job " + detached.job_id;
  if (detached.auto_backgrounded) {
    const std::uint64_t after_ms =
        outcome.foreground_timeout_ms.value_or(outcome.wall_time_ms);
    footer += " after " + FormatDurationSeconds(after_ms);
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

std::string_view ExecutionStopName(const ExecutionStop& stop) noexcept {
  return std::visit(
      [](const auto& s) -> std::string_view {
        using T = std::decay_t<decltype(s)>;
        if constexpr (std::same_as<T, Exited>) {
          return "exited";
        } else if constexpr (std::same_as<T, Signaled>) {
          return "signaled";
        } else if constexpr (std::same_as<T, TimedOut>) {
          return "timed_out";
        } else if constexpr (std::same_as<T, OrphanedPipe>) {
          return "orphaned_pipe";
        } else if constexpr (std::same_as<T, Detached>) {
          return "detached";
        } else if constexpr (std::same_as<T, Aborted>) {
          return "aborted";
        } else if constexpr (std::same_as<T, SpawnFailed>) {
          return "spawn_failed";
        } else {
          static_assert(false, "unhandled ExecutionStop alternative");
        }
      },
      stop);
}

BashDetailsWire BuildDetailsWire(const BashOutcome& outcome) {
  BashDetailsWire wire{
      .execution_stop = std::string{ExecutionStopName(outcome.stop)},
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

  std::visit(
      [&wire](const auto& s) {
        using T = std::decay_t<decltype(s)>;
        if constexpr (std::same_as<T, Exited>) {
          wire.exit_code = s.exit_code;
        } else if constexpr (std::same_as<T, Signaled>) {
          wire.signal = s.signal;
          wire.signal_name =
              !s.signal_name.empty() ? s.signal_name : SignalName(s.signal);
        } else if constexpr (std::same_as<T, TimedOut>) {
          if (!wire.foreground_timeout_ms.has_value() && s.timeout_ms > 0U) {
            wire.foreground_timeout_ms = s.timeout_ms;
          }
        } else if constexpr (std::same_as<T, OrphanedPipe>) {
          wire.exit_code = s.shell_exit_code;
          wire.orphaned_processes_killed = true;
        } else if constexpr (std::same_as<T, Detached>) {
          wire.job_id = s.job_id;
        } else if constexpr (std::same_as<T, Aborted> ||
                             std::same_as<T, SpawnFailed>) {
          // No additional stop-specific fields.
        } else {
          static_assert(false, "unhandled ExecutionStop alternative");
        }
      },
      outcome.stop);

  return wire;
}

pike::Result<std::string> SerializeDetailsWireJson(
    const BashDetailsWire& wire) {
  std::string json = pike::json::ToJsonString(wire);
  if (json.empty()) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "bash: failed to serialize details JSON");
  }
  return json;
}

}  // namespace

std::string SignalName(int sig) {
  switch (sig) {
    case SIGHUP:
      return "SIGHUP";
    case SIGINT:
      return "SIGINT";
    case SIGQUIT:
      return "SIGQUIT";
    case SIGILL:
      return "SIGILL";
    case SIGTRAP:
      return "SIGTRAP";
    case SIGABRT:
      return "SIGABRT";
    case SIGBUS:
      return "SIGBUS";
    case SIGFPE:
      return "SIGFPE";
    case SIGKILL:
      return "SIGKILL";
    case SIGUSR1:
      return "SIGUSR1";
    case SIGSEGV:
      return "SIGSEGV";
    case SIGUSR2:
      return "SIGUSR2";
    case SIGPIPE:
      return "SIGPIPE";
    case SIGALRM:
      return "SIGALRM";
    case SIGTERM:
      return "SIGTERM";
    case SIGCHLD:
      return "SIGCHLD";
    case SIGCONT:
      return "SIGCONT";
    case SIGSTOP:
      return "SIGSTOP";
    case SIGTSTP:
      return "SIGTSTP";
    case SIGXCPU:
      return "SIGXCPU";
    case SIGXFSZ:
      return "SIGXFSZ";
    default:
      return "SIG" + std::to_string(sig);
  }
}

std::string FormatDurationSeconds(std::uint64_t ms) {
  if (ms % 1000U == 0U) {
    return std::to_string(ms / 1000U) + "s";
  }
  const double secs = static_cast<double>(ms) / 1000.0;
  return pike::FormatGeneral3(secs) + "s";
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
  if (execution_stop == "timed_out") {
    return "timed out";
  }
  if (execution_stop == "aborted") {
    return "stopped";
  }
  return execution_stop.empty() ? std::string{"finished"}
                                : std::string{execution_stop};
}

ExecutionStop MapProcOutcomeToExecutionStop(
    const pike::ProcDriver::Outcome& outcome,
    std::optional<std::uint64_t> timeout_ms, bool force_timed_out,
    bool force_aborted) {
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

  BashDetailsWire details = BuildDetailsWire(outcome);
  ToolOutcome res{
      .tool_call_id = request.id,
      .name = request.name,
      .spilled_output_path = outcome.output.spill_path,
      .raw_byte_size = static_cast<std::size_t>(outcome.output.total_bytes),
  };
  if (auto details_json = SerializeDetailsWireJson(details);
      details_json.has_value()) {
    res.structured_json = std::move(*details_json);
  }

  std::visit(
      [&](const auto& s) {
        using T = std::decay_t<decltype(s)>;
        if constexpr (std::same_as<T, Exited>) {
          if (s.exit_code == 0) {
            res.success = true;
            res.content = body.empty() ? std::string{"(no output)"} : body;
          } else {
            const std::string status =
                "Command exited with code " + std::to_string(s.exit_code);
            AppendLine(body, status);
            res.success = false;
            res.error_presentation = ToolErrorPresentation::kToolRenderedBody;
            res.content = std::move(body);
            res.error =
                pike::MakeError(pike::ErrorCode::kSubprocessFailed, status);
          }
        } else if constexpr (std::same_as<T, Signaled>) {
          const std::string sig_name =
              !s.signal_name.empty() ? s.signal_name : SignalName(s.signal);
          const std::string status = "Command terminated by signal " +
                                     sig_name + " (" +
                                     std::to_string(128 + s.signal) + ")";
          AppendLine(body, status);
          res.success = false;
          res.error_presentation = ToolErrorPresentation::kToolRenderedBody;
          res.content = std::move(body);
          res.error =
              pike::MakeError(pike::ErrorCode::kSubprocessFailed, status);
        } else if constexpr (std::same_as<T, TimedOut>) {
          const std::uint64_t timeout_ms =
              s.timeout_ms > 0U ? s.timeout_ms
                                : outcome.foreground_timeout_ms.value_or(0U);
          const std::string status =
              "Command timed out after " + FormatDurationSeconds(timeout_ms);
          AppendLine(body, status);
          res.success = false;
          res.error_presentation = ToolErrorPresentation::kToolRenderedBody;
          res.content = std::move(body);
          res.error = pike::MakeError(pike::ErrorCode::kTimeout, status);
        } else if constexpr (std::same_as<T, OrphanedPipe>) {
          AppendLine(body, "[Note: shell exited with code " +
                               std::to_string(s.shell_exit_code) +
                               ", but background child processes kept "
                               "stdout/stderr open and were terminated]");
          if (s.shell_exit_code == 0) {
            res.success = true;
            res.content = std::move(body);
          } else {
            const std::string status =
                "Command exited with code " + std::to_string(s.shell_exit_code);
            AppendLine(body, status);
            res.success = false;
            res.error_presentation = ToolErrorPresentation::kToolRenderedBody;
            res.content = std::move(body);
            res.error =
                pike::MakeError(pike::ErrorCode::kSubprocessFailed, status);
          }
        } else if constexpr (std::same_as<T, Detached>) {
          AppendLine(body, FormatDetachFooter(s, outcome));
          res.success = true;
          res.content = std::move(body);
        } else if constexpr (std::same_as<T, Aborted>) {
          const std::string status =
              outcome.job_id.has_value() && !outcome.job_id->empty()
                  ? ("Background job " + *outcome.job_id + " stopped")
                  : std::string{"Command aborted"};
          AppendLine(body, status);
          res.success = false;
          res.error_presentation = ToolErrorPresentation::kToolRenderedBody;
          res.content = std::move(body);
          res.error = pike::MakeError(pike::ErrorCode::kCancelled, status);
        } else if constexpr (std::same_as<T, SpawnFailed>) {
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

  return RenderedBashOutcome{
      .tool = std::move(res),
      .details = std::move(details),
  };
}

ToolOutcome RenderBashToolOutcome(const ToolCallRequest& request,
                                  const BashOutcome& outcome) {
  return RenderBashOutcomeWithDetails(request, outcome).tool;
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

  if (completed.rendered_output.empty() &&
      summary.execution_stop == "aborted") {
    res.content = "Background job " + summary.job_id + " stopped";
  } else {
    res.content = completed.rendered_output;
  }
  return res;
}

}  // namespace pike::tools::bash_kernel
