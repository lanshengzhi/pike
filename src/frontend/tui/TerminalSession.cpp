#include "TerminalSession.hpp"

#include <cerrno>
#include <cstring>
#include <unistd.h>

namespace pike::tui {

pike::Result<RawTerminal> RawTerminal::Enable() {
  RawTerminal terminal;
  if (::tcgetattr(STDIN_FILENO, &terminal.original_) != 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      std::string{"cannot read terminal attributes: "} +
                          std::strerror(errno));
  }
  termios raw = terminal.original_;
  ::cfmakeraw(&raw);
  raw.c_cc[VMIN] = 1;
  raw.c_cc[VTIME] = 0;
  if (::tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      std::string{"cannot enable raw terminal mode: "} +
                          std::strerror(errno));
  }
  terminal.active_ = true;
  return terminal;
}

RawTerminal::RawTerminal(RawTerminal&& other) noexcept
    : original_(other.original_), active_(other.active_) {
  other.active_ = false;
}

RawTerminal& RawTerminal::operator=(RawTerminal&& other) noexcept {
  if (this != &other) {
    Restore();
    original_ = other.original_;
    active_ = other.active_;
    other.active_ = false;
  }
  return *this;
}

RawTerminal::~RawTerminal() { Restore(); }

void RawTerminal::Restore() {
  if (!active_) {
    return;
  }
  active_ = false;
  (void)::tcsetattr(STDIN_FILENO, TCSANOW, &original_);
}

}  // namespace pike::tui
