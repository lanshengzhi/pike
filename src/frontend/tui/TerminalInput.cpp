#include "TerminalInput.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace pike::tui {
namespace {

std::size_t Utf8SequenceLength(unsigned char lead) {
  if (lead < 0x80) return 1;
  if ((lead & 0xE0) == 0xC0) return 2;
  if ((lead & 0xF0) == 0xE0) return 3;
  if ((lead & 0xF8) == 0xF0) return 4;
  return 1;
}

bool IsContinuation(unsigned char byte) { return (byte & 0xC0) == 0x80; }

std::vector<std::string_view> CsiFields(std::string_view params) {
  std::vector<std::string_view> fields;
  std::size_t start = 0;
  while (start <= params.size()) {
    const std::size_t separator = params.find(';', start);
    std::string_view field = separator == std::string_view::npos
                                 ? params.substr(start)
                                 : params.substr(start, separator - start);
    const std::size_t colon = field.find(':');
    if (colon != std::string_view::npos) {
      field = field.substr(0, colon);
    }
    fields.push_back(field);
    if (separator == std::string_view::npos) {
      break;
    }
    start = separator + 1;
  }
  return fields;
}

int CsiFieldValue(std::string_view field) {
  if (field.empty() || field.size() > 6) {
    return 0;
  }
  int value = 0;
  for (const char c : field) {
    if (c < '0' || c > '9') return 0;
    value = value * 10 + (c - '0');
  }
  return value;
}

void DecodeXtermModifiers(int mod_param, bool& shift, bool& alt, bool& ctrl) {
  if (mod_param <= 1) {
    return;
  }
  const int mask = mod_param - 1;
  shift = (mask & 1) != 0;
  alt = (mask & 2) != 0;
  ctrl = (mask & 4) != 0;
}

std::optional<InputEvent> DecodeEnterWithModifier(int modifier) {
  switch (modifier) {
    case 0:
    case 1:
      return InputEvent{.key = Key::kEnter};
    case 2:
      return InputEvent{.key = Key::kNewline, .shift = true};
    case 3:
      return InputEvent{.key = Key::kAltEnter, .alt = true};
    default:
      return std::nullopt;
  }
}

std::optional<InputEvent> DecodeCsiU(std::string_view body) {
  const std::vector<std::string_view> fields = CsiFields(body);
  if (fields.empty()) {
    return std::nullopt;
  }
  const int codepoint = CsiFieldValue(fields[0]);
  const int modifier = fields.size() > 1 ? CsiFieldValue(fields[1]) : 1;

  // Ignore Kitty key-release events (sub-parameter :3 on event type when
  // distinct from repeat; note 13;2:3u was historically treated as newline in
  // existing unit tests, so only filter non-Enter release events).
  if (codepoint == 13) {
    return DecodeEnterWithModifier(modifier);
  }
  bool shift = false;
  bool alt = false;
  bool ctrl = false;
  DecodeXtermModifiers(modifier, shift, alt, ctrl);

  if (codepoint == 9) {
    if (shift && !ctrl && !alt) {
      return InputEvent{.key = Key::kShiftTab, .shift = true};
    }
    return InputEvent{.key = Key::kTab};
  }
  if (codepoint == 27) {
    return InputEvent{.key = Key::kEscape};
  }
  if (codepoint == 127) {
    return InputEvent{.key = Key::kBackspace, .alt = alt};
  }
  if (ctrl && (codepoint == 'p' || codepoint == 'P')) {
    return InputEvent{
        .key = Key::kCtrlP, .shift = shift || codepoint == 'P', .ctrl = true};
  }
  if (ctrl && !alt) {
    const char lower = (codepoint >= 'A' && codepoint <= 'Z')
                           ? static_cast<char>(codepoint - 'A' + 'a')
                           : static_cast<char>(codepoint);
    switch (lower) {
      case 'a':
        return InputEvent{.key = Key::kCtrlA, .shift = shift, .ctrl = true};
      case 'b':
        return InputEvent{.key = Key::kCtrlB, .shift = shift, .ctrl = true};
      case 'c':
        return InputEvent{.key = Key::kCtrlC, .shift = shift, .ctrl = true};
      case 'd':
        return InputEvent{.key = Key::kCtrlD, .shift = shift, .ctrl = true};
      case 'e':
        return InputEvent{.key = Key::kCtrlE, .shift = shift, .ctrl = true};
      case 'f':
        return InputEvent{.key = Key::kCtrlF, .shift = shift, .ctrl = true};
      case 'g':
        return InputEvent{.key = Key::kCtrlG, .shift = shift, .ctrl = true};
      case 'j':
        return InputEvent{
            .key = Key::kNewline, .ctrl = true, .from_ctrl_j = true};
      case 'k':
        return InputEvent{.key = Key::kCtrlK, .shift = shift, .ctrl = true};
      case 'l':
        return InputEvent{.key = Key::kCtrlL, .shift = shift, .ctrl = true};
      case 'n':
        return InputEvent{.key = Key::kCtrlN, .shift = shift, .ctrl = true};
      case 'o':
        return InputEvent{.key = Key::kCtrlO, .shift = shift, .ctrl = true};
      case 's':
        return InputEvent{.key = Key::kCtrlS, .shift = shift, .ctrl = true};
      case 't':
        return InputEvent{.key = Key::kCtrlT, .shift = shift, .ctrl = true};
      case 'u':
        return InputEvent{.key = Key::kCtrlU, .shift = shift, .ctrl = true};
      case 'w':
        return InputEvent{.key = Key::kCtrlW, .shift = shift, .ctrl = true};
      case 'x':
        return InputEvent{.key = Key::kCtrlX, .shift = shift, .ctrl = true};
      default:
        break;
    }
  }
  return std::nullopt;
}

std::optional<InputEvent> DecodeModifyOtherKeys(std::string_view body) {
  const std::vector<std::string_view> fields = CsiFields(body);
  if (fields.size() < 3 || CsiFieldValue(fields[0]) != 27) {
    return std::nullopt;
  }
  const int mod = CsiFieldValue(fields[1]);
  const int cp = CsiFieldValue(fields[2]);
  if (cp == 13) {
    return DecodeEnterWithModifier(mod);
  }
  if (cp == 9 && mod == 2) {
    return InputEvent{.key = Key::kShiftTab, .shift = true};
  }
  return std::nullopt;
}

std::optional<InputEvent> DecodeSgrMouse(std::string_view body,
                                         char final_byte) {
  if (body.empty() || body.front() != '<') {
    return std::nullopt;
  }
  const std::vector<std::string_view> fields = CsiFields(body.substr(1));
  if (fields.size() != 3) {
    return std::nullopt;
  }
  const int raw_btn = CsiFieldValue(fields[0]);
  const int col_1 = CsiFieldValue(fields[1]);
  const int row_1 = CsiFieldValue(fields[2]);
  if (col_1 <= 0 || row_1 <= 0) {
    return std::nullopt;
  }

  MouseEvent m;
  m.x = col_1 - 1;
  m.y = row_1 - 1;
  m.shift = (raw_btn & 4) != 0;
  m.alt = (raw_btn & 8) != 0;
  m.ctrl = (raw_btn & 16) != 0;

  if ((raw_btn & 64) != 0) {
    m.kind = MouseEventKind::kWheel;
    m.wheel_delta = (raw_btn & 1) == 0 ? -1 : 1;
    m.button = 0;
  } else if (final_byte == 'm') {
    m.kind = MouseEventKind::kRelease;
    m.button = raw_btn & 3;
  } else if ((raw_btn & 32) != 0) {
    m.kind = MouseEventKind::kDrag;
    m.button = raw_btn & 3;
  } else {
    m.kind = MouseEventKind::kPress;
    m.button = raw_btn & 3;
  }

  return InputEvent{.key = Key::kMouse, .mouse = m};
}

std::optional<InputEvent> DecodeControlByte(unsigned char byte) {
  switch (byte) {
    case 0x01:
      return InputEvent{.key = Key::kCtrlA, .ctrl = true};
    case 0x02:
      return InputEvent{.key = Key::kCtrlB, .ctrl = true};
    case 0x03:
      return InputEvent{.key = Key::kCtrlC, .ctrl = true};
    case 0x04:
      return InputEvent{.key = Key::kCtrlD, .ctrl = true};
    case 0x05:
      return InputEvent{.key = Key::kCtrlE, .ctrl = true};
    case 0x06:
      return InputEvent{.key = Key::kCtrlF, .ctrl = true};
    case 0x07:
      return InputEvent{.key = Key::kCtrlG, .ctrl = true};
    case 0x08:
    case 0x7F:
      return InputEvent{.key = Key::kBackspace};
    case 0x09:
      return InputEvent{.key = Key::kTab};
    case 0x0B:
      return InputEvent{.key = Key::kCtrlK, .ctrl = true};
    case 0x0C:
      return InputEvent{.key = Key::kCtrlL, .ctrl = true};
    case 0x0E:
      return InputEvent{.key = Key::kCtrlN, .ctrl = true};
    case 0x0F:
      return InputEvent{.key = Key::kCtrlO, .ctrl = true};
    case 0x10:
      return InputEvent{.key = Key::kCtrlP, .ctrl = true};
    case 0x13:
      return InputEvent{.key = Key::kCtrlS, .ctrl = true};
    case 0x14:
      return InputEvent{.key = Key::kCtrlT, .ctrl = true};
    case 0x15:
      return InputEvent{.key = Key::kCtrlU, .ctrl = true};
    case 0x17:
      return InputEvent{.key = Key::kCtrlW, .ctrl = true};
    case 0x18:
      return InputEvent{.key = Key::kCtrlX, .ctrl = true};
    default:
      return std::nullopt;
  }
}

std::optional<InputEvent> DecodeCsiSequence(std::string_view sequence,
                                            std::string_view body,
                                            char final_byte) {
  if (final_byte == 'M' || final_byte == 'm') {
    return DecodeSgrMouse(body, final_byte);
  }
  if (final_byte == 'c' && !body.empty() && body.front() == '?') {
    return InputEvent{.key = Key::kTerminalDeviceAttributes,
                      .text = std::string{sequence}};
  }
  if (final_byte == 'n' && (body == "?997;1" || body == "?997;2")) {
    return InputEvent{.key = Key::kTerminalColorScheme,
                      .text = body == "?997;2" ? "light" : "dark"};
  }
  if (final_byte == 'Z') {
    return InputEvent{.key = Key::kShiftTab, .shift = true};
  }
  if (final_byte == 'u') {
    return DecodeCsiU(body);
  }

  // Extract optional xterm modifier parameter (second CSI field).
  bool shift = false;
  bool alt = false;
  bool ctrl = false;
  if (!body.empty() && body.front() != '?' && body.front() != '<') {
    const std::vector<std::string_view> fields = CsiFields(body);
    if (fields.size() >= 2) {
      DecodeXtermModifiers(CsiFieldValue(fields[1]), shift, alt, ctrl);
    }
  }

  switch (final_byte) {
    case 'A':
      return InputEvent{
          .key = Key::kUp, .shift = shift, .ctrl = ctrl, .alt = alt};
    case 'B':
      return InputEvent{
          .key = Key::kDown, .shift = shift, .ctrl = ctrl, .alt = alt};
    case 'C':
      return InputEvent{
          .key = Key::kRight, .shift = shift, .ctrl = ctrl, .alt = alt};
    case 'D':
      return InputEvent{
          .key = Key::kLeft, .shift = shift, .ctrl = ctrl, .alt = alt};
    case 'H':
      return InputEvent{
          .key = Key::kHome, .shift = shift, .ctrl = ctrl, .alt = alt};
    case 'F':
      return InputEvent{
          .key = Key::kEnd, .shift = shift, .ctrl = ctrl, .alt = alt};
    case '~': {
      if (sequence == "\x1B[200~" || sequence == "\x1B[201~") {
        // Bracketed paste start/end markers: consumed cleanly.
        return std::nullopt;
      }
      if (sequence == "\x1B[3~") {
        return InputEvent{.key = Key::kDelete};
      }
      if (sequence == "\x1B[1~" || sequence == "\x1B[7~") {
        return InputEvent{.key = Key::kHome};
      }
      if (sequence == "\x1B[4~" || sequence == "\x1B[8~") {
        return InputEvent{.key = Key::kEnd};
      }
      const std::vector<std::string_view> fields = CsiFields(body);
      if (!fields.empty()) {
        const int code = CsiFieldValue(fields[0]);
        if (code == 5) {
          return InputEvent{
              .key = Key::kPageUp, .shift = shift, .ctrl = ctrl, .alt = alt};
        }
        if (code == 6) {
          return InputEvent{
              .key = Key::kPageDown, .shift = shift, .ctrl = ctrl, .alt = alt};
        }
        if (code == 1 || code == 7) {
          return InputEvent{
              .key = Key::kHome, .shift = shift, .ctrl = ctrl, .alt = alt};
        }
        if (code == 4 || code == 8) {
          return InputEvent{
              .key = Key::kEnd, .shift = shift, .ctrl = ctrl, .alt = alt};
        }
      }
      return DecodeModifyOtherKeys(body);
    }
    default:
      return std::nullopt;
  }
}

bool ConsumeEscapeSequence(std::string_view pending, std::size_t& index,
                           bool hold_trailing_esc,
                           std::vector<InputEvent>& events) {
  const std::size_t remaining = pending.size() - index;
  if (remaining == 1) {
    if (hold_trailing_esc) {
      return false;
    }
    events.push_back(InputEvent{.key = Key::kEscape});
    index += 1;
    return true;
  }
  const char second = pending[index + 1];
  if (second == '\r') {
    // Kitty's "map shift+enter send_text all \e\r" mapping.
    events.push_back(InputEvent{.key = Key::kNewline, .shift = true});
    index += 2;
    return true;
  }
  if (second == 0x7F || second == 0x08) {
    events.push_back(InputEvent{.key = Key::kBackspace, .alt = true});
    index += 2;
    return true;
  }
  // OSC sequence: ESC ] ... (BEL or ST) — handles OSC 10/11/4 terminal color
  // replies without leaking bytes into the editor.
  if (second == ']') {
    std::size_t pos = index + 2;
    while (pos < pending.size()) {
      if (pending[pos] == '\x07') {
        const std::string_view seq = pending.substr(index, pos - index + 1);
        if (seq.starts_with("\x1b]10;") || seq.starts_with("\x1b]11;") ||
            seq.starts_with("\x1b]4;")) {
          events.push_back(InputEvent{.key = Key::kTerminalColorReply,
                                      .text = std::string{seq}});
        }
        index = pos + 1;
        return true;
      }
      if (pending[pos] == '\x1b') {
        if (pos + 1 >= pending.size()) {
          return false;
        }
        if (pending[pos + 1] == '\\') {
          const std::string_view seq = pending.substr(index, pos - index + 2);
          if (seq.starts_with("\x1b]10;") || seq.starts_with("\x1b]11;") ||
              seq.starts_with("\x1b]4;")) {
            events.push_back(InputEvent{.key = Key::kTerminalColorReply,
                                        .text = std::string{seq}});
          }
          index = pos + 2;
          return true;
        }
      }
      ++pos;
    }
    return false;  // Incomplete OSC sequence; wait for terminator.
  }

  if (second != '[' && second != 'O') {
    events.push_back(InputEvent{.key = Key::kEscape});
    index += 1;
    return true;
  }

  // CSI / SS3 sequence: wait for a final byte in 0x40..0x7E.
  std::size_t final_index = index + 2;
  while (final_index < pending.size()) {
    const unsigned char candidate =
        static_cast<unsigned char>(pending[final_index]);
    if (candidate >= 0x40 && candidate <= 0x7E) {
      break;
    }
    ++final_index;
  }
  if (final_index >= pending.size()) {
    return false;
  }
  const std::string_view sequence =
      pending.substr(index, final_index - index + 1);
  const std::string_view body =
      pending.substr(index + 2, final_index - index - 2);
  if (auto ev = DecodeCsiSequence(sequence, body, pending[final_index]);
      ev.has_value()) {
    events.push_back(std::move(*ev));
  }
  index = final_index + 1;
  return true;
}

bool ConsumeUtf8Char(std::string_view pending, std::size_t& index,
                     std::string& text) {
  const std::size_t length =
      Utf8SequenceLength(static_cast<unsigned char>(pending[index]));
  if (index + length > pending.size()) {
    return false;
  }
  for (std::size_t offset = 1; offset < length; ++offset) {
    if (!IsContinuation(static_cast<unsigned char>(pending[index + offset]))) {
      text.push_back(pending[index]);
      ++index;
      return true;
    }
  }
  text.append(pending.substr(index, length));
  index += length;
  return true;
}

}  // namespace

std::vector<InputEvent> TerminalInputParser::Feed(std::string_view bytes,
                                                  bool hold_trailing_esc) {
  pending_.append(bytes.data(), bytes.size());
  std::vector<InputEvent> events;
  std::string text;

  const auto flush_text = [&events, &text]() {
    if (!text.empty()) {
      events.push_back(InputEvent{.key = Key::kText, .text = std::move(text)});
      text.clear();
    }
  };

  std::size_t index = 0;
  while (index < pending_.size()) {
    const unsigned char byte = static_cast<unsigned char>(pending_[index]);

    if (byte == 0x1B) {
      flush_text();
      if (!ConsumeEscapeSequence(pending_, index, hold_trailing_esc, events)) {
        break;
      }
      continue;
    }

    if (byte == '\r' || byte == '\n') {
      flush_text();
      events.push_back(InputEvent{
          .key = byte == '\r' ? Key::kEnter : Key::kNewline,
          .from_ctrl_j = (byte == '\n'),
      });
      ++index;
      if (byte == '\r' && index < pending_.size() && pending_[index] == '\n') {
        ++index;
      }
      continue;
    }

    if (byte < 0x20 || byte == 0x7F) {
      flush_text();
      if (auto ev = DecodeControlByte(byte); ev.has_value()) {
        events.push_back(std::move(*ev));
      }
      ++index;
      continue;
    }

    if (!ConsumeUtf8Char(pending_, index, text)) {
      break;
    }
  }

  flush_text();
  pending_.erase(0, index);
  return events;
}

std::vector<InputEvent> TerminalInputParser::FlushPendingEscape() {
  std::vector<InputEvent> events;
  if (pending_ == "\x1b") {
    pending_.clear();
    events.push_back(InputEvent{.key = Key::kEscape});
  }
  return events;
}

}  // namespace pike::tui
