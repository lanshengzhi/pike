#include "ReadClassify.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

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

bool HasUtf8Bom(std::span<const std::byte> bytes) noexcept {
  static constexpr std::array<std::uint8_t, 3> kUtf8Bom = {0xEFU, 0xBBU, 0xBFU};
  return HasPrefix(bytes, kUtf8Bom);
}

}  // namespace

FileClass ClassifyHeader(std::span<const std::byte> peek_bytes,
                         std::uint64_t /*file_size*/) {
  if (peek_bytes.empty()) {
    return TextClass{.encoding = TextEncoding::kUtf8, .has_bom = false};
  }
  if (const auto mime = DetectImageMagic(peek_bytes); mime.has_value()) {
    return ImageClass{.mime = *mime};
  }
  if (std::memchr(peek_bytes.data(), 0, peek_bytes.size()) != nullptr) {
    return BinaryClass{.detected_kind = "binary"};
  }
  return TextClass{
      .encoding = TextEncoding::kUtf8,
      .has_bom = HasUtf8Bom(peek_bytes),
  };
}

}  // namespace pike::tools::read_kernel
