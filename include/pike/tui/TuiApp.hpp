#pragma once

#include "pike/ai/Thinking.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/SessionCoordinator.hpp"

#include <optional>
#include <string>
#include <vector>

namespace pike::tui {

// Options carried from the CLI into the interactive TUI frontend. Session
// construction (journal, history, provider adapter, tool pipeline) happens
// inside RunTui; the TUI itself observes and mutates session state exclusively
// through SessionCommand + the ReadModel stream (ADR-0004).
struct TuiOptions {
  pike::session::SessionOpenSpec session{};
  // Configuration, Project Trust, Context Files, Skills, and Prompt Templates
  // CLI overrides (ADR-0008).
  pike::config::ResourceLoaderOptions resources{};
  // Tool selection & MCP CLI overrides.
  pike::frontend::FrontendRuntime::ToolFlags tools{};
  // Model/thinking/startup CLI overrides.
  std::string model_pattern{};
  std::vector<std::string> model_scope_patterns{};
  std::optional<pike::ai::ThinkingLevel> thinking_level{};
  // Interactive presentation overrides (`--tui-mode`, `--use-theme`).
  std::string tui_mode{};
  std::string use_theme{};
  bool offline{false};
  bool verbose{false};
  // When true (`-r`/`--resume`), open the interactive session selector on
  // startup.
  bool open_resume_picker{false};
  // Prompt text prefilled into the editor when the TUI opens (e.g. a
  // positional CLI prompt without --print). It is not submitted
  // automatically.
  std::string initial_prompt{};
};

// Runs the interactive TUI on the current TTY. Returns a process exit code:
// 0 on a clean exit, 2 for configuration/setup errors, 1 for a terminal or
// runtime failure. The caller must only invoke this with stdin/stdout
// attached to a terminal; otherwise use the print-mode frontend.
[[nodiscard]] int RunTui(const TuiOptions& options);

}  // namespace pike::tui
