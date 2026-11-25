#pragma once

#include "McpPeer.hpp"
#include "McpProtocol.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

// Transport-neutral view of one started MCP server. Both the stdio client and
// the Streamable-HTTP client implement it, so tool discovery and execution
// join the same shared registration + Tool Pipeline path regardless of the
// transport.
class McpToolSource {
 public:
  using CallToolCallback =
      std::move_only_function<void(McpResult<McpCallResult>)>;
  using ListResourcesCallback =
      std::move_only_function<void(McpResult<McpResourcesPage>)>;
  using ListResourceTemplatesCallback =
      std::move_only_function<void(McpResult<McpResourceTemplatesPage>)>;
  using ReadResourceCallback =
      std::move_only_function<void(McpResult<McpReadResourceResult>)>;

  virtual ~McpToolSource() = default;

  [[nodiscard]] virtual bool Running() const noexcept = 0;
  [[nodiscard]] virtual const std::string& ServerName() const noexcept = 0;
  [[nodiscard]] virtual const std::vector<McpToolDescriptor>& Tools()
      const noexcept = 0;
  [[nodiscard]] virtual bool HasResources() const noexcept { return false; }
  [[nodiscard]] virtual const std::string& Instructions() const noexcept {
    static const std::string kEmpty;
    return kEmpty;
  }

  // Starts one non-blocking tools/call on the reactor. `arguments_json` must
  // be a JSON object (empty text means "{}"). `timeout` overrides the
  // transport's configured request timeout.
  [[nodiscard]] virtual pike::AsyncOp StartCallTool(
      std::string_view tool_name, std::string_view arguments_json,
      CallToolCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) = 0;

  [[nodiscard]] virtual pike::AsyncOp StartListResources(
      std::string_view /*cursor*/, ListResourcesCallback on_complete,
      std::optional<std::chrono::milliseconds> /*timeout*/ = std::nullopt) {
    if (on_complete) {
      on_complete(std::unexpected(McpProtocolError{
          .kind = McpErrorKind::kProtocolError,
          .message = "server does not support resources/list",
          .server = ServerName(),
      }));
    }
    return {};
  }

  [[nodiscard]] virtual pike::AsyncOp StartListResourceTemplates(
      std::string_view /*cursor*/, ListResourceTemplatesCallback on_complete,
      std::optional<std::chrono::milliseconds> /*timeout*/ = std::nullopt) {
    if (on_complete) {
      on_complete(std::unexpected(McpProtocolError{
          .kind = McpErrorKind::kProtocolError,
          .message = "server does not support resources/templates/list",
          .server = ServerName(),
      }));
    }
    return {};
  }

  [[nodiscard]] virtual pike::AsyncOp StartReadResource(
      std::string_view /*uri*/, ReadResourceCallback on_complete,
      std::optional<std::chrono::milliseconds> /*timeout*/ = std::nullopt) {
    if (on_complete) {
      on_complete(std::unexpected(McpProtocolError{
          .kind = McpErrorKind::kProtocolError,
          .message = "server does not support resources/read",
          .server = ServerName(),
      }));
    }
    return {};
  }
};

// Shared McpPeer-backed base for transport clients (McpStdioClient and
// McpHttpClient). Centralizes McpPeer read-only getters and reactor-op
// forwarding so each transport only implements its lifecycle and exchange seam.
class McpPeerClientBase : public McpToolSource {
 public:
  [[nodiscard]] bool Running() const noexcept override;
  [[nodiscard]] const std::string& ServerName() const noexcept override;
  [[nodiscard]] const McpServerInfo& Info() const noexcept;
  [[nodiscard]] bool HasResources() const noexcept override;
  [[nodiscard]] const std::string& Instructions() const noexcept override;
  [[nodiscard]] const std::vector<McpToolDescriptor>& Tools()
      const noexcept override;

  [[nodiscard]] pike::AsyncOp StartCallTool(
      std::string_view tool_name, std::string_view arguments_json,
      CallToolCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  [[nodiscard]] pike::AsyncOp StartListResources(
      std::string_view cursor, ListResourcesCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  [[nodiscard]] pike::AsyncOp StartListResourceTemplates(
      std::string_view cursor, ListResourceTemplatesCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  [[nodiscard]] pike::AsyncOp StartReadResource(
      std::string_view uri, ReadResourceCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

 protected:
  [[nodiscard]] virtual pike::EventLoop& PeerLoop() const noexcept = 0;
  [[nodiscard]] virtual McpPeer& Peer() noexcept = 0;
  [[nodiscard]] virtual const McpPeer& Peer() const noexcept = 0;
  [[nodiscard]] virtual std::chrono::milliseconds DefaultRequestTimeout()
      const noexcept = 0;
  [[nodiscard]] virtual McpExchange MakePeerExchange() = 0;
};

// Namespace of a server's tools: `mcp__<server>` with non-identifier chars
// replaced by `_`.
[[nodiscard]] std::string McpNamespace(std::string_view server);

// A server's one-line summary for the system prompt: first line of configured
// `description`, else first line of `instructions` from `initialize`.
[[nodiscard]] std::string McpServerSummary(std::string_view description,
                                           std::string_view instructions);

// Builds the model-facing tool name for one discovered MCP tool:
// `mcp__<server>__<tool>` sanitized to `[A-Za-z0-9_]` and
// shortened with an 8-hex-char SHA-256 suffix when > 64 chars or taken.
[[nodiscard]] std::string McpQualifiedToolName(
    std::string_view server, std::string_view tool,
    const std::function<bool(std::string_view)>& is_taken = {});

// Resolves the effective ToolExposure for one MCP tool given server default
// and exact / wildcard (`*`) per-tool overrides.
[[nodiscard]] ToolExposure ResolveMcpToolExposure(
    ToolExposure server_exposure,
    const std::vector<std::pair<std::string, ToolExposure>>& tool_exposure,
    std::string_view raw_tool_name);

struct McpToolRegistrationOptions {
  ToolExposure default_exposure{ToolExposure::kDirect};
  std::vector<std::pair<std::string, ToolExposure>> tool_exposure{};
  std::string server_description{};
  std::vector<std::string>* registered_names_out{nullptr};
};

// Registers every discovered tool on the pipeline under its qualified name,
// routing each call through source.StartCallTool(). All names are checked
// before the first registration, so a conflict leaves the catalog unchanged.
// The source must outlive the pipeline (destroy the pipeline first).
[[nodiscard]] Status RegisterMcpTools(
    ToolPipeline& pipeline, McpToolSource& source,
    const McpToolRegistrationOptions& options = {});

// Registers `list_mcp_resources`, `list_mcp_resource_templates`, and
// `read_mcp_resource` backed by `resource_sources`. Returns the registered
// tool names so the host can unregister them on Stop(). `loop` allocates the
// outer op of multi-server list fan-outs.
[[nodiscard]] Result<std::vector<std::string>> RegisterMcpResourceTools(
    pike::EventLoop& loop, ToolPipeline& pipeline,
    std::vector<McpToolSource*> resource_sources, ToolExposure exposure);

}  // namespace pike::tools
