#include "Unicode.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace pike::tui {
namespace {

// Boundclass constants matching utf8proc_boundclass_t (UAX #29).
constexpr int kBcStart = 0;
constexpr int kBcOther = 1;
constexpr int kBcCr = 2;
constexpr int kBcLf = 3;
constexpr int kBcControl = 4;
constexpr int kBcExtend = 5;
constexpr int kBcL = 6;
constexpr int kBcV = 7;
constexpr int kBcT = 8;
constexpr int kBcLv = 9;
constexpr int kBcLvt = 10;
constexpr int kBcRegionalIndicator = 11;
constexpr int kBcSpacingMark = 12;
constexpr int kBcPrepend = 13;
constexpr int kBcZwj = 14;
constexpr int kBcExtendedPictographic = 19;
constexpr int kBcEZwg = 20;

// Indic_Conjunct_Break constants matching utf8proc_indic_conjunct_break_t.
constexpr int kIcbLinker = 1;
constexpr int kIcbConsonant = 2;
constexpr int kIcbExtend = 3;

constexpr bool IsUtf8Cont(unsigned char ch) noexcept {
  return (ch & 0xC0U) == 0x80U;
}

bool GraphemeBreakSimple(int lbc, int tbc) noexcept {
  if (lbc == kBcStart) return true;
  if (lbc == kBcCr && tbc == kBcLf) return false;
  if (lbc >= kBcCr && lbc <= kBcControl) return true;
  if (tbc >= kBcCr && tbc <= kBcControl) return true;
  if (lbc == kBcL &&
      (tbc == kBcL || tbc == kBcV || tbc == kBcLv || tbc == kBcLvt)) {
    return false;
  }
  if ((lbc == kBcLv || lbc == kBcV) && (tbc == kBcV || tbc == kBcT)) {
    return false;
  }
  if ((lbc == kBcLvt || lbc == kBcT) && tbc == kBcT) {
    return false;
  }
  if (tbc == kBcExtend || tbc == kBcZwj || tbc == kBcSpacingMark ||
      lbc == kBcPrepend) {
    return false;
  }
  if (lbc == kBcEZwg && tbc == kBcExtendedPictographic) {
    return false;
  }
  if (lbc == kBcRegionalIndicator && tbc == kBcRegionalIndicator) {
    return false;
  }
  return true;
}

}  // namespace

Utf8Decoded DecodeUtf8(std::string_view text) noexcept {
  if (text.empty()) {
    return {};
  }
  const auto b0 = static_cast<unsigned char>(text[0]);
  if (b0 < 0x80U) {
    return {.codepoint = static_cast<std::int32_t>(b0), .bytes = 1};
  }
  if (b0 < 0xC2U || b0 > 0xF4U) {
    return {};
  }
  if (b0 < 0xE0U) {
    if (text.size() < 2) {
      return {};
    }
    const auto b1 = static_cast<unsigned char>(text[1]);
    if (!IsUtf8Cont(b1)) {
      return {};
    }
    return {.codepoint =
                static_cast<std::int32_t>(((b0 & 0x1FU) << 6U) | (b1 & 0x3FU)),
            .bytes = 2};
  }
  if (b0 < 0xF0U) {
    if (text.size() < 3) {
      return {};
    }
    const auto b1 = static_cast<unsigned char>(text[1]);
    const auto b2 = static_cast<unsigned char>(text[2]);
    if (!IsUtf8Cont(b1) || !IsUtf8Cont(b2)) {
      return {};
    }
    if (b0 == 0xEDU && b1 > 0x9FU) {
      return {};  // UTF-16 surrogate
    }
    const std::uint32_t cp =
        ((b0 & 0x0FU) << 12U) | ((b1 & 0x3FU) << 6U) | (b2 & 0x3FU);
    if (cp < 0x800U) {
      return {};
    }
    return {.codepoint = static_cast<std::int32_t>(cp), .bytes = 3};
  }
  if (text.size() < 4) {
    return {};
  }
  const auto b1 = static_cast<unsigned char>(text[1]);
  const auto b2 = static_cast<unsigned char>(text[2]);
  const auto b3 = static_cast<unsigned char>(text[3]);
  if (!IsUtf8Cont(b1) || !IsUtf8Cont(b2) || !IsUtf8Cont(b3)) {
    return {};
  }
  if (b0 == 0xF0U && b1 < 0x90U) {
    return {};
  }
  if (b0 == 0xF4U && b1 > 0x8FU) {
    return {};
  }
  const std::uint32_t cp = ((b0 & 0x07U) << 18U) | ((b1 & 0x3FU) << 12U) |
                           ((b2 & 0x3FU) << 6U) | (b3 & 0x3FU);
  return {.codepoint = static_cast<std::int32_t>(cp), .bytes = 4};
}

std::size_t EncodeUtf8(std::int32_t cp, char* dst) noexcept {
  if (cp < 0 || cp >= 0x110000) {
    return 0;
  }
  const auto u = static_cast<std::uint32_t>(cp);
  if (u < 0x80U) {
    dst[0] = static_cast<char>(u);
    return 1;
  }
  if (u < 0x800U) {
    dst[0] = static_cast<char>(0xC0U + (u >> 6U));
    dst[1] = static_cast<char>(0x80U + (u & 0x3FU));
    return 2;
  }
  if (u < 0x10000U) {
    dst[0] = static_cast<char>(0xE0U + (u >> 12U));
    dst[1] = static_cast<char>(0x80U + ((u >> 6U) & 0x3FU));
    dst[2] = static_cast<char>(0x80U + (u & 0x3FU));
    return 3;
  }
  dst[0] = static_cast<char>(0xF0U + (u >> 18U));
  dst[1] = static_cast<char>(0x80U + ((u >> 12U) & 0x3FU));
  dst[2] = static_cast<char>(0x80U + ((u >> 6U) & 0x3FU));
  dst[3] = static_cast<char>(0x80U + (u & 0x3FU));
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
  if (cp < 0 || cp >= 0x110000) {
    return cp;
  }
  if (cp < 0x80) {
    return (cp >= 'A' && cp <= 'Z') ? (cp + 32) : cp;
  }
  const auto u = static_cast<std::uint32_t>(cp);
  const auto runs = unicode_detail::GetToLowerRuns();
  const auto it = std::upper_bound(
      runs.begin(), runs.end(), u,
      [](std::uint32_t key, const unicode_detail::ToLowerRun& r) {
        return key < (r.meta & 0x1FFFFFU);
      });
  if (it == runs.begin()) {
    return cp;
  }
  const auto& run = *(it - 1);
  const std::uint32_t start = run.meta & 0x1FFFFFU;
  const std::uint32_t step = ((run.meta >> 21U) & 1U) != 0U ? 2U : 1U;
  const std::uint32_t count = run.meta >> 22U;
  const std::uint32_t diff = u - start;
  if (diff < count * step && (step == 1U || (diff & 1U) == 0U)) {
    return cp + run.delta;
  }
  return cp;
}

bool GraphemeBreakStateful(std::int32_t c1, std::int32_t c2,
                           std::int32_t& state) noexcept {
  const std::uint16_t p1 = unicode_detail::LookupPackedProperty(c1);
  const std::uint16_t p2 = unicode_detail::LookupPackedProperty(c2);
  const int lbc = static_cast<int>((p1 >> 7U) & 0x1FU);
  const int tbc = static_cast<int>((p2 >> 7U) & 0x1FU);
  const int licb = static_cast<int>((p1 >> 12U) & 0x03U);
  const int ticb = static_cast<int>((p2 >> 12U) & 0x03U);

  int state_bc = 0;
  int state_icb = 0;
  if (state == 0) {
    state_bc = lbc;
    state_icb = licb;
  } else {
    state_bc = state & 0xFF;
    state_icb = state >> 8;
  }

  const bool break_permitted =
      GraphemeBreakSimple(state_bc, tbc) &&
      !(state_icb == kIcbLinker && ticb == kIcbConsonant);

  state_icb =
      (state_icb == kIcbLinker && ticb == kIcbExtend) ? state_icb : ticb;

  if (state_bc == tbc && tbc == kBcRegionalIndicator) {
    state_bc = kBcOther;
  } else if (state_bc == kBcExtendedPictographic) {
    if (tbc == kBcExtend) {
      state_bc = kBcExtendedPictographic;
    } else if (tbc == kBcZwj) {
      state_bc = kBcEZwg;
    } else {
      state_bc = tbc;
    }
  } else {
    state_bc = tbc;
  }

  state = state_bc + (state_icb << 8);
  return break_permitted;
}

}  // namespace pike::tui
