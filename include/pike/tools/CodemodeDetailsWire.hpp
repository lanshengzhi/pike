#pragma once

#include "pike/tools/BashDetailsWire.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools::codemode {

inline constexpr std::size_t kMaxCallArgsPreviewChars = 200U;
inline constexpr std::size_t kMaxCallErrorPreviewChars = 500U;
inline constexpr std::size_t kMaxProgressCalls = 20U;
inline constexpr std::size_t kMaxDetailsCalls = 20U;

// Single SSOT predicate for canonical `Script Stop` wire values.
[[nodiscard]] constexpr bool IsKnownCodemodeScriptStop(
    std::string_view stop) noexcept {
  return stop == "completed" || stop == "script_error" || stop == "stalled" ||
         stop == "memory_limit" || stop == "call_limit_exceeded" ||
         stop == "timed_out" || stop == "aborted" || stop == "worker_failed";
}

using BudgetUsage = pike::tools::bash_kernel::BudgetUsage;

// Strictly body-free SSOT wire representation of one nested tool call inside a
// codemode Script Execution, shared across live `CodemodeProgressWire` updates
// and terminal `CodemodeDetailsWire` summaries.
struct CodemodeCallWire {
  std::uint64_t id{0};
  std::string name{};
  std::string args_preview{};
  std::string status{};  // "running" | "ok" | "error" | "cancelled"
  std::optional<std::uint64_t> duration_ms{};
  std::optional<std::string> error_preview{};
  bool operator==(const CodemodeCallWire&) const = default;
};

// Strictly body-free live progress snapshot emitted via
// `ToolPipeline::ProgressObserver` (~100ms leading + trailing throttle, flushed
// immediately on completion/abort), projected through `Read Model`
// (`ToolProgressUpdated` -> `ActiveToolExecution::progress_json`) and
// `JsonEventStream` (`tool_execution_update.partialResult.details`).
struct CodemodeProgressWire {
  std::uint64_t nested_calls_total{0};
  std::uint64_t nested_calls_running{0};
  std::uint64_t nested_calls_ok{0};
  std::uint64_t nested_calls_failed{0};
  std::uint64_t nested_calls_cancelled{0};
  std::vector<CodemodeCallWire> calls{};
  bool calls_truncated{false};
  bool operator==(const CodemodeProgressWire&) const = default;
};

// Strictly body-free terminal SSOT wire struct serialized via `pike::json` into
// `ToolOutcome::structured_json` -> `ToolExecutionRecord::details_json`,
// persisted across JSONL Session Store save/reopen, and consumed directly by
// frontends (`RenderCodemodeCard`, `--mode json`, `--mode rpc`).
struct CodemodeDetailsWire {
  std::string script_stop{"completed"};
  std::uint64_t wall_time_ms{0};
  std::uint64_t effective_timeout_ms{0};
  std::optional<std::uint64_t> requested_timeout_ms{};
  bool timeout_clamped{false};
  bool exited_early{false};
  bool worker_output_truncated{false};
  bool truncated{false};
  std::uint64_t total_bytes{0};
  std::uint64_t total_lines{0};
  BudgetUsage budget_used{};
  std::optional<std::string> spill_path{};
  std::optional<std::string> spill_error{};
  std::uint64_t nested_calls_total{0};
  std::uint64_t nested_calls_ok{0};
  std::uint64_t nested_calls_failed{0};
  std::uint64_t nested_calls_cancelled{0};
  std::vector<CodemodeCallWire> calls{};
  bool calls_truncated{false};
  bool operator==(const CodemodeDetailsWire&) const = default;
};

}  // namespace pike::tools::codemode
