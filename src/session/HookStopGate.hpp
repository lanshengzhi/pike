#pragma once

#include "pike/config/HooksConfig.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/HookRunner.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pike::json {
class Writer;
}  // namespace pike::json

namespace pike::session::stop_hook_detail {

// Token budget for the concatenated blocking `stop` feedback (after each
// blocking hook's own `additional_context` has been budgeted against its
// `additional_context_limit`). Budgeted through `BudgetHookAdditionalContext`
// with label `"stop"`; spilling writes the full combined text to recovery file.
inline constexpr std::uint64_t kCombinedStopContextLimit = 2500;

struct StopHookGateInput {
  std::shared_ptr<pike::tools::HookRunner> hook_runner{};
  std::shared_ptr<const pike::config::HooksConfig> active_hooks{};
  pike::tools::HookCommonContext common{};
  std::optional<std::string> last_assistant_message{};
  bool stop_hook_active{false};
  std::uint64_t stop_continuations_used{0};
  std::optional<pike::config::HookSandboxConfig> default_sandbox{};
  std::vector<std::string> sandbox_writable_roots{};
  // Session artifacts directory shared with ToolPipeline for Output Spill.
  std::string artifacts_dir{};
  pike::CancelToken cancel_token{};
};

struct StopHookGateResult {
  // True when `stop` blocked clean settle: caller commits `context_text` as a
  // `hook_context` Runtime Context Delta in the same turn_id and continues.
  bool blocked{false};
  // True on Interrupt / cancellation: caller finishes Aborted (kCancelled)
  // without committing context or running another model / stop turn.
  bool cancelled{false};
  std::string context_text{};
  // Non-empty when `max_stop_continuations` was already reached before this
  // settle check: caller publishes this warning diagnostic and settles cleanly.
  std::string cap_warning{};
};

// True when a runner and `stop` config exist, hook depth allows hooks, and at
// least one configured `stop` entry matches `""` (catch-all subject).
[[nodiscard]] bool HasMatchingStopHooks(
    const pike::tools::HookRunner* runner,
    const pike::config::HooksConfig* hooks) noexcept;

void WriteStopHookFields(
    pike::json::Writer& w, bool stop_hook_active,
    const std::optional<std::string>& last_assistant_message);

[[nodiscard]] pike::Task<StopHookGateResult> RunStopHookGate(
    StopHookGateInput input);

}  // namespace pike::session::stop_hook_detail
