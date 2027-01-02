#pragma once

#include "pike/support/ProcDriver.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace pike::session::coord_detail {

inline std::optional<std::string> UserBashStop(
    pike::ProcDriver::ExitReason reason) {
  using Reason = pike::ProcDriver::ExitReason;
  if (reason == Reason::kUnknown) return "unknown";
  if (reason == Reason::kTimeout) return "timed_out";
  if (reason == Reason::kSpawnFailed) return "spawn_failed";
  return std::nullopt;
}

inline std::string UserBashOutput(const pike::ProcDriver::Outcome& outcome) {
  if (outcome.reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
    return outcome.SpawnError("failed to exec subprocess").message;
  }
  std::string output = outcome.stdout_data;
  if (!outcome.stderr_data.empty()) {
    if (!output.empty() && output.back() != '\n') {
      output += '\n';
    }
    output += "[stderr]\n" + outcome.stderr_data;
  }
  if (outcome.stdout_truncated || outcome.stderr_truncated) {
    output += "\n[output truncated]\n";
  }
  auto append = [&](std::string_view note) {
    if (!output.empty() && output.back() != '\n') output += '\n';
    output += note;
  };
  if (outcome.orphaned_pipe)
    append("[Orphaned Pipe: output may be incomplete]");
  using Reason = pike::ProcDriver::ExitReason;
  if (outcome.reason == Reason::kSignaled) {
    append("Command terminated by signal " +
           std::to_string(outcome.term_signal));
  } else if (outcome.reason == Reason::kUnknown) {
    append("Command result is unknown (lost exit status)");
  } else if (outcome.reason == Reason::kTimeout) {
    append("Command timed out");
  } else if (outcome.reason == Reason::kCancelled) {
    append("Operation aborted");
  }
  return output;
}

}  // namespace pike::session::coord_detail
