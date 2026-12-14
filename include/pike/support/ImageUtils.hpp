#pragma once

#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pike {

struct ImageDimensions {
  std::uint32_t width{0};
  std::uint32_t height{0};
};

struct ImageResizeOptions {
  std::uint32_t max_width{2000};
  std::uint32_t max_height{2000};
  std::size_t max_base64_bytes{std::size_t{4500} * 1024U};
  int jpeg_quality{80};
};

struct ResizedImage {
  std::string bytes{};
  std::string mime_type{};
  std::uint32_t original_width{0};
  std::uint32_t original_height{0};
  std::uint32_t width{0};
  std::uint32_t height{0};
  bool was_resized{false};
};

// Detects supported image MIME types from leading magic bytes (image/jpeg,
// image/png [non-APNG], image/gif, image/webp, image/bmp). Returns
// std::nullopt for non-images or unsupported formats.
[[nodiscard]] std::optional<std::string> DetectSupportedImageMimeType(
    std::span<const std::uint8_t> bytes);

// Parses pixel dimensions from PNG/JPEG/GIF/WebP/BMP headers when present.
[[nodiscard]] std::optional<ImageDimensions> ParseImageDimensions(
    std::span<const std::uint8_t> bytes, std::string_view mime_type);

// Resizes and/or re-encodes an image to fit within max_width, max_height, and
// max_base64_bytes. Returns original bytes unchanged when a supported vision
// format (PNG/JPEG/GIF/WebP) is already within limits. Always transcodes BMP
// into PNG/JPEG. Rejects decompression bombs before allocating pixel buffers.
[[nodiscard]] Result<ResizedImage> ResizeImageBytes(
    std::span<const std::uint8_t> bytes, std::string_view mime_type,
    const ImageResizeOptions& options = {});

// Transcodes PNG/JPEG/GIF/BMP bytes into PNG bytes (returning PNG input
// unchanged). Rejects decompression bombs and unsupported formats (e.g. WebP).
[[nodiscard]] Result<std::string> TranscodeImageToPng(
    std::span<const std::uint8_t> bytes, std::string_view mime_type);

// Standard Base64 encoding and decoding (with whitespace stripping on decode).
[[nodiscard]] std::string Base64Encode(std::span<const std::uint8_t> bytes);
[[nodiscard]] Result<std::string> Base64Decode(std::string_view encoded);

// Builds dimension/resize hint lines for an image read/output.
[[nodiscard]] std::string FormatImageReadNote(
    std::string_view mime_type, std::optional<ImageDimensions> dims,
    std::size_t byte_size, bool auto_resize_hint = true);

// Formats a coordinate-mapping note when an image was scaled from
// orig_w x orig_h to new_w x new_h. Returns empty when dimensions are equal
// or zero.
[[nodiscard]] std::string FormatResizedImageDimensionNote(std::uint32_t orig_w,
                                                          std::uint32_t orig_h,
                                                          std::uint32_t new_w,
                                                          std::uint32_t new_h);

}  // namespace pike
