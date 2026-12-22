#pragma once

#include <span>
#include <string>
#include <string_view>

namespace pike::cli {

// Executes `pike hooks list [--json]`.
// `args` contains the arguments following `hooks`. Returns process exit code
// (`0` on success/help, `2` on CLI usage error, `1` on load/IO failure such as
// a missing or invalid explicit `--hooks` file). Pure static config inspection
// with zero network dependency.
[[nodiscard]] int RunHooksCommand(std::span<const std::string_view> args,
                                  std::string_view cwd = {},
                                  std::string_view config_dir = {},
                                  std::string* output_capture = nullptr,
                                  std::string* error_capture = nullptr);

}  // namespace pike::cli
