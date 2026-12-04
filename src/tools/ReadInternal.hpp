#pragma once

#include "ReadKernel.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>

namespace pike::tools::read_kernel {

struct TextClass {
  TextEncoding encoding{TextEncoding::kUtf8};
  bool has_bom{false};
};
struct ImageClass {
  ImageMime mime{ImageMime::kPng};
};
struct BinaryClass {
  std::string detected_kind{};
};
using FileClass = std::variant<TextClass, ImageClass, BinaryClass>;

struct ReadBudget {
  std::uint64_t max_lines{kDefaultLineLimit};
  std::uint64_t max_chars{kDefaultMaxChars};
  std::uint64_t max_est_tokens{(kDefaultMaxChars + 3U) / 4U};
  std::uint64_t per_line_soft_cap{kDefaultPerLineSoftCap};
};

struct CodepointSlice {
  std::size_t byte_len{0};
  std::uint64_t codepoints{0};
  std::uint64_t token_quarters{0};
};

struct DecodeState {
  TextEncoding encoding{TextEncoding::kUtf8};
  bool strip_leading_bom{false};
  bool started{false};
  bool lossy{false};
  std::array<std::uint8_t, 4> utf8_buf{};
  std::uint8_t utf8_len{0};
  std::uint8_t utf8_expected{0};
  std::uint8_t utf8_lower{0x80U};
  std::uint8_t utf8_upper{0xBFU};
  bool utf16_has_pending_byte{false};
  std::uint8_t utf16_pending_byte{0};
  std::uint16_t utf16_pending_high{0};
};

struct ProjectedImageResult {
  FileIdentity identity{};
  ImageProjection image{};
};

class PageHasher {
 public:
  void Update(std::string_view bytes) noexcept {
    for (const char ch : bytes) {
      UpdateByte(static_cast<std::uint8_t>(ch));
    }
  }
  void Update(std::span<const std::byte> bytes) noexcept {
    for (const std::byte b : bytes) {
      UpdateByte(std::to_integer<std::uint8_t>(b));
    }
  }
  void UpdateByte(std::uint8_t value) noexcept {
    hash_ ^= value;
    hash_ *= 1099511628211ULL;
  }
  [[nodiscard]] std::uint64_t Finalize() const noexcept {
    std::uint64_t h = hash_;
    h ^= h >> 33U;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33U;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33U;
    return h == 0U ? 1U : h;
  }

 private:
  std::uint64_t hash_{14695981039346656037ULL};
};

constexpr std::uint8_t ByteAt(std::span<const std::byte> bytes,
                              std::size_t index) noexcept {
  return std::to_integer<std::uint8_t>(bytes[index]);
}

constexpr std::uint16_t ReadU16Le(std::span<const std::byte> b,
                                  std::size_t off) noexcept {
  return static_cast<std::uint16_t>(
      ByteAt(b, off) | (static_cast<std::uint16_t>(ByteAt(b, off + 1U)) << 8U));
}

constexpr std::uint16_t ReadU16Be(std::span<const std::byte> b,
                                  std::size_t off) noexcept {
  return static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(ByteAt(b, off)) << 8U) | ByteAt(b, off + 1U));
}

constexpr std::uint32_t ReadU24Le(std::span<const std::byte> b,
                                  std::size_t off) noexcept {
  return static_cast<std::uint32_t>(ByteAt(b, off)) |
         (static_cast<std::uint32_t>(ByteAt(b, off + 1U)) << 8U) |
         (static_cast<std::uint32_t>(ByteAt(b, off + 2U)) << 16U);
}

constexpr std::uint32_t ReadU32Le(std::span<const std::byte> b,
                                  std::size_t off) noexcept {
  return static_cast<std::uint32_t>(ByteAt(b, off)) |
         (static_cast<std::uint32_t>(ByteAt(b, off + 1U)) << 8U) |
         (static_cast<std::uint32_t>(ByteAt(b, off + 2U)) << 16U) |
         (static_cast<std::uint32_t>(ByteAt(b, off + 3U)) << 24U);
}

constexpr std::uint32_t ReadU32Be(std::span<const std::byte> b,
                                  std::size_t off) noexcept {
  return (static_cast<std::uint32_t>(ByteAt(b, off)) << 24U) |
         (static_cast<std::uint32_t>(ByteAt(b, off + 1U)) << 16U) |
         (static_cast<std::uint32_t>(ByteAt(b, off + 2U)) << 8U) |
         static_cast<std::uint32_t>(ByteAt(b, off + 3U));
}

inline bool StartsWithBytes(std::span<const std::byte> bytes, std::size_t off,
                            std::string_view pat) noexcept {
  if (bytes.size() < off || bytes.size() - off < pat.size()) {
    return false;
  }
  for (std::size_t i = 0; i < pat.size(); ++i) {
    if (ByteAt(bytes, off + i) != static_cast<std::uint8_t>(pat[i])) {
      return false;
    }
  }
  return true;
}

// Shared chunk reader that fills `buf` up to EOF with cancellation checks.
[[nodiscard]] std::expected<std::size_t, ReadError> ReadFullChunk(
    ByteSourceView source, std::uint64_t offset, std::span<std::byte> buf,
    const StopCheck& stop);

// Stage 2 & 3 (media): classification + image gate & validation.
[[nodiscard]] FileClass ClassifyHeader(std::span<const std::byte> peek_bytes,
                                       std::uint64_t file_size);
[[nodiscard]] std::expected<ProjectedImageResult, ReadError> ProjectImage(
    ByteSourceView source, const FileIdentity& initial_identity,
    std::span<const std::byte> peek_bytes, ImageMime initial_mime,
    std::string_view display_path, const ReadCapabilities& capabilities,
    const StopCheck& stop);

// Stage 2 & 3 (text): UTF-8 sanitization, decoding, measurement, and text
// projection.
constexpr std::uint64_t TokenQuarters(char32_t cp) noexcept {
  if (cp <= 0x7FU) return 1U;
  const bool wide =
      (cp >= 0x1100U && cp <= 0x11FFU) || (cp >= 0x2E80U && cp <= 0xA4CFU) ||
      (cp >= 0xA960U && cp <= 0xA97FU) || (cp >= 0xAC00U && cp <= 0xD7FFU) ||
      (cp >= 0xF900U && cp <= 0xFAFFU) || (cp >= 0xFE10U && cp <= 0xFE1FU) ||
      (cp >= 0xFE30U && cp <= 0xFE6FU) || (cp >= 0xFF00U && cp <= 0xFFEFU) ||
      (cp >= 0x1B000U && cp <= 0x1B2FFU) ||
      (cp >= 0x1F000U && cp <= 0x1FAFFU) || (cp >= 0x20000U && cp <= 0x3FFFFU);
  return wide ? 4U : 2U;
}

void DecodeChunk(std::span<const std::byte> input, bool is_eof, DecodeState& st,
                 std::string& out);
[[nodiscard]] std::string SanitizeUtf8(std::string_view raw);
[[nodiscard]] CodepointSlice MeasureUtf8Segment(std::string_view text) noexcept;
[[nodiscard]] CodepointSlice SkipUtf8Codepoints(
    std::string_view text, std::uint64_t max_codepoints) noexcept;
[[nodiscard]] CodepointSlice SliceUtf8ToBudget(
    std::string_view text, std::uint64_t max_chars,
    std::uint64_t max_token_quarters) noexcept;
[[nodiscard]] std::expected<TextProjection, ReadError> ProjectText(
    ByteSourceView source, const FileIdentity& initial_identity,
    std::span<const std::byte> initial_peek, const TextClass& text_class,
    const ReadRequest& request, const ReadBudget& budget,
    const StopCheck& stop);

}  // namespace pike::tools::read_kernel
