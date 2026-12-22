#pragma once

#include "pike/config/HooksConfig.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/Task.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike {

class EventLoop;

namespace json {
class Writer;
}  // namespace json

}  // namespace pike

namespace pike::tools {

// The five v1 Lifecycle Hook events.
enum class HookEventKind : std::uint8_t {
  kPreToolUse = 0,
  kPostToolUse,
  kUserPromptSubmit,
  kPreCompact,
  kStop,
};

[[nodiscard]] std::string_view HookEventKindName(HookEventKind kind) noexcept;

// Effective per-hook decision after protocol decoding and `on_error` handling.
enum class HookDecision : std::uint8_t {
  kPass = 0,
  kAllow,
  kAsk,
  kDeny,
};

// One structured entry on a Lifecycle Hook Read Model patch. `kind` is one of
// `"context"`, `"feedback"`, `"system_message"`, `"warning"`, `"error"`;
// `text` carries the entry body. `system_message` entries are user-only and
// must never be injected into model-visible context.
struct HookEntry {
  std::string kind{};
  std::string text{};

  bool operator==(const HookEntry&) const = default;
};

// Read Model patch emitted when a Lifecycle Hook subprocess starts running.
// `tool_call_id` and `status_message` are omitted on the wire when empty.
struct HookStarted {
  static constexpr std::string_view kKind = "hook_started";

  std::string hook_run_id{};
  std::string event{};
  std::string tool_call_id{};
  std::string name{};
  std::string source{};
  std::string status_message{};
  std::string status{"running"};
  std::uint64_t duration_ms{0};
  std::vector<HookEntry> entries{};

  bool operator==(const HookStarted&) const = default;
};

// Read Model patch emitted when a Lifecycle Hook run settles (symmetric with
// its `HookStarted` via `hook_run_id`). `status` is `"completed"` for
// pass/allow/ask, `"blocked"` for `deny` / exit-2 feedback, and `"failed"` for
// `hook_error` (even when `on_error` continues) or cancellation.
struct HookCompleted {
  static constexpr std::string_view kKind = "hook_completed";

  std::string hook_run_id{};
  std::string event{};
  std::string tool_call_id{};
  std::string name{};
  std::string source{};
  std::string status_message{};
  std::string status{"completed"};
  std::uint64_t duration_ms{0};
  std::vector<HookEntry> entries{};

  bool operator==(const HookCompleted&) const = default;
};

// Common session metadata sent to every Lifecycle Hook on stdin and used to
// populate `PIKE_*` environment variables.
struct HookCommonContext {
  std::string session_id{};
  std::string turn_id{};
  std::string cwd{};
  // When disengaged or empty, `session_locator` is JSON `null`.
  std::optional<std::string> session_locator{};
  std::string model{};
  // Current Execution Policy preset/label (e.g. `full_access`).
  std::string execution_policy{};

  bool operator==(const HookCommonContext&) const = default;
};

// Outcome of one executed Lifecycle Hook subprocess.
struct HookRunOutcome {
  std::string hook_run_id{};
  std::string name{};
  config::HookSource source{config::HookSource::kUser};
  HookDecision decision{HookDecision::kPass};
  std::string reason{};
  // User-only message (`system_message`); never injected into model context.
  std::string system_message{};
  // Model context candidate consumed by `additional_context` tickets.
  std::string additional_context{};
  // Originating hook's Output Spill token limit (`0` disables spilling).
  std::uint64_t additional_context_limit{2500};
  // Exit-code-2 feedback on non-blocking events (e.g.
  // `post_tool_use`/`pre_compact`).
  std::string feedback{};
  std::optional<std::string> updated_arguments_json{};
  std::optional<std::string> updated_output{};
  // True when the hook itself failed (bad exit/JSON/timeout/spawn/cap) before
  // `on_error` mapping; `on_error` may still turn it into `kPass` or `kDeny`.
  bool hook_error{false};
  bool error_warned{false};
  std::string error_detail{};
  // Non-fatal warning surfaced as a `"warning"` HookCompleted entry while
  // status stays `"completed"` (e.g. unsupported `deny` or exit-2 on
  // `pre_compact`, which never blocks compaction).
  std::string warning_message{};
  bool timed_out{false};
  bool cancelled{false};
  int exit_code{-1};
  std::uint64_t duration_ms{0};

  bool operator==(const HookRunOutcome&) const = default;
};

// Aggregate result of `HookRunner::RunSync`.
struct HookRunSummary {
  // Per-hook outcomes in execution order, one per hook actually spawned.
  std::vector<HookRunOutcome> outcomes{};
  // True when cancelled via `request.cancel_token` or runner `Shutdown()`.
  bool cancelled{false};
  // True when `PIKE_HOOK_DEPTH >= 1` skipped all hook execution.
  bool skipped_depth{false};

  bool operator==(const HookRunSummary&) const = default;
};

// Input to one synchronous Lifecycle Hook pipeline run. Caller passes the
// candidate hooks in canonical order and the event's matcher subject; the
// runner filters via `HookDefinition::Matches(matcher_subject)`.
struct HookRunRequest {
  HookEventKind event_kind{HookEventKind::kPreToolUse};
  std::vector<config::HookDefinition> hooks{};
  std::string matcher_subject{};
  HookCommonContext context{};
  // Tool-call correlation; also projected into HookStarted/HookCompleted.
  std::optional<std::string> tool_call_id{};
  // Tool events: empty emits JSON `null` for `parent_tool_call_id`.
  std::string parent_tool_call_id{};
  // Tool events: `"direct"`, `"tool_call"`, or `"script"`.
  std::string route{};
  // Optional writer merging event-specific flat fields into the stdin JSON
  // object (e.g. `tool` object, `prompt`, `trigger`).
  std::function<void(pike::json::Writer&)> write_event_fields{};
  // Additional inherited environment keys to strip (e.g. `shell_env` keys).
  std::vector<std::string> extra_env_unset{};
  // Active run CancelToken (turn cancellation / Interrupt).
  pike::CancelToken cancel_token{};
  // Invoked synchronously after each hook settles (before `stop_when` and
  // before the next hook spawns), allowing callers to chain state such as
  // rewritten arguments into subsequent `write_event_fields` invocations.
  std::function<void(const HookRunOutcome&)> on_hook_completed{};
  // Optional per-hook early-stop predicate (e.g. `pre_tool_use` stops on
  // `kDeny` so later hooks never spawn). Cancelled runs always stop.
  std::function<bool(const HookRunOutcome&)> stop_when{};
  // Optional top-level default sandbox settings (`HooksConfig::sandbox`)
  // applied to hooks whose per-hook `sandbox` is unset. `pike_session`
  // callers should copy `hooks_config.sandbox` here.
  std::optional<config::HookSandboxConfig> default_sandbox{};
  // Active Execution Policy writable roots `[cwd, ...extra_roots]` (or just
  // writable `extra_roots`, never `extra_read_roots`). Used together with
  // `context.cwd` as default writable roots when an enabled sandbox has an
  // empty `writable_paths` list (`HookRunner` always ensures `context.cwd` is
  // included, resolves relative entries against `context.cwd`, and
  // de-duplicates). Fill per run from current policy roots (e.g.
  // `impl->canonical_roots` in `ToolPipeline` or coordinator policy
  // `extra_roots`) so mid-session `SetExecutionPolicy` never goes stale.
  std::vector<std::string> sandbox_writable_roots{};
};

// Synchronous out-of-process Lifecycle Hook executor built on `EventLoop`,
// `ProcDriver` (its own instance, never shared with tool execution), and
// `CancelToken`. Reactor-confined: all methods must be called on `loop`.
//
// One `HookRunner` per session is shared by `ToolPipeline` and
// `SessionCoordinator` so `HookStarted`/`HookCompleted` observer patches, the
// session-lifetime shutdown/cancel domain, and `PIKE_HOOK_DEPTH` handling are
// uniform across all Lifecycle Hook events. `RunSync` runs matching
// non-`is_async` hooks sequentially and schedules matching `is_async` hooks
// fire-and-forget onto a bounded per-session async pool (max 8 concurrent,
// queued beyond 8) bound to session lifetime, emitting
// `HookStarted`/`HookCompleted` for both through its observers. Async hook
// outcomes are never included in `HookRunSummary::outcomes`.
class HookRunner {
 public:
  using StartedObserver = std::function<void(const HookStarted&)>;
  using CompletedObserver = std::function<void(const HookCompleted&)>;

  explicit HookRunner(pike::EventLoop& loop);
  ~HookRunner();
  HookRunner(const HookRunner&) = delete;
  HookRunner& operator=(const HookRunner&) = delete;
  HookRunner(HookRunner&&) = delete;
  HookRunner& operator=(HookRunner&&) = delete;

  void SetObservers(StartedObserver on_started, CompletedObserver on_completed);
  // Extra inherited env keys to strip from every child (merged with built-in
  // provider credential env keys, `*_API_KEY` keys, and per-run extra keys).
  void SetExtraEnvUnset(std::vector<std::string> keys);

  // Permanently shuts down this runner: suppresses future patches/spawns,
  // cancels session cancellation token and all in-flight hook process groups,
  // and invalidates internal WeakHandles. Idempotent.
  void Shutdown() noexcept;
  // Cancels in-flight hook subprocesses without disabling future runs.
  void CancelAll() noexcept;

  // True when inherited `PIKE_HOOK_DEPTH` parses to an integer >= 1 (or any
  // positive prefix), meaning hook execution must be skipped to avoid
  // recursive Lifecycle Hook loops.
  [[nodiscard]] static bool HooksDisabledByDepth() noexcept;

  // Runs matching synchronous (`is_async == false`) hooks sequentially on
  // `loop` and schedules matching `is_async` hooks fire-and-forget on the
  // per-session async pool. Returns without waiting for async hooks; async
  // outcomes are never added to `summary.outcomes`. Bound to session lifetime
  // (`Shutdown()`), not `request.cancel_token`.
  [[nodiscard]] pike::Task<HookRunSummary> RunSync(HookRunRequest request);

 private:
  struct Impl;
  static pike::Task<HookRunSummary> RunSyncTask(pike::WeakHandle<Impl> owner,
                                                HookRunRequest request);
  static pike::Task<HookRunOutcome> RunOneHookTask(
      pike::WeakHandle<Impl> owner, std::string hook_run_id,
      config::HookDefinition def, const HookRunRequest& request,
      std::string stdin_line, std::vector<std::string> extra_env_unset);

  struct AsyncInput;
  static pike::Task<void> RunAsyncHookTask(pike::WeakHandle<Impl> owner,
                                           AsyncInput input);

  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
