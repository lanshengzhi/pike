#pragma once

#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/Result.hpp"

#include <functional>
#include <memory>
#include <string_view>

namespace pike::cli {

struct RpcOptions {
  pike::frontend::FrontendRuntime::Options runtime{};
};

// Headless JSONL RPC session host over a `SessionChannel`.
// Receives JSONL commands via `HandleLine()` and emits protocol responses and
// session events through `write_line`.
class RpcSessionHost {
 public:
  using OutputLineFn = std::function<void(std::string_view)>;

  RpcSessionHost(pike::frontend::SessionChannel& channel,
                 OutputLineFn write_line);
  ~RpcSessionHost();

  RpcSessionHost(const RpcSessionHost&) = delete;
  RpcSessionHost& operator=(const RpcSessionHost&) = delete;
  RpcSessionHost(RpcSessionHost&&) = delete;
  RpcSessionHost& operator=(RpcSessionHost&&) = delete;

  // Subscribes to session events on the underlying `SessionChannel`.
  void Start();

  // Parses and dispatches one JSONL command line.
  void HandleLine(std::string_view line);

  // Requests orderly shutdown (aborting any in-flight prompt or user bash).
  void RequestShutdown();

  // True when no prompt run, user bash command, compaction, or async RPC
  // request is active.
  [[nodiscard]] bool IsIdle() const noexcept;

  // Registers a callback invoked whenever the host transitions to idle.
  void SetOnIdle(std::function<void()> cb);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Headless `--mode rpc` runner: opens `FrontendRuntime`, monitors stdin and
// stdout non-blockingly on `EventLoop`, streams protocol responses and session
// events on stdout, and performs orderly shutdown on stdin EOF or I/O error.
int RunRpcMode(const RpcOptions& options);

}  // namespace pike::cli
