#pragma once

#include <span>
#include <string>
#include <string_view>

namespace pike::cli {

// Executes `pike mcp <add|remove|list|login|logout> [...]`.
// `args` contains the arguments following `mcp`. Returns process exit code.
[[nodiscard]] int RunMcpCommand(std::span<const std::string_view> args,
                                std::string_view cwd = {},
                                std::string_view config_dir = {},
                                std::string* output_capture = nullptr,
                                std::string* error_capture = nullptr);

}  // namespace pike::cli
