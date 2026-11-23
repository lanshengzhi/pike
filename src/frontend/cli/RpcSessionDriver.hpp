#pragma once

#include <functional>
#include <memory>
#include <string_view>

namespace pike::frontend {

class FrontendRuntime;

}  // namespace pike::frontend

namespace pike::cli {

// Headless JSONL RPC command router and ReadModel event projector (ADR-0004,
// ADR-0008). Decoupled from POSIX stdin/stdout via an injected OutputSink so
// the entire RPC command surface and response/event projection can be unit
// tested in-process without spawning subprocesses or pipes.
class RpcSessionDriver {
 public:
  using OutputSink = std::function<void(std::string_view json_line)>;

  RpcSessionDriver(pike::frontend::FrontendRuntime& runtime,
                   OutputSink emit_line);
  ~RpcSessionDriver();
  RpcSessionDriver(const RpcSessionDriver&) = delete;
  RpcSessionDriver& operator=(const RpcSessionDriver&) = delete;
  RpcSessionDriver(RpcSessionDriver&&) = delete;
  RpcSessionDriver& operator=(RpcSessionDriver&&) = delete;

  // Parses and dispatches one newline-stripped JSONL RPC command line.
  void HandleLine(std::string_view line);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::cli
