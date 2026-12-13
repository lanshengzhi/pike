#include "TerminalInput.hpp"

#include "TerminalCapabilities.hpp"
#include "TextLayout.hpp"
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

constexpr std::string_view kPasteStart = "\x1b[200~";
constexpr std::string_view kPasteEnd = "\x1b[201~";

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
  for (std::size_t start = 0; start <= text.size();) {
    const auto pos = text.find(sep, start);
    if (out.count >= out.items.size()) {
      out.overflow = true;
      return out;
    }
    out.items[out.count++] = pos == std::string_view::npos
                                 ? text.substr(start)
                                 : text.substr(start, pos - start);
    if (pos == std::string_view::npos) break;
    start = pos + 1;
  }
  return out;
}

std::optional<int> ParseSmallUint(std::string_view f) noexcept {
  if (f.empty() || f.size() > 7 || f.front() == '-' || f.front() == '+') {
    return std::nullopt;
  }
  const auto v = ParseIntExact<int>(f);
  return (v && *v >= 0) ? v : std::nullopt;
}

bool IsSymbolKey(int cp) noexcept {
  constexpr std::string_view kS = "`-=[]\\;',./!@#$%^&*()_+|~{}:<>?";
  return cp >= 0x21 && cp <= 0x7E &&
         kS.find(static_cast<char>(cp)) != std::string_view::npos;
}
bool IsShiftedSymbol(int cp) noexcept {
  constexpr std::string_view kS = "~!@#$%^&*()_+|{}:<>?";
  return cp >= 0x21 && cp <= 0x7E &&
         kS.find(static_cast<char>(cp)) != std::string_view::npos;
}
bool IsRecognizedAscii(int cp) noexcept {
  return (cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9') ||
         IsSymbolKey(cp) || cp == ' ';
}

struct Modifiers {
  bool shift{false}, alt{false}, ctrl{false}, super{false}, unsupported{false};
  [[nodiscard]] bool Any() const noexcept {
    return shift || alt || ctrl || super;
  }
};

Modifiers DecodeMods(int param) noexcept {
  if (param <= 1) return {};
  const int eff = (param - 1) & ~(64 | 128);
  if ((eff & ~15) != 0) return {.unsupported = true};
  return {(eff & 1) != 0, (eff & 2) != 0, (eff & 4) != 0, (eff & 8) != 0,
          false};
}

bool ParseModAndEvent(std::string_view field, Modifiers& mods,
                      bool& is_release) noexcept {
  is_release = false;
  const auto p = SplitSmall(field, ':');
  if (p.overflow || p.count > 2) return false;
  int mp = 1;
  if (!p.items[0].empty()) {
    const auto v = ParseSmallUint(p.items[0]);
    if (!v) {
      mods.unsupported = true;
      return false;
    }
    mp = *v;
  }
  if (p.count == 2 && !p.items[1].empty()) {
    const auto ev = ParseSmallUint(p.items[1]);
    if (!ev) return false;
    is_release = *ev == 3;
  }
  mods = DecodeMods(mp);
  return !mods.unsupported;
}

InputEvent MakeEvent(Key k, const Modifiers& m) {
  return {.key = k,
          .shift = m.shift,
          .ctrl = m.ctrl,
          .alt = m.alt,
          .super = m.super};
}

template <typename K, std::size_t N>
constexpr std::optional<Key> Lookup(const std::array<std::pair<K, Key>, N>& t,
                                    K code) noexcept {
  for (const auto& [c, k] : t) {
    if (c == code) return k;
  }
  return std::nullopt;
}

constexpr std::array<int, 8> kKpPunct = {'.', '/', '*', '-', '+', 13, '=', ','};
constexpr std::array<Key, 10> kKpNav = {
    Key::kLeft,     Key::kRight, Key::kUp,  Key::kDown,   Key::kPageUp,
    Key::kPageDown, Key::kHome,  Key::kEnd, Key::kInsert, Key::kDelete};
constexpr std::array<std::pair<int, Key>, 20> kTildeKeys = {{
    {1, Key::kHome},   {2, Key::kInsert},   {3, Key::kDelete}, {4, Key::kEnd},
    {5, Key::kPageUp}, {6, Key::kPageDown}, {7, Key::kHome},   {8, Key::kEnd},
    {11, Key::kF1},    {12, Key::kF2},      {13, Key::kF3},    {14, Key::kF4},
    {15, Key::kF5},    {17, Key::kF6},      {18, Key::kF7},    {19, Key::kF8},
    {20, Key::kF9},    {21, Key::kF10},     {23, Key::kF11},   {24, Key::kF12},
}};
constexpr std::array<std::pair<int, Key>, 6> kCaretKeys = {{
    {2, Key::kInsert},
    {3, Key::kDelete},
    {5, Key::kPageUp},
    {6, Key::kPageDown},
    {7, Key::kHome},
    {8, Key::kEnd},
}};
constexpr std::array<std::pair<char, Key>, 10> kLetterKeys = {{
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
constexpr std::array<std::pair<char, Key>, 5> kDblBracketF = {{
    {'A', Key::kF1},
    {'B', Key::kF2},
    {'C', Key::kF3},
    {'D', Key::kF4},
    {'E', Key::kF5},
}};

int NormKp(int cp) noexcept {
  if (cp >= 57399 && cp <= 57408) return '0' + (cp - 57399);
  if (cp >= 57409 && cp <= 57416)
    return kKpPunct[static_cast<std::size_t>(cp - 57409)];
  return cp;
}

std::optional<InputEvent> DecodeCpWithMods(int cp, std::optional<int> shifted,
                                           std::optional<int> base_layout,
                                           Modifiers mods, bool mok) {
  if (mods.unsupported) return std::nullopt;
  if (cp >= 57417 && cp <= 57426) {
    return MakeEvent(kKpNav[static_cast<std::size_t>(cp - 57417)], mods);
  }
  cp = NormKp(cp);
  if (cp >= 57344 && cp <= 63743) return std::nullopt;
  if (cp == 13) {
    if (!mods.Any()) return InputEvent{.key = Key::kEnter};
    if (mods.shift && !mods.ctrl && !mods.alt && !mods.super) {
      return InputEvent{.key = Key::kNewline, .shift = true};
    }
    if (mods.alt && !mods.shift && !mods.ctrl && !mods.super) {
      return InputEvent{.key = Key::kAltEnter, .alt = true};
    }
    return MakeEvent(Key::kEnter, mods);
  }
  if (cp == 9) {
    return (mods.shift && !mods.ctrl && !mods.alt && !mods.super)
               ? InputEvent{.key = Key::kShiftTab, .shift = true}
               : MakeEvent(Key::kTab, mods);
  }
  if (cp == 27) return MakeEvent(Key::kEscape, mods);
  if (cp == 127 || cp == 8) return MakeEvent(Key::kBackspace, mods);
  if (!mods.ctrl && !mods.alt && !mods.super) {
    int eff = cp;
    if (mods.shift && shifted) {
      eff = NormKp(*shifted);
      if (IsSymbolKey(eff)) mods.shift = false;
    } else if (mods.shift && !mok && cp >= 'a' && cp <= 'z') {
      eff = cp - 'a' + 'A';
    } else if (mok && mods.shift && IsShiftedSymbol(eff)) {
      mods.shift = false;
    }
    if (eff < 0x20 || eff > 0x10FFFF || (eff >= 0xD800 && eff <= 0xDFFF) ||
        (eff >= 57344 && eff <= 63743)) {
      return std::nullopt;
    }
    std::array<char, 4> buf{};
    const auto n = EncodeUtf8(static_cast<std::int32_t>(eff), buf.data());
    if (n == 0) return std::nullopt;
    return InputEvent{
        .key = Key::kText, .text = {buf.data(), n}, .shift = mods.shift};
  }
  if (!mok && mods.shift && shifted) {
    if (const int sc = NormKp(*shifted); IsSymbolKey(sc)) {
      cp = sc;
      mods.shift = false;
    }
  } else if (mok && mods.shift && IsShiftedSymbol(cp)) {
    mods.shift = false;
  }
  auto norm_up = [&](int c) noexcept {
    if (c >= 'A' && c <= 'Z') {
      mods.shift = true;
      return c - 'A' + 'a';
    }
    return c;
  };
  cp = norm_up(cp);
  if (!IsRecognizedAscii(cp)) {
    if (!base_layout) return std::nullopt;
    cp = norm_up(NormKp(*base_layout));
    if (!IsRecognizedAscii(cp)) return std::nullopt;
  }
  const char ch = static_cast<char>(cp);
  if (ch == 'j' && mods.ctrl && !mods.shift && !mods.alt && !mods.super) {
    return InputEvent{.key = Key::kNewline, .ctrl = true, .from_ctrl_j = true};
  }
  return InputEvent{.key = Key::kModifiedChar,
                    .text = std::string(1, ch),
                    .shift = mods.shift,
                    .ctrl = mods.ctrl,
                    .alt = mods.alt,
                    .super = mods.super};
}

std::optional<InputEvent> DecodeTildeCsi(std::span<const std::string_view> f,
                                         const Modifiers& mods) {
  if (f.empty()) return std::nullopt;
  const auto code = ParseSmallUint(f[0]);
  if (!code) return std::nullopt;
  if (*code == 27) {
    if (f.size() < 3) return std::nullopt;
    const auto cp = ParseSmallUint(f[2]);
    return cp ? DecodeCpWithMods(*cp, std::nullopt, std::nullopt, mods, true)
              : std::nullopt;
  }
  const auto k = Lookup(kTildeKeys, *code);
  return k ? std::optional{MakeEvent(*k, mods)} : std::nullopt;
}

std::optional<InputEvent> DecodeLowerArrow(char fin, Modifiers m) {
  if (fin < 'a' || fin > 'e') return std::nullopt;
  const auto k = Lookup(kLetterKeys, static_cast<char>(fin - 'a' + 'A'));
  return k ? std::optional{MakeEvent(*k, m)} : std::nullopt;
}

std::optional<InputEvent> DecodeSgrMouse(std::string_view body, char fin) {
  if (body.empty() || body.front() != '<') return std::nullopt;
  const auto f = SplitSmall(body.substr(1), ';');
  if (f.overflow || f.count != 3) return std::nullopt;
  const auto btn = ParseSmallUint(f.items[0]), c1 = ParseSmallUint(f.items[1]),
             r1 = ParseSmallUint(f.items[2]);
  if (!btn || !c1 || !r1 || *c1 <= 0 || *r1 <= 0) return std::nullopt;
  MouseEvent m{.x = *c1 - 1,
               .y = *r1 - 1,
               .shift = (*btn & 4) != 0,
               .alt = (*btn & 8) != 0,
               .ctrl = (*btn & 16) != 0};
  if ((*btn & 64) != 0) {
    m.kind = MouseEventKind::kWheel;
    m.wheel_delta = (*btn & 1) == 0 ? -1 : 1;
  } else {
    m.button = *btn & 3;
    m.kind = fin == 'm'           ? MouseEventKind::kRelease
             : ((*btn & 32) != 0) ? MouseEventKind::kDrag
                                  : MouseEventKind::kPress;
  }
  return InputEvent{.key = Key::kMouse, .mouse = m};
}

std::optional<InputEvent> DecodeKittyKey(std::string_view body) {
  const auto f = SplitSmall(body, ';');
  if (f.overflow || f.count == 0 || f.count > 3) return std::nullopt;
  const auto cp_p = SplitSmall(f.items[0], ':');
  if (cp_p.overflow || cp_p.count == 0 || cp_p.count > 3) return std::nullopt;
  const auto cp = ParseSmallUint(cp_p.items[0]);
  if (!cp) return std::nullopt;
  auto opt_p = [&](std::size_t i, std::optional<int>& dst) {
    if (cp_p.count <= i || cp_p.items[i].empty()) return true;
    dst = ParseSmallUint(cp_p.items[i]);
    return dst.has_value();
  };
  std::optional<int> sh, bl;
  if (!opt_p(1, sh) || !opt_p(2, bl)) return std::nullopt;
  Modifiers mods;
  bool rel = false;
  if (f.count >= 2 && !f.items[1].empty() &&
      (!ParseModAndEvent(f.items[1], mods, rel) || rel)) {
    return std::nullopt;
  }
  return DecodeCpWithMods(*cp, sh, bl, mods, false);
}

std::optional<InputEvent> DecodeCsi(std::string_view seq, std::string_view body,
                                    char fin) {
  if (fin == 'M' || fin == 'm') return DecodeSgrMouse(body, fin);
  if (fin == 'c' && body.starts_with('?')) {
    return InputEvent{.key = Key::kTerminalDeviceAttributes,
                      .text = std::string{seq}};
  }
  if (fin == 'n' && (body == "?997;1" || body == "?997;2")) {
    return InputEvent{.key = Key::kTerminalColorScheme,
                      .text = body == "?997;2" ? "light" : "dark"};
  }
  if (fin == 'u' && body.starts_with('?')) {
    return ParseKittyKeyboardProtocolReply(seq)
               ? std::optional{InputEvent{.key = Key::kTerminalKeyboardProtocol,
                                          .text = std::string{seq}}}
               : std::nullopt;
  }
  if (fin == 't') {
    return ParseCellSizeReply(seq)
               ? std::optional{InputEvent{.key = Key::kTerminalCellSize,
                                          .text = std::string{seq}}}
               : std::nullopt;
  }
  if (!body.empty() && (body.front() == '?' || body.front() == '<' ||
                        body.front() == '>' || body.front() == '=')) {
    return std::nullopt;
  }
  if (fin == 'u') return DecodeKittyKey(body);
  const auto rp = SplitSmall(body, ';');
  if (rp.overflow) return std::nullopt;
  const auto rf = rp.View();
  Modifiers mods;
  bool rel = false;
  if (!body.empty() && rf.size() >= 2 && !rf[1].empty() &&
      (!ParseModAndEvent(rf[1], mods, rel) || rel)) {
    return std::nullopt;
  }
  if (fin == '~') return DecodeTildeCsi(rf, mods);
  if (fin == '^') {
    if (rf.size() != 1) return std::nullopt;
    const auto c = ParseSmallUint(rf[0]);
    const auto k = c ? Lookup(kCaretKeys, *c) : std::nullopt;
    return k ? std::optional{InputEvent{.key = *k, .ctrl = true}}
             : std::nullopt;
  }
  if (fin == '$' && rf.size() == 1) {
    mods.shift = true;
    return DecodeTildeCsi(rf, mods);
  }
  if (body.empty() && fin >= 'a' && fin <= 'e') {
    return DecodeLowerArrow(fin, {.shift = true});
  }
  if (!body.empty() && rf[0] != "1") return std::nullopt;
  if (fin == 'Z') {
    mods.shift = true;
    return MakeEvent(Key::kShiftTab, mods);
  }
  const auto k = Lookup(kLetterKeys, fin);
  return k ? std::optional{MakeEvent(*k, mods)} : std::nullopt;
}

std::optional<InputEvent> DecodeSs3(std::string_view body, char fin) {
  Modifiers mods;
  if (!body.empty()) {
    const auto f = SplitSmall(body, ';');
    if (f.overflow) return std::nullopt;
    bool rel = false;
    if (f.count == 1) {
      const auto mp = ParseSmallUint(f.items[0]);
      if (!mp) return std::nullopt;
      mods = DecodeMods(*mp);
    } else if (f.count == 2 && f.items[0] == "1") {
      if (!ParseModAndEvent(f.items[1], mods, rel) || rel) return std::nullopt;
    } else {
      return std::nullopt;
    }
    if (mods.unsupported) return std::nullopt;
  }
  if (body.empty() && fin >= 'a' && fin <= 'e') {
    return DecodeLowerArrow(fin, {.ctrl = true});
  }
  if (fin == 'R') return MakeEvent(Key::kF3, mods);
  if (fin == 'M') return MakeEvent(Key::kEnter, mods);
  const auto k = Lookup(kLetterKeys, fin);
  return k ? std::optional{MakeEvent(*k, mods)} : std::nullopt;
}

bool ConsumeOsc(std::string_view p, std::size_t& idx,
                std::vector<InputEvent>& evs) {
  auto emit = [&](std::string_view seq) {
    if (seq.starts_with("\x1b]10;") || seq.starts_with("\x1b]11;") ||
        seq.starts_with("\x1b]4;")) {
      evs.push_back(
          {.key = Key::kTerminalColorReply, .text = std::string{seq}});
    } else if (IsProgramStatusReply(seq)) {
      evs.push_back(
          {.key = Key::kTerminalProgramStatusReply, .text = std::string{seq}});
    }
  };
  for (std::size_t pos = idx + 2; pos < p.size(); ++pos) {
    if (p[pos] == '\x07') {
      emit(p.substr(idx, pos - idx + 1));
      idx = pos + 1;
      return true;
    }
    if (p[pos] == '\x1b') {
      if (pos + 1 >= p.size()) return false;
      if (p[pos + 1] == '\\') {
        emit(p.substr(idx, pos - idx + 2));
        idx = pos + 2;
        return true;
      }
    }
  }
  return false;
}

bool ConsumeEscape(std::string_view p, std::size_t& idx, bool hold_esc,
                   bool kitty_active, std::vector<InputEvent>& evs,
                   bool& entered_paste) {
  entered_paste = false;
  if (p.size() - idx == 1) {
    if (hold_esc) return false;
    evs.push_back({.key = Key::kEscape});
    ++idx;
    return true;
  }
  const char sec = p[idx + 1];
  if (sec == ']') return ConsumeOsc(p, idx, evs);
  if (sec != '[' && sec != 'O') {
    const auto b = static_cast<unsigned char>(sec);
    if (b == '\r') {
      evs.push_back(kitty_active
                        ? InputEvent{.key = Key::kNewline, .shift = true}
                        : InputEvent{.key = Key::kAltEnter, .alt = true});
      idx += 2;
    } else if (b == 0x7F || b == 0x08) {
      evs.push_back({.key = Key::kBackspace, .alt = true});
      idx += 2;
    } else if (b == 0x1D || b == 0x1F) {
      evs.push_back({.key = Key::kModifiedChar,
                     .text = b == 0x1D ? "]" : "-",
                     .ctrl = true,
                     .alt = true});
      idx += 2;
    } else if (sec == ' ' || (sec >= '0' && sec <= '9') ||
               (sec >= 'a' && sec <= 'z') || (sec >= 'A' && sec <= 'Z')) {
      const bool up = sec >= 'A' && sec <= 'Z';
      evs.push_back({.key = Key::kModifiedChar,
                     .text = std::string(
                         1, up ? static_cast<char>(sec - 'A' + 'a') : sec),
                     .shift = up,
                     .alt = true});
      idx += 2;
    } else {
      evs.push_back({.key = Key::kEscape});
      ++idx;
    }
    return true;
  }
  if (sec == '[' && idx + 2 < p.size() && p[idx + 2] == '[') {
    if (idx + 3 >= p.size()) return false;
    const char nxt = p[idx + 3];
    if (const auto k = Lookup(kDblBracketF, nxt)) {
      evs.push_back({.key = *k});
      idx += 4;
      return true;
    }
    if (nxt == '5' || nxt == '6') {
      if (idx + 4 >= p.size()) return false;
      if (p[idx + 4] == '~') {
        evs.push_back({.key = nxt == '5' ? Key::kPageUp : Key::kPageDown});
        idx += 5;
      } else {
        idx += 4;
      }
      return true;
    }
    idx += 3;
    return true;
  }
  std::size_t fin = idx + 2;
  while (fin < p.size()) {
    const auto c = static_cast<unsigned char>(p[fin]);
    const bool rxvt_end =
        sec == '[' && fin == idx + 3 && p[fin] == '$' &&
        std::string_view{"235678"}.find(p[idx + 2]) != std::string_view::npos;
    if ((c >= 0x40 && c <= 0x7E) || rxvt_end) break;
    ++fin;
  }
  if (fin >= p.size()) return false;
  const auto seq = p.substr(idx, fin - idx + 1);
  if (sec == '[' && seq == kPasteStart) {
    entered_paste = true;
    idx = fin + 1;
    return true;
  }
  const auto body = p.substr(idx + 2, fin - idx - 2);
  if (auto ev =
          sec == '[' ? DecodeCsi(seq, body, p[fin]) : DecodeSs3(body, p[fin])) {
    evs.push_back(std::move(*ev));
  }
  idx = fin + 1;
  return true;
}

}  // namespace

std::optional<int> ParseKittyKeyboardProtocolReply(std::string_view seq) {
  if (seq.size() < 5 || !seq.starts_with("\x1b[?") || seq.back() != 'u') {
    return std::nullopt;
  }
  return ParseSmallUint(seq.substr(3, seq.size() - 4));
}

std::optional<CellSizeReply> ParseCellSizeReply(std::string_view seq) {
  // XTWINOPS CSI 16 t reply format: ESC [ 6 ; <height_px> ; <width_px> t
  if (seq.size() < 8 || !seq.starts_with("\x1b[6;") || seq.back() != 't') {
    return std::nullopt;
  }
  const auto parts = SplitSmall(seq.substr(4, seq.size() - 5), ';');
  if (parts.overflow || parts.count != 2) return std::nullopt;
  const auto height_px = ParseSmallUint(parts.items[0]);
  const auto width_px = ParseSmallUint(parts.items[1]);
  if (!height_px || !width_px || *height_px <= 0 || *width_px <= 0) {
    return std::nullopt;
  }
  return CellSizeReply{.width_px = *width_px, .height_px = *height_px};
}

void PushControlByte(unsigned char b, std::vector<InputEvent>& evs) {
  if (b == 0x08 || b == 0x7F) {
    evs.push_back({.key = Key::kBackspace});
  } else if (b == 0x09) {
    evs.push_back({.key = Key::kTab});
  } else {
    const char ch = b == 0x00                  ? ' '
                    : (b >= 0x01 && b <= 0x1A) ? static_cast<char>('a' + b - 1)
                    : b == 0x1C                ? '\\'
                    : b == 0x1D                ? ']'
                    : b == 0x1F                ? '-'
                                               : '\0';
    if (ch != '\0') {
      evs.push_back({.key = Key::kModifiedChar,
                     .text = std::string(1, ch),
                     .ctrl = true});
    }
  }
}

bool ConsumeUtf8Char(std::string_view pending, std::size_t& i,
                     std::string& text) {
  const auto b = static_cast<unsigned char>(pending[i]);
  const std::size_t len = pike::utf8::SequenceLength(b);
  if (i + len > pending.size()) return false;
  bool valid = true;
  for (std::size_t o = 1; o < len; ++o) {
    if (!pike::utf8::IsContinuationByte(
            static_cast<unsigned char>(pending[i + o]))) {
      valid = false;
      break;
    }
  }
  if (valid) {
    text.append(pending.data() + i, len);
    i += len;
  } else {
    text.push_back(pending[i++]);
  }
  return true;
}

std::vector<InputEvent> TerminalInputParser::Feed(std::string_view bytes,
                                                  bool hold_trailing_esc) {
  pending_.append(bytes.data(), bytes.size());
  std::vector<InputEvent> evs;
  std::string text;
  auto flush = [&]() {
    if (!text.empty()) {
      evs.push_back({.key = Key::kText, .text = std::move(text)});
      text.clear();
    }
  };
  std::size_t i = 0;
  while (i < pending_.size()) {
    if (in_paste_) {
      const std::size_t prev = paste_buffer_.size();
      paste_buffer_.append(pending_.data() + i, pending_.size() - i);
      const std::size_t ov = kPasteEnd.size() - 1;
      const auto ep = paste_buffer_.find(kPasteEnd, prev > ov ? prev - ov : 0);
      if (ep == std::string::npos) {
        i = pending_.size();
        break;
      }
      const std::size_t consumed = (ep + kPasteEnd.size()) - prev;
      paste_buffer_.resize(ep);
      evs.push_back({.key = Key::kPaste, .text = std::move(paste_buffer_)});
      paste_buffer_.clear();
      in_paste_ = false;
      i += consumed;
      continue;
    }
    const auto b = static_cast<unsigned char>(pending_[i]);
    if (b == 0x1B) {
      flush();
      bool entered = false;
      if (!ConsumeEscape(pending_, i, hold_trailing_esc, kitty_protocol_active_,
                         evs, entered)) {
        break;
      }
      if (entered) {
        in_paste_ = true;
        paste_buffer_.clear();
      }
    } else if (b == '\r' || b == '\n') {
      flush();
      evs.push_back({.key = b == '\r' ? Key::kEnter : Key::kNewline,
                     .from_ctrl_j = b == '\n'});
      ++i;
      if (b == '\r' && i < pending_.size() && pending_[i] == '\n') ++i;
    } else if (b < 0x20 || b == 0x7F) {
      flush();
      PushControlByte(b, evs);
      ++i;
    } else if (!ConsumeUtf8Char(pending_, i, text)) {
      break;
    }
  }
  flush();
  pending_.erase(0, i);
  return evs;
}

std::vector<InputEvent> TerminalInputParser::FlushPendingEscape() {
  if (!in_paste_ && pending_ == "\x1b") {
    pending_.clear();
    return {{.key = Key::kEscape}};
  }
  return {};
}

}  // namespace pike::tui
