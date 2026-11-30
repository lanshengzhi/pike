#include "BashRender.hpp"

#include "pike/support/Overloaded.hpp"

#include <glaze/glaze.hpp>

#include <csignal>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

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

}  // namespace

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
  return std::format("{:.3g}s", secs);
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

pike::Result<std::string> RenderStructuredJson(const BashOutcome& outcome) {
  const BashDetailsWire wire = BuildDetailsWire(outcome);
  std::string json;
  if (const auto ec = glz::write_json(wire, json); ec) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "bash: failed to serialize details JSON");
  }
  return json;
}

ToolOutcome RenderBashToolOutcome(const ToolCallRequest& request,
                                  const BashOutcome& outcome) {
  std::string body = outcome.output.body;
  AppendLine(body, outcome.output.truncation_note);
  const std::optional<std::uint64_t> effective_clamped_ms =
      outcome.foreground_timeout_ms.has_value()
          ? outcome.foreground_timeout_ms
          : outcome.background_hard_timeout_ms;
  if (outcome.timeout_clamped && outcome.requested_timeout_ms.has_value() &&
      effective_clamped_ms.has_value()) {
    AppendLine(body, "[timeout clamped: " +
                         FormatDurationSeconds(*outcome.requested_timeout_ms) +
                         " " + std::string{kRightArrow} + " " +
                         FormatDurationSeconds(*effective_clamped_ms) + "]");
  }
  if (outcome.output.spill_error.has_value() &&
      !outcome.output.spill_error->empty()) {
    AppendLine(body, "[Note: full output could not be saved: " +
                         *outcome.output.spill_error + "]");
  }
  AppendLine(body, outcome.extra_note);

  ToolOutcome res{
      .tool_call_id = request.id,
      .name = request.name,
      .spilled_output_path = outcome.output.spill_path,
      .raw_byte_size = static_cast<std::size_t>(outcome.output.total_bytes),
  };
  if (auto details = RenderStructuredJson(outcome); details.has_value()) {
    res.structured_json = std::move(*details);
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
          constexpr std::string_view kStatus = "Command aborted";
          AppendLine(body, kStatus);
          res.success = false;
          res.error_presentation = ToolErrorPresentation::kToolRenderedBody;
          res.content = std::move(body);
          res.error = pike::MakeError(pike::ErrorCode::kCancelled,
                                      std::string{kStatus});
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

  return res;
}

namespace {

std::string DescribeCompletedStatus(const BackgroundJobCompleted& completed) {
  if (completed.execution_stop == "exited" && completed.exit_code.has_value()) {
    return "exited with code " + std::to_string(*completed.exit_code);
  }
  if (completed.execution_stop == "orphaned_pipe" &&
      completed.exit_code.has_value()) {
    return "exited with code " + std::to_string(*completed.exit_code) +
           " (orphaned descendants terminated)";
  }
  if (completed.execution_stop == "signaled" && completed.signal.has_value()) {
    const std::string name =
        completed.signal_name.has_value() && !completed.signal_name->empty()
            ? *completed.signal_name
            : SignalName(*completed.signal);
    return "terminated by signal " + name + " (" +
           std::to_string(128 + *completed.signal) + ")";
  }
  if (completed.execution_stop == "timed_out") {
    return "timed out";
  }
  if (completed.execution_stop == "aborted") {
    return "stopped";
  }
  return completed.execution_stop.empty() ? std::string{"finished"}
                                          : completed.execution_stop;
}

}  // namespace

ToolOutcome RenderBashStopToolOutcome(const ToolCallRequest& request,
                                      const BackgroundJobCompleted& completed,
                                      bool already_finished) {
  ToolOutcome res{
      .tool_call_id = request.id,
      .name = request.name,
      .success = true,
      .structured_json = completed.details_json,
      .spilled_output_path = completed.spill_path,
  };

  if (already_finished) {
    std::string summary = "Background job " + completed.job_id +
                          " already finished (" +
                          DescribeCompletedStatus(completed) + "; wall time " +
                          FormatDurationSeconds(completed.wall_time_ms);
    if (completed.spill_path.has_value() && !completed.spill_path->empty()) {
      summary += "; output: " + *completed.spill_path;
    }
    summary += ")";
    res.content = std::move(summary);
    return res;
  }

  std::string body = completed.rendered_output;
  constexpr std::string_view kAbortedLine = "Command aborted";
  if (completed.execution_stop == "aborted") {
    if (body == kAbortedLine) {
      body.clear();
    } else if (body.ends_with("\nCommand aborted")) {
      body.resize(body.size() - kAbortedLine.size() - 1U);
    }
    AppendLine(body, "Background job " + completed.job_id + " stopped");
  }
  res.content = std::move(body);
  return res;
}

}  // namespace pike::tools::bash_kernel
