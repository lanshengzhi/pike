#pragma once

#include "pike/support/Result.hpp"
#include "pike/tools/BashDetailsWire.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>

namespace pike::tools::bash_kernel {

// Single authoritative Wire Structs for `bash` and `bash_stop`.
struct BashArgs {
  std::string command{};
  std::optional<double> timeout{};
  std::optional<bool> background{};
};

struct BashStopArgs {
  std::string id{};
};

constexpr std::uint64_t kDefaultForegroundYieldMs = 120'000U;
constexpr std::uint64_t kMaxForegroundYieldMs = 1'800'000U;
constexpr std::size_t kDefaultMaxBackgroundJobs = 32U;

constexpr std::uint64_t kDefaultMaxLines = 2'000U;
constexpr std::uint64_t kDefaultMaxChars = 50'000U;
constexpr std::uint64_t kDefaultPerLineCap = 2'000U;
constexpr std::uint64_t kDefaultMaxEstTokens = 16'000U;
constexpr std::size_t kHeadBudgetDivisor = 8U;
constexpr std::uint64_t kSpillCompactWatermarkBytes = 32ULL * 1024U * 1024U;
constexpr std::uint64_t kSpillHeadBytes = 3ULL * 1024U * 1024U;
constexpr std::uint64_t kSpillTailBytes = 13ULL * 1024U * 1024U;

struct BashBudget {
  std::uint64_t max_lines{kDefaultMaxLines};
  std::uint64_t max_chars{kDefaultMaxChars};
  std::uint64_t max_est_tokens{kDefaultMaxEstTokens};
  std::uint64_t per_line_cap{kDefaultPerLineCap};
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
};

struct OrphanedPipe {
  int shell_exit_code{0};
};

struct Detached {
  std::string job_id{};
  bool auto_backgrounded{false};
};

struct Aborted {
  bool still_stopping{false};
};

struct SpawnFailed {
  int err_no{0};
  std::string detail{};
};

using ExecutionStop = std::variant<Exited, Signaled, TimedOut, OrphanedPipe,
                                   Detached, Aborted, SpawnFailed>;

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
  std::optional<std::string> job_id{};
  std::uint64_t wall_time_ms{0};
  std::optional<std::uint64_t> foreground_timeout_ms{};
  std::optional<std::uint64_t> requested_timeout_ms{};
  bool timeout_clamped{false};
  std::string extra_note{};
  BashOutputSummary output{};
};

[[nodiscard]] pike::Status ValidateBashSemantics(const BashArgs& args);

}  // namespace pike::tools::bash_kernel
