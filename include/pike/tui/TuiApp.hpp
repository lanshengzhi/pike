#pragma once

#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/MediaBlobStore.hpp"

#include <optional>
#include <string>
#include <vector>

namespace pike::tui {

// Options carried from the CLI into the interactive TUI frontend. Session
// construction happens inside RunTui; the TUI itself observes and mutates
// session state exclusively through `SessionChannel` (`SessionCommand` +
// `ReadModel` stream).
struct TuiOptions {
  // Shared runtime/session/resource/model CLI options.
  pike::frontend::SessionChannel::Options runtime{};
  // Interactive presentation overrides (`--tui-mode`, `--use-theme`).
  std::string tui_mode{};
  std::string use_theme{};
  // When true (`-r`/`--resume`), open the interactive session selector on
  // startup.
  bool open_resume_picker{false};
  // Prompt text prefilled into the editor when the TUI opens.
  std::string initial_prompt{};
  // Expand CLI @file arguments after the interactive loop is live.
  std::vector<std::string> initial_positionals{};
  // Initial prompt messages auto-submitted in order once the TUI starts
  // (populated from CLI positional and expanded `@file` arguments).
  std::vector<std::string> initial_messages{};
  // Image and PDF attachments from CLI `@file` arguments, attached to
  // `initial_messages[0]` (or staged as pending draft attachments when
  // `initial_messages` is empty).
  std::vector<pike::AttachmentInput> initial_attachments{};
  // Force verbose startup header and loaded resources (overrides quietStartup).
  bool verbose{false};
  // When true, open the in-TUI Project Trust selector immediately on startup.
  bool prompt_project_trust_on_startup{false};
  // Override the RenderScheduler frame-coalescing interval in milliseconds.
  // Unset uses RenderScheduler::kDefaultFrameInterval; tests set 0 to render
  // every update immediately, making paint counts and emitted byte totals
  // independent of machine speed.
  std::optional<int> render_frame_interval_ms{};
};

// Runs the interactive TUI on the current TTY. Returns a process exit code:
// 0 on a clean operator exit, 130/143/129 on external SIGINT/SIGTERM/SIGHUP,
// 2 for configuration/setup errors, 1 for a terminal or runtime failure.
[[nodiscard]] int RunTui(const TuiOptions& options);

}  // namespace pike::tui
