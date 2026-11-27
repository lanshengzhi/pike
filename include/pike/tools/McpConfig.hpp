#pragma once

#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

inline constexpr std::size_t kDefaultMaxMcpFrameBytes = 4u << 20;

// Transport selected for one configured MCP server.
enum class McpTransport : std::uint8_t { kStdio = 0, kHttp };

// Where an MCP server definition originated.
enum class McpConfigScope : std::uint8_t { kUser = 0, kProject, kExplicit };

// OAuth 2.0 authorization parameters for one MCP server's resource
// authorization flow (RFC 8252 loopback redirect + RFC 7636 PKCE S256).
struct McpOAuthConfig {
  std::string client_id{};
  std::string client_secret{};
  std::string authorization_endpoint{};
  std::string token_endpoint{};
  std::string scope{};
  // RFC 8707 resource indicator; empty borrows the MCP server URL.
  std::string resource{};
  std::optional<std::uint16_t> callback_port{};
  std::string callback_url{};
  std::string client_name{};
  std::string client_registration{};
  std::string auth_server_metadata_url{};
  // How long the loopback listener waits for the browser redirect.
  std::chrono::milliseconds authorize_timeout{300000};
  std::chrono::milliseconds token_timeout{30000};
};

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
  std::size_t max_frame_bytes{kDefaultMaxMcpFrameBytes};
  // Rolling cap on captured stderr diagnostics (oldest lines are dropped).
  std::size_t max_stderr_bytes{64u << 10};
  // Opt-in client->server transport recording (JSONL, one line per framed
  // message; see McpStdioRecorder). Empty (the default) disables recording
  // entirely: no file is opened and the seam costs one branch per frame.
  std::string record_path{};
};

// One MCP server reached over the Streamable-HTTP transport. `name` scopes
// its discovered tools as mcp__<name>__<tool>; `url` is the single MCP
// endpoint. OAuth is optional; when configured, the client stores credentials
// by server URL and runs the RFC 8252 loopback flow on demand.
struct McpHttpServerConfig {
  std::string name{};  // [A-Za-z0-9_-]{1,64}
  std::string url{};   // http(s)://...
  std::vector<std::pair<std::string, std::string>> headers{};
  std::chrono::milliseconds initialize_timeout{10000};
  std::chrono::milliseconds request_timeout{60000};
  std::size_t max_response_bytes{4u << 20};
  std::optional<McpOAuthConfig> oauth{};
  // empty uses the McpOAuthSession default store path.
  std::string credential_store_path{};
};

// Parses a ToolExposure string ("deferred", "direct", "hidden").
[[nodiscard]] Result<ToolExposure> ParseToolExposure(std::string_view text);

// Canonical wire string for a ToolExposure value.
[[nodiscard]] std::string_view ToolExposureToString(
    ToolExposure exposure) noexcept;

// Expands `${VAR}` and `${VAR:-default}` references using process environment.
[[nodiscard]] std::string ExpandMcpEnvVars(std::string_view text);

// Returns true when `name` matches `[A-Za-z0-9_-]{1,64}` (portable MCP server
// identifier shared by `mcp.json` and ACP `mcpServers`).
[[nodiscard]] bool IsValidMcpServerName(std::string_view name) noexcept;

// One mcp.json server entry: transport discriminator, transport config,
// exposure/policy fields, and provenance metadata.
struct McpServerDefinition {
  McpTransport transport{McpTransport::kStdio};
  McpServerConfig stdio{};     // transport == kStdio
  McpHttpServerConfig http{};  // transport == kHttp
  bool enabled{true};
  ToolExposure exposure{ToolExposure::kDeferred};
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
  // Primary path read from; empty when no file existed.
  std::string source_path{};
};

// Options controlling implicit MCP config discovery.
struct LoadMcpConfigOptions {
  // Working directory used to locate trusted `<cwd>/.pike/mcp.json`.
  std::string cwd{};
  // Optional XDG config directory override; empty resolves
  // `$PIKE_CONFIG_DIR` / `$XDG_CONFIG_HOME/pike` / `~/.config/pike`.
  std::string config_dir{};
  // When false, `<cwd>/.pike/mcp.json` is never loaded (Project Trust gate).
  bool project_trusted{false};
};

// Loads MCP server definitions in `mcp_servers` wire format.
// Resolution order:
//   1. $PIKE_MCP_CONFIG (explicitly named file; missing is an error)
//   2. `<config_dir>/mcp.json` (user scope; missing is empty)
//      merged with `<cwd>/.pike/mcp.json` when `options.project_trusted` is
//      true. Project entries may either define/replace a full server or carry
//      override-only policy fields (`enabled`, `exposure`, `tool_exposure`,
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
