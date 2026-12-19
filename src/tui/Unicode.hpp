#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace pike::tui {

enum class UnicodeCategory : std::uint8_t {
  kCn = 0,
  kLu = 1,
  kLl = 2,
  kLt = 3,
  kLm = 4,
  kLo = 5,
  kMn = 6,
  kMc = 7,
  kMe = 8,
  kNd = 9,
  kNl = 10,
  kNo = 11,
  kPc = 12,
  kPd = 13,
  kPs = 14,
  kPe = 15,
  kPi = 16,
  kPf = 17,
  kPo = 18,
  kSm = 19,
  kSc = 20,
  kSk = 21,
  kSo = 22,
  kZs = 23,
  kZl = 24,
  kZp = 25,
  kCc = 26,
  kCf = 27,
  kCs = 28,
  kCo = 29,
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

[[nodiscard]] std::size_t PreviousCodepoint(std::string_view text,
                                            std::size_t index) noexcept;
[[nodiscard]] std::size_t NextCodepoint(std::string_view text,
                                        std::size_t index) noexcept;
[[nodiscard]] std::size_t CountCodepoints(std::string_view text) noexcept;
[[nodiscard]] Utf8Decoded DecodeUtf8(std::string_view text) noexcept;
[[nodiscard]] std::size_t EncodeUtf8(std::int32_t cp, char* dst) noexcept;
[[nodiscard]] int CharWidth(std::int32_t cp) noexcept;
[[nodiscard]] UnicodeCategory Category(std::int32_t cp) noexcept;
[[nodiscard]] std::int32_t ToLower(std::int32_t cp) noexcept;
[[nodiscard]] bool GraphemeBreakStateful(std::int32_t c1, std::int32_t c2,
                                         std::int32_t& state) noexcept;
[[nodiscard]] Grapheme NextGrapheme(std::string_view text,
                                    std::size_t pos) noexcept;
// Returns the start of the grapheme containing `pos`, or the grapheme
// immediately preceding `pos` when `pos` is already on a boundary.
[[nodiscard]] std::size_t PreviousGrapheme(std::string_view text,
                                           std::size_t pos) noexcept;

namespace unicode_detail {
struct ToLowerRun {
  std::uint32_t meta{0};
  std::int32_t delta{0};
};
[[nodiscard]] std::uint16_t LookupPackedProperty(std::int32_t cp) noexcept;
[[nodiscard]] std::span<const ToLowerRun> GetToLowerRuns() noexcept;
}  // namespace unicode_detail

}  // namespace pike::tui
