#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike {

class EventLoop;

}  // namespace pike

namespace pike::tools {

enum class ToolExposure : std::uint8_t {
  kDirect = 0,
  kDeferred,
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
  bool operator==(const BashSessionEnv&) const = default;
};

struct BashExecutionPolicyRequest {
  std::string raw_command{};
  std::string display_command{};
  std::string workspace_root{};
  std::string shell_executable{};
  bool background_requested{false};
  std::optional<std::uint64_t> foreground_timeout_ms{};
  std::optional<std::uint64_t> background_hard_timeout_ms{};
  bool operator==(const BashExecutionPolicyRequest&) const = default;
};

struct BashExecutionPolicyDecision {
  bool allowed{true};
  std::string deny_reason{};
  bool operator==(const BashExecutionPolicyDecision&) const = default;
};

// Injectable pre-execution authorization and confinement seam evaluated before
// spawning a `bash` Command Execution. Empty defaults to unrestricted workspace
// execution.
using BashExecutionPolicy = std::function<BashExecutionPolicyDecision(
    const BashExecutionPolicyRequest&)>;

struct ReadImagePayload {
  std::string mime_type{};
  std::uint32_t width{0};
  std::uint32_t height{0};
  std::vector<std::byte> bytes{};
};

// Optional host-injected image processing hook invoked on structurally
// validated image bytes before enforcing the 3.75 MiB / 8,000 px caps.
using ReadImageProcessor = std::function<pike::Result<ReadImagePayload>(
    ReadImagePayload, std::uint64_t, std::uint32_t)>;

struct ToolBatchContext {
  std::optional<BashSessionEnv> bash_session_env{};
  bool supports_image_input{false};
  std::optional<std::string> confined_read_root{};
  std::shared_ptr<const ReadImageProcessor> read_image_processor{};

  bool operator==(const ToolBatchContext&) const = default;
};

struct ToolSelectionOptions {
  bool no_tools{false};
  bool no_builtin_tools{false};
  std::optional<std::vector<std::string>> cli_tools{};
  std::vector<std::string> exclude_tools{};
  std::optional<std::vector<std::string>> settings_default_tools{};
};

// Resolves a `config.json` `default_tools` entry list against the canonical
// built-in `ToolSpec` table (expanding modifier-only lists like `["+mcp__x"]`
// against the default-active built-in tools).
[[nodiscard]] std::vector<std::string> ResolveDefaultTools(
    const std::vector<std::string>& entries,
    bool background_tasks_enabled = false);

// Returns the concise system-prompt one-line summary for a built-in tool name
// from the canonical `ToolSpec` table, or empty `string_view` if not built-in.
[[nodiscard]] std::string_view BuiltinToolPromptSnippet(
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
  std::string content{};  // Normalized result text (diagnostic detail on fail).
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::optional<std::string> structured_json{};
  std::optional<std::string> spilled_output_path{};
  std::size_t raw_byte_size{0};
  pike::Error error{};  // Meaningful only when success == false.
  ToolErrorPresentation error_presentation{
      ToolErrorPresentation::kFrameworkPrefix};
};

struct DynamicToolResult {
  std::string content{};
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::optional<std::string> structured_json{};
  bool is_error{false};
};

struct DynamicTool {
  using CompletionCallback =
      std::move_only_function<void(pike::Result<DynamicToolResult>)>;

  pike::ai::ToolSchema schema{};
  ToolExposure exposure{ToolExposure::kDirect};
  std::optional<ToolNamespace> tool_namespace{};
  bool read_only{false};
  std::optional<std::string> output_schema_json{};
  std::function<pike::AsyncOp(const ToolCallRequest&, CompletionCallback)>
      start{};
};

enum class ToolOutputStream : std::uint8_t { kStdout = 0, kStderr };

struct ToolOutputChunk {
  std::string tool_call_id{};
  std::string tool_name{};
  ToolOutputStream stream{ToolOutputStream::kStdout};
  std::string text{};
};

// Read-only snapshot of an active or terminated session-scoped Background Job.
struct BackgroundJobSnapshot {
  std::string job_id{};
  std::string tool_call_id{};
  std::string display_command{};
  std::uint64_t started_ms{0};
  std::optional<std::string> spill_path{};
  bool running{true};
  bool auto_backgrounded{false};
  bool operator==(const BackgroundJobSnapshot&) const = default;
};

// Terminal completion payload emitted by `BackgroundJobRegistry` to the owning
// session observer when a detached Background Job finishes or is stopped.
struct BackgroundJobCompleted {
  std::string job_id{};
  std::string tool_call_id{};
  std::string display_command{};
  std::string execution_stop{};
  std::optional<int> exit_code{};
  std::optional<int> signal{};
  std::optional<std::string> signal_name{};
  std::uint64_t wall_time_ms{0};
  bool success{false};
  bool truncated{false};
  bool binary{false};
  bool orphaned_processes_killed{false};
  bool stopped_by_request{false};
  std::string rendered_output{};
  std::optional<std::string> spill_path{};
  std::optional<std::string> details_json{};
};

class ToolPipeline {
 public:
  enum class ExecutionPhase : std::uint8_t { kStarted = 0, kFinished };

  using ExecutionObserver =
      std::function<void(const ToolCallRequest&, ExecutionPhase)>;
  using OutputObserver = std::function<void(const ToolOutputChunk&)>;
  using ToolsActivatedObserver =
      std::function<void(std::vector<pike::ai::ToolSchema>)>;
  using BackgroundJobStartedObserver =
      std::function<void(const BackgroundJobSnapshot&)>;
  using BackgroundJobCompletedObserver =
      std::function<void(const BackgroundJobCompleted&)>;

  struct Config {
    std::string workspace_root{};
    // Effective foreground timeout for bash calls that pass no explicit
    // `timeout`. Defaults to 120s; zero explicitly disables the default.
    std::chrono::milliseconds bash_default_timeout{std::chrono::seconds{120}};
    // Configurable upper ceiling for foreground `bash` `timeout` values;
    // larger requests clamp silently with a disclosure notice.
    std::chrono::milliseconds bash_max_foreground_timeout{
        std::chrono::seconds{1800}};
    // Uniform process-group SIGTERM -> SIGKILL grace window for `bash`
    // timeouts and operator interrupts.
    std::chrono::milliseconds bash_termination_grace{
        std::chrono::milliseconds{2000}};
    // Maximum time an operator-interrupted foreground `bash` call waits for
    // graceful exit output before settling as `Aborted` with partial output
    // while `ProcDriver` finishes reaping asynchronously.
    std::chrono::milliseconds bash_interrupt_settle_wait{
        std::chrono::milliseconds{500}};
    // Post-`pidfd`-exit pipe drain window before killing surviving
    // pipe-holding descendants and classifying the run as `OrphanedPipe`.
    std::chrono::milliseconds bash_orphan_pipe_drain{
        std::chrono::milliseconds{200}};
    // Gates advertisement and acceptance of `bash`'s `background` parameter
    // and the companion `bash_stop` tool.
    bool background_tasks_enabled{false};
    // Initial observation window for explicit `background: true` commands;
    // processes finishing within this window return synchronously with no job.
    std::chrono::milliseconds bash_background_launch_window{
        std::chrono::milliseconds{2000}};
    // Optional hard-kill deadline ceiling for detached background jobs (0 =
    // unlimited, letting long builds run to completion).
    std::chrono::milliseconds bash_background_max_timeout{0};
    // Maximum concurrent running background jobs per session.
    std::size_t max_background_jobs{32U};
    // Optional shell executable override for `bash` (empty = auto-resolve
    // `/bin/bash` -> `PATH` `bash` -> `/bin/sh`).
    std::string bash_shell{};
    // Injectable pre-execution authorization policy evaluated before spawning
    // a `bash` subprocess. Empty defaults to unrestricted workspace execution.
    BashExecutionPolicy bash_execution_policy{};
    // Bash inline output budget (`Read Budget`-aligned defaults).
    std::uint64_t bash_max_output_lines{2000U};
    std::uint64_t bash_max_output_chars{50'000U};
    std::uint64_t bash_max_output_est_tokens{12'500U};
    std::uint64_t bash_per_line_cap{2000U};
    // Disk-driven rolling spill compaction thresholds (never kills child).
    std::uint64_t bash_spill_compact_watermark_bytes{std::uint64_t{32} * 1024U *
                                                     1024U};
    std::uint64_t bash_spill_head_bytes{std::uint64_t{3} * 1024U * 1024U};
    std::uint64_t bash_spill_tail_bytes{std::uint64_t{13} * 1024U * 1024U};
    std::size_t max_output_bytes{1u << 20};
    std::size_t max_read_bytes{1u << 20};
    std::string artifacts_dir{};
    std::size_t spillover_threshold_bytes{std::size_t{16} * 1024U};
    ToolSelectionOptions selection{};
    std::vector<std::string> initial_active_tools{};
    BashSessionEnv bash_session_env{};
    ExecutionObserver observer{};
    OutputObserver output_observer{};
    ToolsActivatedObserver tools_activated_observer{};
    BackgroundJobStartedObserver background_job_started_observer{};
    BackgroundJobCompletedObserver background_job_completed_observer{};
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
  [[nodiscard]] std::vector<std::string> ActiveToolNames() const;
  [[nodiscard]] std::vector<std::string> AllToolNames() const;

  void SetActiveTools(std::vector<std::string> names);
  std::vector<pike::ai::ToolSchema> ActivateTools(
      std::span<const std::string> names);
  void SyncPromotedTools(std::span<const std::string> names);
  void ConfigureToolSelection(const ToolSelectionOptions& options);
  void ApplyMcpAutoActivation(bool has_deferred_mcp);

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
  [[nodiscard]] bool HasTool(std::string_view name) const;

  void SetExecutionObserver(ExecutionObserver observer);
  void SetOutputObserver(OutputObserver observer);
  void SetToolsActivatedObserver(ToolsActivatedObserver observer);
  void SetBackgroundJobStartedObserver(BackgroundJobStartedObserver observer);
  void SetBackgroundJobCompletedObserver(
      BackgroundJobCompletedObserver observer);

  [[nodiscard]] bool HasActiveBackgroundJobs() const;
  [[nodiscard]] std::vector<BackgroundJobSnapshot> ActiveBackgroundJobs() const;
  [[nodiscard]] pike::Task<pike::Result<BackgroundJobCompleted>>
  StopBackgroundJob(std::string job_id);
  [[nodiscard]] pike::Task<std::vector<BackgroundJobCompleted>>
  StopAllBackgroundJobs();
  // Immediately terminates all remaining session background jobs, suppresses
  // late completion observers, optionally resets monotonic job IDs (`bg_1`),
  // and returns snapshots of the jobs that were running when terminated.
  [[nodiscard]] std::vector<BackgroundJobSnapshot>
  TerminateAllBackgroundJobsForTeardown(bool reset_ids = true);

  // Re-roots the pipeline when the session's workspace changes (settings
  // reload, project trust, cross-cwd resume): re-canonicalizes
  // `workspace_root` with realpath exactly as construction does. An invalid
  // root fails later batches until a valid root is supplied.
  void UpdateWorkspaceRoot(std::string workspace_root);
  // Canonical workspace root resolved by construction or the latest
  // UpdateWorkspaceRoot (the raw value when it failed to resolve).
  [[nodiscard]] const std::string& WorkspaceRoot() const noexcept;

  std::size_t CancelActive();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
