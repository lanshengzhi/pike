#pragma once

#include "ReadKernelTypes.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace pike::tools::read_kernel {

// Streaming byte-to-UTF-8 decoder seam. Keeps encoding state and cross-chunk
// byte carry decoupled from text pagination so full lossy UTF-8 DFA and
// streaming UTF-16 transcoding can evolve independently.
struct DecodeState {
  TextEncoding encoding{TextEncoding::kUtf8};
  bool strip_leading_bom{false};
  bool bom_stripped{false};
  bool started{false};
  bool lossy{false};
  std::array<std::uint8_t, 4> utf8_buf{};
  std::uint8_t utf8_len{0};
  std::uint8_t utf8_expected{0};
  std::uint8_t utf8_lower{0x80U};
  std::uint8_t utf8_upper{0xBFU};
  bool utf16_has_pending_byte{false};
  std::uint8_t utf16_pending_byte{0};
  std::uint16_t utf16_pending_high_surrogate{0};
};

struct CodepointSlice {
  std::size_t byte_len{0};
  std::uint64_t codepoints{0};
  std::uint64_t token_quarters{0};
};

void DecodeChunk(std::span<const std::byte> input, bool is_eof,
                 DecodeState& state, std::string& out_utf8);

// Lossily sanitizes an arbitrary byte string (e.g. a Linux filename) into
// strictly valid UTF-8 by replacing malformed sequences with U+FFFD.
[[nodiscard]] std::string SanitizeUtf8(std::string_view raw);

// Shared O(1)-per-codepoint token-weight measurement (ASCII=0.25, CJK/wide=1.0,
// other non-ASCII=0.5 tok/char, represented in quarter-tokens).
[[nodiscard]] CodepointSlice MeasureUtf8Segment(std::string_view text) noexcept;
[[nodiscard]] CodepointSlice SliceUtf8ToBudget(
    std::string_view text, std::uint64_t max_codepoints,
    std::uint64_t max_token_quarters) noexcept;
[[nodiscard]] CodepointSlice SkipUtf8Codepoints(
    std::string_view text, std::uint64_t max_skip) noexcept;

}  // namespace pike::tools::read_kernel
