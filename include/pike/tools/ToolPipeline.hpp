#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike {

class EventLoop;

}  // namespace pike

namespace pike::tools {

// Visibility policy governing whether a registered tool is declared directly
// to the model, deferred until discovered via `tool_search`, hidden, or
// model-only (GLOSSARY.md "Tool Exposure").
enum class ToolExposure : std::uint8_t {
  kDirect = 0,
  kDeferred,
  kHidden,
  kModelOnly,
};

// Namespace metadata for grouped tools (such as MCP servers), used by
// `tool_search` BM25 ranking.
struct ToolNamespace {
  std::string name{};
  std::vector<std::string> aliases{};
  std::string description{};
  std::string instructions{};
  bool operator==(const ToolNamespace&) const = default;
};

// Per-command session metadata injected exclusively into LLM-callable `bash`
// tool calls (PIKE_SESSION_ID, PIKE_SESSION_FILE, PIKE_MODEL,
// PIKE_REASONING_LEVEL, PIKE_PROVIDER), never into operator `!`/`!!` commands.
struct BashSessionEnv {
  std::string session_id{};
  std::string session_file{};
  std::string model{};
  std::string reasoning_level{};
  std::string provider{};
  bool operator==(const BashSessionEnv&) const = default;
};

// Immutable per-batch session context supplied to ToolPipeline::StartBatch()
// so consecutive or overlapping batches never share mutable pipeline state.
struct ToolBatchContext {
  // Optional per-command session env vars injected into LLM `bash` calls.
  // When unset, falls back to `ToolPipeline::Config::bash_session_env`.
  std::optional<BashSessionEnv> bash_session_env{};
  bool operator==(const ToolBatchContext&) const = default;
};

// Active tool selection policy derived from CLI flags (`--tools`,
// `--exclude-tools`, `--no-builtin-tools`, `--no-tools`) and `config.json`
// (`default_tools`).
struct ToolSelectionOptions {
  bool no_tools{false};
  bool no_builtin_tools{false};
  // Raw entries from `--tools` / `-t`: either an allowlist (exact names or `*`
  // patterns) or pure `+name`/`-name` deltas applied against defaults.
  std::optional<std::vector<std::string>> cli_tools{};
  // Denylist entries from `--exclude-tools` / `-xt` (exact names or `*`
  // patterns); applies to all tools including MCP tools.
  std::vector<std::string> exclude_tools{};
  // Raw entries from `config.json` `default_tools`.
  std::optional<std::vector<std::string>> settings_default_tools{};
};

// One tool invocation requested by the model. The Turn Engine reassembles
// these from the provider-neutral ToolCall stream events (see
// pike/ai/StreamEvent.hpp) and hands them to the pipeline.
struct ToolCallRequest {
  std::string id{};
  std::string name{};
  std::string arguments{};  // Raw JSON object text.
  bool operator==(const ToolCallRequest&) const = default;
};

// Normalized, model-facing result of one tool invocation. Every failure is a
// structured tool error outcome: it is fed back to the model and never
// aborts the turn.
struct ToolOutcome {
  std::string tool_call_id{};
  std::string name{};
  bool success{false};
  std::string content{};  // Normalized result text (diagnostic detail on fail).
  // Optional multimodal content blocks (text + image) for tools returning
  // images (e.g. `read` on image files, MCP image results).
  std::vector<pike::ai::ContentBlock> content_blocks{};
  // Optional JSON-serialized structured result (e.g. `read` image block, `bash`
  // output object, MCP CallToolResult).
  std::optional<std::string> structured_json{};
  pike::Error error{};  // Meaningful only when success == false.
};

// Completion payload for dynamic tools, supporting text, multimodal content
// blocks, structured JSON, and tool-declared errors (such as MCP tools and
// resource tools).
struct DynamicToolResult {
  std::string content{};
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::optional<std::string> structured_json{};
  bool is_error{false};
};

// A dynamically registered tool: the model-facing schema plus the non-blocking
// starter invoked during the Execute stage. This is how MCP-discovered tools
// join the same catalog and pipeline as the built-ins.
struct DynamicTool {
  using CompletionCallback =
      std::move_only_function<void(pike::Result<DynamicToolResult>)>;

  pike::ai::ToolSchema schema{};
  ToolExposure exposure{ToolExposure::kDirect};
  std::optional<ToolNamespace> tool_namespace{};
  bool read_only{false};
  std::optional<std::string> output_schema_json{};
  // Starts the tool asynchronously on the reactor thread without pumping
  // RunUntil. Must invoke `on_complete` exactly once (synchronously or on a
  // later reactor tick) with the normalized result or a structured failure.
  std::function<pike::AsyncOp(const ToolCallRequest&, CompletionCallback)>
      start{};
};

enum class ToolOutputStream : std::uint8_t { kStdout = 0, kStderr };

// Incremental output observed while a tool executes. `text` is the newly
// captured chunk, not the accumulated output; observers keep their own
// bounded preview.
struct ToolOutputChunk {
  std::string tool_call_id{};
  std::string tool_name{};
  ToolOutputStream stream{ToolOutputStream::kStdout};
  std::string text{};
};

// Executes the built-in tools (`read`, `write`, `edit`, `bash`, `grep`,
// `find`, `ls`, `tool_search`) and dynamically registered (MCP) tools through
// the five-stage Tool Pipeline:
//
//   Validate   - parse arguments against the tool's Wire Struct (or JSON
//                object for dynamic tools).
//   Authorize  - resolve file/search paths relative to `cwd` with `~`
//                expansion and symlink-aware canonicalization; preserve
//                regular-file and inode-identity checks for `read`, `write`,
//                and `edit`.
//   Schedule   - split the batch into concurrent read-only groups and a serial
//                lane.
//   Execute    - run lanes asynchronously on the single-threaded EventLoop.
//   Normalize  - project every result back to a ToolOutcome in original
//                request order, including multimodal ImageBlocks.
class ToolPipeline {
 public:
  enum class ExecutionPhase : std::uint8_t { kStarted = 0, kFinished };

  using ExecutionObserver =
      std::function<void(const ToolCallRequest&, ExecutionPhase)>;
  using OutputObserver = std::function<void(const ToolOutputChunk&)>;
  // Invoked synchronously when `tool_search` promotes deferred tools into the
  // active declared set.
  using ToolsActivatedObserver =
      std::function<void(std::vector<pike::ai::ToolSchema>)>;

  struct Config {
    // Working directory against which relative paths and bash cwd resolve.
    // Must name an existing directory (canonicalized).
    std::string workspace_root{};
    // Default ceiling for one bash invocation when `timeout` is omitted.
    std::chrono::milliseconds bash_default_timeout{30000};
    // Per-stream capture cap for bash output.
    std::size_t max_output_bytes{1u << 20};
    // Maximum bytes read returns.
    std::size_t max_read_bytes{1u << 20};
    // Tool selection options (defaults: read, bash, edit, write).
    ToolSelectionOptions selection{};
    // Optional explicit active tool list override (empty uses `selection`).
    std::vector<std::string> initial_active_tools{};
    // Optional per-command session env vars injected into LLM `bash` calls.
    BashSessionEnv bash_session_env{};
    // Optional execution progress observer; empty disables notifications.
    ExecutionObserver observer{};
    // Optional incremental output observer (stdout/stderr tails).
    OutputObserver output_observer{};
    // Optional callback invoked when `tool_search` activates deferred tools.
    ToolsActivatedObserver tools_activated_observer{};
  };

  ToolPipeline(pike::EventLoop& loop, Config config);
  ~ToolPipeline();
  ToolPipeline(const ToolPipeline&) = delete;
  ToolPipeline& operator=(const ToolPipeline&) = delete;
  ToolPipeline(ToolPipeline&&) = delete;
  ToolPipeline& operator=(ToolPipeline&&) = delete;

  using BatchCallback = std::move_only_function<void(std::vector<ToolOutcome>)>;

  // JSON-Schema descriptors of the active model-declared tools, advertised to
  // the model through InferenceRequest::tools.
  [[nodiscard]] std::vector<pike::ai::ToolSchema> ToolSchemas() const;

  // Names of all currently active model-declared tools.
  [[nodiscard]] std::vector<std::string> ActiveToolNames() const;

  // Names of all registered tools (built-in + dynamic).
  [[nodiscard]] std::vector<std::string> AllToolNames() const;

  // Replaces the active tool set with the valid registered tool names in
  // `names` (preserving order and deduplicating).
  void SetActiveTools(std::vector<std::string> names);

  // Activates additional registered tools not already in the active set and
  // returns the newly activated ToolSchemas.
  std::vector<pike::ai::ToolSchema> ActivateTools(
      std::span<const std::string> names);

  // Synchronizes the set of `tool_search`-promoted tools to match `names`
  // (removing any previously promoted tool absent from `names`, and activating
  // newly present registered tools without firing `tools_activated_observer`).
  void SyncPromotedTools(std::span<const std::string> names);

  // Applies CLI/config tool selection rules (`--tools`, `--exclude-tools`,
  // `--no-builtin-tools`, `--no-tools`, `default_tools`) to the active tool
  // set.
  void ConfigureToolSelection(const ToolSelectionOptions& options);

  // Activates `tool_search` automatically when deferred MCP tools are
  // registered (respecting `--exclude-tools` and `--no-tools`).
  void ApplyMcpAutoActivation(bool has_deferred_mcp);

  // Starts all five stages over one batch asynchronously on the EventLoop
  // without blocking, using an explicit immutable per-batch context. Returns a
  // non-zero OpId completed when the batch finishes; `on_complete` is invoked
  // exactly once with outcomes in the original request order, one per request,
  // including failures.
  [[nodiscard]] pike::OpId StartBatch(std::span<const ToolCallRequest> calls,
                                      ToolBatchContext context,
                                      BatchCallback on_complete);

  // Convenience overload forwarding a default ToolBatchContext{}.
  [[nodiscard]] pike::OpId StartBatch(std::span<const ToolCallRequest> calls,
                                      BatchCallback on_complete);

  // Cancels a specific in-flight batch started by StartBatch(). Returns true
  // if the batch was active and cancellation was triggered.
  bool Cancel(pike::OpId batch_op);

  // ---- Dynamic tool catalog ----
  // Registers a tool discovered at runtime (e.g. from an MCP server).
  // kInvalidArgument when the name/start/schema is empty or the schema is
  // not a JSON object; kAlreadyExists when the name shadows a built-in or an
  // already registered dynamic tool.
  [[nodiscard]] Status RegisterTool(DynamicTool tool);
  // Returns false when no dynamic tool with this name is registered.
  bool UnregisterTool(std::string_view name);
  // Updates the exposure of a registered dynamic tool and synchronizes its
  // membership in the active set.
  bool UpdateToolExposure(std::string_view name, ToolExposure exposure);
  [[nodiscard]] bool HasTool(std::string_view name) const;

  // Replaces runtime context hooks.
  void SetExecutionObserver(ExecutionObserver observer);
  void SetOutputObserver(OutputObserver observer);
  void SetToolsActivatedObserver(ToolsActivatedObserver observer);

  // Cancels all in-flight tool work (active batches, bash/grep/find
  // subprocesses, and direct MCP requests) on the current reactor tick.
  // Returns the number of cancelled operations.
  std::size_t CancelActive();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
