#pragma once

#include "pike/support/Result.hpp"
#include "pike/tools/McpHttpClient.hpp"
#include "pike/tools/McpStdioClient.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace pike::tools {

// Transport selected for one configured MCP server.
enum class McpTransport : std::uint8_t { kStdio = 0, kHttp };

// One mcp.json server entry: the transport discriminator plus the matching
// transport configuration. Exactly one payload is meaningful.
struct McpServerDefinition {
  McpTransport transport{McpTransport::kStdio};
  McpServerConfig stdio{};     // transport == kStdio
  McpHttpServerConfig http{};  // transport == kHttp

  [[nodiscard]] const std::string& Name() const noexcept {
    return transport == McpTransport::kStdio ? stdio.name : http.name;
  }
};

// MCP servers configured for this runtime, in file order (registration order).
struct McpConfig {
  std::vector<McpServerDefinition> servers{};
  // Path the configuration was read from; empty when no file exists.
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

// Loads MCP server definitions. Resolution order:
//   1. $PIKE_MCP_CONFIG (an explicitly named file; missing is an error)
//   2. `<agent-dir>/mcp.json` (user scope; missing is empty)
//      merged with `<cwd>/.pike/mcp.json` when `options.project_trusted` is
//      true (project entries override user entries of the same name).
// A missing implicit file is an empty configuration, not an error.
//
// Wire shape:
//   {
//     "servers": [
//       {"name": "files", "transport": "stdio", "command": "mcp-server-files",
//        "args": ["--root", "."], "initialize_timeout_ms": 10000,
//        "request_timeout_ms": 30000, "max_frame_bytes": 4194304,
//        "max_stderr_bytes": 65536, "record_path": "/tmp/files-session.jsonl"},
//       {"name": "remote", "transport": "http", "url": "https://host/mcp",
//        "initialize_timeout_ms": 10000, "request_timeout_ms": 30000,
//        "max_response_bytes": 4194304,
//        "oauth": {"client_id": "pike",
//                  "authorization_endpoint": "https://auth/authorize",
//                  "token_endpoint": "https://auth/token",
//                  "scope": "tools.read", "resource": "https://host/mcp",
//                  "authorize_timeout_ms": 300000,
//                  "token_timeout_ms": 30000}}
//     ]
//   }
//
// `transport` defaults to "stdio" when omitted. "record_path" (stdio only)
// opts a server into client->server transport recording: every framed
// JSON-RPC message is appended to the JSONL file as one
// {"ts":<ms>,"msg":"<frame>"} line (steady_clock-relative ts); unset or
// empty disables it and a recording failure never disturbs the session.
// Malformed JSON is kParseError. An invalid entry is kInvalidArgument:
// missing/duplicated name, stdio without command, http without an http(s)
// url, http carrying stdio fields or a non-empty "record_path", a
// non-positive timeout/size, or incomplete OAuth endpoints.
[[nodiscard]] Result<McpConfig> LoadMcpConfig(
    const LoadMcpConfigOptions& options = {});

}  // namespace pike::tools
