#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

enum class Key : std::uint8_t {
  kText = 0,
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
  kAltEnter,
  kModifiedChar,
  kMouse,
  kTerminalColorReply,
  kTerminalDeviceAttributes,
  kTerminalColorScheme,
  kTerminalKeyboardProtocol,
  kTerminalProgramStatusReply,
  kTerminalCellSize,
  kPaste,
};

enum class MouseEventKind : std::uint8_t {
  kPress = 0,
  kRelease,
  kDrag,
  kWheel
};

struct MouseEvent {
  MouseEventKind kind{MouseEventKind::kPress};
  int button{0}, x{0}, y{0}, wheel_delta{0};
  bool shift{false}, alt{false}, ctrl{false};
};

struct InputEvent {
  Key key{Key::kText};
  std::string text{};
  bool shift{false}, ctrl{false}, alt{false}, super{false}, from_ctrl_j{false};
  MouseEvent mouse{};

  [[nodiscard]] bool IsCtrl(char ch) const noexcept {
    return key == Key::kModifiedChar && ctrl && !shift && !alt && !super &&
           text.size() == 1 && text[0] == ch;
  }
};

struct CellSizeReply {
  int width_px{0};
  int height_px{0};
  bool operator==(const CellSizeReply&) const = default;
};

[[nodiscard]] std::optional<int> ParseKittyKeyboardProtocolReply(
    std::string_view sequence);
[[nodiscard]] std::optional<CellSizeReply> ParseCellSizeReply(
    std::string_view sequence);

class TerminalInputParser {
 public:
  void SetKittyProtocolActive(bool active) noexcept {
    kitty_protocol_active_ = active;
  }
  [[nodiscard]] bool kitty_protocol_active() const noexcept {
    return kitty_protocol_active_;
  }
  [[nodiscard]] std::vector<InputEvent> Feed(std::string_view bytes,
                                             bool hold_trailing_esc = false);
  [[nodiscard]] bool HasPendingInput() const noexcept {
    return in_paste_ || !pending_.empty();
  }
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
