#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

// Optional first-line `// @options: {"max_output_tokens": N, "timeout_ms": M}`
// parsed from raw Codemode JavaScript source (matching pi's source.ts).
struct CodemodeSourceOptions {
  std::optional<std::size_t> max_output_tokens{};
  std::optional<std::uint64_t> timeout_ms{};
  bool operator==(const CodemodeSourceOptions&) const = default;
};

struct ParsedCodemodeSource {
  // Script with the @options line replaced by a blank line so line numbers
  // match the original input.
  std::string code{};
  CodemodeSourceOptions options{};
  bool operator==(const ParsedCodemodeSource&) const = default;
};

// Splits and validates an optional leading `// @options: {...}` directive from
// raw JavaScript source. Rejects empty input, misplaced `@options` lines,
// invalid JSON, unknown keys, and out-of-range values.
[[nodiscard]] pike::Result<ParsedCodemodeSource> ParseCodemodeSource(
    std::string_view raw_source);

// One host-tool invocation requested by guest JavaScript. `arguments` is the
// JSON object text produced by JSON.stringify for the guest's argument value.
struct CodemodeHostCall {
  std::string name{};
  std::string arguments{};
};

// Normalized result of one host-tool invocation. When `has_structured_json` is
// true (for tools declaring an output schema such as `read` image blocks,
// `bash`, MCP tools, and resource tools), the guest promise resolves to the
// parsed JSON value even when `success` is false (matching pi's toScriptValue).
// Otherwise failures reject with an Error carrying `message`, `code`, and
// `content`.
struct CodemodeHostOutcome {
  bool success{false};
  std::string content{};
  std::string structured_json{};
  bool has_structured_json{false};
  pike::Error error{};
};

// Handle for one asynchronous host invocation started on the reactor.
// `cancel` (when set) stops the in-flight work; implementations may report the
// cancellation through the completion callback later. Completion callbacks
// must run on the reactor thread and must be safe to call after the sandbox
// run has already returned (for example after a timeout cancel).
struct CodemodeHostOperation {
  pike::OpId op{0};
  std::move_only_function<void()> cancel{};
};

using CodemodeHostCallback = std::move_only_function<void(CodemodeHostOutcome)>;

// Starts an asynchronous host call on the reactor. The invoker must invoke
// `complete` exactly once, possibly synchronously, when the call resolves.
// The returned operation identifies the reactor op for nested pumping.
using CodemodeHostInvoker = std::function<CodemodeHostOperation(
    const CodemodeHostCall&, CodemodeHostCallback)>;

// Tool metadata exposed inside the sandbox (`tools.*`, `ALL_TOOLS`,
// `searchTools()`, `describeTool()`, `describeNamespace()`).
struct CodemodeToolDescriptor {
  std::string name{};
  std::string js_name{};
  std::string description{};
  std::string declaration{};
  std::string parameters_json{};
  std::string namespace_name{};
  std::string namespace_description{};
  std::string namespace_instructions{};
  std::vector<std::string> namespace_aliases{};
  bool has_output_schema{false};
};

// Optional host bridge for `models.*` inside Codemode scripts when the local
// Model Gateway advertises classifier or image-generation models.
struct CodemodeModelBridge {
  std::vector<pike::ai::ModelInfo> models{};
  // Async `models.classify(model, context)` -> JSON string result.
  std::function<CodemodeHostOperation(
      std::string_view provider, std::string_view model_id,
      std::string_view context_json, CodemodeHostCallback on_complete)>
      classify{};
  // Async `models.generateImages(model, context)` -> JSON string result.
  std::function<CodemodeHostOperation(
      std::string_view provider, std::string_view model_id,
      std::string_view context_json, CodemodeHostCallback on_complete)>
      generate_images{};
};

struct CodemodeOutputItem {
  enum class Kind : std::uint8_t { kText = 0, kConsole, kImage };
  Kind kind{Kind::kText};
  std::string text{};
  std::string image_data{};
  std::string image_mime_type{};
  bool operator==(const CodemodeOutputItem&) const = default;
};

struct CodemodeStoreWrites {
  // Ordered (key, raw_json_value) writes performed via `store(key, value)`.
  std::vector<std::pair<std::string, std::string>> set_json{};
  // Keys deleted via `store(key, undefined)`.
  std::vector<std::string> deleted_keys{};

  [[nodiscard]] bool Empty() const noexcept {
    return set_json.empty() && deleted_keys.empty();
  }
  bool operator==(const CodemodeStoreWrites&) const = default;
};

struct CodemodeSandboxConfig {
  // QuickJS allocation ceiling. 0 means unlimited (not recommended).
  std::size_t memory_limit_bytes{64u << 20};
  // QuickJS C-stack ceiling for guest recursion.
  std::size_t max_stack_size_bytes{512u << 10};
  // Default wall-clock budget for one script; a Run() override wins.
  std::chrono::milliseconds wall_clock_timeout{30000};
  // Bridge to the workspace and MCP tools. Guest `tools.*` calls fail
  // deterministically when this is empty.
  CodemodeHostInvoker host_invoker{};
};

struct CodemodeRunInput {
  std::string_view script{};
  std::chrono::milliseconds timeout{};
  std::vector<CodemodeToolDescriptor> tools{};
  // Branch-scoped initial JSON object mapping keys -> raw JSON values.
  std::string initial_store_json{"{}"};
  // Optional `models.*` runtime when classifier or image models are available.
  std::optional<CodemodeModelBridge> models{};
};

struct CodemodeResult {
  // Completion value: strings verbatim, other JSON-serializable values as
  // JSON, and empty when undefined.
  std::string value{};
  bool has_value{false};
  // Output items emitted via `text()`, `image()`, and `console.*` in order.
  std::vector<CodemodeOutputItem> output{};
  // Branch-scoped `store()` mutations committed on successful exit.
  CodemodeStoreWrites store_writes{};
  // Number of host tool calls observed by the bridge.
  std::size_t host_calls{0};
};

// Embedded QuickJS-ng Codemode sandbox (docs/adr/0002, ADR-0008, ADR-0012).
//
// Guest programs run on the reactor thread with full pi sandbox globals:
//   - `tools.<name>(args)` / `tools.call(name, args)` (built-in + MCP tools)
//   - `ALL_TOOLS`, `searchTools()`, `describeTool()`, `describeNamespace()`
//   - `text()`, `image()`, `console.*`, `exit()`
//   - branch-scoped synchronous `store(key, value)` / `load(key)`
//   - optional `models.*` forwarding for classifier / image models
//
// Synchronous guest `await` / `Promise.allSettled` is driven by a bounded
// nested EventLoop::RunUntil pump, never by threads. Memory and wall-clock
// ceilings are enforced by QuickJS itself and surface as
// kSandboxMemoryLimit / kSandboxTimeout.
//
// quickjs.h is deliberately confined to src/tools/CodemodeSandbox.cpp.
class CodemodeSandbox {
 public:
  CodemodeSandbox(pike::EventLoop& loop, CodemodeSandboxConfig config);
  ~CodemodeSandbox();
  CodemodeSandbox(const CodemodeSandbox&) = delete;
  CodemodeSandbox& operator=(const CodemodeSandbox&) = delete;
  CodemodeSandbox(CodemodeSandbox&&) = delete;
  CodemodeSandbox& operator=(CodemodeSandbox&&) = delete;

  [[nodiscard]] pike::Result<CodemodeResult> Run(const CodemodeRunInput& input);

  // Convenience overload for standalone sandbox runs without custom metadata.
  [[nodiscard]] pike::Result<CodemodeResult> Run(
      std::string_view script, std::chrono::milliseconds timeout = {});

  // Cancels an in-flight Run() immediately on the current reactor tick: sets
  // the QuickJS interrupt flag, cancels all pending nested host calls, and
  // wakes any active host-call RunUntil pump so Run() returns kCancelled.
  // Returns true if a run was active and cancellation was triggered.
  bool CancelActive();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
