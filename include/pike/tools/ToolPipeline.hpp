#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace pike {

class EventLoop;

}  // namespace pike

namespace pike::tools {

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
  std::string
      content{};  // Normalized result text (diagnostic detail on failure).
  pike::Error error{};  // Meaningful only when success == false.
};

// Handle for an in-flight asynchronous tool operation (such as a dynamic MCP
// tool). Calling `cancel` (when set) aborts the operation on the current
// reactor tick; its completion callback resolves with ErrorCode::kCancelled.
struct AsyncToolOp {
  pike::OpId op{0};
  std::function<void()> cancel{};
};

// A dynamically registered tool: the model-facing schema plus the non-blocking
// starter invoked during the Execute stage. This is how MCP-discovered tools
// join the same catalog and pipeline as the built-ins (ADR-0012).
struct DynamicTool {
  using CompletionCallback = std::function<void(pike::Result<std::string>)>;

  pike::ai::ToolSchema schema{};
  // Starts the tool asynchronously on the reactor thread without pumping
  // RunUntil. Must invoke `on_complete` exactly once (synchronously or on a
  // later reactor tick) with the normalized content for the model or a
  // structured failure.
  std::function<AsyncToolOp(const ToolCallRequest&, CompletionCallback)>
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

// Executes the built-in workspace tools (`read`, `write`, `edit`, `bash`,
// `codemode`) through the five-stage Tool Pipeline:
//
//   Validate   - parse the arguments JSON and check required fields and
//                types per tool. Unknown fields, missing required fields,
//                unknown tool names, and invalid values become
//                kToolValidationFailed outcomes here.
//   Authorize  - resolve file-tool paths against the workspace root with
//                symlink-aware canonicalization; paths escaping the workspace
//                are rejected (kInvalidArgument). Existing non-regular file
//                targets are rejected here, and a regular target's device and
//                inode identity is recorded for execution-time revalidation.
//   Schedule   - split the batch into read-only groups and a serial lane.
//                Read-only tools are dispatched concurrently through reactor
//                operations within their group; mutating and shell tools keep
//                strict request order. A read group runs at its position in
//                the request stream, so reads observe every mutation
//                requested before them. `codemode` occupies the serial lane;
//                the host calls one script issues through a single nested pump
//                reproduce the same contract, so a shell command still sees
//                the workspace as of its guest request position.
//   Execute    - run the scheduled lanes asynchronously on the reactor thread
//                without pumping RunUntil (ADR-0012). bash runs through
//                ProcDriver; read streams through reactor-scheduled chunk
//                reads; dynamic (MCP) tools run through DynamicTool::start;
//                codemode runs via a 0 ms reactor step so StartBatch returns
//                immediately; write/edit run against the workspace. File opens
//                are non-blocking, re-check that the opened inode is a regular
//                file, and compare its device/inode with the authorized
//                identity before reading, truncating, or writing. edit matches
//                every edits[].oldText against the original content, rejects a
//                non-unique or overlapping range, and writes only after every
//                edit has matched, so a failed call never leaves a partial
//                result on disk.
//   Normalize  - project every result back to a ToolOutcome in the original
//                request order, success or failure.
//
// Single-threaded determinism (ADR-0001): all work happens on the reactor
// thread; "concurrent" means overlapping reactor-scheduled operations, never
// threads.
//
// Dynamically registered tools (DynamicTool) participate in the same stages:
// a JSON-object argument check, the serial lane, the shared execution
// observer, and ToolOutcome normalization.
class ToolPipeline {
 public:
  enum class ExecutionPhase : std::uint8_t { kStarted = 0, kFinished };

  // Observation hook for live tool progress (frontends/ReadModel) and for
  // deterministic scheduling assertions in tests. Invoked synchronously on
  // the reactor thread when a validated call starts and finishes executing.
  using ExecutionObserver =
      std::function<void(const ToolCallRequest&, ExecutionPhase)>;
  using OutputObserver = std::function<void(const ToolOutputChunk&)>;

  struct Config {
    // Tools execute inside this directory; relative paths and the bash cwd
    // resolve against it. Must name an existing directory (canonicalized).
    std::string workspace_root{};
    // Default ceiling for one bash invocation; a per-call timeout_ms wins.
    std::chrono::milliseconds bash_default_timeout{30000};
    // Per-stream capture cap for bash output.
    std::size_t max_output_bytes{1u << 20};
    // Maximum bytes read returns.
    std::size_t max_read_bytes{1u << 20};
    // QuickJS guest allocation ceiling for the codemode tool.
    std::size_t codemode_memory_limit_bytes{64u << 20};
    // Maximum bytes of the codemode tool's returned value handed back to the
    // model. Larger guest completion values are head-truncated at this cap
    // and carry the same deterministic "[output truncated]" marker as bash
    // output, so the guest can never hand the provider an unbounded result.
    std::size_t codemode_max_output_bytes{1u << 20};
    // Default codemode wall-clock budget; a per-call timeout_ms wins.
    std::chrono::milliseconds codemode_default_timeout{30000};
    // Optional execution progress observer; empty disables notifications.
    ExecutionObserver observer{};
    // Optional incremental output observer (stdout/stderr tails).
    OutputObserver output_observer{};
  };

  ToolPipeline(pike::EventLoop& loop, Config config);
  ~ToolPipeline();
  ToolPipeline(const ToolPipeline&) = delete;
  ToolPipeline& operator=(const ToolPipeline&) = delete;
  ToolPipeline(ToolPipeline&&) = delete;
  ToolPipeline& operator=(ToolPipeline&&) = delete;

  using BatchCallback = std::function<void(std::vector<ToolOutcome>)>;

  // JSON-Schema descriptors of the built-in and dynamically registered tools,
  // advertised to the model through InferenceRequest::tools.
  [[nodiscard]] std::vector<pike::ai::ToolSchema> ToolSchemas() const;

  // Starts all five stages over one batch asynchronously on the EventLoop
  // without blocking. Returns a non-zero OpId completed when the batch
  // finishes; `on_complete` is invoked exactly once with outcomes in the
  // original request order, one per request, including failures.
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
  [[nodiscard]] bool HasTool(std::string_view name) const;

  // Replaces the execution/output observation hooks (used by the Session
  // Coordinator to project live tool state into the Read Model). Passing an
  // empty callback disables that notification.
  void SetExecutionObserver(ExecutionObserver observer);
  void SetOutputObserver(OutputObserver observer);

  // Cancels all in-flight tool work (active batches, bash subprocesses,
  // CodemodeSandbox scripts + pending nested host calls, and direct MCP
  // requests) on the current reactor tick. Returns the number of cancelled
  // operations.
  std::size_t CancelActive();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
