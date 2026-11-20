#pragma once

#include "pike/ai/InferenceRequest.hpp"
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

// A dynamically registered tool: the model-facing schema plus the handler run
// during the Execute stage. This is how MCP-discovered tools join the same
// catalog and pipeline as the built-ins.
struct DynamicTool {
  pike::ai::ToolSchema schema{};
  // Runs synchronously on the reactor thread and may pump the reactor (an MCP
  // stdio round trip does); it must resolve within its own deadline. The
  // returned text is the normalized content for the model; a failure becomes
  // a structured ToolOutcome and never aborts the batch.
  std::function<pike::Result<std::string>(const ToolCallRequest&)> handler{};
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
//   Execute    - run the scheduled lanes on the reactor thread. bash runs
//                asynchronously through the ProcDriver and is pumped to
//                completion with EventLoop::RunUntil; read streams through
//                reactor-scheduled chunk reads; the remaining local file tools
//                run synchronously against the workspace. File opens are
//                non-blocking, re-check that the opened inode is a regular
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

  // JSON-Schema descriptors of the built-in and dynamically registered tools,
  // advertised to the model through InferenceRequest::tools.
  [[nodiscard]] std::vector<pike::ai::ToolSchema> ToolSchemas() const;

  // Runs all five stages over one batch. The returned outcomes are always in
  // the original request order, one per request, including failures.
  [[nodiscard]] std::vector<ToolOutcome> Execute(
      std::span<const ToolCallRequest> calls);

  // ---- Dynamic tool catalog ----
  // Registers a tool discovered at runtime (e.g. from an MCP server).
  // kInvalidArgument when the name/handler/schema is empty or the schema is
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

  // Cancels in-flight tool work (currently the active bash child) after an
  // interrupt request. Returns the number of cancelled operations.
  std::size_t CancelActive();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
