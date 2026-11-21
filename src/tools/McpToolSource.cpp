#include "pike/tools/McpToolSource.hpp"

#include "pike/tools/ToolPipeline.hpp"

#include <string>
#include <utility>
#include <vector>

namespace pike::tools {

std::string McpQualifiedToolName(std::string_view server,
                                 std::string_view tool) {
  std::string name = "mcp__";
  name.append(server);
  name.append("__");
  name.append(tool);
  return name;
}

Status RegisterMcpTools(ToolPipeline& pipeline, McpToolSource& source) {
  if (!source.Running()) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot register tools from a stopped MCP server '" +
                    source.ServerName() + "'");
  }
  const std::string& server = source.ServerName();
  std::vector<std::string> names;
  names.reserve(source.Tools().size());
  for (const McpToolDescriptor& tool : source.Tools()) {
    names.push_back(McpQualifiedToolName(server, tool.name));
    if (pipeline.HasTool(names.back())) {
      return Fail(
          ErrorCode::kAlreadyExists,
          "MCP tool '" + names.back() + "' conflicts with an existing tool");
    }
  }
  for (std::size_t index = 0; index < source.Tools().size(); ++index) {
    const McpToolDescriptor& tool = source.Tools()[index];
    std::string qualified = names[index];
    DynamicTool dynamic;
    dynamic.schema = pike::ai::ToolSchema{
        .name = qualified,
        .description = tool.description,
        .parameters_json = tool.input_schema_json,
    };
    dynamic.start =
        [&source, tool_name = tool.name, server_name = server](
            const ToolCallRequest& request,
            DynamicTool::CompletionCallback on_complete) -> AsyncToolOp {
      McpOperation op = source.StartCallTool(
          tool_name, request.arguments,
          [server_name, tool_name,
           cb = std::move(on_complete)](McpResult<McpCallResult> result) {
            if (!cb) {
              return;
            }
            if (!result.has_value()) {
              cb(std::unexpected(result.error().ToError()));
              return;
            }
            if (result->is_error) {
              std::string message = "MCP tool '" + server_name + "__" +
                                    tool_name + "' reported an error";
              if (!result->content_text.empty()) {
                message += ": ";
                message += result->content_text;
              }
              cb(std::unexpected(MakeError(ErrorCode::kToolExecutionFailed,
                                           std::move(message))));
              return;
            }
            if (!result->content_text.empty()) {
              cb(std::move(result->content_text));
              return;
            }
            if (!result->structured_json.empty()) {
              cb(std::move(result->structured_json));
              return;
            }
            cb(std::string{});
          });
      return AsyncToolOp{.op = op.op, .cancel = std::move(op.cancel)};
    };
    const Status registered = pipeline.RegisterTool(std::move(dynamic));
    if (!registered.has_value()) {
      // Best-effort rollback keeps the catalog unchanged on a late conflict.
      for (std::size_t rollback = 0; rollback < index; ++rollback) {
        (void)pipeline.UnregisterTool(names[rollback]);
      }
      return registered;
    }
  }
  return Ok();
}

}  // namespace pike::tools
