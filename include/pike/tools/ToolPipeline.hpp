#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/ExecutionPolicy.hpp"

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike {

class EventLoop;

namespace config {
struct HooksConfig;
}  // namespace config

}  // namespace pike

namespace pike::tools {

struct McpServerDefinition;
class HookRunner;

enum class ToolExposure : std::uint8_t {
  kDirect = 0,
  kDeferred,
  kCodemode,
  kHidden,
  kModelOnly,
};

struct ToolNamespace {
  std::string name{};
  std::vector<std::string> aliases{};
  std::string description{};
  std::string instructions{};
  bool operator==(const ToolNamespace&) const = default;
};

struct BashSessionEnv {
  std::string session_id{};
  std::string session_locator{};
  std::string model{};
  std::string reasoning_level{};
  std::string provider{};
  // Active Prompt Run turn identifier (supplies Lifecycle Hook `turn_id`).
  std::string turn_id{};
  bool operator==(const BashSessionEnv&) const = default;
};

// Session-scoped shell environment overlay applied strictly in memory to that
// session's Command Execution (`bash`) child processes. Never persisted to
// disk, JSONL Session Store, ReadModel snapshots, or system prompt summaries.
struct ShellEnv {
  std::vector<std::pair<std::string, std::string>> env_overrides{};
  std::vector<std::string> path_prepend{};
  bool operator==(const ShellEnv&) const = default;
};

struct BashSandboxConfig {
  bool enabled{false};
  bool allow_tmp{true};
  std::vector<std::string> writable_paths{};
  std::optional<std::uint64_t> max_memory_bytes{};
  std::optional<std::uint64_t> max_processes{};
  bool operator==(const BashSandboxConfig&) const = default;
};

struct BashConfig {
  // Session-scoped environment overrides and PATH prefix applied exclusively to
  // Command Execution child processes spawned by this pipeline.
  ShellEnv shell_env{};
  // Optional Linux kernel sandbox (Landlock write allowlist + setrlimit).
  BashSandboxConfig sandbox{};
  // Optional custom shell executable path (e.g. "/bin/zsh"). When unset or
  // empty, resolves `/bin/bash`, `bash` in PATH, or `/bin/sh`.
  std::optional<std::string> shell_path{};
  // Optional prefix prepended with a separating newline before every bash
  // command passed to `<shell> -c`.
  std::optional<std::string> shell_command_prefix{};
  // Optional default timeout for bash calls that pass no explicit `timeout`.
  // Defaults to 0 (no default timeout); only an explicit `timeout` argument
  // or a positive override here bounds execution.
  std::chrono::milliseconds default_timeout{0};
  // Uniform process-group SIGTERM -> SIGKILL grace window for `bash`
  // timeouts and operator interrupts.
  std::chrono::milliseconds termination_grace{std::chrono::milliseconds{2000}};
  // Maximum time an operator-interrupted `bash` call waits for
  // graceful exit output before settling as `Aborted` with partial output
  // while `ProcDriver` finishes reaping asynchronously.
  std::chrono::milliseconds interrupt_settle_wait{
      std::chrono::milliseconds{500}};
  // Drain open pipes after leader exit or final escalation. ProcDriver
  // caps this window at 200 ms and flags output that may be incomplete.
  std::chrono::milliseconds orphan_pipe_drain{std::chrono::milliseconds{200}};
  // Bash inline output budget (high-SNR defaults; full output spills to disk).
  std::uint64_t max_output_lines{300U};
  std::uint64_t max_output_chars{12'000U};
  std::uint64_t max_output_est_tokens{3'500U};
  // Disk-driven rolling spill compaction thresholds (never kills child).
  std::uint64_t spill_compact_watermark_bytes{std::uint64_t{32} * 1024U *
                                              1024U};
  std::uint64_t spill_head_bytes{std::uint64_t{3} * 1024U * 1024U};
  std::uint64_t spill_tail_bytes{std::uint64_t{13} * 1024U * 1024U};
};

enum class CodemodeMode : std::uint8_t {
  kOn = 0,
  kOnly,
};

[[nodiscard]] constexpr std::string_view CodemodeModeName(
    CodemodeMode mode) noexcept {
  switch (mode) {
    case CodemodeMode::kOn:
      return "on";
    case CodemodeMode::kOnly:
      return "only";
  }
  return "on";
}

[[nodiscard]] constexpr std::optional<CodemodeMode> ParseCodemodeMode(
    std::string_view name) noexcept {
  if (name == "on") return CodemodeMode::kOn;
  if (name == "only") return CodemodeMode::kOnly;
  return std::nullopt;
}

// Tri-state session-level codemode policy (`off` | `on` | `only`) used by
// SessionSpec / SessionChannel::Options.
enum class CodemodePolicy : std::uint8_t {
  kOff = 0,
  kOn,
  kOnly,
};

[[nodiscard]] constexpr std::string_view CodemodePolicyName(
    CodemodePolicy policy) noexcept {
  switch (policy) {
    case CodemodePolicy::kOff:
      return "off";
    case CodemodePolicy::kOn:
      return "on";
    case CodemodePolicy::kOnly:
      return "only";
  }
  return "off";
}

[[nodiscard]] constexpr std::optional<CodemodePolicy> ParseCodemodePolicy(
    std::string_view name) noexcept {
  if (name == "off") return CodemodePolicy::kOff;
  if (name == "on") return CodemodePolicy::kOn;
  if (name == "only") return CodemodePolicy::kOnly;
  return std::nullopt;
}

struct CodemodeConfig {
  static constexpr std::uint64_t kDefaultMaxOutputTokens = 10'000U;
  // Exposure mode when `codemode` is active (`kOn`: direct tools stay declared
  // with `Codemode:` hints; `kOnly`: callable direct tools are hidden from
  // top-level declarations and listed inside `codemode`'s description up to
  // `inline_budget`, while `model-only` tools remain declared directly).
  CodemodeMode mode{CodemodeMode::kOn};
  // Estimated token budget (~4 chars/token) for inline tool declarations of
  // non-direct `codemode`-exposed tools in `<codemode>`. Zero omits optional
  // declarations while keeping direct tools hidden by `mode == kOnly` inlined.
  std::size_t inline_budget{0U};
  // Maximum concurrent in-flight nested tool calls per Script Execution
  // (`read_only` calls run concurrently up to this cap; non-`read_only` calls
  // serialize on the host). Zero disables the concurrency cap.
  std::size_t max_concurrent_nested_calls{0U};
  // Maximum total nested tool calls allowed per Script Execution before
  // terminating with `ScriptStop::kCallLimitExceeded`. Zero disables the cap.
  std::size_t max_tool_calls{0U};
  // Default wall-clock deadline in milliseconds when `timeout_ms` is omitted
  // (clamped to `max_timeout_ms`). Zero disables the default timeout.
  std::uint64_t default_timeout_ms{0U};
  // Upper clamp for per-call `timeout_ms` in milliseconds. Zero falls back to
  // 2,147,483,647 ms (INT32_MAX).
  std::uint64_t max_timeout_ms{2'147'483'647U};
  // QuickJS heap memory cap in bytes per worker. Zero falls back to 256 MiB.
  std::uint64_t memory_limit_bytes{std::uint64_t{256} * 1024U * 1024U};
  // QuickJS max C stack size in bytes per worker. Zero falls back to 512 KiB
  // (worker preserves safe headroom under ASan builds).
  std::uint64_t max_stack_bytes{std::uint64_t{512} * 1024U};
  // Worker-side safety cap on total emitted output chars (default 16 MiB) and
  // total emitted text/console items (default 100,000). Zero falls back to
  // defaults.
  std::uint64_t worker_max_output_chars{std::uint64_t{16} * 1024U * 1024U};
  std::uint64_t worker_max_output_items{100'000U};
  // Host-side inline output defaults (overridable per call via
  // `max_output_tokens`).
  std::uint64_t max_output_lines{2000U};
  std::uint64_t max_output_chars{kDefaultMaxOutputTokens * 4U};
  std::uint64_t max_output_est_tokens{kDefaultMaxOutputTokens};
};

// L5 Q295. A present TZ can be empty (UTC) and must fit in 256 bytes
// without ASCII control characters. An absent value selects the system zone.
class WorkerTimeZone {
 public:
  WorkerTimeZone() = default;
  explicit WorkerTimeZone(std::string_view value);
  [[nodiscard]] bool HasValue() const noexcept { return value_.has_value(); }
  [[nodiscard]] const std::optional<std::string>& Value() const noexcept {
    return value_;
  }
  bool operator==(const WorkerTimeZone&) const = default;

 private:
  std::optional<std::string> value_{};
};

struct ToolBatchContext {
  std::optional<BashSessionEnv> bash_session_env{};
  bool supports_image_input{false};
  std::optional<bool> auto_resize_images{};
  std::optional<std::uint32_t> max_image_dimension{};
  std::optional<std::size_t> max_image_base64_bytes{};
  std::map<std::string, std::string> codemode_store{};
  WorkerTimeZone worker_time_zone{};
  // A model response can only use names declared in its own request. Local
  // callers without an inference request use the live selection.
  std::optional<std::vector<std::string>> declared_tools{};

  bool operator==(const ToolBatchContext&) const = default;
};

[[nodiscard]] std::vector<std::string> DefaultToolNames(
    const std::optional<std::vector<std::string>>& settings);
[[nodiscard]] Status ValidateToolList(std::span<const std::string> entries);

struct ToolSelectionState {
  std::vector<std::string> active{};
  std::vector<std::string> promoted{};
  std::vector<std::string> removed{};
};

struct ToolSelectionOptions {
  bool no_tools{false};
  bool no_builtin_tools{false};
  std::optional<std::vector<std::string>> cli_tools{};
  std::vector<std::string> exclude_tools{};
  std::optional<std::vector<std::string>> settings_default_tools{};
  // Implicitly activates `codemode` (for example from `--codemode-mode only`)
  // unless disabled by `no_tools`, `no_builtin_tools`, `exclude_tools`, or an
  // explicit `-codemode` CLI modifier.
  bool implicit_activate_codemode{false};
};

// Returns the concise system-prompt one-line summary for a built-in tool name
// from the canonical `ToolSpec` table, or empty `string_view` if not built-in.
[[nodiscard]] std::string_view BuiltinToolPromptSnippet(
    std::string_view name) noexcept;

// Returns the system-prompt guideline bullets contributed by a built-in tool
// from the canonical `ToolSpec` table, or an empty span if not built-in or
// none are defined.
[[nodiscard]] std::span<const std::string_view> BuiltinToolPromptGuidelines(
    std::string_view name) noexcept;

// Conservatively strips provably side-effect-free leading
// `cd <workspace_root> &&` or `cd . &&` prefixes strictly for UI/log display.
// Never mutates the command executed by `<shell> -c`.
[[nodiscard]] std::string StripLeadingWorkspaceCdForDisplay(
    std::string_view command, std::string_view workspace_root);

enum class ToolErrorPresentation : std::uint8_t {
  kFrameworkPrefix = 0,  // PromptRun prepends "Error[<code>]: <msg>\n".
  kToolRenderedBody,     // Tool already rendered natural status in `content`.
};

struct ToolCallRequest {
  std::string id{};
  std::string name{};
  std::string arguments{};  // Raw JSON object text.
  bool operator==(const ToolCallRequest&) const = default;
};

struct ToolOutcome {
  std::string tool_call_id{};
  std::string name{};
  bool success{false};
  pike::ai::ToolEffect effect{pike::ai::ToolEffect::kUnknown};
  std::string content{};  // Normalized result text (diagnostic detail on fail).
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::optional<std::string> resolved_arguments_json{};
  std::optional<std::string> structured_json{};
  // What the session record keeps in place of `structured_json`. Set it when
  // the structured result repeats `content`.
  std::optional<std::string> record_details_json{};
  std::optional<std::string> spilled_output_path{};
  std::size_t raw_byte_size{0};
  pike::Error error{};  // Meaningful only when success == false.
  ToolErrorPresentation error_presentation{
      ToolErrorPresentation::kFrameworkPrefix};
  std::map<std::string, std::optional<std::string>> codemode_store_writes{};
};

struct DynamicToolResult {
  std::string content{};
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::optional<std::string> structured_json{};
  std::optional<std::string> record_details_json{};
  bool is_error{false};
  std::optional<pike::ai::ToolEffect> effect{};
};

struct DynamicTool {
  using CompletionCallback =
      std::move_only_function<void(pike::Result<DynamicToolResult>)>;

  pike::ai::ToolSchema schema{};
  ToolExposure exposure{ToolExposure::kDirect};
  std::optional<ToolNamespace> tool_namespace{};
  std::optional<std::string> mcp_server{};
  std::optional<std::string> mcp_tool_name{};
  bool read_only{false};
  std::optional<std::string> output_schema_json{};
  std::function<pike::AsyncOp(const ToolCallRequest&, CompletionCallback)>
      start{};
  // Set if a call can wait for the operator while it runs. Tells the observer
  // when that starts and stops, until the returned handle is released.
  std::function<std::shared_ptr<void>(const ToolCallRequest&,
                                      std::function<void(bool waiting)>)>
      watch_operator_wait{};
};

enum class ToolOutputStream : std::uint8_t { kStdout = 0, kStderr };

struct ToolOutputChunk {
  std::string tool_call_id{};
  std::string tool_name{};
  ToolOutputStream stream{ToolOutputStream::kStdout};
  std::string text{};
};

struct ToolProgressUpdate {
  std::string tool_call_id{};
  std::string tool_name{};
  std::string progress_json{};
  bool operator==(const ToolProgressUpdate&) const = default;
};

class ToolPipeline {
 public:
  enum class ExecutionPhase : std::uint8_t { kStarted = 0, kFinished };

  using ExecutionObserver =
      std::function<void(const ToolCallRequest&, ExecutionPhase)>;
  using OutputObserver = std::function<void(const ToolOutputChunk&)>;
  using ProgressObserver = std::function<void(const ToolProgressUpdate&)>;
  using ToolApprovalHandler =
      std::function<pike::Task<pike::Result<ToolApprovalDecision>>(
          ToolApprovalRequest, pike::CancelToken)>;
  struct Config {
    std::string workspace_root{};
    BashConfig bash{};
    CodemodeConfig codemode{};
    std::size_t max_output_bytes{1u << 20};
    std::size_t max_read_bytes{1u << 20};
    bool auto_resize_images{true};
    // Base directory for Output Spill files, stored per Session under
    // `<artifacts_dir>/<session_id>/<generated-id>.log` in private `0700`
    // directories as exclusive `0600` regular files named by Pike (never
    // derived from call IDs).
    std::string artifacts_dir{};
    std::size_t spillover_threshold_bytes{std::size_t{16} * 1024U};
    ToolSelectionOptions selection{};
    BashSessionEnv bash_session_env{};
    ExecutionPolicy execution_policy{};
    ToolApprovalHandler approval_handler{};
    ExecutionObserver observer{};
    OutputObserver output_observer{};
    ProgressObserver progress_observer{};
    pike::OffloadPool* offload_pool{nullptr};
  };

  ToolPipeline(pike::EventLoop& loop, Config config);
  ~ToolPipeline();
  ToolPipeline(const ToolPipeline&) = delete;
  ToolPipeline& operator=(const ToolPipeline&) = delete;
  ToolPipeline(ToolPipeline&&) = delete;
  ToolPipeline& operator=(ToolPipeline&&) = delete;

  using BatchCallback = std::move_only_function<void(std::vector<ToolOutcome>)>;

  [[nodiscard]] std::vector<pike::ai::ToolSchema> ToolSchemas() const;
  [[nodiscard]] std::string RenderCodemodeSection() const;
  [[nodiscard]] std::vector<std::string> ActiveToolNames() const;
  [[nodiscard]] std::vector<std::string> AllToolNames() const;

  void ApplyMcpAutoActivation(bool has_deferred_mcp,
                              bool auto_enable_codemode = false);
  void ReloadDefaultTools(std::optional<std::vector<std::string>> defaults);
  [[nodiscard]] std::vector<std::string> PromotedToolNames() const;
  void ResetToolSelection();
  void RestoreToolSelection(const ToolSelectionState& state);
  [[nodiscard]] bool ScriptOnlyMode() const;
  [[nodiscard]] bool CanReachTool(std::string_view name) const;
  // Suspend definitions during a refresh. Forget any missing names with
  // UnregisterTool once the new inventory is known.
  void SuspendTool(std::string_view name);

  [[nodiscard]] pike::OpId StartBatch(std::span<const ToolCallRequest> calls,
                                      ToolBatchContext context,
                                      BatchCallback on_complete);
  [[nodiscard]] pike::OpId StartBatch(std::span<const ToolCallRequest> calls,
                                      BatchCallback on_complete);

  // Coroutine-native batch execution with `CancelToken` propagation and RAII
  // destructor cancellation.
  [[nodiscard]] pike::Task<std::vector<ToolOutcome>> ExecuteBatch(
      std::span<const ToolCallRequest> calls, ToolBatchContext context = {},
      pike::CancelToken token = {});

  bool Cancel(pike::OpId batch_op);

  [[nodiscard]] Status RegisterTool(DynamicTool tool);
  bool UnregisterTool(std::string_view name);
  bool UpdateToolExposure(std::string_view name, ToolExposure exposure);
  [[nodiscard]] bool MayDeclareMcpTools(
      const McpServerDefinition& server) const;
  [[nodiscard]] bool HasTool(std::string_view name) const;

  void SetExecutionObserver(ExecutionObserver observer);
  void SetOutputObserver(OutputObserver observer);
  void SetProgressObserver(ProgressObserver observer);
  void SetApprovalHandler(ToolApprovalHandler handler);

  using PendingNamespacesProvider = std::function<std::vector<std::string>()>;
  using NamespaceReadyWaiter = std::function<pike::AsyncOp(
      std::string_view namespace_name,
      std::move_only_function<void(bool ready)> on_done)>;
  void SetPendingNamespaceHooks(PendingNamespacesProvider list_pending,
                                NamespaceReadyWaiter wait_ready);

  void SetExecutionPolicy(ExecutionPolicy policy);
  // Lifecycle Hook configuration for `pre_tool_use` gating and shared
  // per-session `HookRunner` (session-owned runner shares observer/Read Model
  // publication, cancellation, and shutdown across hook call sites).
  void SetHooksConfig(std::shared_ptr<const pike::config::HooksConfig> hooks);
  void SetHookRunner(std::shared_ptr<HookRunner> runner);
  void AddSessionGrants(std::span<const SessionGrant> grants);
  void ClearSessionGrants();
  [[nodiscard]] PolicyDisposition EvaluateApprovalRequest(
      const ToolApprovalRequest& request) const;

  // Re-roots the pipeline when the session's workspace changes (settings
  // reload, project trust, cross-cwd resume): re-canonicalizes
  // `workspace_root` with realpath exactly as construction does. An invalid
  // root fails later batches until a valid root is supplied.
  void UpdateWorkspaceRoot(std::string workspace_root);
  // Canonical workspace root resolved by construction or the latest
  // UpdateWorkspaceRoot (the raw value when it failed to resolve).
  [[nodiscard]] const std::string& WorkspaceRoot() const noexcept;
  // Base artifacts directory used for tool and Lifecycle Hook output/context
  // spills (from `Config::artifacts_dir`).
  [[nodiscard]] const std::string& ArtifactsDir() const noexcept;

  std::size_t CancelActive();

 private:
  friend void SetWorkerCommandForTests(ToolPipeline& pipeline,
                                       std::vector<std::string> argv);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
