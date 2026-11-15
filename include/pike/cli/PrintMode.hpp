#pragma once

#include "pike/support/Result.hpp"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::cli {

struct PrintOptions {
  // Ordered prompts for one print invocation. The first prompt already
  // includes any piped stdin prefix and @file text; later entries run as
  // follow-up prompts in the same session before anything is written to
  // stdout. Empty means the caller has no prompt to run.
  std::vector<std::string> prompts{};
  // Empty means start a new session. Non-empty reloads that session's
  // persisted branched history from the SQLite WAL journal.
  std::string resume_session_id{};
  // Optional with resume_session_id: re-point the active cursor at this
  // earlier record so the next prompt starts a sibling branch.
  std::string fork_record_id{};
};

// Reads piped stdin to EOF. main calls this only when stdin is not a TTY so
// the interactive TUI never competes with a script for input.
[[nodiscard]] Result<std::string> ReadPipedStdin();

// Builds the ordered prompts from raw positional arguments. Positionals that
// start with '@' name text files and are folded into the first prompt as
// <file name="path"> blocks; all other positionals are prompts. stdin_content
// is prepended to the first prompt, with a newline inserted when needed.
// Empty or whitespace-only input yields no prompts, letting main print help
// (implicit print) or a usage error (explicit --print) without blocking.
[[nodiscard]] Result<std::vector<std::string>> BuildPrintPrompts(
    std::span<const std::string> positionals, std::string_view stdin_content);

// Print-mode tracer bullet: compiles each prompt through the Context Compiler
// into an Inference Request, runs them in order in one session, and writes
// only the final successful assistant text to stdout. Diagnostics (including
// a truncated-response warning) go to stderr. Returns the process exit code
// (0 on completion; non-zero on failure or a length-truncated final answer).
int RunPrintMode(const PrintOptions& options);

}  // namespace pike::cli
