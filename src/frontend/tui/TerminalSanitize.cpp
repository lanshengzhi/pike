#include "TerminalSanitize.hpp"

#include <utf8proc.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace pike::tui {
namespace {

constexpr unsigned char kAsciiBel = 0x07;
constexpr unsigned char kAsciiCan = 0x18;
constexpr unsigned char kAsciiSub = 0x1A;
constexpr unsigned char kAsciiEsc = 0x1B;
constexpr unsigned char kAsciiDel = 0x7F;

// Bounds invisible byte growth while preserving ordinary combining sequences.
constexpr int kMaxZeroWidthPerBase = 8;

constexpr bool IsTextByte(unsigned char byte) noexcept {
  return byte == '\t' || byte == '\n' || (byte >= 0x20 && byte != kAsciiDel);
}

constexpr bool CancelsSequence(unsigned char byte) noexcept {
  // CAN and SUB are ECMA-48 cancellation bytes. LF also bounds malformed
  // sequences in streamed, line-oriented output.
  return byte == '\n' || byte == kAsciiCan || byte == kAsciiSub;
}

constexpr bool IsEscapeIntermediate(unsigned char byte) noexcept {
  return byte >= 0x20 && byte <= 0x2F;
}

constexpr bool IsEscapeFinal(unsigned char byte) noexcept {
  return byte >= 0x30 && byte <= 0x7E;
}

constexpr bool IsCsiFinal(unsigned char byte) noexcept {
  return byte >= 0x40 && byte <= 0x7E;
}

// Terminal format controls and C1 controls can hide, reorder, or corrupt
// content even when assigned zero display width. Variation selectors remain
// available for emoji presentation.
bool CodepointRequiresSubstitution(utf8proc_int32_t cp) noexcept {
  if (cp >= 0x0080 && cp <= 0x009F) {
    return true;  // C1 controls
  }
  if (cp == 0x00AD || cp == 0x034F || cp == 0x061C) {
    return true;  // soft hyphen, combining grapheme joiner, Arabic letter mark
  }
  if (cp == 0x115F || cp == 0x1160 || cp == 0x180E) {
    return true;  // Hangul fillers, Mongolian vowel separator
  }
  if (cp >= 0x200B && cp <= 0x200F) {
    return true;  // ZWSP, ZWNJ, ZWJ, LRM, RLM
  }
  if (cp >= 0x2028 && cp <= 0x202E) {
    return true;  // line/paragraph separators, BiDi overrides/embeddings
  }
  if (cp >= 0x2060 && cp <= 0x206F) {
    return true;  // word joiner, BiDi isolates, deprecated format controls
  }
  if (cp == 0x3164 || cp == 0xFEFF || cp == 0xFFA0) {
    return true;  // Hangul fillers, BOM / ZWNBSP
  }
  if (cp >= 0xFFF9 && cp <= 0xFFFB) {
    return true;  // interlinear annotation marks
  }
  if (cp >= 0xE0000 && cp <= 0xE007F) {
    return true;  // language tags
  }
  const utf8proc_category_t category = utf8proc_category(cp);
  return category == UTF8PROC_CATEGORY_CC || category == UTF8PROC_CATEGORY_CS;
}

}  // namespace

CtrlStrip::ByteAction CtrlStrip::Step(unsigned char byte) noexcept {
  switch (state_) {
    case State::kText:
      if (byte == kAsciiEsc) {
        state_ = State::kEscape;
      } else if (IsTextByte(byte)) {
        return ByteAction::kEmit;
      }
      return ByteAction::kConsume;

    case State::kEscape:
      if (byte == '[') {
        state_ = State::kCsi;
      } else if (byte == ']') {
        state_ = State::kOsc;
      } else if (byte == 'P' || byte == '^' || byte == '_' || byte == 'X') {
        state_ = State::kControlString;
      } else if (IsEscapeIntermediate(byte)) {
        state_ = State::kEscapeIntermediate;
      } else if (IsEscapeFinal(byte)) {
        state_ = State::kText;
      } else {
        state_ = State::kText;
        return ByteAction::kReprocess;
      }
      return ByteAction::kConsume;

    case State::kCsi:
      if (CancelsSequence(byte)) {
        state_ = State::kText;
        return ByteAction::kReprocess;
      }
      if (IsCsiFinal(byte)) {
        state_ = State::kText;
      }
      return ByteAction::kConsume;

    case State::kOsc:
      if (CancelsSequence(byte)) {
        state_ = State::kText;
        return ByteAction::kReprocess;
      }
      if (byte == kAsciiBel) {
        state_ = State::kText;
      } else if (byte == kAsciiEsc) {
        state_ = State::kOscEscape;
      }
      return ByteAction::kConsume;

    case State::kOscEscape:
      if (byte == '\\') {
        state_ = State::kText;
        return ByteAction::kConsume;
      }
      if (CancelsSequence(byte)) {
        state_ = State::kText;
      } else {
        state_ = State::kOsc;
      }
      return ByteAction::kReprocess;

    case State::kControlString:
      if (CancelsSequence(byte)) {
        state_ = State::kText;
        return ByteAction::kReprocess;
      }
      if (byte == kAsciiEsc) {
        state_ = State::kControlStringEscape;
      }
      return ByteAction::kConsume;

    case State::kControlStringEscape:
      if (byte == '\\') {
        state_ = State::kText;
        return ByteAction::kConsume;
      }
      if (CancelsSequence(byte)) {
        state_ = State::kText;
      } else {
        state_ = State::kControlString;
      }
      return ByteAction::kReprocess;

    case State::kEscapeIntermediate:
      if (CancelsSequence(byte)) {
        state_ = State::kText;
        return ByteAction::kReprocess;
      }
      if (IsEscapeFinal(byte)) {
        state_ = State::kText;
      }
      return ByteAction::kConsume;
  }
  return ByteAction::kConsume;
}

void CtrlStrip::Feed(std::string_view input, std::string& output) {
  output.reserve(output.size() + input.size());
  for (const char raw : input) {
    const auto byte = static_cast<unsigned char>(raw);
    ByteAction action = ByteAction::kConsume;
    do {
      action = Step(byte);
    } while (action == ByteAction::kReprocess);
    if (action == ByteAction::kEmit) {
      output.push_back(raw);
    }
  }
}

std::string CtrlStrip::Feed(std::string_view input) {
  std::string out;
  Feed(input, out);
  return out;
}

std::string StripTerminalControls(std::string_view input) {
  CtrlStrip strip;
  return strip.Feed(input);
}

std::string StripTerminalControlsOneLine(std::string_view input) {
  std::string out = StripTerminalControls(input);
  for (char& ch : out) {
    if (ch == '\n' || ch == '\t') {
      ch = ' ';
    }
  }
  return out;
}

std::string SanitizeForDisplay(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  int zero_width_run = 0;
  std::size_t offset = 0;
  while (offset < text.size()) {
    const auto byte = static_cast<unsigned char>(text[offset]);
    if (byte < 0x80) {
      if (IsTextByte(byte)) {
        out.push_back(static_cast<char>(byte));
      } else {
        out.push_back('?');
      }
      zero_width_run = 0;
      ++offset;
      continue;
    }

    utf8proc_int32_t cp = -1;
    const utf8proc_ssize_t decoded = utf8proc_iterate(
        reinterpret_cast<const utf8proc_uint8_t*>(text.data() + offset),
        static_cast<utf8proc_ssize_t>(text.size() - offset), &cp);
    if (decoded <= 0 || cp < 0) {
      out.push_back('?');
      zero_width_run = 0;
      ++offset;
      continue;
    }

    const auto cp_len = static_cast<std::size_t>(decoded);
    if (CodepointRequiresSubstitution(cp)) {
      out.push_back('?');
      zero_width_run = 0;
    } else {
      const int cells = utf8proc_charwidth(cp);
      if (cells <= 0) {
        if (zero_width_run < kMaxZeroWidthPerBase) {
          out.append(text.data() + offset, cp_len);
          ++zero_width_run;
        }
      } else {
        out.append(text.data() + offset, cp_len);
        zero_width_run = 0;
      }
    }
    offset += cp_len;
  }
  return out;
}

std::string FlattenForDisplay(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  bool previous_was_space = true;
  int zero_width_run = 0;
  std::size_t offset = 0;
  while (offset < text.size()) {
    const auto byte = static_cast<unsigned char>(text[offset]);
    if (byte < 0x80) {
      const bool is_space = byte == ' ' || byte == '\t' || byte == '\n' ||
                            byte == '\r' || byte < 0x20 || byte == kAsciiDel;
      if (is_space) {
        if (!previous_was_space) {
          out.push_back(' ');
          previous_was_space = true;
        }
      } else {
        out.push_back(static_cast<char>(byte));
        previous_was_space = false;
      }
      zero_width_run = 0;
      ++offset;
      continue;
    }

    utf8proc_int32_t cp = -1;
    const utf8proc_ssize_t decoded = utf8proc_iterate(
        reinterpret_cast<const utf8proc_uint8_t*>(text.data() + offset),
        static_cast<utf8proc_ssize_t>(text.size() - offset), &cp);
    if (decoded <= 0 || cp < 0) {
      out.push_back('?');
      zero_width_run = 0;
      previous_was_space = false;
      ++offset;
      continue;
    }

    const auto cp_len = static_cast<std::size_t>(decoded);
    if (CodepointRequiresSubstitution(cp)) {
      out.push_back('?');
      zero_width_run = 0;
      previous_was_space = false;
    } else {
      const int cells = utf8proc_charwidth(cp);
      if (cells <= 0) {
        if (zero_width_run < kMaxZeroWidthPerBase) {
          out.append(text.data() + offset, cp_len);
          ++zero_width_run;
        }
      } else {
        out.append(text.data() + offset, cp_len);
        zero_width_run = 0;
        previous_was_space = false;
      }
    }
    offset += cp_len;
  }

  if (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

std::string SanitizeUntrustedOutput(std::string_view text) {
  return SanitizeForDisplay(StripTerminalControls(text));
}

std::string SanitizeUntrustedOneLine(std::string_view text) {
  return FlattenForDisplay(StripTerminalControls(text));
}

}  // namespace pike::tui
