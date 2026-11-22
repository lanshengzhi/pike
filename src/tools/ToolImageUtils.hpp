#pragma once

#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pike::tools::detail {

struct ImageDimensions {
  std::uint32_t width{0};
  std::uint32_t height{0};
};

// Detects supported image MIME types from leading magic bytes, matching pi's
// utils/mime.ts (image/jpeg, image/png [non-APNG], image/gif, image/webp,
// image/bmp). Returns std::nullopt for non-images or unsupported formats.
[[nodiscard]] std::optional<std::string> DetectSupportedImageMimeType(
    std::span<const std::uint8_t> bytes);

// Parses pixel dimensions from PNG/JPEG/GIF/WebP/BMP headers when present.
[[nodiscard]] std::optional<ImageDimensions> ParseImageDimensions(
    std::span<const std::uint8_t> bytes, std::string_view mime_type);

// Standard Base64 encoding and decoding (with whitespace stripping on decode).
[[nodiscard]] std::string Base64Encode(std::span<const std::uint8_t> bytes);
[[nodiscard]] pike::Result<std::string> Base64Decode(std::string_view encoded);

// Builds pi-compatible dimension/resize hint lines for an image read/output.
[[nodiscard]] std::string FormatImageReadNote(
    std::string_view mime_type, std::optional<ImageDimensions> dims,
    std::size_t byte_size, bool auto_resize_hint = true);

// Writes `data` to a unique temporary file under /tmp (`<prefix>-XXXXXX<ext>`).
[[nodiscard]] pike::Result<std::string> WriteTempOutputFile(
    std::string_view prefix, std::string_view extension, std::string_view data);

}  // namespace pike::tools::detail
