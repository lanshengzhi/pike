#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools::tool_wire {

// Single authoritative wire struct for the `bash` tool contract: drives JSON
// Schema derivation and argument parsing (`ToolWireSchemas.cpp`), and request
// preparation (`BashPrepare.cpp`).
struct BashWire {
  std::optional<std::string> command{};
  std::optional<double> timeout{};
  std::optional<bool> background{};
};

// Single authoritative wire struct for the `bash_stop` companion tool.
struct BashStopWire {
  std::optional<std::string> id{};
};

}  // namespace pike::tools::tool_wire

namespace pike::tools::bash_kernel {

constexpr std::uint64_t kDefaultForegroundYieldMs = 120'000U;
constexpr std::uint64_t kMaxForegroundYieldMs = 1'800'000U;
constexpr std::uint64_t kBackgroundLaunchWindowMs = 2'000U;
constexpr std::uint64_t kDefaultTerminationGraceMs = 2'000U;
constexpr std::uint64_t kInterruptSettleWaitMs = 500U;
constexpr std::uint64_t kOrphanPipeDrainMs = 200U;
constexpr std::size_t kDefaultMaxBackgroundJobs = 32U;

constexpr std::uint64_t kDefaultMaxLines = 2'000U;
constexpr std::uint64_t kDefaultMaxChars = 50'000U;
constexpr std::uint64_t kDefaultPerLineCap = 2'000U;
constexpr std::size_t kHeadBudgetDivisor = 8U;
constexpr std::uint64_t kSpillCompactWatermarkBytes = 32ULL * 1024U * 1024U;
constexpr std::uint64_t kSpillHeadBytes = 3ULL * 1024U * 1024U;
constexpr std::uint64_t kSpillTailBytes = 13ULL * 1024U * 1024U;

struct Exited {
  int exit_code{0};
  bool operator==(const Exited&) const = default;
};

struct Signaled {
  int signal{0};
  std::string signal_name{};
  bool operator==(const Signaled&) const = default;
};

struct TimedOut {
  std::uint64_t timeout_ms{0};
  bool operator==(const TimedOut&) const = default;
};

struct OrphanedPipe {
  int shell_exit_code{0};
  bool operator==(const OrphanedPipe&) const = default;
};

struct Detached {
  std::string job_id{};
  bool auto_backgrounded{false};
  bool operator==(const Detached&) const = default;
};

struct Aborted {
  bool still_stopping{false};
  bool operator==(const Aborted&) const = default;
};

struct SpawnFailed {
  int err_no{0};
  std::string detail{};
  bool operator==(const SpawnFailed&) const = default;
};

using ExecutionStop = std::variant<Exited, Signaled, TimedOut, OrphanedPipe,
                                   Detached, Aborted, SpawnFailed>;

struct BudgetUsage {
  std::uint64_t lines{0};
  std::uint64_t chars{0};
  std::uint64_t est_tokens{0};
  bool operator==(const BudgetUsage&) const = default;
};

// Strictly body-free wire struct serialized via Glaze into `details_json` on
// every terminal and `detached` bash outcome.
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

enum class ShellKind : std::uint8_t {
  kBash = 0,
  kPosixSh,
  kCustom,
};

struct ShellSpec {
  std::string executable{};
  ShellKind kind{ShellKind::kBash};
  bool operator==(const ShellSpec&) const = default;
};

struct ChildEnvPolicy {
  bool harden_non_interactive{true};
  std::vector<std::pair<std::string, std::string>> extra_set{};
  std::vector<std::string> extra_unset{};
};

struct ChildEnv {
  std::vector<std::pair<std::string, std::string>> env_set{};
  std::vector<std::string> env_unset{};
  bool operator==(const ChildEnv&) const = default;
};

struct ExecutionPolicyDecision {
  bool allowed{true};
  std::string deny_reason{};
  bool operator==(const ExecutionPolicyDecision&) const = default;
};

struct BashRequest {
  // Exact verbatim command passed to `<shell> -c`; never mutated.
  std::string raw_command{};
  // Display-only command with provably-no-op leading workspace `cd` stripped.
  std::string display_command{};
  std::string workspace_root{};
  ShellSpec shell{};
  ChildEnv child_env{};
  bool background_requested{false};
  std::optional<std::uint64_t> foreground_timeout_ms{};
  std::optional<std::uint64_t> requested_timeout_ms{};
  bool timeout_clamped{false};
  std::optional<std::uint64_t> background_hard_timeout_ms{};
};

// Injectable pre-execution authorization and confinement seam evaluated before
// spawning a Command Execution. Empty defaults to unrestricted workspace
// execution.
using ExecutionPolicy =
    std::function<ExecutionPolicyDecision(const BashRequest&)>;

// Seam separating stream capture / sanitization / shaping / spill from final
// projection (`BashRender`).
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
  std::optional<std::uint64_t> background_hard_timeout_ms{};
  bool timeout_clamped{false};
  std::string extra_note{};
  BashOutputSummary output{};
};

}  // namespace pike::tools::bash_kernel
