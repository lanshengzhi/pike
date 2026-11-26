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
  terminal.raw_ = terminal.original_;
  ::cfmakeraw(&terminal.raw_);
  terminal.raw_.c_cc[VMIN] = 1;
  terminal.raw_.c_cc[VTIME] = 0;
  if (::tcsetattr(STDIN_FILENO, TCSANOW, &terminal.raw_) != 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      std::string{"cannot enable raw terminal mode: "} +
                          std::strerror(errno));
  }
  terminal.has_original_ = true;
  terminal.active_ = true;
  return terminal;
}

RawTerminal::RawTerminal(RawTerminal&& other) noexcept
    : original_(other.original_),
      raw_(other.raw_),
      has_original_(other.has_original_),
      active_(other.active_) {
  other.active_ = false;
  other.has_original_ = false;
}

RawTerminal& RawTerminal::operator=(RawTerminal&& other) noexcept {
  if (this != &other) {
    Restore();
    original_ = other.original_;
    raw_ = other.raw_;
    has_original_ = other.has_original_;
    active_ = other.active_;
    other.active_ = false;
    other.has_original_ = false;
  }
  return *this;
}

RawTerminal::~RawTerminal() { Restore(); }

void RawTerminal::Suspend() { Restore(); }

pike::Status RawTerminal::Resume() {
  if (!has_original_ || active_) {
    return pike::Ok();
  }
  if (::tcsetattr(STDIN_FILENO, TCSANOW, &raw_) != 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      std::string{"cannot re-enable raw terminal mode: "} +
                          std::strerror(errno));
  }
  active_ = true;
  return pike::Ok();
}

void RawTerminal::Restore() {
  if (!active_) {
    return;
  }
  active_ = false;
  (void)::tcsetattr(STDIN_FILENO, TCSANOW, &original_);
}

}  // namespace pike::tui
