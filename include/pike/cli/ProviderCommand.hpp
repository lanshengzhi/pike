#pragma once

#include <span>
#include <string_view>

namespace pike::cli {

// Executes `pike provider <list|add|remove|login|logout|test|print-api-key|
// print-bearer-token> [...]`. `args` contains the arguments following
// `provider`. Returns process exit code.
[[nodiscard]] int RunProviderCommand(std::span<const std::string_view> args);

}  // namespace pike::cli
