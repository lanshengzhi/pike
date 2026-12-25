#include "TerminalSanitize.hpp"

#include "TextLayout.hpp"
#include "Unicode.hpp"

#include <cstddef>
#include <format>
#include <string>
#include <string_view>

namespace pike::tui {
namespace {

constexpr bool IsTextByte(unsigned char b) noexcept {
  return b == '\t' || b == '\n' || (b >= 0x20 && b != 0x7F);
}
constexpr bool CancelsSeq(unsigned char b) noexcept {
  return b == '\n' || b == 0x18 || b == 0x1A;
}

bool NeedsSubstitution(std::int32_t cp) noexcept {
  if ((cp >= 0x0080 && cp <= 0x009F) || (cp >= 0x200B && cp <= 0x200F) ||
      (cp >= 0x2028 && cp <= 0x202E) || (cp >= 0x2060 && cp <= 0x206F) ||
      (cp >= 0xFFF9 && cp <= 0xFFFB) || (cp >= 0xE0000 && cp <= 0xE007F) ||
      cp == 0x00AD || cp == 0x034F || cp == 0x061C || cp == 0x115F ||
      cp == 0x1160 || cp == 0x180E || cp == 0x3164 || cp == 0xFEFF ||
      cp == 0xFFA0) {
    return true;
  }
  const auto cat = Category(cp);
  return cat == UnicodeCategory::kCc || cat == UnicodeCategory::kCs;
}

std::string SanitizeDisplayImpl(std::string_view text, bool flatten) {
  std::string out;
  out.reserve(text.size());
  bool prev_space = true;
  int zw_run = 0;
  for (std::size_t off = 0; off < text.size();) {
    const auto b = static_cast<unsigned char>(text[off]);
    if (b < 0x80) {
      if (flatten) {
        if (b <= 0x20 || b == 0x7F) {
          if (!prev_space) {
            out.push_back(' ');
            prev_space = true;
          }
        } else {
          out.push_back(static_cast<char>(b));
          prev_space = false;
        }
      } else {
        out.push_back(IsTextByte(b) ? static_cast<char>(b) : '?');
      }
      zw_run = 0;
      ++off;
      continue;
    }
    const auto dec = DecodeUtf8(text.substr(off));
    if (dec.bytes == 0 || dec.codepoint < 0) {
      out.push_back('?');
      zw_run = 0;
      prev_space = false;
      ++off;
      continue;
    }
    if (NeedsSubstitution(dec.codepoint)) {
      out.push_back('?');
      zw_run = 0;
      prev_space = false;
    } else if (CharWidth(dec.codepoint) <= 0) {
      if (zw_run < 8) {
        out.append(text.data() + off, dec.bytes);
        ++zw_run;
        prev_space = false;
      }
    } else {
      out.append(text.data() + off, dec.bytes);
      zw_run = 0;
      prev_space = false;
    }
    off += dec.bytes;
  }
  if (flatten && !out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

}  // namespace

CtrlStrip::ByteAction CtrlStrip::Step(unsigned char b) noexcept {
  switch (state_) {
    case State::kText:
      if (b == 0x1B)
        state_ = State::kEscape;
      else if (IsTextByte(b))
        return ByteAction::kEmit;
      return ByteAction::kConsume;
    case State::kEscape:
      if (b == '[')
        state_ = State::kCsi;
      else if (b == ']')
        state_ = State::kOsc;
      else if (b == 'P' || b == '^' || b == '_' || b == 'X')
        state_ = State::kControlString;
      else if (b >= 0x20 && b <= 0x2F)
        state_ = State::kEscapeIntermediate;
      else if (b >= 0x30 && b <= 0x7E)
        state_ = State::kText;
      else {
        state_ = State::kText;
        return ByteAction::kReprocess;
      }
      return ByteAction::kConsume;
    case State::kCsi:
    case State::kEscapeIntermediate: {
      if (CancelsSeq(b)) {
        state_ = State::kText;
        return ByteAction::kReprocess;
      }
      const bool fin = state_ == State::kCsi ? (b >= 0x40 && b <= 0x7E)
                                             : (b >= 0x30 && b <= 0x7E);
      if (b == 0x1B)
        state_ = State::kEscape;
      else if (fin)
        state_ = State::kText;
      return ByteAction::kConsume;
    }
    case State::kOsc:
    case State::kControlString:
      if (CancelsSeq(b)) {
        state_ = State::kText;
        return ByteAction::kReprocess;
      }
      if (state_ == State::kOsc && b == 0x07) {
        state_ = State::kText;
      } else if (b == 0x1B) {
        state_ = state_ == State::kOsc ? State::kOscEscape
                                       : State::kControlStringEscape;
      }
      return ByteAction::kConsume;
    case State::kOscEscape:
    case State::kControlStringEscape:
      if (b == '\\') {
        state_ = State::kText;
        return ByteAction::kConsume;
      }
      state_ = CancelsSeq(b)
                   ? State::kText
                   : (state_ == State::kOscEscape ? State::kOsc
                                                  : State::kControlString);
      return ByteAction::kReprocess;
  }
  return ByteAction::kConsume;
}

void CtrlStrip::Feed(std::string_view input, std::string& output) {
  output.reserve(output.size() + input.size());
  for (const char raw : input) {
    ByteAction act = ByteAction::kConsume;
    do {
      act = Step(static_cast<unsigned char>(raw));
    } while (act == ByteAction::kReprocess);
    if (act == ByteAction::kEmit) output.push_back(raw);
  }
}

std::string CtrlStrip::Feed(std::string_view input) {
  std::string out;
  Feed(input, out);
  return out;
}

std::string StripTerminalControls(std::string_view input) {
  return CtrlStrip{}.Feed(input);
}

std::string StripTerminalControlsOneLine(std::string_view input) {
  std::string out = StripTerminalControls(input);
  for (char& ch : out) {
    if (ch == '\n' || ch == '\t') ch = ' ';
  }
  return out;
}

std::string SanitizeForDisplay(std::string_view text) {
  return SanitizeDisplayImpl(text, false);
}
std::string FlattenForDisplay(std::string_view text) {
  return SanitizeDisplayImpl(text, true);
}
std::string SanitizeUntrustedOutput(std::string_view text) {
  return SanitizeForDisplay(StripTerminalControls(text));
}
std::string SanitizeUntrustedOneLine(std::string_view text) {
  return FlattenForDisplay(StripTerminalControls(text));
}
std::string RevealUntrusted(std::string_view text, bool keep_newlines) {
  constexpr int kMaxMarksPerCharacter = 8;
  std::string out;
  out.reserve(text.size());
  int marks = 0;
  for (std::size_t at = 0; at < text.size();) {
    const auto byte = static_cast<unsigned char>(text[at]);
    if (byte < 0x80) {
      const bool shown = IsTextByte(byte) && (byte != '\n' || keep_newlines);
      if (byte == '\t') {
        out += ExpandTabs("\t");
      } else if (shown) {
        out.push_back(text[at]);
      } else {
        out += std::format("\\x{:02x}", byte);
      }
      marks = 0;
      ++at;
      continue;
    }
    const auto decoded = DecodeUtf8(text.substr(at));
    if (decoded.bytes == 0 || decoded.codepoint < 0) {
      out += std::format("\\x{:02x}", byte);
      marks = 0;
      ++at;
      continue;
    }
    const bool mark = CharWidth(decoded.codepoint) <= 0;
    marks = mark ? marks + 1 : 0;
    if (NeedsSubstitution(decoded.codepoint) || marks > kMaxMarksPerCharacter) {
      out += std::format("\\u{{{:x}}}", decoded.codepoint);
    } else {
      out.append(text, at, decoded.bytes);
    }
    at += decoded.bytes;
  }
  return out;
}

}  // namespace pike::tui
