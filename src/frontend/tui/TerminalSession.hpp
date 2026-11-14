#pragma once

#include "pike/support/Result.hpp"

#include <termios.h>

namespace pike::tui {

// RAII raw-mode terminal owner. Restores the exact original termios on
// destruction so an interrupted or failed TUI never leaves the shell in raw
// mode. Input/output file descriptors are the process's STDIN/STDOUT.
class RawTerminal {
 public:
  static pike::Result<RawTerminal> Enable();

  RawTerminal(RawTerminal&& other) noexcept;
  RawTerminal& operator=(RawTerminal&& other) noexcept;
  RawTerminal(const RawTerminal&) = delete;
  RawTerminal& operator=(const RawTerminal&) = delete;
  ~RawTerminal();

  [[nodiscard]] bool active() const { return active_; }

 private:
  RawTerminal() = default;
  void Restore();

  termios original_{};
  bool active_{false};
};

}  // namespace pike::tui
