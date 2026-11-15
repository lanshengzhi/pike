#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

enum class Key : std::uint8_t {
  kText = 0,
  // kEnter submits the editor. kNewline inserts a line break: Ctrl+J (0x0A),
  // Shift+Enter (CSI-u / modifyOtherKeys), and the Kitty "send_text" form
  // ESC CR all map here.
  kEnter,
  kNewline,
  kTab,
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
  // Alt+Enter (CSI-u / modifyOtherKeys). Reserved for the follow-up queue;
  // TuiApp::AdmitFollowUp is the single admission point for it.
  kAltEnter,
};

struct InputEvent {
  Key key{Key::kText};
  std::string text{};  // UTF-8 text for Key::kText.
};

// Incremental TTY byte parser. Raw-mode input arrives in arbitrary chunks;
// escape sequences and UTF-8 code points may straddle reads. A lone ESC at
// the end of a chunk is reported immediately as kEscape (terminals send arrow
// keys as one write in practice), so ESC still cancels overlays instantly.
class TerminalInputParser {
 public:
  [[nodiscard]] std::vector<InputEvent> Feed(std::string_view bytes);

 private:
  std::string pending_{};
};

}  // namespace pike::tui
