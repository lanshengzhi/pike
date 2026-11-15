#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

enum class Key : std::uint8_t {
  kText = 0,
  kEnter,
  kBackspace,
  kDelete,
  kLeft,
  kRight,
  kUp,
  kDown,
  kHome,
  kEnd,
  kEscape,
  kCtrlC,
  kCtrlD,
  kCtrlL,
  kCtrlU,
  kCtrlW,
};

struct InputEvent {
  Key key{Key::kText};
  std::string text{};  // UTF-8 text for Key::kText.
};

// Incremental TTY byte parser. Raw-mode input arrives in arbitrary chunks;
// escape sequences and UTF-8 code points may straddle reads. A lone ESC at
// the end of a chunk is reported immediately as kEscape (terminals send arrow
// keys as one write in practice).
class TerminalInputParser {
 public:
  [[nodiscard]] std::vector<InputEvent> Feed(std::string_view bytes);

 private:
  std::string pending_{};
};

}  // namespace pike::tui
