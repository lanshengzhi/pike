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

// Persisted Script Stops include legacy "stalled". The Worker protocol
// accepts a narrower set of completion reasons.
[[nodiscard]] constexpr bool IsKnownCodemodeScriptStop(
    std::string_view stop) noexcept {
  return stop == "completed" || stop == "script_error" || stop == "stalled" ||
         stop == "memory_limit" || stop == "cpu_limit" ||
         stop == "call_limit_exceeded" || stop == "timed_out" ||
         stop == "aborted" || stop == "worker_failed";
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
// frontends (`RenderCodemodeCard`, `--mode json`, `--mode host`).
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

namespace pike::json {

template <>
struct JsonStruct<pike::tools::codemode::CodemodeCallWire> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::codemode::CodemodeCallWire;
    return std::tuple{
        Field("id", &T::id),
        Field("name", &T::name),
        Field("args_preview", &T::args_preview),
        Field("status", &T::status),
        Field("duration_ms", &T::duration_ms),
        Field("error_preview", &T::error_preview),
    };
  }
};

template <>
struct JsonStruct<pike::tools::codemode::CodemodeProgressWire> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::codemode::CodemodeProgressWire;
    return std::tuple{
        Field("nested_calls_total", &T::nested_calls_total),
        Field("nested_calls_running", &T::nested_calls_running),
        Field("nested_calls_ok", &T::nested_calls_ok),
        Field("nested_calls_failed", &T::nested_calls_failed),
        Field("nested_calls_cancelled", &T::nested_calls_cancelled),
        Field("calls", &T::calls),
        Field("calls_truncated", &T::calls_truncated),
    };
  }
};

template <>
struct JsonStruct<pike::tools::codemode::CodemodeDetailsWire> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::codemode::CodemodeDetailsWire;
    return std::tuple{
        Field("script_stop", &T::script_stop),
        Field("wall_time_ms", &T::wall_time_ms),
        Field("effective_timeout_ms", &T::effective_timeout_ms),
        Field("requested_timeout_ms", &T::requested_timeout_ms),
        Field("timeout_clamped", &T::timeout_clamped),
        Field("exited_early", &T::exited_early),
        Field("worker_output_truncated", &T::worker_output_truncated),
        Field("truncated", &T::truncated),
        Field("total_bytes", &T::total_bytes),
        Field("total_lines", &T::total_lines),
        Field("budget_used", &T::budget_used),
        Field("spill_path", &T::spill_path),
        Field("spill_error", &T::spill_error),
        Field("nested_calls_total", &T::nested_calls_total),
        Field("nested_calls_ok", &T::nested_calls_ok),
        Field("nested_calls_failed", &T::nested_calls_failed),
        Field("nested_calls_cancelled", &T::nested_calls_cancelled),
        Field("calls", &T::calls),
        Field("calls_truncated", &T::calls_truncated),
    };
  }
};

static_assert(IsValidWireStruct<pike::tools::codemode::CodemodeCallWire>());
static_assert(IsValidWireStruct<pike::tools::codemode::CodemodeProgressWire>());
static_assert(IsValidWireStruct<pike::tools::codemode::CodemodeDetailsWire>());
static_assert([]() consteval {
  auto is_body_free = [](const auto& keys) {
    for (const auto key : keys) {
      if (key == "body" || key == "output" || key == "stdout" ||
          key == "stderr" || key == "content" || key == "return_value") {
        return false;
      }
    }
    return true;
  };
  return is_body_free(
             WireStructKeys<pike::tools::codemode::CodemodeProgressWire>()) &&
         is_body_free(
             WireStructKeys<pike::tools::codemode::CodemodeDetailsWire>());
}());

}  // namespace pike::json
