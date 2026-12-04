#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace pike::tui {

// Unicode General Category values (matching Unicode 18.0.0 / utf8proc).
enum class UnicodeCategory : std::uint8_t {
  kCn = 0,   // Other, not assigned
  kLu = 1,   // Letter, uppercase
  kLl = 2,   // Letter, lowercase
  kLt = 3,   // Letter, titlecase
  kLm = 4,   // Letter, modifier
  kLo = 5,   // Letter, other
  kMn = 6,   // Mark, nonspacing
  kMc = 7,   // Mark, spacing combining
  kMe = 8,   // Mark, enclosing
  kNd = 9,   // Number, decimal digit
  kNl = 10,  // Number, letter
  kNo = 11,  // Number, other
  kPc = 12,  // Punctuation, connector
  kPd = 13,  // Punctuation, dash
  kPs = 14,  // Punctuation, open
  kPe = 15,  // Punctuation, close
  kPi = 16,  // Punctuation, initial quote
  kPf = 17,  // Punctuation, final quote
  kPo = 18,  // Punctuation, other
  kSm = 19,  // Symbol, math
  kSc = 20,  // Symbol, currency
  kSk = 21,  // Symbol, modifier
  kSo = 22,  // Symbol, other
  kZs = 23,  // Separator, space
  kZl = 24,  // Separator, line
  kZp = 25,  // Separator, paragraph
  kCc = 26,  // Other, control
  kCf = 27,  // Other, format
  kCs = 28,  // Other, surrogate
  kCo = 29,  // Other, private use
};

struct Utf8Decoded {
  std::int32_t codepoint{-1};
  std::size_t bytes{0};
};

struct Grapheme {
  std::size_t begin{0};
  std::size_t end{0};
  int width{0};
  std::int32_t first_cp{-1};
};

// UTF-8 byte stepping helpers. Invalid bytes count as one code point so
// editing and navigation always make forward progress.
[[nodiscard]] std::size_t PreviousCodepoint(std::string_view text,
                                            std::size_t index) noexcept;
[[nodiscard]] std::size_t NextCodepoint(std::string_view text,
                                        std::size_t index) noexcept;
[[nodiscard]] std::size_t CountCodepoints(std::string_view text) noexcept;

// Decodes one UTF-8 codepoint from the start of `text`.
// Returns {.codepoint = -1, .bytes = 0} on empty or invalid UTF-8 input.
[[nodiscard]] Utf8Decoded DecodeUtf8(std::string_view text) noexcept;

// Encodes `cp` (0..0x10FFFF) as UTF-8 into `dst` (must hold at least 4 bytes).
// Returns the number of bytes written (1..4), or 0 if `cp` is out of range.
[[nodiscard]] std::size_t EncodeUtf8(std::int32_t cp, char* dst) noexcept;

// Terminal display column width (0, 1, or 2) matching utf8proc_charwidth.
[[nodiscard]] int CharWidth(std::int32_t cp) noexcept;

// Unicode General Category matching utf8proc_category.
[[nodiscard]] UnicodeCategory Category(std::int32_t cp) noexcept;

// Simple Unicode lowercase mapping matching utf8proc_tolower.
[[nodiscard]] std::int32_t ToLower(std::int32_t cp) noexcept;

// UAX #29 stateful extended grapheme cluster boundary check matching
// utf8proc_grapheme_break_stateful.
[[nodiscard]] bool GraphemeBreakStateful(std::int32_t c1, std::int32_t c2,
                                         std::int32_t& state) noexcept;

// Reads the next UAX #29 grapheme cluster starting at `pos` (stopping before
// ESC/CR/LF continuation bytes) and computes its terminal display width.
[[nodiscard]] Grapheme NextGrapheme(std::string_view text,
                                    std::size_t pos) noexcept;

namespace unicode_detail {

struct ToLowerRun {
  // bits  0..20: start codepoint
  // bit      21: step2 flag (0 => step 1, 1 => step 2)
  // bits 22..29: entry count (1..255)
  std::uint32_t meta{0};
  std::int32_t delta{0};
};

[[nodiscard]] std::uint16_t LookupPackedProperty(std::int32_t cp) noexcept;
[[nodiscard]] std::span<const ToLowerRun> GetToLowerRuns() noexcept;

}  // namespace unicode_detail

}  // namespace pike::tui
