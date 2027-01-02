#pragma once

#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <string>
#include <string_view>

namespace pike::tools {

// Writes `bytes` to a new private file and returns its path. An empty
// `configured_dir` means the MCP directory below the state directory.
[[nodiscard]] Result<std::string> SaveMcpArtifact(
    std::string_view configured_dir, std::string_view bytes,
    std::string_view extension);

// Keep the service name and status together even if the list spills to disk.
[[nodiscard]] std::string ResourceListStatus(std::string_view server,
                                             std::string_view detail);

// Limits `out.content` and describes the call for the session record. The
// structured result repeats the content, so the record does not store it.
void FinishMcpResult(DynamicToolResult& out, std::string_view server,
                     std::string_view tool, std::string_view artifacts_dir,
                     std::string_view servers_json = {});

}  // namespace pike::tools
