#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/WorkspaceEngine.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

namespace pike::frontend {

// Agent Client Protocol (ACP) newline-delimited JSON-RPC 2.0 server backed by
// `WorkspaceEngine` (ADR-0001). Transport-independent: drives `pike acp` over
// non-blocking stdio or per-client streams inside `DaemonServer`.
class AcpServer {
 public:
  // Invoked with one compact JSON-RPC 2.0 line (without trailing '\n').
  using OutputCallback = std::function<void(std::string_view json_line)>;

  AcpServer(pike::session::WorkspaceEngine& engine,
            std::vector<pike::ai::ModelInfo> available_models,
            OutputCallback output,
            SessionMcpController* mcp_controller = nullptr);
  ~AcpServer();

  AcpServer(const AcpServer&) = delete;
  AcpServer& operator=(const AcpServer&) = delete;
  AcpServer(AcpServer&&) = delete;
  AcpServer& operator=(AcpServer&&) = delete;

  // Processes one inbound JSON-RPC 2.0 request, notification, or response line.
  void HandleLine(std::string_view line);

  // Number of unresolved `session/request_permission` server requests.
  [[nodiscard]] std::size_t PendingPermissionCount() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Runs `AcpServer` over non-blocking `STDIN_FILENO` / `STDOUT_FILENO` on
// `runtime.Loop()` until stdin reaches EOF or SIGINT/SIGTERM arrives.
int RunAcpStdio(FrontendRuntime& runtime);

}  // namespace pike::frontend
