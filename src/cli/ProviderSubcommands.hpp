#pragma once

#include <string>

namespace pike::cli {

// Pipe-separated names of the provider subcommands, derived from the same
// registration table RunProviderCommand dispatches over. Private to CLI help
// and dispatch formatting; declared here so `include/pike/cli/` stays limited
// to cross-layer entry points.
[[nodiscard]] std::string FormatProviderSubcommandList();

}  // namespace pike::cli
