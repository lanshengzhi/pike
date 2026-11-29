#include "ReadImageProject.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools::read_kernel {

namespace {

// Upper memory guard for raw image reads before passing to an optional
// ImageProcessor hook (prevents unbounded allocations on giant files).
constexpr std::uint64_t kMaxRawImageReadBytes =
    std::uint64_t{32} * 1024U * 1024U;

struct ImageDims {
  std::uint32_t width{0};
  std::uint32_t height{0};
};

constexpr std::uint8_t ByteAt(std::span<const std::byte> bytes,
                              std::size_t index) noexcept {
  return std::to_integer<std::uint8_t>(bytes[index]);
}

constexpr std::uint16_t ReadU16LE(std::span<const std::byte> b,
                                  std::size_t off) noexcept {
  return static_cast<std::uint16_t>(
      static_cast<std::uint16_t>(ByteAt(b, off)) |
      (static_cast<std::uint16_t>(ByteAt(b, off + 1U)) << 8U));
}

constexpr std::uint16_t ReadU16BE(std::span<const std::byte> b,
                                  std::size_t off) noexcept {
  return static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(ByteAt(b, off)) << 8U) |
      static_cast<std::uint16_t>(ByteAt(b, off + 1U)));
}

constexpr std::uint32_t ReadU24LE(std::span<const std::byte> b,
                                  std::size_t off) noexcept {
  return static_cast<std::uint32_t>(ByteAt(b, off)) |
         (static_cast<std::uint32_t>(ByteAt(b, off + 1U)) << 8U) |
         (static_cast<std::uint32_t>(ByteAt(b, off + 2U)) << 16U);
}

constexpr std::uint32_t ReadU32LE(std::span<const std::byte> b,
                                  std::size_t off) noexcept {
  return static_cast<std::uint32_t>(ByteAt(b, off)) |
         (static_cast<std::uint32_t>(ByteAt(b, off + 1U)) << 8U) |
         (static_cast<std::uint32_t>(ByteAt(b, off + 2U)) << 16U) |
         (static_cast<std::uint32_t>(ByteAt(b, off + 3U)) << 24U);
}

constexpr std::uint32_t ReadU32BE(std::span<const std::byte> b,
                                  std::size_t off) noexcept {
  return (static_cast<std::uint32_t>(ByteAt(b, off)) << 24U) |
         (static_cast<std::uint32_t>(ByteAt(b, off + 1U)) << 16U) |
         (static_cast<std::uint32_t>(ByteAt(b, off + 2U)) << 8U) |
         static_cast<std::uint32_t>(ByteAt(b, off + 3U));
}

bool HasBytesPrefix(std::span<const std::byte> bytes, std::size_t off,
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

bool StartsWithAscii(std::span<const std::byte> bytes, std::size_t off,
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

std::optional<ImageMime> DetectImageMagic(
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

bool IsJpegSofMarker(std::uint8_t marker) noexcept {
  return (marker >= 0xC0U && marker <= 0xC3U) ||
         (marker >= 0xC5U && marker <= 0xC7U) ||
         (marker >= 0xC9U && marker <= 0xCBU) ||
         (marker >= 0xCDU && marker <= 0xCFU);
}

std::optional<ImageDims> ParseWebpFirstChunkDims(
    std::span<const std::byte> bytes, std::uint32_t chunk_size) noexcept {
  if (StartsWithAscii(bytes, 12U, "VP8X")) {
    if (chunk_size < 10U || bytes.size() < 30U) {
      return std::nullopt;
    }
    const std::uint32_t w = 1U + ReadU24LE(bytes, 24U);
    const std::uint32_t h = 1U + ReadU24LE(bytes, 27U);
    return ImageDims{.width = w, .height = h};
  }
  if (StartsWithAscii(bytes, 12U, "VP8L")) {
    if (chunk_size < 5U || bytes.size() < 25U || ByteAt(bytes, 20U) != 0x2FU) {
      return std::nullopt;
    }
    const std::uint32_t bits = ReadU32LE(bytes, 21U);
    const std::uint32_t w = (bits & 0x3FFFU) + 1U;
    const std::uint32_t h = ((bits >> 14U) & 0x3FFFU) + 1U;
    return ImageDims{.width = w, .height = h};
  }
  if (StartsWithAscii(bytes, 12U, "VP8 ")) {
    if (chunk_size < 10U || bytes.size() < 30U || ByteAt(bytes, 23U) != 0x9DU ||
        ByteAt(bytes, 24U) != 0x01U || ByteAt(bytes, 25U) != 0x2AU) {
      return std::nullopt;
    }
    const std::uint32_t w = ReadU16LE(bytes, 26U) & 0x3FFFU;
    const std::uint32_t h = ReadU16LE(bytes, 28U) & 0x3FFFU;
    if (w == 0U || h == 0U) {
      return std::nullopt;
    }
    return ImageDims{.width = w, .height = h};
  }
  return std::nullopt;
}

ImageDims ParseJpegDimsBestEffort(std::span<const std::byte> bytes) noexcept {
  if (bytes.size() < 4U || ByteAt(bytes, 0U) != 0xFFU ||
      ByteAt(bytes, 1U) != 0xD8U) {
    return {};
  }
  std::size_t pos = 2U;
  while (pos + 4U <= bytes.size()) {
    while (pos < bytes.size() && ByteAt(bytes, pos) != 0xFFU) {
      ++pos;
    }
    while (pos < bytes.size() && ByteAt(bytes, pos) == 0xFFU) {
      ++pos;
    }
    if (pos >= bytes.size()) {
      break;
    }
    const std::uint8_t marker = ByteAt(bytes, pos++);
    if (marker == 0xD9U || marker == 0xDAU) {
      break;
    }
    if (marker == 0x01U || (marker >= 0xD0U && marker <= 0xD7U)) {
      continue;
    }
    if (pos + 2U > bytes.size()) {
      break;
    }
    const std::uint16_t seg_len = ReadU16BE(bytes, pos);
    if (seg_len < 2U || pos + seg_len > bytes.size()) {
      break;
    }
    if (IsJpegSofMarker(marker) && seg_len >= 7U) {
      const std::uint32_t h = ReadU16BE(bytes, pos + 3U);
      const std::uint32_t w = ReadU16BE(bytes, pos + 5U);
      if (w > 0U && h > 0U) {
        return ImageDims{.width = w, .height = h};
      }
      return {};
    }
    pos += seg_len;
  }
  return {};
}

ImageDims ParseImageDimsBestEffort(std::span<const std::byte> bytes,
                                   ImageMime mime) noexcept {
  switch (mime) {
    case ImageMime::kPng:
      if (bytes.size() >= 24U && ReadU32BE(bytes, 8U) == 13U &&
          StartsWithAscii(bytes, 12U, "IHDR")) {
        return ImageDims{.width = ReadU32BE(bytes, 16U),
                         .height = ReadU32BE(bytes, 20U)};
      }
      return {};
    case ImageMime::kGif:
      if (bytes.size() >= 10U) {
        return ImageDims{.width = ReadU16LE(bytes, 6U),
                         .height = ReadU16LE(bytes, 8U)};
      }
      return {};
    case ImageMime::kJpeg:
      return ParseJpegDimsBestEffort(bytes);
    case ImageMime::kWebp:
      if (bytes.size() >= 20U) {
        const std::uint32_t chunk_size = ReadU32LE(bytes, 16U);
        if (const auto dims = ParseWebpFirstChunkDims(bytes, chunk_size);
            dims.has_value()) {
          return *dims;
        }
      }
      return {};
  }
  return {};
}

std::expected<ImageDims, MalformedImage> ValidatePng(
    std::span<const std::byte> bytes) {
  static constexpr std::array<std::uint8_t, 8> kPngSig = {
      0x89U, 0x50U, 0x4EU, 0x47U, 0x0DU, 0x0AU, 0x1AU, 0x0AU};
  if (bytes.size() < 33U || !HasBytesPrefix(bytes, 0U, kPngSig)) {
    return std::unexpected(
        MalformedImage{.mime = ImageMime::kPng, .reason = "truncated PNG"});
  }

  ImageDims dims{};
  bool saw_ihdr = false;
  std::size_t offset = 8U;
  while (offset < bytes.size()) {
    if (bytes.size() - offset < 12U) {
      return std::unexpected(MalformedImage{
          .mime = ImageMime::kPng, .reason = "truncated PNG chunk header"});
    }
    const std::uint32_t chunk_len = ReadU32BE(bytes, offset);
    if (chunk_len > 0x7FFFFFFFU || chunk_len > bytes.size() - offset - 12U) {
      return std::unexpected(MalformedImage{
          .mime = ImageMime::kPng, .reason = "truncated PNG chunk payload"});
    }
    if (!saw_ihdr) {
      if (chunk_len != 13U || !StartsWithAscii(bytes, offset + 4U, "IHDR")) {
        return std::unexpected(MalformedImage{
            .mime = ImageMime::kPng, .reason = "missing or invalid PNG IHDR"});
      }
      dims.width = ReadU32BE(bytes, offset + 8U);
      dims.height = ReadU32BE(bytes, offset + 12U);
      if (dims.width == 0U || dims.height == 0U || dims.width > 0x7FFFFFFFU ||
          dims.height > 0x7FFFFFFFU) {
        return std::unexpected(MalformedImage{
            .mime = ImageMime::kPng, .reason = "invalid PNG IHDR dimensions"});
      }
      saw_ihdr = true;
    } else if (StartsWithAscii(bytes, offset + 4U, "IEND")) {
      if (chunk_len != 0U) {
        return std::unexpected(MalformedImage{
            .mime = ImageMime::kPng, .reason = "non-empty PNG IEND chunk"});
      }
      return dims;
    }
    offset += 12U + static_cast<std::size_t>(chunk_len);
  }
  return std::unexpected(MalformedImage{.mime = ImageMime::kPng,
                                        .reason = "missing PNG IEND trailer"});
}

bool SkipJpegEntropyScan(std::span<const std::byte> bytes,
                         std::size_t& pos) noexcept {
  while (pos < bytes.size()) {
    if (ByteAt(bytes, pos) != 0xFFU) {
      ++pos;
      continue;
    }
    std::size_t next = pos + 1U;
    while (next < bytes.size() && ByteAt(bytes, next) == 0xFFU) {
      ++next;
    }
    if (next >= bytes.size()) {
      return false;
    }
    const std::uint8_t marker = ByteAt(bytes, next);
    if (marker == 0x00U || (marker >= 0xD0U && marker <= 0xD7U)) {
      pos = next + 1U;
      continue;
    }
    // Leave `pos` at the 0xFF preceding the next real marker (e.g., EOI/SOS).
    pos = next - 1U;
    return true;
  }
  return false;
}

std::expected<ImageDims, MalformedImage> ValidateJpeg(
    std::span<const std::byte> bytes) {
  if (bytes.size() < 4U || ByteAt(bytes, 0U) != 0xFFU ||
      ByteAt(bytes, 1U) != 0xD8U || ByteAt(bytes, 2U) != 0xFFU) {
    return std::unexpected(MalformedImage{.mime = ImageMime::kJpeg,
                                          .reason = "invalid JPEG SOI header"});
  }

  ImageDims dims{};
  bool saw_sof = false;
  std::size_t pos = 2U;
  while (pos < bytes.size()) {
    if (ByteAt(bytes, pos) != 0xFFU) {
      return std::unexpected(MalformedImage{
          .mime = ImageMime::kJpeg, .reason = "expected JPEG marker prefix"});
    }
    while (pos < bytes.size() && ByteAt(bytes, pos) == 0xFFU) {
      ++pos;
    }
    if (pos >= bytes.size()) {
      break;
    }
    const std::uint8_t marker = ByteAt(bytes, pos++);
    if (marker == 0xD9U) {
      if (!saw_sof) {
        return std::unexpected(MalformedImage{
            .mime = ImageMime::kJpeg, .reason = "missing JPEG SOF header"});
      }
      return dims;
    }
    if (marker == 0x00U || marker == 0xD8U) {
      return std::unexpected(MalformedImage{
          .mime = ImageMime::kJpeg, .reason = "unexpected JPEG marker"});
    }
    if (marker == 0x01U || (marker >= 0xD0U && marker <= 0xD7U)) {
      continue;
    }
    if (bytes.size() - pos < 2U) {
      return std::unexpected(MalformedImage{
          .mime = ImageMime::kJpeg, .reason = "truncated JPEG segment length"});
    }
    const std::uint16_t seg_len = ReadU16BE(bytes, pos);
    if (seg_len < 2U || seg_len > bytes.size() - pos) {
      return std::unexpected(MalformedImage{
          .mime = ImageMime::kJpeg, .reason = "truncated JPEG segment"});
    }
    if (IsJpegSofMarker(marker)) {
      if (seg_len < 7U) {
        return std::unexpected(MalformedImage{
            .mime = ImageMime::kJpeg, .reason = "truncated JPEG SOF segment"});
      }
      const std::uint32_t h = ReadU16BE(bytes, pos + 3U);
      const std::uint32_t w = ReadU16BE(bytes, pos + 5U);
      if (w == 0U || h == 0U) {
        return std::unexpected(MalformedImage{
            .mime = ImageMime::kJpeg, .reason = "invalid JPEG SOF dimensions"});
      }
      if (!saw_sof) {
        dims = ImageDims{.width = w, .height = h};
        saw_sof = true;
      }
    }
    pos += seg_len;
    if (marker == 0xDAU && !SkipJpegEntropyScan(bytes, pos)) {
      return std::unexpected(
          MalformedImage{.mime = ImageMime::kJpeg,
                         .reason = "missing JPEG EOI (FF D9) trailer"});
    }
  }
  return std::unexpected(MalformedImage{
      .mime = ImageMime::kJpeg, .reason = "missing JPEG EOI (FF D9) trailer"});
}

bool SkipGifSubBlocks(std::span<const std::byte> bytes,
                      std::size_t& pos) noexcept {
  while (pos < bytes.size()) {
    const std::uint8_t sub_len = ByteAt(bytes, pos++);
    if (sub_len == 0U) {
      return true;
    }
    if (sub_len > bytes.size() - pos) {
      return false;
    }
    pos += sub_len;
  }
  return false;
}

std::expected<ImageDims, MalformedImage> ValidateGif(
    std::span<const std::byte> bytes) {
  if (bytes.size() < 14U || (!StartsWithAscii(bytes, 0U, "GIF87a") &&
                             !StartsWithAscii(bytes, 0U, "GIF89a"))) {
    return std::unexpected(
        MalformedImage{.mime = ImageMime::kGif, .reason = "truncated GIF"});
  }
  const std::uint32_t width = ReadU16LE(bytes, 6U);
  const std::uint32_t height = ReadU16LE(bytes, 8U);
  if (width == 0U || height == 0U) {
    return std::unexpected(MalformedImage{.mime = ImageMime::kGif,
                                          .reason = "invalid GIF dimensions"});
  }
  std::size_t pos = 13U;
  const std::uint8_t packed = ByteAt(bytes, 10U);
  if ((packed & 0x80U) != 0U) {
    const std::size_t gct_bytes =
        std::size_t{3U} * (std::size_t{1U} << ((packed & 0x07U) + 1U));
    if (gct_bytes > bytes.size() - pos) {
      return std::unexpected(MalformedImage{
          .mime = ImageMime::kGif, .reason = "truncated GIF color table"});
    }
    pos += gct_bytes;
  }

  while (pos < bytes.size()) {
    const std::uint8_t introducer = ByteAt(bytes, pos++);
    if (introducer == 0x3BU) {
      return ImageDims{.width = width, .height = height};
    }
    if (introducer == 0x21U) {
      if (pos >= bytes.size()) {
        return std::unexpected(MalformedImage{
            .mime = ImageMime::kGif, .reason = "truncated GIF extension"});
      }
      ++pos;
      if (!SkipGifSubBlocks(bytes, pos)) {
        return std::unexpected(MalformedImage{
            .mime = ImageMime::kGif, .reason = "truncated GIF extension data"});
      }
      continue;
    }
    if (introducer == 0x2CU) {
      if (bytes.size() - pos < 9U) {
        return std::unexpected(
            MalformedImage{.mime = ImageMime::kGif,
                           .reason = "truncated GIF image descriptor"});
      }
      const std::uint8_t local_packed = ByteAt(bytes, pos + 8U);
      pos += 9U;
      if ((local_packed & 0x80U) != 0U) {
        const std::size_t lct_bytes =
            std::size_t{3U} *
            (std::size_t{1U} << ((local_packed & 0x07U) + 1U));
        if (lct_bytes > bytes.size() - pos) {
          return std::unexpected(
              MalformedImage{.mime = ImageMime::kGif,
                             .reason = "truncated GIF local color table"});
        }
        pos += lct_bytes;
      }
      if (pos >= bytes.size()) {
        return std::unexpected(MalformedImage{
            .mime = ImageMime::kGif, .reason = "truncated GIF image data"});
      }
      ++pos;  // LZW minimum code size.
      if (!SkipGifSubBlocks(bytes, pos)) {
        return std::unexpected(MalformedImage{
            .mime = ImageMime::kGif, .reason = "truncated GIF image blocks"});
      }
      continue;
    }
    return std::unexpected(MalformedImage{
        .mime = ImageMime::kGif, .reason = "unexpected GIF block introducer"});
  }
  return std::unexpected(MalformedImage{
      .mime = ImageMime::kGif, .reason = "missing GIF trailer (0x3B)"});
}

std::expected<ImageDims, MalformedImage> ValidateWebp(
    std::span<const std::byte> bytes) {
  if (bytes.size() < 12U || !StartsWithAscii(bytes, 0U, "RIFF") ||
      !StartsWithAscii(bytes, 8U, "WEBP")) {
    return std::unexpected(
        MalformedImage{.mime = ImageMime::kWebp, .reason = "truncated WebP"});
  }
  const std::uint32_t riff_size = ReadU32LE(bytes, 4U);
  if (riff_size < 4U ||
      static_cast<std::uint64_t>(riff_size) + 8U != bytes.size()) {
    return std::unexpected(MalformedImage{
        .mime = ImageMime::kWebp,
        .reason = "WebP RIFF container length does not match file size"});
  }

  std::optional<ImageDims> dims{};
  std::size_t pos = 12U;
  while (pos < bytes.size()) {
    if (bytes.size() - pos < 8U) {
      return std::unexpected(MalformedImage{
          .mime = ImageMime::kWebp, .reason = "truncated WebP chunk header"});
    }
    const std::uint32_t chunk_size = ReadU32LE(bytes, pos + 4U);
    const std::uint64_t padded_size =
        static_cast<std::uint64_t>(chunk_size) + (chunk_size & 1U);
    if (padded_size > bytes.size() - pos - 8U) {
      return std::unexpected(MalformedImage{
          .mime = ImageMime::kWebp, .reason = "truncated WebP chunk payload"});
    }
    if (pos == 12U) {
      dims = ParseWebpFirstChunkDims(bytes, chunk_size);
      if (!dims.has_value()) {
        return std::unexpected(
            MalformedImage{.mime = ImageMime::kWebp,
                           .reason = "invalid or unsupported WebP header"});
      }
    }
    pos += 8U + static_cast<std::size_t>(padded_size);
  }
  if (!dims.has_value() || dims->width == 0U || dims->height == 0U) {
    return std::unexpected(MalformedImage{
        .mime = ImageMime::kWebp, .reason = "missing WebP image chunk"});
  }
  return *dims;
}

std::expected<ImageDims, MalformedImage> ValidateImageStructure(
    std::span<const std::byte> bytes, ImageMime mime) {
  switch (mime) {
    case ImageMime::kPng:
      return ValidatePng(bytes);
    case ImageMime::kJpeg:
      return ValidateJpeg(bytes);
    case ImageMime::kGif:
      return ValidateGif(bytes);
    case ImageMime::kWebp:
      return ValidateWebp(bytes);
  }
  return std::unexpected(
      MalformedImage{.mime = mime, .reason = "unsupported image format"});
}

std::string ShellQuoteSingle(std::string_view value) {
  std::string out;
  out.reserve(value.size() + 2U);
  out.push_back('\'');
  for (const char c : value) {
    if (c == '\'') {
      out += "'\\''";
    } else {
      out.push_back(c);
    }
  }
  out.push_back('\'');
  return out;
}

std::string_view ExtensionForMime(ImageMime mime) noexcept {
  switch (mime) {
    case ImageMime::kPng:
      return "png";
    case ImageMime::kJpeg:
      return "jpg";
    case ImageMime::kGif:
      return "gif";
    case ImageMime::kWebp:
      return "webp";
  }
  return "png";
}

std::string BuildResizeHint(std::string_view display_path, ImageMime mime) {
  const std::string_view input =
      display_path.empty() ? std::string_view{"image"} : display_path;
  const std::string output =
      std::string{input} + "-resized." + std::string{ExtensionForMime(mime)};
  const std::string quoted_in = ShellQuoteSingle(input);
  const std::string quoted_out = ShellQuoteSingle(output);
  return std::format(
      "resize to <=8000px and <=3.75 MiB before re-reading, e.g.: "
      "magick {} -resize '2000x2000>' {} "
      "(or ffmpeg -i {} -vf "
      "\"scale='min(2000,iw)':'min(2000,ih)':force_original_aspect_ratio="
      "decrease\" {})",
      quoted_in, quoted_out, quoted_in, quoted_out);
}

std::expected<std::vector<std::byte>, ReadError> ReadRemainingImageBytes(
    ByteSourceView source, std::vector<std::byte> prefix,
    std::uint64_t expected_size, std::uint64_t max_read_bytes,
    const StopCheck& stop, bool& exceeded_read_cap) {
  exceeded_read_cap = false;
  if (expected_size <= max_read_bytes) {
    prefix.reserve(static_cast<std::size_t>(expected_size));
  }
  std::vector<std::byte> chunk(kPeekChunkBytes);
  std::uint64_t offset = prefix.size();
  for (;;) {
    if (IsStopped(stop)) {
      return std::unexpected(Cancelled{});
    }
    auto n = source.ReadAt(offset, chunk);
    if (!n.has_value()) {
      return std::unexpected(std::move(n.error()));
    }
    if (*n == 0U) {
      break;
    }
    if (prefix.size() + *n > max_read_bytes) {
      exceeded_read_cap = true;
      break;
    }
    prefix.insert(prefix.end(), chunk.begin(),
                  chunk.begin() + static_cast<std::ptrdiff_t>(*n));
    offset += *n;
  }
  return prefix;
}

bool ExceedsImageCaps(std::uint64_t byte_size, ImageDims dims) noexcept {
  return byte_size > kMaxImageBytes || dims.width > kMaxImageDimension ||
         dims.height > kMaxImageDimension;
}

}  // namespace

std::expected<ProjectedImageResult, ReadError> ProjectImage(
    ByteSourceView source, const FileIdentity& initial_identity,
    std::span<const std::byte> peek_bytes, ImageMime initial_mime,
    std::string_view display_path, const ReadCapabilities& capabilities,
    const StopCheck& stop) {
  if (!capabilities.image_input) {
    const ImageDims dims = ParseImageDimsBestEffort(peek_bytes, initial_mime);
    return std::unexpected(CapabilityUnsupported{
        .mime = initial_mime,
        .width = dims.width,
        .height = dims.height,
        .size_bytes = initial_identity.size,
    });
  }

  FileIdentity attempt_identity = initial_identity;
  std::vector<std::byte> image_bytes;
  ImageMime mime = initial_mime;

  for (int attempt = 0; attempt < 2; ++attempt) {
    if (attempt_identity.size > kMaxRawImageReadBytes) {
      const ImageDims dims = ParseImageDimsBestEffort(
          attempt == 0 ? peek_bytes : std::span<const std::byte>{}, mime);
      return std::unexpected(ImageTooLarge{
          .mime = mime,
          .width = dims.width,
          .height = dims.height,
          .size_bytes = attempt_identity.size,
          .resize_hint = BuildResizeHint(display_path, mime),
      });
    }

    bool exceeded_read_cap = false;
    if (attempt == 0) {
      image_bytes.assign(peek_bytes.begin(), peek_bytes.end());
      if (peek_bytes.size() == kPeekChunkBytes) {
        auto full = ReadRemainingImageBytes(
            source, std::move(image_bytes), attempt_identity.size,
            kMaxRawImageReadBytes, stop, exceeded_read_cap);
        if (!full.has_value()) {
          return std::unexpected(std::move(full.error()));
        }
        image_bytes = std::move(*full);
      }
    } else {
      auto full = ReadRemainingImageBytes(source, {}, attempt_identity.size,
                                          kMaxRawImageReadBytes, stop,
                                          exceeded_read_cap);
      if (!full.has_value()) {
        return std::unexpected(std::move(full.error()));
      }
      image_bytes = std::move(*full);
    }

    auto post_stat = source.Stat();
    if (!post_stat.has_value()) {
      return std::unexpected(std::move(post_stat.error()));
    }
    if (*post_stat != attempt_identity) {
      if (attempt == 0) {
        attempt_identity = *post_stat;
        continue;
      }
      return std::unexpected(ImageMutatedDuringRead{});
    }

    if (exceeded_read_cap) {
      const ImageDims dims = ParseImageDimsBestEffort(image_bytes, mime);
      return std::unexpected(ImageTooLarge{
          .mime = mime,
          .width = dims.width,
          .height = dims.height,
          .size_bytes = attempt_identity.size,
          .resize_hint = BuildResizeHint(display_path, mime),
      });
    }

    if (attempt > 0) {
      const auto redetected = DetectImageMagic(image_bytes);
      if (!redetected.has_value()) {
        return std::unexpected(MalformedImage{
            .mime = mime,
            .reason = "image header changed to non-image format on retry"});
      }
      mime = *redetected;
    }
    break;
  }

  auto dims = ValidateImageStructure(image_bytes, mime);
  if (!dims.has_value()) {
    return std::unexpected(std::move(dims.error()));
  }

  ImageProjection projection{
      .mime = mime,
      .width = dims->width,
      .height = dims->height,
      .bytes = std::move(image_bytes),
  };

  if (capabilities.image_processor) {
    auto processed = capabilities.image_processor(
        std::move(projection), kMaxImageBytes, kMaxImageDimension);
    if (!processed.has_value()) {
      return std::unexpected(std::move(processed.error()));
    }
    projection = std::move(*processed);
    const auto processed_mime = DetectImageMagic(projection.bytes);
    if (!processed_mime.has_value()) {
      return std::unexpected(MalformedImage{
          .mime = projection.mime,
          .reason = "ImageProcessor produced unrecognized image bytes"});
    }
    projection.mime = *processed_mime;
    auto post_dims = ValidateImageStructure(projection.bytes, projection.mime);
    if (!post_dims.has_value()) {
      return std::unexpected(std::move(post_dims.error()));
    }
    projection.width = post_dims->width;
    projection.height = post_dims->height;
  }

  const ImageDims final_dims{.width = projection.width,
                             .height = projection.height};
  if (ExceedsImageCaps(projection.bytes.size(), final_dims)) {
    return std::unexpected(ImageTooLarge{
        .mime = projection.mime,
        .width = projection.width,
        .height = projection.height,
        .size_bytes = projection.bytes.size(),
        .resize_hint = BuildResizeHint(display_path, projection.mime),
    });
  }

  return ProjectedImageResult{
      .identity = attempt_identity,
      .image = std::move(projection),
  };
}

}  // namespace pike::tools::read_kernel
