#pragma once

#include "pike/support/Result.hpp"
#include "pike/tools/McpStdioClient.hpp"

#include <string>
#include <vector>

namespace pike::tools {

// MCP servers configured for this runtime. Only the stdio transport belongs to
// this stage; the config shape leaves room for the Streamable-HTTP transport
// added later.
struct McpConfig {
  std::vector<McpServerConfig> servers{};
  // Path the configuration was read from; empty when no file exists.
  std::string source_path{};
};

// Loads MCP server definitions. Resolution order:
//   $PIKE_MCP_CONFIG (an explicitly named file; missing is an error)
//   $XDG_CONFIG_HOME/pike/mcp.json, else $HOME/.config/pike/mcp.json
// A missing implicit file is an empty configuration, not an error.
//
// Wire shape:
//   {
//     "servers": [
//       {"name": "files", "transport": "stdio", "command": "mcp-server-files",
//        "args": ["--root", "."], "initialize_timeout_ms": 10000,
//        "request_timeout_ms": 30000, "max_frame_bytes": 4194304,
//        "max_stderr_bytes": 65536}
//     ]
//   }
//
// Malformed JSON is kParseError. An invalid entry — missing/duplicated name,
// missing command, non-positive timeout, or a non-stdio transport — is
// kInvalidArgument.
[[nodiscard]] Result<McpConfig> LoadMcpConfig();

}  // namespace pike::tools
