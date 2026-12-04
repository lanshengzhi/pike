#include "TerminalInput.hpp"

#include "TerminalCapabilities.hpp"
#include "Unicode.hpp"
#include "pike/support/Utf8.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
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

struct SmallParts {
  std::array<std::string_view, 4> items{};
  std::size_t count{0};
  bool overflow{false};

  [[nodiscard]] std::span<const std::string_view> View() const noexcept {
    return {items.data(), count};
  }
};

SmallParts SplitSmall(std::string_view text, char sep) noexcept {
  SmallParts out;
  std::size_t start = 0;
  while (start <= text.size()) {
    const std::size_t pos = text.find(sep, start);
    const std::string_view part = pos == std::string_view::npos
                                      ? text.substr(start)
                                      : text.substr(start, pos - start);
    if (out.count >= out.items.size()) {
      out.overflow = true;
      return out;
    }
    out.items[out.count++] = part;
    if (pos == std::string_view::npos) {
      break;
    }
    start = pos + 1;
  }
  return out;
}

std::optional<int> ParseUnsignedInt(std::string_view field) noexcept {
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
  std::array<char, 4> buf{};
  const std::size_t n = EncodeUtf8(static_cast<std::int32_t>(cp), buf.data());
  if (n == 0U) {
    return false;
  }
  out.append(buf.data(), n);
  return true;
}

bool IsSymbolKey(int cp) noexcept {
  constexpr std::string_view kSymbols = "`-=[]\\;',./!@#$%^&*()_+|~{}:<>?";
  return cp >= 0x21 && cp <= 0x7E &&
         kSymbols.find(static_cast<char>(cp)) != std::string_view::npos;
}

bool IsShiftedSymbolKey(int cp) noexcept {
  constexpr std::string_view kShiftedSymbols = "~!@#$%^&*()_+|{}:<>?";
  return cp >= 0x21 && cp <= 0x7E &&
         kShiftedSymbols.find(static_cast<char>(cp)) != std::string_view::npos;
}

bool IsRecognizedAsciiKey(int cp) noexcept {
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

Modifiers DecodeXtermModifiers(int mod_param) noexcept {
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
                           bool& is_release) noexcept {
  is_release = false;
  const SmallParts parts = SplitSmall(field, ':');
  if (parts.overflow || parts.count > 2) {
    return false;
  }
  int mod_param = 1;
  if (!parts.items[0].empty()) {
    const auto parsed = ParseUnsignedInt(parts.items[0]);
    if (!parsed.has_value()) {
      mods.unsupported = true;
      return false;
    }
    mod_param = *parsed;
  }
  if (parts.count == 2 && !parts.items[1].empty()) {
    const auto event_type = ParseUnsignedInt(parts.items[1]);
    if (!event_type.has_value()) {
      return false;
    }
    is_release = (*event_type == 3);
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

template <typename KeyT, std::size_t N>
constexpr std::optional<Key> LookupTable(
    const std::array<std::pair<KeyT, Key>, N>& table, KeyT code) noexcept {
  for (const auto& [entry_code, key] : table) {
    if (entry_code == code) {
      return key;
    }
  }
  return std::nullopt;
}

constexpr std::array<int, 8> kKittyKeypadPunct = {'.', '/', '*', '-',
                                                  '+', 13,  '=', ','};
constexpr std::array<Key, 10> kKittyKeypadNav = {
    Key::kLeft,     Key::kRight, Key::kUp,  Key::kDown,   Key::kPageUp,
    Key::kPageDown, Key::kHome,  Key::kEnd, Key::kInsert, Key::kDelete,
};

constexpr std::array<std::pair<int, Key>, 20> kTildeCsiKeys = {{
    {1, Key::kHome},   {2, Key::kInsert},   {3, Key::kDelete}, {4, Key::kEnd},
    {5, Key::kPageUp}, {6, Key::kPageDown}, {7, Key::kHome},   {8, Key::kEnd},
    {11, Key::kF1},    {12, Key::kF2},      {13, Key::kF3},    {14, Key::kF4},
    {15, Key::kF5},    {17, Key::kF6},      {18, Key::kF7},    {19, Key::kF8},
    {20, Key::kF9},    {21, Key::kF10},     {23, Key::kF11},   {24, Key::kF12},
}};

constexpr std::array<std::pair<int, Key>, 6> kRxvtCaretKeys = {{
    {2, Key::kInsert},
    {3, Key::kDelete},
    {5, Key::kPageUp},
    {6, Key::kPageDown},
    {7, Key::kHome},
    {8, Key::kEnd},
}};

constexpr std::array<std::pair<char, Key>, 10> kCsiLetterKeys = {{
    {'A', Key::kUp},
    {'B', Key::kDown},
    {'C', Key::kRight},
    {'D', Key::kLeft},
    {'E', Key::kClear},
    {'H', Key::kHome},
    {'F', Key::kEnd},
    {'P', Key::kF1},
    {'Q', Key::kF2},
    {'S', Key::kF4},
}};

constexpr std::array<std::pair<char, Key>, 5> kDoubleBracketFKeys = {{
    {'A', Key::kF1},
    {'B', Key::kF2},
    {'C', Key::kF3},
    {'D', Key::kF4},
    {'E', Key::kF5},
}};

int NormalizeKittyKeypadCodepoint(int cp) noexcept {
  if (cp >= 57399 && cp <= 57408) {
    return '0' + (cp - 57399);
  }
  if (cp >= 57409 && cp <= 57416) {
    return kKittyKeypadPunct[static_cast<std::size_t>(cp - 57409)];
  }
  return cp;
}

InputEvent MakeModifiedCharEvent(char ch, const Modifiers& mods) {
  if (ch == 'j' && mods.ctrl && !mods.shift && !mods.alt && !mods.super) {
    return InputEvent{.key = Key::kNewline, .ctrl = true, .from_ctrl_j = true};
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
    Modifiers& mods, bool is_modify_other_keys) noexcept {
  if (!is_modify_other_keys && mods.shift && shifted_key.has_value()) {
    const int sc = NormalizeKittyKeypadCodepoint(*shifted_key);
    if (IsSymbolKey(sc)) {
      cp = sc;
      mods.shift = false;
    }
  } else if (is_modify_other_keys && mods.shift && IsShiftedSymbolKey(cp)) {
    mods.shift = false;
  }

  const auto normalize_upper = [&](int c) noexcept {
    if (c >= 'A' && c <= 'Z') {
      mods.shift = true;
      return c - 'A' + 'a';
    }
    return c;
  };
  cp = normalize_upper(cp);
  if (IsRecognizedAsciiKey(cp)) {
    return cp;
  }
  if (!base_layout_key.has_value()) {
    return std::nullopt;
  }
  const int base_cp =
      normalize_upper(NormalizeKittyKeypadCodepoint(*base_layout_key));
  return IsRecognizedAsciiKey(base_cp) ? std::optional<int>{base_cp}
                                       : std::nullopt;
}

std::optional<InputEvent> DecodeCodepointWithModifiers(
    int codepoint, std::optional<int> shifted_key,
    std::optional<int> base_layout_key, Modifiers mods,
    bool is_modify_other_keys) {
  if (mods.unsupported) {
    return std::nullopt;
  }
  if (codepoint >= 57417 && codepoint <= 57426) {
    return MakeEventForMods(
        kKittyKeypadNav[static_cast<std::size_t>(codepoint - 57417)], mods);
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
  const SmallParts fields = SplitSmall(body, ';');
  if (fields.overflow || fields.count == 0 || fields.count > 3) {
    return std::nullopt;
  }
  const SmallParts cp_parts = SplitSmall(fields.items[0], ':');
  if (cp_parts.overflow || cp_parts.count == 0 || cp_parts.count > 3) {
    return std::nullopt;
  }
  const auto codepoint = ParseUnsignedInt(cp_parts.items[0]);
  if (!codepoint.has_value()) {
    return std::nullopt;
  }
  auto parse_opt_part = [&](std::size_t idx, std::optional<int>& dst) -> bool {
    if (cp_parts.count <= idx || cp_parts.items[idx].empty()) {
      return true;
    }
    dst = ParseUnsignedInt(cp_parts.items[idx]);
    return dst.has_value();
  };
  std::optional<int> shifted_key;
  std::optional<int> base_layout_key;
  if (!parse_opt_part(1, shifted_key) || !parse_opt_part(2, base_layout_key)) {
    return std::nullopt;
  }
  Modifiers mods;
  if (fields.count >= 2 && !fields.items[1].empty()) {
    bool is_release = false;
    if (!ParseModifierAndEvent(fields.items[1], mods, is_release) ||
        is_release) {
      return std::nullopt;
    }
  }
  return DecodeCodepointWithModifiers(*codepoint, shifted_key, base_layout_key,
                                      mods, /*is_modify_other_keys=*/false);
}

std::optional<InputEvent> DecodeTildeCsi(
    std::span<const std::string_view> raw_fields, const Modifiers& mods) {
  if (raw_fields.empty()) {
    return std::nullopt;
  }
  const auto code = ParseUnsignedInt(raw_fields[0]);
  if (!code.has_value()) {
    return std::nullopt;
  }
  if (*code == 27) {
    if (raw_fields.size() < 3) {
      return std::nullopt;
    }
    const auto cp = ParseUnsignedInt(raw_fields[2]);
    return cp.has_value() ? DecodeCodepointWithModifiers(
                                *cp, std::nullopt, std::nullopt, mods,
                                /*is_modify_other_keys=*/true)
                          : std::nullopt;
  }
  if (const auto key = LookupTable(kTildeCsiKeys, *code); key.has_value()) {
    return MakeEventForMods(*key, mods);
  }
  return std::nullopt;
}

std::optional<InputEvent> DecodeSgrMouse(std::string_view body,
                                         char final_byte) {
  if (body.empty() || body.front() != '<') {
    return std::nullopt;
  }
  const SmallParts fields = SplitSmall(body.substr(1), ';');
  if (fields.overflow || fields.count != 3) {
    return std::nullopt;
  }
  const auto raw_btn = ParseUnsignedInt(fields.items[0]);
  const auto col_1 = ParseUnsignedInt(fields.items[1]);
  const auto row_1 = ParseUnsignedInt(fields.items[2]);
  if (!raw_btn.has_value() || !col_1.has_value() || !row_1.has_value() ||
      *col_1 <= 0 || *row_1 <= 0) {
    return std::nullopt;
  }

  MouseEvent m{
      .x = *col_1 - 1,
      .y = *row_1 - 1,
      .shift = (*raw_btn & 4) != 0,
      .alt = (*raw_btn & 8) != 0,
      .ctrl = (*raw_btn & 16) != 0,
  };
  if ((*raw_btn & 64) != 0) {
    m.kind = MouseEventKind::kWheel;
    m.wheel_delta = (*raw_btn & 1) == 0 ? -1 : 1;
  } else {
    m.button = *raw_btn & 3;
    m.kind = final_byte == 'm'
                 ? MouseEventKind::kRelease
                 : (((*raw_btn & 32) != 0) ? MouseEventKind::kDrag
                                           : MouseEventKind::kPress);
  }
  return InputEvent{.key = Key::kMouse, .mouse = m};
}

std::optional<InputEvent> DecodeControlByte(unsigned char byte) {
  if (byte == 0x08 || byte == 0x7F) {
    return InputEvent{.key = Key::kBackspace};
  }
  if (byte == 0x09) {
    return InputEvent{.key = Key::kTab};
  }
  char ch = '\0';
  if (byte == 0x00) {
    ch = ' ';
  } else if (byte >= 0x01 && byte <= 0x1A) {
    ch = static_cast<char>('a' + (byte - 1));
  } else if (byte == 0x1C) {
    ch = '\\';
  } else if (byte == 0x1D) {
    ch = ']';
  } else if (byte == 0x1F) {
    ch = '-';
  } else {
    return std::nullopt;
  }
  return InputEvent{
      .key = Key::kModifiedChar,
      .text = std::string(1, ch),
      .ctrl = true,
  };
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
  for (std::size_t pos = index + 2; pos < pending.size(); ++pos) {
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
  }
  return false;
}

std::optional<InputEvent> DecodeCsiSequence(std::string_view sequence,
                                            std::string_view body,
                                            char final_byte) {
  if (final_byte == 'M' || final_byte == 'm') {
    return DecodeSgrMouse(body, final_byte);
  }
  if (final_byte == 'c' && body.starts_with('?')) {
    return InputEvent{.key = Key::kTerminalDeviceAttributes,
                      .text = std::string{sequence}};
  }
  if (final_byte == 'n' && (body == "?997;1" || body == "?997;2")) {
    return InputEvent{.key = Key::kTerminalColorScheme,
                      .text = body == "?997;2" ? "light" : "dark"};
  }
  if (final_byte == 'u' && body.starts_with('?')) {
    return ParseKittyKeyboardProtocolReply(sequence).has_value()
               ? std::optional<InputEvent>{InputEvent{
                     .key = Key::kTerminalKeyboardProtocol,
                     .text = std::string{sequence}}}
               : std::nullopt;
  }
  if (!body.empty() && (body.front() == '?' || body.front() == '<' ||
                        body.front() == '>' || body.front() == '=')) {
    return std::nullopt;
  }
  if (final_byte == 'u') {
    return DecodeCsiU(body);
  }

  const SmallParts raw_parts = SplitSmall(body, ';');
  if (raw_parts.overflow) {
    return std::nullopt;
  }
  const std::span<const std::string_view> raw_fields = raw_parts.View();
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
    if (raw_fields.size() != 1) {
      return std::nullopt;
    }
    const auto code = ParseUnsignedInt(raw_fields[0]);
    const auto key =
        code.has_value() ? LookupTable(kRxvtCaretKeys, *code) : std::nullopt;
    return key.has_value() ? std::optional<InputEvent>{InputEvent{.key = *key,
                                                                  .ctrl = true}}
                           : std::nullopt;
  }
  if (final_byte == '$' && raw_fields.size() == 1) {
    mods.shift = true;
    return DecodeTildeCsi(raw_fields, mods);
  }
  if (body.empty() && final_byte >= 'a' && final_byte <= 'e') {
    const auto key =
        LookupTable(kCsiLetterKeys, static_cast<char>(final_byte - 'a' + 'A'));
    return key.has_value() ? std::optional<InputEvent>{MakeEventForMods(
                                 *key, Modifiers{.shift = true})}
                           : std::nullopt;
  }
  if (!body.empty() && raw_fields[0] != "1") {
    return std::nullopt;
  }
  if (final_byte == 'Z') {
    mods.shift = true;
    return MakeEventForMods(Key::kShiftTab, mods);
  }
  const auto key = LookupTable(kCsiLetterKeys, final_byte);
  return key.has_value()
             ? std::optional<InputEvent>{MakeEventForMods(*key, mods)}
             : std::nullopt;
}

std::optional<InputEvent> DecodeSs3Sequence(std::string_view body,
                                            char final_byte) {
  Modifiers mods;
  if (!body.empty()) {
    const SmallParts fields = SplitSmall(body, ';');
    if (fields.overflow) {
      return std::nullopt;
    }
    if (fields.count == 1) {
      const auto mod_param = ParseUnsignedInt(fields.items[0]);
      if (!mod_param.has_value()) {
        return std::nullopt;
      }
      mods = DecodeXtermModifiers(*mod_param);
    } else if (fields.count == 2 && fields.items[0] == "1") {
      bool is_release = false;
      if (!ParseModifierAndEvent(fields.items[1], mods, is_release) ||
          is_release) {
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
    const auto key =
        LookupTable(kCsiLetterKeys, static_cast<char>(final_byte - 'a' + 'A'));
    return key.has_value() ? std::optional<InputEvent>{MakeEventForMods(
                                 *key, Modifiers{.ctrl = true})}
                           : std::nullopt;
  }
  if (final_byte == 'R') {
    return MakeEventForMods(Key::kF3, mods);
  }
  if (final_byte == 'M') {
    return MakeEventForMods(Key::kEnter, mods);
  }
  const auto key = LookupTable(kCsiLetterKeys, final_byte);
  return key.has_value()
             ? std::optional<InputEvent>{MakeEventForMods(*key, mods)}
             : std::nullopt;
}

bool ConsumeDoubleBracketCsi(std::string_view pending, std::size_t& index,
                             std::vector<InputEvent>& events) {
  if (index + 3 >= pending.size()) {
    return false;
  }
  const char next = pending[index + 3];
  if (const auto key = LookupTable(kDoubleBracketFKeys, next);
      key.has_value()) {
    events.push_back(InputEvent{.key = *key});
    index += 4;
    return true;
  }
  if (next == '5' || next == '6') {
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
  }
  index += 3;
  return true;
}

bool ConsumeLegacyEscAfter(std::string_view pending, std::size_t& index,
                           bool kitty_protocol_active,
                           std::vector<InputEvent>& events) {
  // Only fold unambiguous legacy ESC pairs (`\r` -> shift+enter when Kitty is
  // active, alt+enter otherwise, Backspace, `Ctrl+]`, `Ctrl+-`, and
  // `Alt+<alnum/space>`). Leaving other control bytes (such as Ctrl+C /
  // Ctrl+D) and punctuation (such as `/command`) un-folded prevents rapid
  // `Esc` + command/exit sequences from misfiring during the escape timeout
  // window.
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
  if (second == 0x1D || second == 0x1F) {
    events.push_back(InputEvent{
        .key = Key::kModifiedChar,
        .text = second == 0x1D ? "]" : "-",
        .ctrl = true,
        .alt = true,
    });
    index += 2;
    return true;
  }
  if (second == 0x1B) {
    events.push_back(InputEvent{.key = Key::kEscape});
    index += 1;
    return true;
  }
  const char ch = static_cast<char>(second);
  if (ch == ' ' || (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
      (ch >= 'A' && ch <= 'Z')) {
    const bool is_upper = (ch >= 'A' && ch <= 'Z');
    const char lower = is_upper ? static_cast<char>(ch - 'A' + 'a') : ch;
    events.push_back(InputEvent{
        .key = Key::kModifiedChar,
        .text = std::string(1, lower),
        .shift = is_upper,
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
  if (pending.size() - index == 1) {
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
  if (auto ev = second == '[' ? DecodeCsiSequence(sequence, body, final_byte)
                              : DecodeSs3Sequence(body, final_byte);
      ev.has_value()) {
    events.push_back(std::move(*ev));
  }
  index = final_index + 1;
  return true;
}

bool ConsumeUtf8Char(std::string_view pending, std::size_t& index,
                     std::string& text) {
  const std::size_t length =
      pike::utf8::SequenceLength(static_cast<unsigned char>(pending[index]));
  if (index + length > pending.size()) {
    return false;
  }
  for (std::size_t offset = 1; offset < length; ++offset) {
    if (!pike::utf8::IsContinuationByte(
            static_cast<unsigned char>(pending[index + offset]))) {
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
