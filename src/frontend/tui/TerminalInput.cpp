#include "TerminalInput.hpp"

#include <cstddef>
#include <string_view>
#include <vector>

namespace pike::tui {
namespace {

std::size_t Utf8SequenceLength(unsigned char lead) {
  if (lead < 0x80) {
    return 1;
  }
  if ((lead & 0xE0) == 0xC0) {
    return 2;
  }
  if ((lead & 0xF0) == 0xE0) {
    return 3;
  }
  if ((lead & 0xF8) == 0xF0) {
    return 4;
  }
  return 1;  // Invalid lead byte: consume it so the parser cannot stall.
}

bool IsContinuation(unsigned char byte) { return (byte & 0xC0) == 0x80; }

// Splits the parameter part of a CSI sequence into ';'-separated fields,
// dropping any ':sub-parameter' suffix (Kitty event/alternate-key forms).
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

// 0 when the field is missing or not a plain decimal number.
int CsiFieldValue(std::string_view field) {
  if (field.empty() || field.size() > 4) {
    return 0;
  }
  int value = 0;
  for (const char c : field) {
    if (c < '0' || c > '9') {
      return 0;
    }
    value = value * 10 + (c - '0');
  }
  return value;
}

// CSI-u / modifyOtherKeys Enter variants. Modifiers are 1-indexed bit masks:
// 2 = Shift, 3 = Alt, 5 = Ctrl+Shift, ... Only the two we bind are decoded.
Key EnterKeyForModifier(int modifier) {
  switch (modifier) {
    case 0:
    case 1:
      return Key::kEnter;
    case 2:
      return Key::kNewline;  // Shift+Enter
    case 3:
      return Key::kAltEnter;
    default:
      return Key::kText;
  }
}

Key KeyForCsiU(std::string_view sequence) {
  // sequence is the whole CSI body without ESC '[' and without the 'u'.
  const std::vector<std::string_view> fields = CsiFields(sequence);
  if (fields.empty() || CsiFieldValue(fields[0]) != 13) {
    return Key::kText;
  }
  const int modifier = fields.size() > 1 ? CsiFieldValue(fields[1]) : 0;
  return EnterKeyForModifier(modifier);
}

// xterm modifyOtherKeys: CSI 27 ; <modifier> ; <codepoint> ~
Key KeyForModifyOtherKeys(std::string_view sequence) {
  const std::vector<std::string_view> fields = CsiFields(sequence);
  if (fields.size() < 3 || CsiFieldValue(fields[0]) != 27 ||
      CsiFieldValue(fields[2]) != 13) {
    return Key::kText;
  }
  return EnterKeyForModifier(CsiFieldValue(fields[1]));
}

Key KeyForControl(unsigned char byte) {
  switch (byte) {
    case 0x09:
      return Key::kTab;
    case 0x03:
      return Key::kCtrlC;
    case 0x04:
      return Key::kCtrlD;
    case 0x0C:
      return Key::kCtrlL;
    case 0x15:
      return Key::kCtrlU;
    case 0x17:
      return Key::kCtrlW;
    case 0x08:
    case 0x7F:
      return Key::kBackspace;
    default:
      return Key::kText;
  }
}

}  // namespace

std::vector<InputEvent> TerminalInputParser::Feed(std::string_view bytes) {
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
      const std::size_t remaining = pending_.size() - index;
      if (remaining == 1) {
        events.push_back(InputEvent{.key = Key::kEscape});
        index += 1;
        continue;
      }
      const char second = pending_[index + 1];
      if (second == '\r') {
        // Kitty's "map shift+enter send_text all \e\r" mapping.
        events.push_back(InputEvent{.key = Key::kNewline});
        index += 2;
        continue;
      }
      if (second != '[' && second != 'O') {
        events.push_back(InputEvent{.key = Key::kEscape});
        index += 1;
        continue;
      }
      // CSI / SS3 sequence: wait for a final byte in 0x40..0x7E.
      std::size_t final_index = index + 2;
      while (final_index < pending_.size()) {
        const unsigned char candidate =
            static_cast<unsigned char>(pending_[final_index]);
        if (candidate >= 0x40 && candidate <= 0x7E) {
          break;
        }
        ++final_index;
      }
      if (final_index >= pending_.size()) {
        break;  // Incomplete sequence: keep it for the next read.
      }
      const std::string sequence =
          pending_.substr(index, final_index - index + 1);
      const std::string_view body =
          std::string_view{pending_}.substr(index + 2, final_index - index - 2);
      const char final_byte = pending_[final_index];
      Key key = Key::kText;
      switch (final_byte) {
        case 'A':
          key = Key::kUp;
          break;
        case 'B':
          key = Key::kDown;
          break;
        case 'C':
          key = Key::kRight;
          break;
        case 'D':
          key = Key::kLeft;
          break;
        case 'H':
          key = Key::kHome;
          break;
        case 'F':
          key = Key::kEnd;
          break;
        case 'u':
          key = KeyForCsiU(body);
          break;
        case '~':
          if (sequence == "\x1B[3~") {
            key = Key::kDelete;
          } else if (sequence == "\x1B[1~" || sequence == "\x1B[7~") {
            key = Key::kHome;
          } else if (sequence == "\x1B[4~" || sequence == "\x1B[8~") {
            key = Key::kEnd;
          } else {
            key = KeyForModifyOtherKeys(body);
          }
          break;
        default:
          break;
      }
      if (key != Key::kText) {
        events.push_back(InputEvent{.key = key});
      }
      index = final_index + 1;
      continue;
    }

    if (byte == '\r' || byte == '\n') {
      flush_text();
      // Enter submits; Ctrl+J (0x0A) inserts a newline, matching every terminal
      // that reports Shift+Enter as a plain LF.
      events.push_back(
          InputEvent{.key = byte == '\r' ? Key::kEnter : Key::kNewline});
      ++index;
      if (byte == '\r' && index < pending_.size() && pending_[index] == '\n') {
        ++index;
      }
      continue;
    }

    if (byte < 0x20 || byte == 0x7F) {
      flush_text();
      const Key key = KeyForControl(byte);
      if (key != Key::kText) {
        events.push_back(InputEvent{.key = key});
      }
      ++index;
      continue;
    }

    const std::size_t length = Utf8SequenceLength(byte);
    if (index + length > pending_.size()) {
      break;  // Incomplete UTF-8 code point: keep it for the next read.
    }
    bool valid = true;
    for (std::size_t offset = 1; offset < length; ++offset) {
      if (!IsContinuation(
              static_cast<unsigned char>(pending_[index + offset]))) {
        valid = false;
        break;
      }
    }
    if (!valid) {
      // Preserve forward progress instead of stalling on malformed bytes.
      text.push_back(pending_[index]);
      ++index;
      continue;
    }
    text.append(pending_, index, length);
    index += length;
  }

  flush_text();
  pending_.erase(0, index);
  return events;
}

}  // namespace pike::tui
