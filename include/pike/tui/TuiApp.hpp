#pragma once

#include "pike/frontend/FrontendRuntime.hpp"

#include <string>

namespace pike::tui {

// Options carried from the CLI into the interactive TUI frontend. Session
// construction (journal, history, provider adapter, tool pipeline) happens
// inside RunTui; the TUI itself observes and mutates session state exclusively
// through SessionCommand + the ReadModel stream (ADR-0004).
struct TuiOptions {
  // Shared runtime/session/resource/model CLI options.
  pike::frontend::FrontendRuntime::Options runtime{};
  // Interactive presentation overrides (`--tui-mode`, `--use-theme`).
  std::string tui_mode{};
  std::string use_theme{};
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
