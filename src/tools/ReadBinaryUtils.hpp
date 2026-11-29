#pragma once

#include "ReadKernelTypes.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace pike::tools::read_kernel {

constexpr std::uint8_t ByteAt(std::span<const std::byte> bytes,
                              std::size_t index) noexcept {
  return std::to_integer<std::uint8_t>(bytes[index]);
}

inline bool HasBytesPrefix(std::span<const std::byte> bytes, std::size_t off,
                           std::span<const std::uint8_t> prefix) noexcept {
  if (bytes.size() < off || bytes.size() - off < prefix.size()) {
    return false;
  }
  for (std::size_t i = 0; i < prefix.size(); ++i) {
    if (ByteAt(bytes, off + i) != prefix[i]) {
      return false;
    }
  }
  return true;
}

inline bool StartsWithAscii(std::span<const std::byte> bytes, std::size_t off,
                            std::string_view ascii) noexcept {
  if (bytes.size() < off || bytes.size() - off < ascii.size()) {
    return false;
  }
  for (std::size_t i = 0; i < ascii.size(); ++i) {
    if (ByteAt(bytes, off + i) != static_cast<std::uint8_t>(ascii[i])) {
      return false;
    }
  }
  return true;
}

constexpr std::uint16_t ReadU16Le(std::span<const std::byte> bytes,
                                  std::size_t offset) noexcept {
  return static_cast<std::uint16_t>(
      static_cast<std::uint16_t>(ByteAt(bytes, offset)) |
      (static_cast<std::uint16_t>(ByteAt(bytes, offset + 1U)) << 8U));
}

constexpr std::uint16_t ReadU16Be(std::span<const std::byte> bytes,
                                  std::size_t offset) noexcept {
  return static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(ByteAt(bytes, offset)) << 8U) |
      static_cast<std::uint16_t>(ByteAt(bytes, offset + 1U)));
}

constexpr std::uint32_t ReadU24Le(std::span<const std::byte> bytes,
                                  std::size_t offset) noexcept {
  return static_cast<std::uint32_t>(ByteAt(bytes, offset)) |
         (static_cast<std::uint32_t>(ByteAt(bytes, offset + 1U)) << 8U) |
         (static_cast<std::uint32_t>(ByteAt(bytes, offset + 2U)) << 16U);
}

constexpr std::uint32_t ReadU32Le(std::span<const std::byte> bytes,
                                  std::size_t offset) noexcept {
  return static_cast<std::uint32_t>(ByteAt(bytes, offset)) |
         (static_cast<std::uint32_t>(ByteAt(bytes, offset + 1U)) << 8U) |
         (static_cast<std::uint32_t>(ByteAt(bytes, offset + 2U)) << 16U) |
         (static_cast<std::uint32_t>(ByteAt(bytes, offset + 3U)) << 24U);
}

constexpr std::uint32_t ReadU32Be(std::span<const std::byte> bytes,
                                  std::size_t offset) noexcept {
  return (static_cast<std::uint32_t>(ByteAt(bytes, offset)) << 24U) |
         (static_cast<std::uint32_t>(ByteAt(bytes, offset + 1U)) << 16U) |
         (static_cast<std::uint32_t>(ByteAt(bytes, offset + 2U)) << 8U) |
         static_cast<std::uint32_t>(ByteAt(bytes, offset + 3U));
}

[[nodiscard]] inline std::optional<ImageMime> DetectImageMagic(
    std::span<const std::byte> bytes) noexcept {
  static constexpr std::array<std::uint8_t, 8> kPngSig = {
      0x89U, 0x50U, 0x4EU, 0x47U, 0x0DU, 0x0AU, 0x1AU, 0x0AU};
  static constexpr std::array<std::uint8_t, 3> kJpegSig = {0xFFU, 0xD8U, 0xFFU};

  if (HasBytesPrefix(bytes, 0U, kPngSig)) {
    return ImageMime::kPng;
  }
  if (HasBytesPrefix(bytes, 0U, kJpegSig)) {
    return ImageMime::kJpeg;
  }
  if (StartsWithAscii(bytes, 0U, "GIF87a") ||
      StartsWithAscii(bytes, 0U, "GIF89a")) {
    return ImageMime::kGif;
  }
  if (bytes.size() >= 12U && StartsWithAscii(bytes, 0U, "RIFF") &&
      StartsWithAscii(bytes, 8U, "WEBP")) {
    return ImageMime::kWebp;
  }
  return std::nullopt;
}

}  // namespace pike::tools::read_kernel
