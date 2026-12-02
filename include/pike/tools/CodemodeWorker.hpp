#pragma once

#include <string_view>

namespace pike::tools {

inline constexpr std::string_view kInternalCodemodeWorkerFlag =
    "--internal-codemode-worker";

// Returns true when invoked as the internal process-isolated codemode worker
// (`<exe> --internal-codemode-worker`).
[[nodiscard]] inline bool IsCodemodeWorkerInvocation(int argc,
                                                     char** argv) noexcept {
  return argc == 2 && argv != nullptr && argv[1] != nullptr &&
         std::string_view{argv[1]} == kInternalCodemodeWorkerFlag;
}

// Runs the isolated QuickJS-ng Script Execution worker loop over stdin/stdout
// and returns the worker process exit code.
[[nodiscard]] int RunCodemodeWorkerProcess() noexcept;

}  // namespace pike::tools
