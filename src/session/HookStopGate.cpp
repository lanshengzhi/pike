#include "HookStopGate.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/HookOutputSpill.hpp"

#include <string_view>
#include <utility>

namespace pike::session::stop_hook_detail {

namespace {

std::string ResolveStopSpillArtifactsDir() {
  if (auto state_dir = pike::config::ResolveStateDir();
      state_dir.has_value() && !state_dir->empty()) {
    return pike::config::ArtifactsDir(*state_dir);
  }
  return {};
}

pike::tools::HookOutputSpillContext MakeStopSpillContext(
    std::string_view cwd, std::string_view session_id) {
  pike::tools::HookOutputSpillContext spill{};
  spill.artifacts_dir = ResolveStopSpillArtifactsDir();
  spill.cwd = std::string{cwd};
  spill.session_id = std::string{session_id};
  spill.label = "stop";
  return spill;
}

void AppendStopPiece(std::string& joined, std::string_view piece) {
  if (piece.empty()) return;
  if (!joined.empty()) joined.append("\n\n");
  joined.append(piece);
}

bool HasCancelledStopOutcome(
    const std::vector<pike::tools::HookRunOutcome>& outcomes) {
  for (const auto& o : outcomes) {
    if (o.cancelled) return true;
  }
  return false;
}

// Concatenates blocking (`deny`) reasons plus each blocking hook's budgeted
// `additional_context` in user-then-project execution order. Non-blocking
// outcomes (`pass`/`allow`/`ask`, including `on_error: "warn"` fail-open) do
// not block settling and their `additional_context` is intentionally not
// injected on `stop` so passing checks cannot inject stray context loops.
std::string FoldStopBlockingText(
    const std::vector<pike::tools::HookRunOutcome>& outcomes,
    const pike::tools::HookOutputSpillContext& spill) {
  std::string combined;
  bool any_blocked = false;
  for (const auto& o : outcomes) {
    if (o.decision != pike::tools::HookDecision::kDeny) continue;
    any_blocked = true;
    std::string hook_text;
    AppendStopPiece(hook_text, o.reason);
    if (!o.additional_context.empty()) {
      AppendStopPiece(hook_text, pike::tools::BudgetHookAdditionalContext(
                                     o.additional_context,
                                     o.additional_context_limit, spill));
    }
    if (hook_text.empty()) hook_text = "blocked by stop hook";
    AppendStopPiece(combined, hook_text);
  }
  return any_blocked ? combined : std::string{};
}

}  // namespace

bool HasMatchingStopHooks(const pike::tools::HookRunner* runner,
                          const pike::config::HooksConfig* hooks) noexcept {
  if (runner == nullptr || hooks == nullptr || hooks->stop.empty() ||
      pike::tools::HookRunner::HooksDisabledByDepth()) {
    return false;
  }
  for (const auto& def : hooks->stop) {
    if (def.Matches("")) {
      return true;
    }
  }
  return false;
}

void WriteStopHookFields(
    pike::json::Writer& w, bool stop_hook_active,
    const std::optional<std::string>& last_assistant_message) {
  w.Field("stop_hook_active", stop_hook_active);
  if (last_assistant_message.has_value()) {
    w.Field("last_assistant_message", *last_assistant_message);
  } else {
    w.NullField("last_assistant_message");
  }
}

pike::Task<StopHookGateResult> RunStopHookGate(StopHookGateInput input) {
  StopHookGateResult result{};
  if (!HasMatchingStopHooks(input.hook_runner.get(),
                            input.active_hooks.get())) {
    co_return result;
  }
  if (input.cancel_token.IsCancelled()) {
    result.cancelled = true;
    co_return result;
  }

  const std::uint64_t limit = input.active_hooks->max_stop_continuations;
  if (limit != 0U && input.stop_continuations_used >= limit) {
    result.cap_exceeded = true;
    result.cap_warning = "stop Lifecycle Hooks continued this Prompt Run " +
                         std::to_string(input.stop_continuations_used) +
                         " times and reached max_stop_continuations limit (" +
                         std::to_string(limit) +
                         "); allowing the run to settle cleanly";
    co_return result;
  }

  pike::tools::HookRunRequest req{};
  req.event_kind = pike::tools::HookEventKind::kStop;
  req.hooks = input.active_hooks->stop;
  // Non-tool event: catch-all matcher subject ("" matches "" / "*" / omitted).
  req.matcher_subject = "";
  req.context = input.common;
  req.cancel_token = input.cancel_token;
  req.default_sandbox = std::move(input.default_sandbox);
  req.sandbox_writable_roots = std::move(input.sandbox_writable_roots);
  const bool active_flag = input.stop_hook_active;
  const auto last_msg = input.last_assistant_message;
  req.write_event_fields = [active_flag, last_msg](pike::json::Writer& w) {
    WriteStopHookFields(w, active_flag, last_msg);
  };
  // Run ALL matching synchronous stop hooks sequentially so blocking reasons
  // concatenate; never short-circuit on the first deny.
  req.stop_when = {};

  const std::string cwd_copy = req.context.cwd;
  const std::string sid_copy = req.context.session_id;
  auto runner = input.hook_runner;
  const pike::CancelToken token = input.cancel_token;
  const pike::tools::HookRunSummary summary =
      co_await runner->RunSync(std::move(req));

  if (summary.cancelled || token.IsCancelled() ||
      HasCancelledStopOutcome(summary.outcomes)) {
    result.cancelled = true;
    co_return result;
  }
  const pike::tools::HookOutputSpillContext spill =
      MakeStopSpillContext(cwd_copy, sid_copy);
  std::string combined = FoldStopBlockingText(summary.outcomes, spill);
  if (combined.empty()) {
    co_return result;
  }
  const std::string budgeted = pike::tools::BudgetHookAdditionalContext(
      combined, kCombinedStopContextLimit, spill);
  result.context_text = pike::tools::WrapHookContextBlock(budgeted);
  result.blocked = !result.context_text.empty();
  co_return result;
}

}  // namespace pike::session::stop_hook_detail
