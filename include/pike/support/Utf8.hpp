#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace pike::utf8 {

inline constexpr std::string_view kReplacement = "\xEF\xBF\xBD";

[[nodiscard]] constexpr bool IsContinuationByte(unsigned char byte) noexcept {
  return (byte & 0xC0U) == 0x80U;
}

[[nodiscard]] constexpr std::size_t SequenceLength(
    unsigned char lead) noexcept {
  if (lead < 0x80U) {
    return 1U;
  }
  if (lead >= 0xC2U && lead <= 0xDFU) {
    return 2U;
  }
  if (lead >= 0xE0U && lead <= 0xEFU) {
    return 3U;
  }
  if (lead >= 0xF0U && lead <= 0xF4U) {
    return 4U;
  }
  return 1U;
}

[[nodiscard]] bool IsValidSequence(const unsigned char* bytes,
                                   std::size_t length) noexcept;

// Decodes one UTF-8 code point starting at `index`. On success advances
// `index` past the sequence and writes `codepoint`. On malformed input returns
// false leaving `index` untouched.
[[nodiscard]] bool DecodeNext(std::string_view text, std::size_t& index,
                              char32_t& codepoint) noexcept;

// Encodes `codepoint` as UTF-8 and appends it to `out`.
void AppendCodepoint(std::string& out, char32_t codepoint);

// Returns the largest prefix length <= `max_bytes` that does not split a valid
// UTF-8 multi-byte sequence.
[[nodiscard]] std::size_t SafeCutHead(std::string_view text,
                                      std::size_t max_bytes) noexcept;

// Returns the smallest suffix start index >= `text.size() - max_bytes` (or 0
// when `text.size() <= max_bytes`) that does not begin on a UTF-8 continuation
// byte.
[[nodiscard]] std::size_t SafeCutTail(std::string_view text,
                                      std::size_t max_bytes) noexcept;

// Sanitizes arbitrary bytes to valid UTF-8, emitting U+FFFD for each invalid
// byte (and optionally NUL bytes).
[[nodiscard]] std::string SanitizePerByte(std::string_view input,
                                          bool replace_nul = true);

}  // namespace pike::utf8
