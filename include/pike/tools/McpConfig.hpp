#pragma once

#include "pike/support/Result.hpp"
#include "pike/tools/McpHttpClient.hpp"
#include "pike/tools/McpStdioClient.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

// Transport selected for one configured MCP server.
enum class McpTransport : std::uint8_t { kStdio = 0, kHttp };

// Where an MCP server definition originated.
enum class McpConfigScope : std::uint8_t { kUser = 0, kProject, kExplicit };

// Parses a ToolExposure string ("codemode", "codemode-deferred", "deferred",
// "direct", "hidden").
[[nodiscard]] Result<ToolExposure> ParseToolExposure(std::string_view text);

// Canonical wire string for a ToolExposure value.
[[nodiscard]] std::string_view ToolExposureToString(
    ToolExposure exposure) noexcept;

// Expands `${VAR}` and `${VAR:-default}` references using process environment.
[[nodiscard]] std::string ExpandMcpEnvVars(std::string_view text);

// One mcp.json server entry: transport discriminator, transport config,
// exposure/policy fields, and provenance metadata.
struct McpServerDefinition {
  McpTransport transport{McpTransport::kStdio};
  McpServerConfig stdio{};     // transport == kStdio
  McpHttpServerConfig http{};  // transport == kHttp
  bool enabled{true};
  ToolExposure exposure{ToolExposure::kCodemode};
  std::vector<std::pair<std::string, ToolExposure>> tool_exposure{};
  std::string description{};
  McpConfigScope scope{McpConfigScope::kUser};
  std::string source_path{};
  // Non-empty when a trusted project mcp.json overrode a user server's policy.
  std::string override_path{};

  [[nodiscard]] const std::string& Name() const noexcept {
    return transport == McpTransport::kStdio ? stdio.name : http.name;
  }
};

// MCP servers configured for this runtime, in registration order.
struct McpConfig {
  std::vector<McpServerDefinition> servers{};
  bool auto_enable_codemode{true};
  // Primary path read from; empty when no file existed.
  std::string source_path{};
};

// Options controlling implicit MCP config discovery (ADR-0008).
struct LoadMcpConfigOptions {
  // Working directory used to locate trusted `<cwd>/.pike/mcp.json`.
  std::string cwd{};
  // Optional Agent Directory override; empty resolves PIKE_AGENT_DIR /
  // `~/.pike/agent`.
  std::string agent_dir{};
  // When false, `<cwd>/.pike/mcp.json` is never loaded (Project Trust gate).
  bool project_trusted{false};
};

// Loads MCP server definitions in pi's `mcpServers` camelCase wire format.
// Resolution order:
//   1. $PIKE_MCP_CONFIG (explicitly named file; missing is an error)
//   2. `<agent-dir>/mcp.json` (user scope; missing is empty)
//      merged with `<cwd>/.pike/mcp.json` when `options.project_trusted` is
//      true. Project entries may either define/replace a full server or carry
//      override-only policy fields (`enabled`, `exposure`, `toolExposure`,
//      `description`) for a matching user-level server.
[[nodiscard]] Result<McpConfig> LoadMcpConfig(
    const LoadMcpConfigOptions& options = {});

// Loads a single explicit mcp.json file directly (useful for CLI/tests).
[[nodiscard]] Result<McpConfig> LoadMcpConfigFile(
    const std::string& path, McpConfigScope scope = McpConfigScope::kExplicit);

// Adds or updates a server entry in `path` (creating parent dirs as needed).
[[nodiscard]] Status AddMcpServerConfig(const std::string& path,
                                        const McpServerDefinition& server);

// Removes a server entry from `path`. Returns true if removed, false if absent.
[[nodiscard]] Result<bool> RemoveMcpServerConfig(const std::string& path,
                                                 std::string_view server_name);

// Updates `enabled` and/or `exposure` for `server_name` in `path`. When
// `allow_override_entry` is true and `server_name` does not exist in `path`,
// writes an override-only entry containing just the updated policy fields.
[[nodiscard]] Status UpdateMcpServerConfig(const std::string& path,
                                           std::string_view server_name,
                                           std::optional<bool> enabled,
                                           std::optional<ToolExposure> exposure,
                                           bool allow_override_entry = false);

}  // namespace pike::tools
