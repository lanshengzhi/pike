#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpProtocol.hpp"

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools {

class ToolPipeline;

// Configuration for one MCP server launched over stdio. The name scopes its
// discovered tools as mcp__<name>__<tool>.
struct McpServerConfig {
  std::string name{};               // [A-Za-z0-9_-]{1,64}
  std::vector<std::string> argv{};  // Command + args; exec'd directly, no shell.
  std::chrono::milliseconds initialize_timeout{10000};
  std::chrono::milliseconds request_timeout{30000};
  std::size_t max_frame_bytes{McpFrameDecoder::kDefaultMaxFrameBytes};
  // Rolling cap on captured stderr diagnostics (oldest lines are dropped).
  std::size_t max_stderr_bytes{64u << 10};
};

struct McpServerInfo {
  std::string name{};
  std::string version{};
  std::string protocol_version{};
};

// MCP stdio JSON-RPC 2.0 client running on the single-threaded reactor.
//
// Lifecycle (MCP 2025-06-18): spawn the server process, `initialize`, then the
// `notifications/initialized` notification, then `tools/list` (following
// nextCursor pagination). Frames are newline-delimited JSON-RPC 2.0 on the
// child's stdin/stdout; the child's stderr is captured separately as free-form
// diagnostics and never parsed as protocol data.
//
// Requests are synchronous on the reactor thread: Start()/CallTool() send one
// request, pump the reactor through a bounded nested RunUntil, and return the
// matching response. Malformed frames, a server crash/exit, and request
// timeouts resolve as structured McpProtocolError values (kProtocolError,
// kTransportClosed, kTimeout) instead of hanging the reactor. A protocol
// violation or transport loss is fatal: the client tears the server down and
// later calls fail with kTransportClosed.
class McpStdioClient {
 public:
  explicit McpStdioClient(pike::EventLoop& loop);
  ~McpStdioClient();
  McpStdioClient(const McpStdioClient&) = delete;
  McpStdioClient& operator=(const McpStdioClient&) = delete;
  McpStdioClient(McpStdioClient&&) = delete;
  McpStdioClient& operator=(McpStdioClient&&) = delete;

  // Spawns the server, performs the handshake, and discovers every tool. On
  // failure the process is killed and the client is left stopped and unusable:
  // destroy it (or call Stop()) and construct a new client to retry.
  [[nodiscard]] McpResult<void> Start(McpServerConfig config);

  [[nodiscard]] bool Running() const noexcept;
  [[nodiscard]] const std::string& ServerName() const noexcept;
  [[nodiscard]] const McpServerInfo& Info() const noexcept;
  [[nodiscard]] const std::vector<McpToolDescriptor>& Tools() const noexcept;
  // Captured stderr lines (bounded rolling tail, in arrival order).
  [[nodiscard]] const std::vector<std::string>& StderrLines() const noexcept;

  // Calls one discovered tool. `arguments_json` must be a JSON object (empty
  // text means "{}"). `timeout` overrides McpServerConfig::request_timeout.
  [[nodiscard]] McpResult<McpCallResult> CallTool(
      std::string_view tool_name, std::string_view arguments_json,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt);

  // Best-effort orderly shutdown: closes stdin and waits up to `grace` for the
  // server to exit on EOF, then SIGKILLs its process group. Idempotent. Call it
  // only while no request is in flight (the normal end-of-session path).
  void Stop(std::chrono::milliseconds grace = std::chrono::milliseconds{200});

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Builds the model-facing tool name for one discovered MCP tool.
[[nodiscard]] std::string McpQualifiedToolName(std::string_view server,
                                               std::string_view tool);

// Registers every discovered tool on the pipeline under
// mcp__<server>__<tool>, routing each call through client.CallTool(). All
// names are checked before the first registration, so a conflict leaves the
// catalog unchanged. The client must outlive the pipeline (destroy the
// pipeline first).
[[nodiscard]] Status RegisterMcpTools(ToolPipeline& pipeline,
                                      McpStdioClient& client);

}  // namespace pike::tools
