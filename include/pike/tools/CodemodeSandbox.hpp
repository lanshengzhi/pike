#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace pike::tools {

// One host-tool invocation requested by guest JavaScript. `arguments` is the
// JSON object text produced by JSON.stringify for the guest's argument value.
struct CodemodeHostCall {
  std::string name{};
  std::string arguments{};
};

// Normalized result of one host-tool invocation. On failure the guest promise
// rejects with an Error whose `message`, `code`, and `content` properties
// carry this outcome.
struct CodemodeHostOutcome {
  bool success{false};
  std::string content{};
  pike::Error error{};
};

// Handle for one asynchronous host invocation started on the reactor.
// `cancel` (when set) stops the in-flight work; implementations may report the
// cancellation through the completion callback later. Completion callbacks
// must run on the reactor thread and must be safe to call after the sandbox
// run has already returned (for example after a timeout cancel).
struct CodemodeHostOperation {
  pike::OpId op{0};
  std::function<void()> cancel{};
};

using CodemodeHostCallback = std::function<void(CodemodeHostOutcome)>;

// Starts an asynchronous host call on the reactor. The invoker must invoke
// `complete` exactly once, possibly synchronously, when the call resolves.
// The returned operation identifies the reactor op for nested pumping.
using CodemodeHostInvoker = std::function<CodemodeHostOperation(
    const CodemodeHostCall&, CodemodeHostCallback)>;

struct CodemodeSandboxConfig {
  // QuickJS allocation ceiling. 0 means unlimited (not recommended).
  std::size_t memory_limit_bytes{64u << 20};
  // QuickJS C-stack ceiling for guest recursion.
  std::size_t max_stack_size_bytes{512u << 10};
  // Default wall-clock budget for one script; a Run() override wins.
  std::chrono::milliseconds wall_clock_timeout{30000};
  // Bridge to the workspace tools. Guest `tools.*` calls fail deterministically
  // when this is empty.
  CodemodeHostInvoker host_invoker{};
};

struct CodemodeResult {
  // Completion value: strings verbatim, other JSON-serializable values as
  // JSON, and empty for undefined.
  std::string value{};
  // Number of host tool calls observed by the bridge.
  std::size_t host_calls{0};
};

// Embedded QuickJS-ng Codemode sandbox (docs/adr/0002).
//
// Guest programs run on the reactor thread. The global `tools` object exposes
// `read`, `write`, `edit`, `bash`, and `call(name, args)`, each returning a
// Promise settled by the asynchronous host bridge. `tools.edit` takes
// `{ path, edits: [{ oldText, newText }] }`, exactly like the model-facing
// tool. Synchronous guest `await` / `Promise.allSettled` is driven by a
// bounded nested EventLoop::RunUntil pump, never by threads. Memory and
// wall-clock ceilings are enforced by QuickJS itself (allocation limit +
// interrupt handler) and surface as kSandboxMemoryLimit / kSandboxTimeout.
//
// Host calls requested by one pump are started in guest request order: local
// file tools run one at a time and wait for the shell commands requested before
// them, while a run of consecutive shell calls overlaps. A script therefore
// keeps the Tool Pipeline's conservative scheduling even when it fans out with
// Promise.allSettled.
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

  // Runs one guest program. `timeout` overrides the configured wall-clock
  // budget when positive. Programs may use top-level await and `return`; the
  // returned completion value is converted to text for the agent.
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
