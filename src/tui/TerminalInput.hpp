#pragma once

#include <cstdint>
#include <optional>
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
  kShiftTab,
  kBackspace,
  kDelete,
  kInsert,
  kClear,
  kLeft,
  kRight,
  kUp,
  kDown,
  kHome,
  kEnd,
  kPageUp,
  kPageDown,
  kEscape,
  kF1,
  kF2,
  kF3,
  kF4,
  kF5,
  kF6,
  kF7,
  kF8,
  kF9,
  kF10,
  kF11,
  kF12,
  // Alt+Enter (CSI-u / modifyOtherKeys). Reserved for the follow-up queue.
  kAltEnter,
  // Generalized modified ASCII key (letter, digit, space, or symbol in `text`
  // with one or more modifiers, including all Ctrl+<key> combinations). Never
  // used for plain unmodified text.
  kModifiedChar,
  // SGR mouse event (`\x1b[<btn;x;yM` / `m`).
  kMouse,
  // Terminal OSC 10/11/4 color query response (raw sequence in `text`).
  kTerminalColorReply,
  // Terminal primary device attributes response (`\x1b[?...c`).
  kTerminalDeviceAttributes,
  // Terminal color scheme notification (`\x1b[?997;1n` dark / `2n` light).
  kTerminalColorScheme,
  // Kitty keyboard protocol query reply (`\x1b[?<flags>u`, raw sequence in
  // `text`).
  kTerminalKeyboardProtocol,
  // OSC 7501 program status feature-detection reply (`\x1b]7501;?...`).
  kTerminalProgramStatusReply,
  // Bracketed paste payload (`\x1b[200~` .. `\x1b[201~`, raw bytes in `text`).
  kPaste,
};

enum class MouseEventKind : std::uint8_t {
  kPress = 0,
  kRelease,
  kDrag,
  kWheel,
};

struct MouseEvent {
  MouseEventKind kind{MouseEventKind::kPress};
  int button{0};       // 0=left, 1=middle, 2=right
  int x{0};            // 0-based column
  int y{0};            // 0-based row
  int wheel_delta{0};  // -1=up, +1=down
  bool shift{false};
  bool alt{false};
  bool ctrl{false};
};

struct InputEvent {
  Key key{Key::kText};
  std::string text{};  // UTF-8 text for kText / kModifiedChar, raw paste
                       // payload for kPaste, or raw reply.
  bool shift{false};
  bool ctrl{false};
  bool alt{false};
  bool super{false};
  bool from_ctrl_j{false};
  MouseEvent mouse{};

  // Returns true for an unmodified `Ctrl+<ch>` keystroke (excluding Shift,
  // Alt, and Super combinations such as `Ctrl+Shift+C`).
  [[nodiscard]] bool IsCtrl(char ch) const noexcept {
    return key == Key::kModifiedChar && ctrl && !shift && !alt && !super &&
           text.size() == 1 && text[0] == ch;
  }
};

// Parses a Kitty keyboard protocol query reply (`\x1b[?<flags>u`) and returns
// the reported flags bitmask, or std::nullopt if malformed.
[[nodiscard]] std::optional<int> ParseKittyKeyboardProtocolReply(
    std::string_view sequence);

// Incremental TTY byte parser. Raw-mode input arrives in arbitrary chunks;
// escape sequences, OSC color replies, SGR mouse sequences, and UTF-8 code
// points may straddle reads.
class TerminalInputParser {
 public:
  // Configures whether Kitty keyboard protocol mode is active (affects
  // ambiguous legacy ESC+CR interpretation between Alt+Enter and Shift+Enter).
  void SetKittyProtocolActive(bool active) noexcept {
    kitty_protocol_active_ = active;
  }
  [[nodiscard]] bool kitty_protocol_active() const noexcept {
    return kitty_protocol_active_;
  }

  // When `hold_trailing_esc` is false (default), a lone trailing ESC is
  // reported immediately as `Key::kEscape`. When true, a lone trailing ESC is
  // buffered until the next read or `FlushPendingEscape()` (driven by
  // `PIKE_TUI_ESC_TIMEOUT` on the EventLoop).
  [[nodiscard]] std::vector<InputEvent> Feed(std::string_view bytes,
                                             bool hold_trailing_esc = false);

  [[nodiscard]] bool HasPendingEscape() const noexcept {
    return !in_paste_ && pending_ == "\x1b";
  }

  [[nodiscard]] std::vector<InputEvent> FlushPendingEscape();

 private:
  std::string pending_{};
  bool kitty_protocol_active_{false};
  bool in_paste_{false};
  std::string paste_buffer_{};
};

}  // namespace pike::tui
