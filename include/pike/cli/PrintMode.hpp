#pragma once

#include <string>

namespace pike::cli {

struct PrintOptions {
  std::string prompt{};
};

// Print-mode tracer bullet: compiles the prompt through the Context Compiler
// into an Inference Request, streams the Provider Adapter reply to stdout, and
// returns the process exit code (0 on completion; non-zero with a formatted
// diagnostic trace on stderr on failure).
int RunPrintMode(const PrintOptions& options);

}  // namespace pike::cli
