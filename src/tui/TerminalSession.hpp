#pragma once

#include "pike/support/Result.hpp"
#include "pike/tui/TuiSession.hpp"

#include <termios.h>

namespace pike::tui {

// RAII raw-mode terminal owner. Restores the exact original termios on
// destruction so an interrupted or failed TUI never leaves the shell in raw
// mode. Also supports Suspend()/Resume() for spawning external editors.
class RawTerminal {
 public:
  static pike::Result<RawTerminal> Enable();

  RawTerminal(RawTerminal&& other) noexcept;
  RawTerminal& operator=(RawTerminal&& other) noexcept;
  RawTerminal(const RawTerminal&) = delete;
  RawTerminal& operator=(const RawTerminal&) = delete;
  ~RawTerminal();

  void Suspend();
  [[nodiscard]] pike::Status Resume();

  [[nodiscard]] bool active() const { return active_; }

 private:
  RawTerminal() = default;
  void Restore();

  termios original_{};
  termios raw_{};
  bool has_original_{false};
  bool active_{false};
};

// Current terminal dimensions from TIOCGWINSZ, with COLUMNS/LINES and 80x24
// fallback. Viewport clamping stays owned by DifferentialRenderer::SetSize.
[[nodiscard]] TerminalSize QueryTerminalSize(int fd = 1);

}  // namespace pike::tui
