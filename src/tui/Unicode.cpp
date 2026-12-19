#include "Unicode.hpp"

#include "pike/support/Utf8.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace pike::tui {
namespace {

constexpr int kBcStart = 0, kBcOther = 1, kBcCr = 2, kBcLf = 3, kBcControl = 4,
              kBcExtend = 5, kBcL = 6, kBcV = 7, kBcT = 8, kBcLv = 9,
              kBcLvt = 10, kBcRegionalIndicator = 11, kBcSpacingMark = 12,
              kBcPrepend = 13, kBcZwj = 14, kBcExtendedPictographic = 19,
              kBcEZwg = 20;
constexpr int kIcbLinker = 1, kIcbConsonant = 2, kIcbExtend = 3;

bool GraphemeBreakSimple(int lbc, int tbc) noexcept {
  if (lbc == kBcStart) return true;
  if (lbc == kBcCr && tbc == kBcLf) return false;
  if ((lbc >= kBcCr && lbc <= kBcControl) ||
      (tbc >= kBcCr && tbc <= kBcControl)) {
    return true;
  }
  if (lbc == kBcL &&
      (tbc == kBcL || tbc == kBcV || tbc == kBcLv || tbc == kBcLvt)) {
    return false;
  }
  if ((lbc == kBcLv || lbc == kBcV) && (tbc == kBcV || tbc == kBcT)) {
    return false;
  }
  if ((lbc == kBcLvt || lbc == kBcT) && tbc == kBcT) return false;
  if (tbc == kBcExtend || tbc == kBcZwj || tbc == kBcSpacingMark ||
      lbc == kBcPrepend) {
    return false;
  }
  if (lbc == kBcEZwg && tbc == kBcExtendedPictographic) return false;
  if (lbc == kBcRegionalIndicator && tbc == kBcRegionalIndicator) return false;
  return true;
}

}  // namespace

std::size_t PreviousCodepoint(std::string_view text,
                              std::size_t index) noexcept {
  if (index == 0U) return 0U;
  index = std::min(index, text.size()) - 1;
  while (index > 0U && pike::utf8::IsContinuationByte(
                           static_cast<unsigned char>(text[index]))) {
    --index;
  }
  return index;
}

std::size_t NextCodepoint(std::string_view text, std::size_t index) noexcept {
  if (index >= text.size()) return text.size();
  ++index;
  while (index < text.size() && pike::utf8::IsContinuationByte(
                                    static_cast<unsigned char>(text[index]))) {
    ++index;
  }
  return index;
}

std::size_t CountCodepoints(std::string_view text) noexcept {
  std::size_t n = 0;
  for (std::size_t i = 0; i < text.size(); i = NextCodepoint(text, i)) ++n;
  return n;
}

Utf8Decoded DecodeUtf8(std::string_view text) noexcept {
  if (text.empty()) return {};
  const auto b0 = static_cast<unsigned char>(text[0]);
  if (b0 < 0x80U) return {static_cast<std::int32_t>(b0), 1};
  if (b0 < 0xC2U || b0 > 0xF4U) return {};
  const std::size_t len = b0 < 0xE0U ? 2U : (b0 < 0xF0U ? 3U : 4U);
  if (text.size() < len) return {};
  std::uint32_t cp = b0 & (len == 2 ? 0x1FU : (len == 3 ? 0x0FU : 0x07U));
  for (std::size_t i = 1; i < len; ++i) {
    const auto bi = static_cast<unsigned char>(text[i]);
    if (!pike::utf8::IsContinuationByte(bi)) return {};
    cp = (cp << 6U) | (bi & 0x3FU);
  }
  const auto b1 = static_cast<unsigned char>(text[1]);
  if (len == 3 && ((b0 == 0xEDU && b1 > 0x9FU) || cp < 0x800U)) return {};
  if (len == 4 &&
      ((b0 == 0xF0U && b1 < 0x90U) || (b0 == 0xF4U && b1 > 0x8FU))) {
    return {};
  }
  return {static_cast<std::int32_t>(cp), len};
}

std::size_t EncodeUtf8(std::int32_t cp, char* dst) noexcept {
  if (cp < 0 || cp >= 0x110000) return 0;
  const auto u = static_cast<std::uint32_t>(cp);
  if (u < 0x80U) {
    dst[0] = static_cast<char>(u);
    return 1;
  }
  if (u < 0x800U) {
    dst[0] = static_cast<char>(0xC0U | (u >> 6U));
    dst[1] = static_cast<char>(0x80U | (u & 0x3FU));
    return 2;
  }
  if (u < 0x10000U) {
    dst[0] = static_cast<char>(0xE0U | (u >> 12U));
    dst[1] = static_cast<char>(0x80U | ((u >> 6U) & 0x3FU));
    dst[2] = static_cast<char>(0x80U | (u & 0x3FU));
    return 3;
  }
  dst[0] = static_cast<char>(0xF0U | (u >> 18U));
  dst[1] = static_cast<char>(0x80U | ((u >> 12U) & 0x3FU));
  dst[2] = static_cast<char>(0x80U | ((u >> 6U) & 0x3FU));
  dst[3] = static_cast<char>(0x80U | (u & 0x3FU));
  return 4;
}

int CharWidth(std::int32_t cp) noexcept {
  return static_cast<int>(unicode_detail::LookupPackedProperty(cp) & 0x03U);
}

UnicodeCategory Category(std::int32_t cp) noexcept {
  return static_cast<UnicodeCategory>(
      (unicode_detail::LookupPackedProperty(cp) >> 2U) & 0x1FU);
}

std::int32_t ToLower(std::int32_t cp) noexcept {
  if (cp < 0 || cp >= 0x110000) return cp;
  if (cp < 0x80) return (cp >= 'A' && cp <= 'Z') ? (cp + 32) : cp;
  const auto u = static_cast<std::uint32_t>(cp);
  const auto runs = unicode_detail::GetToLowerRuns();
  const auto it = std::upper_bound(
      runs.begin(), runs.end(), u,
      [](std::uint32_t k, const auto& r) { return k < (r.meta & 0x1FFFFFU); });
  if (it == runs.begin()) return cp;
  const auto& r = *(it - 1);
  const std::uint32_t step = ((r.meta >> 21U) & 1U) != 0U ? 2U : 1U;
  const std::uint32_t diff = u - (r.meta & 0x1FFFFFU);
  return (diff < (r.meta >> 22U) * step && (step == 1U || (diff & 1U) == 0U))
             ? cp + r.delta
             : cp;
}

bool GraphemeBreakStateful(std::int32_t c1, std::int32_t c2,
                           std::int32_t& state) noexcept {
  const std::uint16_t p1 = unicode_detail::LookupPackedProperty(c1);
  const std::uint16_t p2 = unicode_detail::LookupPackedProperty(c2);
  const int lbc = static_cast<int>((p1 >> 7U) & 0x1FU);
  const int tbc = static_cast<int>((p2 >> 7U) & 0x1FU);
  const int licb = static_cast<int>((p1 >> 12U) & 0x03U);
  const int ticb = static_cast<int>((p2 >> 12U) & 0x03U);
  int sbc = state == 0 ? lbc : (state & 0xFF);
  int sicb = state == 0 ? licb : (state >> 8);
  const bool brk = GraphemeBreakSimple(sbc, tbc) &&
                   !(sicb == kIcbLinker && ticb == kIcbConsonant);
  sicb = (sicb == kIcbLinker && ticb == kIcbExtend) ? sicb : ticb;
  if (sbc == tbc && tbc == kBcRegionalIndicator) {
    sbc = kBcOther;
  } else if (sbc == kBcExtendedPictographic && tbc == kBcExtend) {
    sbc = kBcExtendedPictographic;
  } else if (sbc == kBcExtendedPictographic && tbc == kBcZwj) {
    sbc = kBcEZwg;
  } else {
    sbc = tbc;
  }
  state = sbc + (sicb << 8);
  return brk;
}

Grapheme NextGrapheme(std::string_view text, std::size_t pos) noexcept {
  if (pos >= text.size()) return {pos, pos, 0, -1};
  const auto first = DecodeUtf8(text.substr(pos));
  if (first.bytes == 0U || first.codepoint < 0) {
    return {pos, pos + 1U, 1, static_cast<unsigned char>(text[pos])};
  }
  const std::int32_t fcp = first.codepoint;
  int w = fcp == '\t'                   ? 1
          : (fcp < 0x20 || fcp == 0x7F) ? 0
                                        : std::max(0, CharWidth(fcp));
  std::size_t cur = pos + first.bytes;
  std::int32_t prev = fcp, state = 0;
  bool vs16 = false, zwj = false;
  while (cur < text.size() && text[cur] != '\x1b' && text[cur] != '\n' &&
         text[cur] != '\r') {
    const auto nxt = DecodeUtf8(text.substr(cur));
    if (nxt.bytes == 0U || nxt.codepoint < 0 ||
        GraphemeBreakStateful(prev, nxt.codepoint, state)) {
      break;
    }
    if (nxt.codepoint == 0xFE0F)
      vs16 = true;
    else if (nxt.codepoint == 0x200D)
      zwj = true;
    else if (nxt.codepoint >= 0x1F3FB && nxt.codepoint <= 0x1F3FF)
      w = std::max(w, 2);
    cur += nxt.bytes;
    prev = nxt.codepoint;
  }
  const bool emoji_base = (fcp >= 0x1F300 && fcp <= 0x1FAFF) ||
                          (fcp >= 0x2600 && fcp <= 0x27BF) || fcp == 0x203C ||
                          fcp == 0x2049 || fcp == 0x2122 || fcp == 0x2139 ||
                          (fcp >= 0x2194 && fcp <= 0x21AA);
  if ((vs16 && emoji_base) || zwj ||
      (fcp >= 0x1F1E6 && fcp <= 0x1F1FF && cur > pos + first.bytes)) {
    w = std::max(w, 2);
  }
  return {pos, cur, w, fcp};
}

std::size_t PreviousGrapheme(std::string_view text, std::size_t pos) noexcept {
  if (pos == 0U) return 0U;
  pos = std::min(pos, text.size());
  std::size_t prev = 0U;
  for (std::size_t i = 0U; i < pos;) {
    const Grapheme g = NextGrapheme(text, i);
    if (g.end >= pos) return i;
    prev = i;
    i = g.end;
  }
  return prev;
}

}  // namespace pike::tui
