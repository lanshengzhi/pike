#pragma once

#include "pike/tools/McpPeer.hpp"
#include "pike/tools/McpProtocol.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools {

class ToolPipeline;

// Transport-neutral view of one started MCP server. Both the stdio client and
// the Streamable-HTTP client implement it, so tool discovery and execution
// join the same shared registration + Tool Pipeline path regardless of the
// transport.
class McpToolSource {
 public:
  using CallToolCallback = std::function<void(McpResult<McpCallResult>)>;

  virtual ~McpToolSource() = default;

  [[nodiscard]] virtual bool Running() const noexcept = 0;
  [[nodiscard]] virtual const std::string& ServerName() const noexcept = 0;
  [[nodiscard]] virtual const std::vector<McpToolDescriptor>& Tools()
      const noexcept = 0;
  // Starts one non-blocking tools/call on the reactor. `arguments_json` must
  // be a JSON object (empty text means "{}"). `timeout` overrides the
  // transport's configured request timeout.
  [[nodiscard]] virtual McpOperation StartCallTool(
      std::string_view tool_name, std::string_view arguments_json,
      CallToolCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) = 0;
};

// Builds the model-facing tool name for one discovered MCP tool.
[[nodiscard]] std::string McpQualifiedToolName(std::string_view server,
                                               std::string_view tool);

// Registers every discovered tool on the pipeline under
// mcp__<server>__<tool>, routing each call through source.StartCallTool(). All
// names are checked before the first registration, so a conflict leaves the
// catalog unchanged. The source must outlive the pipeline (destroy the
// pipeline first).
[[nodiscard]] Status RegisterMcpTools(ToolPipeline& pipeline,
                                      McpToolSource& source);

}  // namespace pike::tools
