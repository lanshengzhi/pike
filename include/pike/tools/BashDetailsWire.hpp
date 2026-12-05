#pragma once

#include "pike/support/JsonCodec.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>

namespace pike::tools::bash_kernel {

struct BudgetUsage {
  std::uint64_t lines{0};
  std::uint64_t chars{0};
  std::uint64_t est_tokens{0};
  bool operator==(const BudgetUsage&) const = default;
};

// Strictly body-free SSOT wire struct serialized via `pike::json` into
// `ToolExecutionRecord::details_json` on every terminal and `detached` bash
// outcome, and consumed directly by frontends (`RenderBashCard`).
struct BashDetailsWire {
  std::string execution_stop{};
  std::optional<std::string> job_id{};
  std::optional<int> exit_code{};
  std::optional<int> signal{};
  std::optional<std::string> signal_name{};
  std::uint64_t wall_time_ms{0};
  std::optional<std::uint64_t> foreground_timeout_ms{};
  std::optional<std::uint64_t> requested_timeout_ms{};
  bool orphaned_processes_killed{false};
  bool truncated{false};
  bool binary{false};
  bool lossy{false};
  std::uint64_t total_bytes{0};
  std::uint64_t total_lines{0};
  std::uint64_t spill_elided_bytes{0};
  BudgetUsage budget_used{};
  std::optional<std::string> spill_path{};
  std::optional<std::string> spill_error{};
};

// Maps a POSIX signal number to its symbolic name (e.g. `SIGKILL`), falling
// back to `SIG<N>` for non-standard numbers.
[[nodiscard]] std::string SignalName(int sig);

// Formats a millisecond duration as concise seconds (`120s`, `0.1s`, `2.5s`).
[[nodiscard]] std::string FormatDurationSeconds(std::uint64_t ms);

// Formats a human-readable status phrase from typed bash completion metadata
// (e.g. `exited with code 1`, `terminated by signal SIGKILL (137)`,
// `timed out`, `stopped`).
[[nodiscard]] std::string DescribeBashStopStatus(
    std::string_view execution_stop, std::optional<int> exit_code,
    std::optional<int> signal, std::optional<std::string_view> signal_name);

}  // namespace pike::tools::bash_kernel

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

static_assert(IsValidWireStruct<pike::tools::bash_kernel::BudgetUsage>());
static_assert(IsValidWireStruct<pike::tools::bash_kernel::BashDetailsWire>());
static_assert([]() consteval {
  for (const auto key :
       WireStructKeys<pike::tools::bash_kernel::BashDetailsWire>()) {
    if (key == "body" || key == "output" || key == "stdout" ||
        key == "stderr" || key == "content") {
      return false;
    }
  }
  return true;
}());

}  // namespace pike::json
