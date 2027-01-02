#pragma once

#include <span>
#include <string>
#include <string_view>

namespace pike::cli {

// Pipe-separated names of the provider subcommands, derived from the same
// registration table RunProviderCommand dispatches over.
[[nodiscard]] std::string FormatProviderSubcommandList();

// Executes `pike provider <list|add|remove|login|logout|test|print-api-key|
// print-bearer-token> [...]`. `args` contains the arguments following
// `provider`. Returns process exit code.
[[nodiscard]] int RunProviderCommand(std::span<const std::string_view> args);

}  // namespace pike::cli
