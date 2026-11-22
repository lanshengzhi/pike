#pragma once

#include "McpStdioRecorder.hpp"
#include "McpToolSource.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpConfig.hpp"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace pike::tools {

// MCP stdio JSON-RPC 2.0 client running on the single-threaded reactor.
//
// Lifecycle (MCP 2025-06-18): spawn the server process, `initialize`, then the
// `notifications/initialized` notification, then `tools/list` (following
// nextCursor pagination). Frames are newline-delimited JSON-RPC 2.0 on the
// child's stdin/stdout; the child's stderr is captured separately as free-form
// diagnostics and never parsed as protocol data.
//
// Reactor-native non-blocking design (ADR-0012): Start() and StartCallTool()
// dispatch requests on the EventLoop and return cancellable pike::AsyncOp
// handles without pumping RunUntil. Multiple concurrent requests may be in
// flight simultaneously on one server connection, matched by JSON-RPC id.
// Malformed frames, a server crash/exit, and request timeouts resolve as
// structured McpProtocolError values (kProtocolError, kTransportClosed,
// kTimeout) instead of hanging the reactor. A protocol violation or transport
// loss is fatal: the client tears the server down and later calls fail with
// kTransportClosed.
class McpStdioClient final : public McpPeerClientBase {
 public:
  using StartCallback = std::move_only_function<void(McpResult<void>)>;

  explicit McpStdioClient(pike::EventLoop& loop);
  ~McpStdioClient() override;
  McpStdioClient(const McpStdioClient&) = delete;
  McpStdioClient& operator=(const McpStdioClient&) = delete;
  McpStdioClient(McpStdioClient&&) = delete;
  McpStdioClient& operator=(McpStdioClient&&) = delete;

  // Spawns the server, performs the handshake, and discovers every tool
  // asynchronously on the EventLoop. On failure the process is killed and the
  // client is left stopped and unusable: destroy it (or call Stop()) and
  // construct a new client to retry.
  [[nodiscard]] pike::AsyncOp Start(McpServerConfig config,
                                    StartCallback on_complete);

  // Captured stderr lines (bounded rolling tail, in arrival order).
  [[nodiscard]] const std::vector<std::string>& StderrLines() const noexcept;

  // Non-blocking orderly shutdown: closes stdin and schedules a grace timer
  // to SIGKILL the process group if the server does not exit on EOF.
  // Idempotent.
  void Stop(std::chrono::milliseconds grace = std::chrono::milliseconds{200});

 protected:
  [[nodiscard]] pike::EventLoop& PeerLoop() const noexcept override;
  [[nodiscard]] McpPeer& Peer() noexcept override;
  [[nodiscard]] const McpPeer& Peer() const noexcept override;
  [[nodiscard]] std::chrono::milliseconds DefaultRequestTimeout()
      const noexcept override;
  [[nodiscard]] McpExchange MakePeerExchange() override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
