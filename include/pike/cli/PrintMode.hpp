#pragma once

#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::cli {

enum class PrintOutputMode : std::uint8_t {
  kText = 0,
  kJson,
};

struct BuiltPrompts {
  std::vector<std::string> prompts{};
  // Image attachments decoded from `@path` arguments, attached to `prompts[0]`.
  std::vector<pike::ai::ImageBlock> initial_images{};
};

struct PrintOptions {
  // Output format: `kText` (default, final assistant text only) or `kJson`
  // (`--mode json`, strict LF-delimited pi-canonical JSONL stream).
  PrintOutputMode output_mode{PrintOutputMode::kText};
  // Ordered prompts for one print invocation. The first prompt already
  // includes any piped stdin prefix and @file text; later entries run as
  // follow-up prompts in the same session. Empty means no prompt to run.
  std::vector<std::string> prompts{};
  // Image attachments from `@image` arguments attached to `prompts[0]`.
  std::vector<pike::ai::ImageBlock> initial_images{};
  // Session opening spec derived from CLI flags (`-c`, `--session`,
  // `--session-id`, `--session-dir`, `--fork`, `--no-session`, `-n`/`--name`).
  pike::session::SessionOpenSpec session{};
  // Configuration, Project Trust, Context Files, Skills, and Prompt Templates
  // CLI overrides (ADR-0008).
  pike::config::ResourceLoaderOptions resources{};
  // Tool selection & MCP CLI overrides.
  pike::frontend::FrontendRuntime::ToolFlags tools{};
  // Model / thinking / startup CLI overrides.
  std::string model_pattern{};
  std::vector<std::string> model_scope_patterns{};
  std::optional<pike::ai::ThinkingLevel> thinking_level{};
  bool offline{false};
  bool verbose{false};
};

// Reads piped stdin to EOF. main calls this only when stdin is not a TTY so
// the interactive TUI never competes with a script for input.
[[nodiscard]] Result<std::string> ReadPipedStdin();

// Builds ordered prompts and image attachments from raw positional arguments.
// Positionals that start with '@' name files: supported image files are
// base64-encoded into `initial_images` (with a `<file name="path">` tag), while
// text files are folded into the first prompt as `<file name="path">` blocks
// (UTF-8 BOM stripped). All other positionals are prompts. `stdin_content` is
// prepended to the first prompt.
[[nodiscard]] Result<BuiltPrompts> BuildPrintInput(
    std::span<const std::string> positionals, std::string_view stdin_content);

// Text-only convenience wrapper preserving existing test call sites.
[[nodiscard]] Result<std::vector<std::string>> BuildPrintPrompts(
    std::span<const std::string> positionals, std::string_view stdin_content);

// Print-mode runner (`--mode text` and `--mode json`): runs prompts in order in
// one session and projects output strictly from the ReadModel stream. Returns
// 0 on completion; non-zero on failure, abort, or length-truncated answer.
int RunPrintMode(const PrintOptions& options);

}  // namespace pike::cli
