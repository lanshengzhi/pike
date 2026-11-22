#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpStdioRecorder.hpp"
#include "pike/tools/McpToolSource.hpp"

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
  std::string name{};  // [A-Za-z0-9_-]{1,64}
  std::vector<std::string>
      argv{};  // Command + args; exec'd directly, no shell.
  std::vector<std::pair<std::string, std::string>> env{};
  std::string cwd{};
  std::chrono::milliseconds initialize_timeout{10000};
  std::chrono::milliseconds request_timeout{60000};
  std::size_t max_frame_bytes{McpFrameDecoder::kDefaultMaxFrameBytes};
  // Rolling cap on captured stderr diagnostics (oldest lines are dropped).
  std::size_t max_stderr_bytes{64u << 10};
  // Opt-in client->server transport recording (JSONL, one line per framed
  // message; see McpStdioRecorder). Empty (the default) disables recording
  // entirely: no file is opened and the seam costs one branch per frame.
  std::string record_path{};
};

// MCP stdio JSON-RPC 2.0 client running on the single-threaded reactor.
//
// Lifecycle (MCP 2025-06-18): spawn the server process, `initialize`, then the
// `notifications/initialized` notification, then `tools/list` (following
// nextCursor pagination). Frames are newline-delimited JSON-RPC 2.0 on the
// child's stdin/stdout; the child's stderr is captured separately as free-form
// diagnostics and never parsed as protocol data.
//
// Reactor-native non-blocking design (ADR-0012): Start() and StartCallTool()
// dispatch requests on the EventLoop and return cancellable McpOperation
// handles without pumping RunUntil. Multiple concurrent requests may be in
// flight simultaneously on one server connection, matched by JSON-RPC id.
// Malformed frames, a server crash/exit, and request timeouts resolve as
// structured McpProtocolError values (kProtocolError, kTransportClosed,
// kTimeout) instead of hanging the reactor. A protocol violation or transport
// loss is fatal: the client tears the server down and later calls fail with
// kTransportClosed.
class McpStdioClient final : public McpToolSource {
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
  [[nodiscard]] McpOperation Start(McpServerConfig config,
                                   StartCallback on_complete);

  [[nodiscard]] bool Running() const noexcept override;
  [[nodiscard]] const std::string& ServerName() const noexcept override;
  [[nodiscard]] const McpServerInfo& Info() const noexcept;
  [[nodiscard]] bool HasResources() const noexcept override;
  [[nodiscard]] const std::string& Instructions() const noexcept override;
  [[nodiscard]] const std::vector<McpToolDescriptor>& Tools()
      const noexcept override;
  // Captured stderr lines (bounded rolling tail, in arrival order).
  [[nodiscard]] const std::vector<std::string>& StderrLines() const noexcept;

  // Calls one discovered tool asynchronously. `arguments_json` must be a JSON
  // object (empty text means "{}"). `timeout` overrides
  // McpServerConfig::request_timeout.
  [[nodiscard]] McpOperation StartCallTool(
      std::string_view tool_name, std::string_view arguments_json,
      CallToolCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  [[nodiscard]] McpOperation StartListResources(
      std::string_view cursor, ListResourcesCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  [[nodiscard]] McpOperation StartListResourceTemplates(
      std::string_view cursor, ListResourceTemplatesCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  [[nodiscard]] McpOperation StartReadResource(
      std::string_view uri, ReadResourceCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  // Non-blocking orderly shutdown: closes stdin and schedules a grace timer
  // to SIGKILL the process group if the server does not exit on EOF.
  // Idempotent.
  void Stop(std::chrono::milliseconds grace = std::chrono::milliseconds{200});

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
