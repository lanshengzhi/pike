#pragma once

#include "pike/config/ResourceLoader.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/SessionCoordinator.hpp"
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
  // Session opening spec derived from CLI flags (`-c`, `--session`,
  // `--session-id`, `--session-dir`, `--fork`, `--no-session`, `-n`/`--name`).
  pike::session::SessionOpenSpec session{};
  // Configuration, Project Trust, Context Files, Skills, and Prompt Templates
  // CLI overrides (ADR-0008).
  pike::config::ResourceLoaderOptions resources{};
  // Tool selection & MCP CLI overrides.
  pike::frontend::FrontendRuntime::ToolFlags tools{};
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

// Print-mode runner: compiles each prompt through the Context Compiler into an
// Inference Request, runs them in order in one session, and writes only the
// final successful assistant text to stdout. Diagnostics (including a
// truncated-response warning) go to stderr. Returns the process exit code (0
// on completion; non-zero on failure or a length-truncated final answer).
int RunPrintMode(const PrintOptions& options);

}  // namespace pike::cli
