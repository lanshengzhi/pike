#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace pike::tools {

// Read-only snapshot of an active or terminated session-scoped Background Job.
struct BackgroundJobSnapshot {
  std::string job_id{};
  std::string tool_call_id{};
  std::string display_command{};
  std::uint64_t started_ms{0};
  std::optional<std::string> spill_path{};
  bool running{true};
  bool auto_backgrounded{false};
  bool operator==(const BackgroundJobSnapshot&) const = default;
};

// Strictly body-free terminal metadata for a completed or stopped Background
// Job, shared directly between `pike_tools` and `pike_session` `ReadModel`
// projections without mirror structs.
struct BackgroundJobSummary {
  std::string job_id{};
  std::string tool_call_id{};
  std::string display_command{};
  std::string execution_stop{};
  std::optional<int> exit_code{};
  std::optional<int> signal{};
  std::optional<std::string> signal_name{};
  std::uint64_t wall_time_ms{0};
  bool success{false};
  bool truncated{false};
  bool binary{false};
  bool orphaned_processes_killed{false};
  bool stopped_by_request{false};
  std::optional<std::string> spill_path{};
  // Strictly body-free BashDetailsWire JSON object.
  std::string details_json{};
  bool operator==(const BackgroundJobSummary&) const = default;
};

// Terminal completion payload emitted by `BashExecutor` to the owning session
// observer and `bash_stop` waiters when a detached Background Job finishes or
// is stopped.
struct BackgroundJobCompleted {
  BackgroundJobSummary summary{};
  std::string rendered_output{};
  bool operator==(const BackgroundJobCompleted&) const = default;
};

}  // namespace pike::tools
