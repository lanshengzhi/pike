#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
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
  std::string content{};  // Normalized result text (diagnostic detail on failure).
  pike::Error error{};    // Meaningful only when success == false.
};

// Executes the built-in workspace tools (`read_file`, `write_file`,
// `edit_file`, `bash`) through the five-stage Tool Pipeline:
//
//   Validate   - parse the arguments JSON and check required fields and
//                types per tool. Unknown tool names and invalid arguments
//                become kToolValidationFailed outcomes here.
//   Authorize  - resolve file-tool paths against the workspace root; paths
//                escaping the workspace are rejected (kInvalidArgument).
//   Schedule   - split the batch into read-only groups and a serial lane.
//                Read-only tools are scheduled concurrently within their
//                group; mutating and shell tools keep strict request order.
//                A read group runs at its position in the request stream, so
//                reads observe every mutation requested before them.
//   Execute    - run the scheduled lanes on the reactor thread. bash runs
//                asynchronously through the ProcDriver and is pumped to
//                completion with EventLoop::RunUntil; local file tools run
//                synchronously against the workspace.
//   Normalize  - project every result back to a ToolOutcome in the original
//                request order, success or failure.
//
// Single-threaded determinism (ADR-0001): all work happens on the reactor
// thread; "concurrent" describes conservative scheduling, never threads.
class ToolPipeline {
 public:
  struct Config {
    // Tools execute inside this directory; relative paths and the bash cwd
    // resolve against it. Must name an existing directory (canonicalized).
    std::string workspace_root{};
    // Default ceiling for one bash invocation; a per-call timeout_ms wins.
    std::chrono::milliseconds bash_default_timeout{30000};
    // Per-stream capture cap for bash output.
    std::size_t max_output_bytes{1u << 20};
    // Maximum bytes read_file returns.
    std::size_t max_read_bytes{1u << 20};
  };

  ToolPipeline(pike::EventLoop& loop, Config config);
  ~ToolPipeline();
  ToolPipeline(const ToolPipeline&) = delete;
  ToolPipeline& operator=(const ToolPipeline&) = delete;
  ToolPipeline(ToolPipeline&&) = delete;
  ToolPipeline& operator=(ToolPipeline&&) = delete;

  // JSON-Schema descriptors of the built-in tools, advertised to the model
  // through InferenceRequest::tools.
  [[nodiscard]] std::vector<pike::ai::ToolSchema> ToolSchemas() const;

  // Runs all five stages over one batch. The returned outcomes are always in
  // the original request order, one per request, including failures.
  [[nodiscard]] std::vector<ToolOutcome> Execute(
      std::span<const ToolCallRequest> calls);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
