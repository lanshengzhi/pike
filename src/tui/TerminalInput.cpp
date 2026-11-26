#include "TerminalInput.hpp"

#include "TerminalCapabilities.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

constexpr int kKittyFunctionalPuaStart = 57344;
constexpr int kKittyFunctionalPuaEnd = 63743;
constexpr std::string_view kBracketedPasteStart = "\x1b[200~";
constexpr std::string_view kBracketedPasteEnd = "\x1b[201~";

std::size_t Utf8SequenceLength(unsigned char lead) {
  if (lead < 0x80) return 1;
  if ((lead & 0xE0) == 0xC0) return 2;
  if ((lead & 0xF0) == 0xE0) return 3;
  if ((lead & 0xF8) == 0xF0) return 4;
  return 1;
}

bool IsContinuation(unsigned char byte) { return (byte & 0xC0) == 0x80; }

std::vector<std::string_view> SplitByChar(std::string_view text, char sep) {
  std::vector<std::string_view> parts;
  std::size_t start = 0;
  while (start <= text.size()) {
    const std::size_t pos = text.find(sep, start);
    if (pos == std::string_view::npos) {
      parts.push_back(text.substr(start));
      break;
    }
    parts.push_back(text.substr(start, pos - start));
    start = pos + 1;
  }
  return parts;
}

std::optional<int> ParseUnsignedInt(std::string_view field) {
  if (field.empty() || field.size() > 7) {
    return std::nullopt;
  }
  int value = 0;
  for (const char c : field) {
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
    value = value * 10 + (c - '0');
  }
  return value;
}

bool AppendUtf8Codepoint(int cp, std::string& out) {
  if (cp < 0x20 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
    return false;
  }
  const auto u = static_cast<std::uint32_t>(cp);
  if (u <= 0x7Fu) {
    out.push_back(static_cast<char>(u));
  } else if (u <= 0x7FFu) {
    out.push_back(static_cast<char>(0xC0u | (u >> 6u)));
    out.push_back(static_cast<char>(0x80u | (u & 0x3Fu)));
  } else if (u <= 0xFFFFu) {
    out.push_back(static_cast<char>(0xE0u | (u >> 12u)));
    out.push_back(static_cast<char>(0x80u | ((u >> 6u) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (u & 0x3Fu)));
  } else {
    out.push_back(static_cast<char>(0xF0u | (u >> 18u)));
    out.push_back(static_cast<char>(0x80u | ((u >> 12u) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | ((u >> 6u) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (u & 0x3Fu)));
  }
  return true;
}

bool IsSymbolKey(int cp) {
  if (cp < 0x21 || cp > 0x7E) {
    return false;
  }
  constexpr std::string_view kSymbols = "`-=[]\\;',./!@#$%^&*()_+|~{}:<>?";
  return kSymbols.find(static_cast<char>(cp)) != std::string_view::npos;
}

bool IsShiftedSymbolKey(int cp) {
  if (cp < 0x21 || cp > 0x7E) {
    return false;
  }
  constexpr std::string_view kShiftedSymbols = "~!@#$%^&*()_+|{}:<>?";
  return kShiftedSymbols.find(static_cast<char>(cp)) != std::string_view::npos;
}

bool IsRecognizedAsciiKey(int cp) {
  return (cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9') ||
         IsSymbolKey(cp) || cp == ' ';
}

struct Modifiers {
  bool shift{false};
  bool alt{false};
  bool ctrl{false};
  bool super{false};
  bool unsupported{false};

  [[nodiscard]] bool Any() const noexcept {
    return shift || alt || ctrl || super;
  }
};

Modifiers DecodeXtermModifiers(int mod_param) {
  constexpr int kKittyLockModifierMask = 64 | 128;
  constexpr int kSupportedModifierMask = 1 | 2 | 4 | 8;
  Modifiers mods;
  if (mod_param <= 1) {
    return mods;
  }
  const int effective = (mod_param - 1) & ~kKittyLockModifierMask;
  if ((effective & ~kSupportedModifierMask) != 0) {
    mods.unsupported = true;
    return mods;
  }
  mods.shift = (effective & 1) != 0;
  mods.alt = (effective & 2) != 0;
  mods.ctrl = (effective & 4) != 0;
  mods.super = (effective & 8) != 0;
  return mods;
}

bool ParseModifierAndEvent(std::string_view field, Modifiers& mods,
                           bool& is_release) {
  is_release = false;
  const std::vector<std::string_view> parts = SplitByChar(field, ':');
  if (parts.size() > 2) {
    return false;
  }
  int mod_param = 1;
  if (!parts[0].empty()) {
    const auto parsed = ParseUnsignedInt(parts[0]);
    if (!parsed.has_value()) {
      mods.unsupported = true;
      return false;
    }
    mod_param = *parsed;
  }
  if (parts.size() == 2 && !parts[1].empty()) {
    const auto event_type = ParseUnsignedInt(parts[1]);
    if (!event_type.has_value()) {
      return false;
    }
    if (*event_type == 3) {
      is_release = true;
    }
  }
  mods = DecodeXtermModifiers(mod_param);
  return !mods.unsupported;
}

InputEvent MakeEventForMods(Key key, const Modifiers& mods) {
  return InputEvent{
      .key = key,
      .shift = mods.shift,
      .ctrl = mods.ctrl,
      .alt = mods.alt,
      .super = mods.super,
  };
}

int NormalizeKittyKeypadCodepoint(int cp) {
  if (cp >= 57399 && cp <= 57408) {
    return '0' + (cp - 57399);
  }
  switch (cp) {
    case 57409:
      return '.';
    case 57410:
      return '/';
    case 57411:
      return '*';
    case 57412:
      return '-';
    case 57413:
      return '+';
    case 57414:
      return 13;  // KP_ENTER
    case 57415:
      return '=';
    case 57416:
      return ',';
    default:
      return cp;
  }
}

std::optional<InputEvent> DecodeKittyKeypadNavKey(int cp,
                                                  const Modifiers& mods) {
  switch (cp) {
    case 57417:
      return MakeEventForMods(Key::kLeft, mods);
    case 57418:
      return MakeEventForMods(Key::kRight, mods);
    case 57419:
      return MakeEventForMods(Key::kUp, mods);
    case 57420:
      return MakeEventForMods(Key::kDown, mods);
    case 57421:
      return MakeEventForMods(Key::kPageUp, mods);
    case 57422:
      return MakeEventForMods(Key::kPageDown, mods);
    case 57423:
      return MakeEventForMods(Key::kHome, mods);
    case 57424:
      return MakeEventForMods(Key::kEnd, mods);
    case 57425:
      return MakeEventForMods(Key::kInsert, mods);
    case 57426:
      return MakeEventForMods(Key::kDelete, mods);
    default:
      return std::nullopt;
  }
}

std::optional<Key> LookupCtrlCharKey(char ch) {
  switch (ch) {
    case 'a':
      return Key::kCtrlA;
    case 'b':
      return Key::kCtrlB;
    case 'c':
      return Key::kCtrlC;
    case 'd':
      return Key::kCtrlD;
    case 'e':
      return Key::kCtrlE;
    case 'f':
      return Key::kCtrlF;
    case 'g':
      return Key::kCtrlG;
    case 'k':
      return Key::kCtrlK;
    case 'l':
      return Key::kCtrlL;
    case 'n':
      return Key::kCtrlN;
    case 'o':
      return Key::kCtrlO;
    case 'p':
      return Key::kCtrlP;
    case 'r':
      return Key::kCtrlR;
    case 's':
      return Key::kCtrlS;
    case 't':
      return Key::kCtrlT;
    case 'u':
      return Key::kCtrlU;
    case 'v':
      return Key::kCtrlV;
    case 'w':
      return Key::kCtrlW;
    case 'x':
      return Key::kCtrlX;
    case 'y':
      return Key::kCtrlY;
    case 'z':
      return Key::kCtrlZ;
    case '-':
      return Key::kCtrlMinus;
    case ']':
      return Key::kCtrlRightBracket;
    default:
      return std::nullopt;
  }
}

InputEvent MakeModifiedCharEvent(char ch, const Modifiers& mods) {
  if (mods.ctrl && !mods.alt && !mods.super) {
    if (ch == 'j' && !mods.shift) {
      return InputEvent{
          .key = Key::kNewline, .ctrl = true, .from_ctrl_j = true};
    }
    // Keep Ctrl+Shift+C and Ctrl+Shift+D distinct from raw kCtrlC/kCtrlD so
    // handlers checking `event.key == Key::kCtrlC` / `kCtrlD` do not misfire.
    if ((ch == 'c' || ch == 'd') && mods.shift) {
      return InputEvent{
          .key = Key::kModifiedChar,
          .text = std::string(1, ch),
          .shift = true,
          .ctrl = true,
      };
    }
    if (const auto ctrl_key = LookupCtrlCharKey(ch); ctrl_key.has_value()) {
      return InputEvent{
          .key = *ctrl_key,
          .shift = mods.shift,
          .ctrl = true,
      };
    }
  }
  if (mods.ctrl && mods.alt && !mods.shift && !mods.super) {
    if (ch == ']') {
      return InputEvent{
          .key = Key::kCtrlRightBracket, .ctrl = true, .alt = true};
    }
    if (ch == '-') {
      return InputEvent{.key = Key::kCtrlMinus, .ctrl = true, .alt = true};
    }
  }
  return InputEvent{
      .key = Key::kModifiedChar,
      .text = std::string(1, ch),
      .shift = mods.shift,
      .ctrl = mods.ctrl,
      .alt = mods.alt,
      .super = mods.super,
  };
}

std::optional<InputEvent> DecodeSpecialCodepoint(int cp,
                                                 const Modifiers& mods) {
  if (cp == 13) {
    if (!mods.Any()) {
      return InputEvent{.key = Key::kEnter};
    }
    if (mods.shift && !mods.ctrl && !mods.alt && !mods.super) {
      return InputEvent{.key = Key::kNewline, .shift = true};
    }
    if (mods.alt && !mods.shift && !mods.ctrl && !mods.super) {
      return InputEvent{.key = Key::kAltEnter, .alt = true};
    }
    return MakeEventForMods(Key::kEnter, mods);
  }
  if (cp == 9) {
    if (mods.shift && !mods.ctrl && !mods.alt && !mods.super) {
      return InputEvent{.key = Key::kShiftTab, .shift = true};
    }
    return MakeEventForMods(Key::kTab, mods);
  }
  if (cp == 27) {
    return MakeEventForMods(Key::kEscape, mods);
  }
  if (cp == 127 || cp == 8) {
    return MakeEventForMods(Key::kBackspace, mods);
  }
  return std::nullopt;
}

std::optional<InputEvent> DecodePlainOrShiftText(int cp,
                                                 std::optional<int> shifted_key,
                                                 Modifiers mods,
                                                 bool is_modify_other_keys) {
  int effective_cp = cp;
  if (mods.shift && shifted_key.has_value()) {
    effective_cp = NormalizeKittyKeypadCodepoint(*shifted_key);
    if (IsSymbolKey(effective_cp)) {
      mods.shift = false;
    }
  } else if (mods.shift && !is_modify_other_keys && cp >= 'a' && cp <= 'z') {
    effective_cp = cp - 'a' + 'A';
  } else if (is_modify_other_keys && mods.shift &&
             IsShiftedSymbolKey(effective_cp)) {
    mods.shift = false;
  }

  if (effective_cp >= kKittyFunctionalPuaStart &&
      effective_cp <= kKittyFunctionalPuaEnd) {
    return std::nullopt;
  }
  std::string utf8;
  if (!AppendUtf8Codepoint(effective_cp, utf8)) {
    return std::nullopt;
  }
  return InputEvent{
      .key = Key::kText,
      .text = std::move(utf8),
      .shift = mods.shift,
  };
}

std::optional<int> ResolveModifiedAsciiCodepoint(
    int cp, std::optional<int> shifted_key, std::optional<int> base_layout_key,
    Modifiers& mods, bool is_modify_other_keys) {
  if (!is_modify_other_keys && mods.shift && shifted_key.has_value()) {
    const int sc = NormalizeKittyKeypadCodepoint(*shifted_key);
    if (IsSymbolKey(sc)) {
      cp = sc;
      mods.shift = false;
    }
  } else if (is_modify_other_keys && mods.shift && IsShiftedSymbolKey(cp)) {
    mods.shift = false;
  }

  if (cp >= 'A' && cp <= 'Z') {
    mods.shift = true;
    cp = cp - 'A' + 'a';
  }
  if (IsRecognizedAsciiKey(cp)) {
    return cp;
  }
  if (!base_layout_key.has_value()) {
    return std::nullopt;
  }
  int base_cp = NormalizeKittyKeypadCodepoint(*base_layout_key);
  if (base_cp >= 'A' && base_cp <= 'Z') {
    mods.shift = true;
    base_cp = base_cp - 'A' + 'a';
  }
  if (IsRecognizedAsciiKey(base_cp)) {
    return base_cp;
  }
  return std::nullopt;
}

std::optional<InputEvent> DecodeCodepointWithModifiers(
    int codepoint, std::optional<int> shifted_key,
    std::optional<int> base_layout_key, Modifiers mods,
    bool is_modify_other_keys) {
  if (mods.unsupported) {
    return std::nullopt;
  }
  if (auto nav = DecodeKittyKeypadNavKey(codepoint, mods); nav.has_value()) {
    return nav;
  }
  codepoint = NormalizeKittyKeypadCodepoint(codepoint);
  if (codepoint >= kKittyFunctionalPuaStart &&
      codepoint <= kKittyFunctionalPuaEnd) {
    return std::nullopt;
  }
  if (auto special = DecodeSpecialCodepoint(codepoint, mods);
      special.has_value()) {
    return special;
  }
  if (!mods.ctrl && !mods.alt && !mods.super) {
    return DecodePlainOrShiftText(codepoint, shifted_key, mods,
                                  is_modify_other_keys);
  }
  const auto resolved = ResolveModifiedAsciiCodepoint(
      codepoint, shifted_key, base_layout_key, mods, is_modify_other_keys);
  if (!resolved.has_value()) {
    return std::nullopt;
  }
  return MakeModifiedCharEvent(static_cast<char>(*resolved), mods);
}

std::optional<InputEvent> DecodeCsiU(std::string_view body) {
  const std::vector<std::string_view> fields = SplitByChar(body, ';');
  if (fields.empty() || fields.size() > 3) {
    return std::nullopt;
  }
  const std::vector<std::string_view> cp_parts = SplitByChar(fields[0], ':');
  if (cp_parts.empty() || cp_parts.size() > 3) {
    return std::nullopt;
  }
  const auto codepoint = ParseUnsignedInt(cp_parts[0]);
  if (!codepoint.has_value()) {
    return std::nullopt;
  }
  std::optional<int> shifted_key;
  if (cp_parts.size() >= 2 && !cp_parts[1].empty()) {
    shifted_key = ParseUnsignedInt(cp_parts[1]);
    if (!shifted_key.has_value()) {
      return std::nullopt;
    }
  }
  std::optional<int> base_layout_key;
  if (cp_parts.size() >= 3 && !cp_parts[2].empty()) {
    base_layout_key = ParseUnsignedInt(cp_parts[2]);
    if (!base_layout_key.has_value()) {
      return std::nullopt;
    }
  }
  Modifiers mods;
  if (fields.size() >= 2 && !fields[1].empty()) {
    bool is_release = false;
    if (!ParseModifierAndEvent(fields[1], mods, is_release) || is_release) {
      return std::nullopt;
    }
  }
  return DecodeCodepointWithModifiers(*codepoint, shifted_key, base_layout_key,
                                      mods, /*is_modify_other_keys=*/false);
}

std::optional<InputEvent> DecodeModifyOtherKeys(
    const std::vector<std::string_view>& raw_fields, const Modifiers& mods) {
  if (raw_fields.size() < 3) {
    return std::nullopt;
  }
  const auto cp = ParseUnsignedInt(raw_fields[2]);
  if (!cp.has_value()) {
    return std::nullopt;
  }
  return DecodeCodepointWithModifiers(*cp, std::nullopt, std::nullopt, mods,
                                      /*is_modify_other_keys=*/true);
}

std::optional<InputEvent> DecodeTildeCsi(
    const std::vector<std::string_view>& raw_fields, const Modifiers& mods) {
  if (raw_fields.empty()) {
    return std::nullopt;
  }
  const auto code = ParseUnsignedInt(raw_fields[0]);
  if (!code.has_value()) {
    return std::nullopt;
  }
  switch (*code) {
    case 200:
    case 201:
      return std::nullopt;
    case 27:
      return DecodeModifyOtherKeys(raw_fields, mods);
    case 1:
    case 7:
      return MakeEventForMods(Key::kHome, mods);
    case 2:
      return MakeEventForMods(Key::kInsert, mods);
    case 3:
      return MakeEventForMods(Key::kDelete, mods);
    case 4:
    case 8:
      return MakeEventForMods(Key::kEnd, mods);
    case 5:
      return MakeEventForMods(Key::kPageUp, mods);
    case 6:
      return MakeEventForMods(Key::kPageDown, mods);
    case 11:
      return MakeEventForMods(Key::kF1, mods);
    case 12:
      return MakeEventForMods(Key::kF2, mods);
    case 13:
      return MakeEventForMods(Key::kF3, mods);
    case 14:
      return MakeEventForMods(Key::kF4, mods);
    case 15:
      return MakeEventForMods(Key::kF5, mods);
    case 17:
      return MakeEventForMods(Key::kF6, mods);
    case 18:
      return MakeEventForMods(Key::kF7, mods);
    case 19:
      return MakeEventForMods(Key::kF8, mods);
    case 20:
      return MakeEventForMods(Key::kF9, mods);
    case 21:
      return MakeEventForMods(Key::kF10, mods);
    case 23:
      return MakeEventForMods(Key::kF11, mods);
    case 24:
      return MakeEventForMods(Key::kF12, mods);
    default:
      return std::nullopt;
  }
}

std::optional<InputEvent> DecodeRxvtCaretKey(
    const std::vector<std::string_view>& raw_fields) {
  if (raw_fields.size() != 1) {
    return std::nullopt;
  }
  const auto code = ParseUnsignedInt(raw_fields[0]);
  if (!code.has_value()) {
    return std::nullopt;
  }
  switch (*code) {
    case 2:
      return InputEvent{.key = Key::kInsert, .ctrl = true};
    case 3:
      return InputEvent{.key = Key::kDelete, .ctrl = true};
    case 5:
      return InputEvent{.key = Key::kPageUp, .ctrl = true};
    case 6:
      return InputEvent{.key = Key::kPageDown, .ctrl = true};
    case 7:
      return InputEvent{.key = Key::kHome, .ctrl = true};
    case 8:
      return InputEvent{.key = Key::kEnd, .ctrl = true};
    default:
      return std::nullopt;
  }
}

std::optional<InputEvent> DecodeCsiLetterKey(char final_byte,
                                             const Modifiers& mods) {
  switch (final_byte) {
    case 'A':
      return MakeEventForMods(Key::kUp, mods);
    case 'B':
      return MakeEventForMods(Key::kDown, mods);
    case 'C':
      return MakeEventForMods(Key::kRight, mods);
    case 'D':
      return MakeEventForMods(Key::kLeft, mods);
    case 'E':
      return MakeEventForMods(Key::kClear, mods);
    case 'H':
      return MakeEventForMods(Key::kHome, mods);
    case 'F':
      return MakeEventForMods(Key::kEnd, mods);
    case 'P':
      return MakeEventForMods(Key::kF1, mods);
    case 'Q':
      return MakeEventForMods(Key::kF2, mods);
    case 'S':
      return MakeEventForMods(Key::kF4, mods);
    default:
      return std::nullopt;
  }
}

std::optional<InputEvent> DecodeSgrMouse(std::string_view body,
                                         char final_byte) {
  if (body.empty() || body.front() != '<') {
    return std::nullopt;
  }
  const std::vector<std::string_view> fields = SplitByChar(body.substr(1), ';');
  if (fields.size() != 3) {
    return std::nullopt;
  }
  const auto raw_btn = ParseUnsignedInt(fields[0]);
  const auto col_1 = ParseUnsignedInt(fields[1]);
  const auto row_1 = ParseUnsignedInt(fields[2]);
  if (!raw_btn.has_value() || !col_1.has_value() || !row_1.has_value() ||
      *col_1 <= 0 || *row_1 <= 0) {
    return std::nullopt;
  }

  MouseEvent m;
  m.x = *col_1 - 1;
  m.y = *row_1 - 1;
  m.shift = (*raw_btn & 4) != 0;
  m.alt = (*raw_btn & 8) != 0;
  m.ctrl = (*raw_btn & 16) != 0;

  if ((*raw_btn & 64) != 0) {
    m.kind = MouseEventKind::kWheel;
    m.wheel_delta = (*raw_btn & 1) == 0 ? -1 : 1;
    m.button = 0;
  } else if (final_byte == 'm') {
    m.kind = MouseEventKind::kRelease;
    m.button = *raw_btn & 3;
  } else if ((*raw_btn & 32) != 0) {
    m.kind = MouseEventKind::kDrag;
    m.button = *raw_btn & 3;
  } else {
    m.kind = MouseEventKind::kPress;
    m.button = *raw_btn & 3;
  }

  return InputEvent{.key = Key::kMouse, .mouse = m};
}

std::optional<InputEvent> DecodeControlByte(unsigned char byte) {
  switch (byte) {
    case 0x00:
      return InputEvent{.key = Key::kModifiedChar, .text = " ", .ctrl = true};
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
    case 0x11:
      return InputEvent{.key = Key::kModifiedChar, .text = "q", .ctrl = true};
    case 0x12:
      return InputEvent{.key = Key::kCtrlR, .ctrl = true};
    case 0x13:
      return InputEvent{.key = Key::kCtrlS, .ctrl = true};
    case 0x14:
      return InputEvent{.key = Key::kCtrlT, .ctrl = true};
    case 0x15:
      return InputEvent{.key = Key::kCtrlU, .ctrl = true};
    case 0x16:
      return InputEvent{.key = Key::kCtrlV, .ctrl = true};
    case 0x17:
      return InputEvent{.key = Key::kCtrlW, .ctrl = true};
    case 0x18:
      return InputEvent{.key = Key::kCtrlX, .ctrl = true};
    case 0x19:
      return InputEvent{.key = Key::kCtrlY, .ctrl = true};
    case 0x1A:
      return InputEvent{.key = Key::kCtrlZ, .ctrl = true};
    case 0x1C:
      return InputEvent{.key = Key::kModifiedChar, .text = "\\", .ctrl = true};
    case 0x1D:
      return InputEvent{.key = Key::kCtrlRightBracket, .ctrl = true};
    case 0x1F:
      return InputEvent{.key = Key::kCtrlMinus, .ctrl = true};
    default:
      return std::nullopt;
  }
}

bool ConsumeOscSequence(std::string_view pending, std::size_t& index,
                        std::vector<InputEvent>& events) {
  auto record_osc_reply = [&](std::string_view seq) {
    if (seq.starts_with("\x1b]10;") || seq.starts_with("\x1b]11;") ||
        seq.starts_with("\x1b]4;")) {
      events.push_back(InputEvent{.key = Key::kTerminalColorReply,
                                  .text = std::string{seq}});
    } else if (IsProgramStatusReply(seq)) {
      events.push_back(InputEvent{.key = Key::kTerminalProgramStatusReply,
                                  .text = std::string{seq}});
    }
  };
  std::size_t pos = index + 2;
  while (pos < pending.size()) {
    if (pending[pos] == '\x07') {
      record_osc_reply(pending.substr(index, pos - index + 1));
      index = pos + 1;
      return true;
    }
    if (pending[pos] == '\x1b') {
      if (pos + 1 >= pending.size()) {
        return false;
      }
      if (pending[pos + 1] == '\\') {
        record_osc_reply(pending.substr(index, pos - index + 2));
        index = pos + 2;
        return true;
      }
    }
    ++pos;
  }
  return false;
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
  if (final_byte == 'u' && !body.empty() && body.front() == '?') {
    if (ParseKittyKeyboardProtocolReply(sequence).has_value()) {
      return InputEvent{.key = Key::kTerminalKeyboardProtocol,
                        .text = std::string{sequence}};
    }
    return std::nullopt;
  }
  if (!body.empty() && (body.front() == '?' || body.front() == '<' ||
                        body.front() == '>' || body.front() == '=')) {
    return std::nullopt;
  }
  if (final_byte == 'u') {
    return DecodeCsiU(body);
  }

  const std::vector<std::string_view> raw_fields = SplitByChar(body, ';');
  Modifiers mods;
  if (!body.empty() && raw_fields.size() >= 2 && !raw_fields[1].empty()) {
    bool is_release = false;
    if (!ParseModifierAndEvent(raw_fields[1], mods, is_release) || is_release) {
      return std::nullopt;
    }
  }

  if (final_byte == '~') {
    return DecodeTildeCsi(raw_fields, mods);
  }
  if (final_byte == '^') {
    return DecodeRxvtCaretKey(raw_fields);
  }
  if (final_byte == '$' && raw_fields.size() == 1) {
    mods.shift = true;
    return DecodeTildeCsi(raw_fields, mods);
  }
  if (body.empty() && final_byte >= 'a' && final_byte <= 'e') {
    const char upper = static_cast<char>(final_byte - 'a' + 'A');
    return DecodeCsiLetterKey(upper, Modifiers{.shift = true});
  }
  if (!body.empty() && raw_fields[0] != "1") {
    return std::nullopt;
  }
  if (final_byte == 'Z') {
    mods.shift = true;
    return MakeEventForMods(Key::kShiftTab, mods);
  }
  return DecodeCsiLetterKey(final_byte, mods);
}

std::optional<InputEvent> DecodeSs3Sequence(std::string_view body,
                                            char final_byte) {
  Modifiers mods;
  if (!body.empty()) {
    const std::vector<std::string_view> fields = SplitByChar(body, ';');
    if (fields.size() == 1) {
      const auto mod_param = ParseUnsignedInt(fields[0]);
      if (!mod_param.has_value()) {
        return std::nullopt;
      }
      mods = DecodeXtermModifiers(*mod_param);
    } else if (fields.size() == 2 && fields[0] == "1") {
      bool is_release = false;
      if (!ParseModifierAndEvent(fields[1], mods, is_release) || is_release) {
        return std::nullopt;
      }
    } else {
      return std::nullopt;
    }
    if (mods.unsupported) {
      return std::nullopt;
    }
  }

  if (body.empty() && final_byte >= 'a' && final_byte <= 'e') {
    const char upper = static_cast<char>(final_byte - 'a' + 'A');
    return DecodeCsiLetterKey(upper, Modifiers{.ctrl = true});
  }
  switch (final_byte) {
    case 'A':
    case 'B':
    case 'C':
    case 'D':
    case 'E':
    case 'H':
    case 'F':
    case 'P':
    case 'Q':
    case 'S':
      return DecodeCsiLetterKey(final_byte, mods);
    case 'R':
      return MakeEventForMods(Key::kF3, mods);
    case 'M':
      return MakeEventForMods(Key::kEnter, mods);
    default:
      return std::nullopt;
  }
}

bool ConsumeDoubleBracketCsi(std::string_view pending, std::size_t& index,
                             std::vector<InputEvent>& events) {
  if (index + 3 >= pending.size()) {
    return false;
  }
  const char next = pending[index + 3];
  switch (next) {
    case 'A':
      events.push_back(InputEvent{.key = Key::kF1});
      index += 4;
      return true;
    case 'B':
      events.push_back(InputEvent{.key = Key::kF2});
      index += 4;
      return true;
    case 'C':
      events.push_back(InputEvent{.key = Key::kF3});
      index += 4;
      return true;
    case 'D':
      events.push_back(InputEvent{.key = Key::kF4});
      index += 4;
      return true;
    case 'E':
      events.push_back(InputEvent{.key = Key::kF5});
      index += 4;
      return true;
    case '5':
    case '6':
      if (index + 4 >= pending.size()) {
        return false;
      }
      if (pending[index + 4] == '~') {
        events.push_back(
            InputEvent{.key = next == '5' ? Key::kPageUp : Key::kPageDown});
        index += 5;
        return true;
      }
      index += 4;
      return true;
    default:
      index += 3;
      return true;
  }
}

bool ConsumeLegacyEscAfter(std::string_view pending, std::size_t& index,
                           bool kitty_protocol_active,
                           std::vector<InputEvent>& events) {
  // Only fold unambiguous legacy ESC pairs (`\r` -> shift+enter when Kitty is
  // active, alt+enter otherwise, Backspace, `Ctrl+]`, `Ctrl+-`, and
  // `Alt+<alnum/space>`). Leaving other control bytes (such as Ctrl+C /
  // Ctrl+D) and punctuation (such as `/command`) un-folded prevents rapid
  // `Esc` + command/exit sequences from misfiring during the escape timeout
  // window; `Alt+<symbol>` and `Ctrl+Alt+<letter>` still decode via Kitty
  // CSI-u and xterm modifyOtherKeys.
  const unsigned char second = static_cast<unsigned char>(pending[index + 1]);
  if (second == '\r') {
    events.push_back(kitty_protocol_active
                         ? InputEvent{.key = Key::kNewline, .shift = true}
                         : InputEvent{.key = Key::kAltEnter, .alt = true});
    index += 2;
    return true;
  }
  if (second == 0x7F || second == 0x08) {
    events.push_back(InputEvent{.key = Key::kBackspace, .alt = true});
    index += 2;
    return true;
  }
  if (second == 0x1D) {
    events.push_back(
        InputEvent{.key = Key::kCtrlRightBracket, .ctrl = true, .alt = true});
    index += 2;
    return true;
  }
  if (second == 0x1F) {
    events.push_back(
        InputEvent{.key = Key::kCtrlMinus, .ctrl = true, .alt = true});
    index += 2;
    return true;
  }
  if (second == 0x1B) {
    events.push_back(InputEvent{.key = Key::kEscape});
    index += 1;
    return true;
  }
  const char ch = static_cast<char>(second);
  if (ch == ' ' || (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z')) {
    events.push_back(InputEvent{
        .key = Key::kModifiedChar,
        .text = std::string(1, ch),
        .alt = true,
    });
    index += 2;
    return true;
  }
  if (ch >= 'A' && ch <= 'Z') {
    const char lower = static_cast<char>(ch - 'A' + 'a');
    events.push_back(InputEvent{
        .key = Key::kModifiedChar,
        .text = std::string(1, lower),
        .shift = true,
        .alt = true,
    });
    index += 2;
    return true;
  }
  events.push_back(InputEvent{.key = Key::kEscape});
  index += 1;
  return true;
}

bool ConsumeEscapeSequence(std::string_view pending, std::size_t& index,
                           bool hold_trailing_esc, bool kitty_protocol_active,
                           std::vector<InputEvent>& events,
                           bool& entered_paste) {
  entered_paste = false;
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
  if (second == ']') {
    return ConsumeOscSequence(pending, index, events);
  }
  if (second != '[' && second != 'O') {
    return ConsumeLegacyEscAfter(pending, index, kitty_protocol_active, events);
  }
  if (second == '[' && index + 2 < pending.size() &&
      pending[index + 2] == '[') {
    return ConsumeDoubleBracketCsi(pending, index, events);
  }

  const auto is_rxvt_shift_end = [&](std::size_t idx) {
    if (second != '[' || idx != index + 3 || pending[idx] != '$') {
      return false;
    }
    const char code = pending[index + 2];
    return code == '2' || code == '3' || code == '5' || code == '6' ||
           code == '7' || code == '8';
  };

  // CSI / SS3 sequence: wait for a final byte in 0x40..0x7E (or rxvt shift
  // `$` terminator on `\x1b[2$`..`\x1b[8$`).
  std::size_t final_index = index + 2;
  while (final_index < pending.size()) {
    const unsigned char candidate =
        static_cast<unsigned char>(pending[final_index]);
    if ((candidate >= 0x40 && candidate <= 0x7E) ||
        is_rxvt_shift_end(final_index)) {
      break;
    }
    ++final_index;
  }
  if (final_index >= pending.size()) {
    return false;
  }
  const std::string_view sequence =
      pending.substr(index, final_index - index + 1);
  if (second == '[' && sequence == kBracketedPasteStart) {
    entered_paste = true;
    index = final_index + 1;
    return true;
  }
  const std::string_view body =
      pending.substr(index + 2, final_index - index - 2);
  const char final_byte = pending[final_index];
  std::optional<InputEvent> ev =
      second == '[' ? DecodeCsiSequence(sequence, body, final_byte)
                    : DecodeSs3Sequence(body, final_byte);
  if (ev.has_value()) {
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

std::optional<int> ParseKittyKeyboardProtocolReply(std::string_view sequence) {
  if (sequence.size() < 5 || !sequence.starts_with("\x1b[?") ||
      sequence.back() != 'u') {
    return std::nullopt;
  }
  return ParseUnsignedInt(sequence.substr(3, sequence.size() - 4));
}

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
    if (in_paste_) {
      const std::size_t prev_size = paste_buffer_.size();
      paste_buffer_.append(pending_.data() + index, pending_.size() - index);
      const std::size_t overlap = kBracketedPasteEnd.size() - 1;
      const std::size_t search_from =
          prev_size > overlap ? prev_size - overlap : 0;
      const std::size_t end_pos =
          paste_buffer_.find(kBracketedPasteEnd, search_from);
      if (end_pos == std::string::npos) {
        index = pending_.size();
        break;
      }
      const std::size_t consumed_from_pending =
          (end_pos + kBracketedPasteEnd.size()) - prev_size;
      paste_buffer_.resize(end_pos);
      events.push_back(InputEvent{
          .key = Key::kPaste,
          .text = std::move(paste_buffer_),
      });
      paste_buffer_.clear();
      in_paste_ = false;
      index += consumed_from_pending;
      continue;
    }

    const unsigned char byte = static_cast<unsigned char>(pending_[index]);

    if (byte == 0x1B) {
      flush_text();
      bool entered_paste = false;
      if (!ConsumeEscapeSequence(pending_, index, hold_trailing_esc,
                                 kitty_protocol_active_, events,
                                 entered_paste)) {
        break;
      }
      if (entered_paste) {
        in_paste_ = true;
        paste_buffer_.clear();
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
  if (!in_paste_ && pending_ == "\x1b") {
    pending_.clear();
    events.push_back(InputEvent{.key = Key::kEscape});
  }
  return events;
}

}  // namespace pike::tui
