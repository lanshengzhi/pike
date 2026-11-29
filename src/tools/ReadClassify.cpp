#include "ReadClassify.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pike::tools::read_kernel {

namespace {

constexpr std::uint8_t ByteAt(std::span<const std::byte> bytes,
                              std::size_t index) noexcept {
  return std::to_integer<std::uint8_t>(bytes[index]);
}

bool HasPrefix(std::span<const std::byte> bytes,
               std::span<const std::uint8_t> prefix) noexcept {
  if (bytes.size() < prefix.size()) {
    return false;
  }
  for (std::size_t i = 0; i < prefix.size(); ++i) {
    if (ByteAt(bytes, i) != prefix[i]) {
      return false;
    }
  }
  return true;
}

std::uint32_t ReadU32Le(std::span<const std::byte> bytes,
                        std::size_t offset) noexcept {
  return static_cast<std::uint32_t>(ByteAt(bytes, offset)) |
         (static_cast<std::uint32_t>(ByteAt(bytes, offset + 1U)) << 8U) |
         (static_cast<std::uint32_t>(ByteAt(bytes, offset + 2U)) << 16U) |
         (static_cast<std::uint32_t>(ByteAt(bytes, offset + 3U)) << 24U);
}

std::uint32_t ReadU32Be(std::span<const std::byte> bytes,
                        std::size_t offset) noexcept {
  return (static_cast<std::uint32_t>(ByteAt(bytes, offset)) << 24U) |
         (static_cast<std::uint32_t>(ByteAt(bytes, offset + 1U)) << 16U) |
         (static_cast<std::uint32_t>(ByteAt(bytes, offset + 2U)) << 8U) |
         static_cast<std::uint32_t>(ByteAt(bytes, offset + 3U));
}

std::optional<ImageMime> DetectImageMagic(
    std::span<const std::byte> bytes) noexcept {
  static constexpr std::array<std::uint8_t, 8> kPngSig = {
      0x89U, 0x50U, 0x4EU, 0x47U, 0x0DU, 0x0AU, 0x1AU, 0x0AU};
  static constexpr std::array<std::uint8_t, 3> kJpegSig = {0xFFU, 0xD8U, 0xFFU};
  static constexpr std::array<std::uint8_t, 6> kGif87Sig = {'G', 'I', 'F',
                                                            '8', '7', 'a'};
  static constexpr std::array<std::uint8_t, 6> kGif89Sig = {'G', 'I', 'F',
                                                            '8', '9', 'a'};
  static constexpr std::array<std::uint8_t, 4> kRiffSig = {'R', 'I', 'F', 'F'};
  static constexpr std::array<std::uint8_t, 4> kWebpSig = {'W', 'E', 'B', 'P'};

  if (HasPrefix(bytes, kPngSig)) {
    return ImageMime::kPng;
  }
  if (HasPrefix(bytes, kJpegSig)) {
    return ImageMime::kJpeg;
  }
  if (HasPrefix(bytes, kGif87Sig) || HasPrefix(bytes, kGif89Sig)) {
    return ImageMime::kGif;
  }
  if (bytes.size() >= 12U && HasPrefix(bytes, kRiffSig) &&
      HasPrefix(bytes.subspan(8U, 4U), kWebpSig)) {
    return ImageMime::kWebp;
  }
  return std::nullopt;
}

bool IsPeExecutable(std::span<const std::byte> bytes) noexcept {
  static constexpr std::array<std::uint8_t, 2> kMzSig = {'M', 'Z'};
  static constexpr std::array<std::uint8_t, 4> kPeSig = {'P', 'E', 0x00U,
                                                         0x00U};
  if (bytes.size() < 0x40U || !HasPrefix(bytes, kMzSig)) {
    return false;
  }
  const std::uint32_t pe_offset = ReadU32Le(bytes, 0x3CU);
  if (pe_offset > bytes.size() - 4U) {
    return false;
  }
  return HasPrefix(bytes.subspan(pe_offset, 4U), kPeSig);
}

bool IsBzip2Magic(std::span<const std::byte> bytes) noexcept {
  static constexpr std::array<std::uint8_t, 3> kBzhSig = {'B', 'Z', 'h'};
  static constexpr std::array<std::uint8_t, 6> kPiSig = {0x31U, 0x41U, 0x59U,
                                                         0x26U, 0x53U, 0x59U};
  if (bytes.size() < 10U || !HasPrefix(bytes, kBzhSig)) {
    return false;
  }
  const std::uint8_t level = ByteAt(bytes, 3U);
  return level >= '1' && level <= '9' &&
         HasPrefix(bytes.subspan(4U, 6U), kPiSig);
}

std::optional<std::string_view> DetectMachoOrJavaMagic(
    std::span<const std::byte> bytes) noexcept {
  static constexpr std::array<std::uint8_t, 4> kMacho32Be = {0xFEU, 0xEDU,
                                                             0xFAU, 0xCEU};
  static constexpr std::array<std::uint8_t, 4> kMacho32Le = {0xCEU, 0xFAU,
                                                             0xEDU, 0xFEU};
  static constexpr std::array<std::uint8_t, 4> kMacho64Be = {0xFEU, 0xEDU,
                                                             0xFAU, 0xCFU};
  static constexpr std::array<std::uint8_t, 4> kMacho64Le = {0xCFU, 0xFAU,
                                                             0xEDU, 0xFEU};
  static constexpr std::array<std::uint8_t, 4> kFatMagic = {0xCAU, 0xFEU, 0xBAU,
                                                            0xBEU};
  static constexpr std::array<std::uint8_t, 4> kFatMagic64 = {0xCAU, 0xFEU,
                                                              0xBAU, 0xBFU};

  if (HasPrefix(bytes, kMacho32Be) || HasPrefix(bytes, kMacho32Le) ||
      HasPrefix(bytes, kMacho64Be) || HasPrefix(bytes, kMacho64Le) ||
      HasPrefix(bytes, kFatMagic64)) {
    return "macho";
  }
  if (HasPrefix(bytes, kFatMagic)) {
    if (bytes.size() >= 8U) {
      const std::uint32_t second_word = ReadU32Be(bytes, 4U);
      if (second_word >= 1U && second_word <= 32U) {
        return "macho";
      }
      return "java_class";
    }
    return "macho";
  }
  return std::nullopt;
}

std::optional<std::string_view> DetectBinaryMagic(
    std::span<const std::byte> bytes) noexcept {
  static constexpr std::array<std::uint8_t, 4> kElfSig = {0x7FU, 'E', 'L', 'F'};
  static constexpr std::array<std::uint8_t, 5> kPdfSig = {'%', 'P', 'D', 'F',
                                                          '-'};
  static constexpr std::array<std::uint8_t, 4> kZipLocal = {'P', 'K', 0x03U,
                                                            0x04U};
  static constexpr std::array<std::uint8_t, 4> kZipEmpty = {'P', 'K', 0x05U,
                                                            0x06U};
  static constexpr std::array<std::uint8_t, 4> kZipSpanned = {'P', 'K', 0x07U,
                                                              0x08U};
  static constexpr std::array<std::uint8_t, 2> kGzipSig = {0x1FU, 0x8BU};
  static constexpr std::array<std::uint8_t, 4> kZstdSig = {0x28U, 0xB5U, 0x2FU,
                                                           0xFDU};
  static constexpr std::array<std::uint8_t, 6> kXzSig = {0xFDU, '7', 'z',
                                                         'X',   'Z', 0x00U};
  static constexpr std::array<std::uint8_t, 16> kSqliteSig = {
      'S', 'Q', 'L', 'i', 't', 'e', ' ', 'f',
      'o', 'r', 'm', 'a', 't', ' ', '3', 0x00U};
  static constexpr std::array<std::uint8_t, 4> kWasmSig = {0x00U, 'a', 's',
                                                           'm'};
  static constexpr std::array<std::uint8_t, 6> k7zSig = {0x37U, 0x7AU, 0xBCU,
                                                         0xAFU, 0x27U, 0x1CU};
  static constexpr std::array<std::uint8_t, 4> kLz4Sig = {0x04U, 0x22U, 0x4DU,
                                                          0x18U};
  static constexpr std::array<std::uint8_t, 6> kRarSig = {'R', 'a',   'r',
                                                          '!', 0x1AU, 0x07U};
  static constexpr std::array<std::uint8_t, 5> kOggSig = {'O', 'g', 'g', 'S',
                                                          0x00U};
  static constexpr std::array<std::uint8_t, 8> kOleSig = {
      0xD0U, 0xCFU, 0x11U, 0xE0U, 0xA1U, 0xB1U, 0x1AU, 0xE1U};
  static constexpr std::array<std::uint8_t, 5> kTarUstar = {'u', 's', 't', 'a',
                                                            'r'};

  if (HasPrefix(bytes, kElfSig)) {
    return "elf";
  }
  if (HasPrefix(bytes, kPdfSig)) {
    return "pdf";
  }
  if (HasPrefix(bytes, kZipLocal) || HasPrefix(bytes, kZipEmpty) ||
      HasPrefix(bytes, kZipSpanned)) {
    return "zip";
  }
  if (HasPrefix(bytes, kGzipSig)) {
    return "gzip";
  }
  if (HasPrefix(bytes, kZstdSig)) {
    return "zstd";
  }
  if (HasPrefix(bytes, kXzSig)) {
    return "xz";
  }
  if (HasPrefix(bytes, kSqliteSig)) {
    return "sqlite";
  }
  if (const auto macho = DetectMachoOrJavaMagic(bytes); macho.has_value()) {
    return macho;
  }
  if (IsPeExecutable(bytes)) {
    return "pe";
  }
  if (HasPrefix(bytes, kWasmSig)) {
    return "wasm";
  }
  if (HasPrefix(bytes, k7zSig)) {
    return "7z";
  }
  if (IsBzip2Magic(bytes)) {
    return "bzip2";
  }
  if (HasPrefix(bytes, kLz4Sig)) {
    return "lz4";
  }
  if (HasPrefix(bytes, kRarSig)) {
    return "rar";
  }
  if (HasPrefix(bytes, kOggSig)) {
    return "ogg";
  }
  if (HasPrefix(bytes, kOleSig)) {
    return "ole";
  }
  if (bytes.size() >= 263U && HasPrefix(bytes.subspan(257U, 5U), kTarUstar)) {
    const std::uint8_t sep = ByteAt(bytes, 262U);
    if (sep == 0x00U || sep == ' ') {
      return "tar";
    }
  }
  return std::nullopt;
}

bool HasUtf8Bom(std::span<const std::byte> bytes) noexcept {
  static constexpr std::array<std::uint8_t, 3> kUtf8Bom = {0xEFU, 0xBBU, 0xBFU};
  return HasPrefix(bytes, kUtf8Bom);
}

constexpr bool IsNonWhitespaceC0Control(std::uint8_t byte) noexcept {
  return (byte >= 0x01U && byte <= 0x08U) || (byte >= 0x0EU && byte <= 0x1FU);
}

constexpr bool IsAsciiTextByte(std::uint8_t byte) noexcept {
  return (byte >= 0x20U && byte <= 0x7EU) || (byte >= 0x09U && byte <= 0x0DU);
}

bool ValidateUtf16BomBody(std::span<const std::byte> body,
                          bool big_endian) noexcept {
  const std::size_t unit_count = body.size() / 2U;
  if (unit_count == 0U) {
    return true;
  }
  std::size_t ctrl_count = 0;
  for (std::size_t i = 0; i < unit_count; ++i) {
    const std::uint8_t b0 = ByteAt(body, i * 2U);
    const std::uint8_t b1 = ByteAt(body, i * 2U + 1U);
    const auto cu = big_endian
                        ? static_cast<std::uint16_t>(
                              (static_cast<std::uint16_t>(b0) << 8U) | b1)
                        : static_cast<std::uint16_t>(
                              b0 | (static_cast<std::uint16_t>(b1) << 8U));
    if (cu == 0x0000U) {
      return false;
    }
    if (cu <= 0x001FU &&
        IsNonWhitespaceC0Control(static_cast<std::uint8_t>(cu))) {
      ++ctrl_count;
    }
  }
  return ctrl_count * 10U <= unit_count;
}

bool MatchesBomlessUtf16Profile(std::size_t num_pairs, std::size_t dom_nul,
                                std::size_t other_nul, std::size_t ctrl_count,
                                std::size_t ascii_text_count) noexcept {
  if (dom_nul < 2U || dom_nul * 10U < num_pairs * 3U) {
    return false;
  }
  if (other_nul * 4U > dom_nul) {
    return false;
  }
  if (num_pairs < 8U && other_nul != 0U) {
    return false;
  }
  if (ctrl_count * 10U > num_pairs) {
    return false;
  }
  return ascii_text_count * 10U >= dom_nul * 8U;
}

std::optional<TextClass> DetectUtf16(std::span<const std::byte> bytes,
                                     std::uint64_t file_size) noexcept {
  static constexpr std::array<std::uint8_t, 4> kUtf32LeBom = {0xFFU, 0xFEU,
                                                              0x00U, 0x00U};
  static constexpr std::array<std::uint8_t, 2> kUtf16LeBom = {0xFFU, 0xFEU};
  static constexpr std::array<std::uint8_t, 2> kUtf16BeBom = {0xFEU, 0xFFU};

  if (HasPrefix(bytes, kUtf32LeBom)) {
    return std::nullopt;
  }
  if (HasPrefix(bytes, kUtf16LeBom)) {
    if (ValidateUtf16BomBody(bytes.subspan(2U), /*big_endian=*/false)) {
      return TextClass{.encoding = TextEncoding::kUtf16Le, .has_bom = true};
    }
    return std::nullopt;
  }
  if (HasPrefix(bytes, kUtf16BeBom)) {
    if (ValidateUtf16BomBody(bytes.subspan(2U), /*big_endian=*/true)) {
      return TextClass{.encoding = TextEncoding::kUtf16Be, .has_bom = true};
    }
    return std::nullopt;
  }

  // BOM-less UTF-16 alternating-NUL heuristic requires an even byte length.
  if (file_size < 4U || (file_size % 2U) != 0U || bytes.size() < 4U ||
      (bytes.size() % 2U) != 0U) {
    return std::nullopt;
  }

  const std::size_t num_pairs = bytes.size() / 2U;
  std::size_t even_nul = 0;
  std::size_t odd_nul = 0;
  std::size_t le_ctrl = 0;
  std::size_t be_ctrl = 0;
  std::size_t le_ascii_text = 0;
  std::size_t be_ascii_text = 0;

  for (std::size_t i = 0; i < num_pairs; ++i) {
    const std::uint8_t even = ByteAt(bytes, i * 2U);
    const std::uint8_t odd = ByteAt(bytes, i * 2U + 1U);
    if (even == 0x00U && odd == 0x00U) {
      return std::nullopt;
    }
    if (odd == 0x00U) {
      ++odd_nul;
      if (IsAsciiTextByte(even)) {
        ++le_ascii_text;
      } else if (IsNonWhitespaceC0Control(even)) {
        ++le_ctrl;
      }
    }
    if (even == 0x00U) {
      ++even_nul;
      if (IsAsciiTextByte(odd)) {
        ++be_ascii_text;
      } else if (IsNonWhitespaceC0Control(odd)) {
        ++be_ctrl;
      }
    }
  }

  if (MatchesBomlessUtf16Profile(num_pairs, odd_nul, even_nul, le_ctrl,
                                 le_ascii_text)) {
    return TextClass{.encoding = TextEncoding::kUtf16Le, .has_bom = false};
  }
  if (MatchesBomlessUtf16Profile(num_pairs, even_nul, odd_nul, be_ctrl,
                                 be_ascii_text)) {
    return TextClass{.encoding = TextEncoding::kUtf16Be, .has_bom = false};
  }
  return std::nullopt;
}

bool HasBinaryControlProfile(std::span<const std::byte> bytes) noexcept {
  if (std::memchr(bytes.data(), 0, bytes.size()) != nullptr) {
    return true;
  }
  std::size_t control_count = 0;
  for (const std::byte raw : bytes) {
    if (IsNonWhitespaceC0Control(std::to_integer<std::uint8_t>(raw))) {
      ++control_count;
    }
  }
  return control_count * 10U > bytes.size();
}

}  // namespace

FileClass ClassifyHeader(std::span<const std::byte> peek_bytes,
                         std::uint64_t file_size) {
  if (peek_bytes.empty()) {
    return TextClass{.encoding = TextEncoding::kUtf8, .has_bom = false};
  }
  if (const auto mime = DetectImageMagic(peek_bytes); mime.has_value()) {
    return ImageClass{.mime = *mime};
  }
  if (const auto binary_kind = DetectBinaryMagic(peek_bytes);
      binary_kind.has_value()) {
    return BinaryClass{.detected_kind = std::string{*binary_kind}};
  }
  if (const auto utf16 = DetectUtf16(peek_bytes, file_size);
      utf16.has_value()) {
    return *utf16;
  }
  if (HasBinaryControlProfile(peek_bytes)) {
    return BinaryClass{.detected_kind = "binary"};
  }
  return TextClass{
      .encoding = TextEncoding::kUtf8,
      .has_bom = HasUtf8Bom(peek_bytes),
  };
}

}  // namespace pike::tools::read_kernel
