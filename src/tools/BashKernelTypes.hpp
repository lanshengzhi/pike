#pragma once

#include "pike/support/Result.hpp"
#include "pike/tools/BashDetailsWire.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace pike::tools::bash_kernel {

// Single authoritative Wire Struct for `bash`.
struct BashArgs {
  std::string command{};
  std::optional<double> timeout{};
};

constexpr std::uint64_t kDefaultMaxLines = 300U;
constexpr std::uint64_t kDefaultMaxChars = 12'000U;
constexpr std::uint64_t kDefaultPerLineCap = 2'000U;
constexpr std::uint64_t kDefaultMaxEstTokens = 3'500U;
constexpr std::size_t kHeadBudgetDivisor = 8U;
constexpr std::uint64_t kSpillCompactWatermarkBytes = 32ULL * 1024U * 1024U;
constexpr std::uint64_t kSpillHeadBytes = 3ULL * 1024U * 1024U;
constexpr std::uint64_t kSpillTailBytes = 13ULL * 1024U * 1024U;

struct BashBudget {
  std::uint64_t max_lines{kDefaultMaxLines};
  std::uint64_t max_chars{kDefaultMaxChars};
  std::uint64_t max_est_tokens{kDefaultMaxEstTokens};
  std::uint64_t per_line_cap{kDefaultPerLineCap};
  bool include_read_hint{true};
};

struct Exited {
  int exit_code{0};
};

struct Signaled {
  int signal{0};
  std::string signal_name{};
};

struct TimedOut {
  std::uint64_t timeout_ms{0};
  std::string wait_channel{};
};

struct OrphanedPipe {
  int shell_exit_code{0};
  bool group_signaled{false};
};

struct Aborted {};
struct Unknown {};

inline constexpr std::string_view kIncompleteOutput =
    "[Note: output may be incomplete]";
inline constexpr std::string_view kUnknownResult =
    "Command result is unknown (lost exit status)";

inline std::string SignalDescription(const Signaled& stop) {
  const auto name =
      stop.signal_name.empty() ? SignalName(stop.signal) : stop.signal_name;
  return "Command terminated by signal " + name + " (" +
         std::to_string(stop.signal) + ")";
}

struct SpawnFailed {
  int err_no{0};
  std::string detail{};
};

using ExecutionStop = std::variant<Exited, Signaled, TimedOut, OrphanedPipe,
                                   Aborted, SpawnFailed, Unknown>;

struct BashOutputSummary {
  std::string body{};
  bool truncated{false};
  bool binary{false};
  bool lossy{false};
  std::uint64_t total_bytes{0};
  std::uint64_t total_lines{0};
  std::uint64_t spill_elided_bytes{0};
  BudgetUsage budget_used{};
  std::optional<std::string> spill_path{};
  std::optional<std::string> spill_error{};
  std::string truncation_note{};
};

struct BashOutcome {
  ExecutionStop stop{Exited{0}};
  std::uint64_t wall_time_ms{0};
  std::optional<std::uint64_t> timeout_ms{};
  BashOutputSummary output{};
  bool incomplete_output{false};
};

[[nodiscard]] pike::Status ValidateBashSemantics(const BashArgs& args);

}  // namespace pike::tools::bash_kernel
