#pragma once

#include <span>
#include <string>
#include <string_view>

namespace pike::cli {

struct ProviderCommandOptions {
  std::string cwd{};
  std::string config_dir{};
  std::string data_dir{};
  std::string state_dir{};
};

// Executes `pike provider <list|add|remove|login|logout|test> [...]`.
// `args` contains the arguments following `provider`. Returns process exit
// code.
[[nodiscard]] int RunProviderCommand(std::span<const std::string_view> args,
                                     const ProviderCommandOptions& options = {},
                                     std::string* output_capture = nullptr,
                                     std::string* error_capture = nullptr);

}  // namespace pike::cli
