#include "ReadInternal.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include "pike/support/StrFormat.hpp"

#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools::read_kernel {

namespace {

// --- Classification ---

std::optional<ImageMime> DetectImageMagic(
    std::span<const std::byte> b) noexcept {
  if (StartsWithBytes(b, 0U, "\x89PNG\r\n\x1A\n")) return ImageMime::kPng;
  if (StartsWithBytes(b, 0U, "\xFF\xD8\xFF")) return ImageMime::kJpeg;
  if (StartsWithBytes(b, 0U, "GIF87a") || StartsWithBytes(b, 0U, "GIF89a")) {
    return ImageMime::kGif;
  }
  if (b.size() >= 12U && StartsWithBytes(b, 0U, "RIFF") &&
      StartsWithBytes(b, 8U, "WEBP")) {
    return ImageMime::kWebp;
  }
  return std::nullopt;
}

std::optional<std::string_view> DetectBinaryMagic(
    std::span<const std::byte> b) noexcept {
  struct MagicEntry {
    std::string_view prefix;
    std::string_view kind;
  };
  using namespace std::string_view_literals;
  static constexpr std::array<MagicEntry, 20> kTable{{
      {"\x7F"
       "ELF"sv,
       "elf"sv},
      {"%PDF-"sv, "pdf"sv},
      {"PK\x03\x04"sv, "zip"sv},
      {"PK\x05\x06"sv, "zip"sv},
      {"PK\x07\x08"sv, "zip"sv},
      {"\x1F\x8B"sv, "gzip"sv},
      {"\x28\xB5\x2F\xFD"sv, "zstd"sv},
      {"\xFD"
       "7zXZ\x00"sv,
       "xz"sv},
      {"SQLite format 3\x00"sv, "sqlite"sv},
      {"\xFE\xED\xFA\xCE"sv, "macho"sv},
      {"\xCE\xFA\xED\xFE"sv, "macho"sv},
      {"\xFE\xED\xFA\xCF"sv, "macho"sv},
      {"\xCF\xFA\xED\xFE"sv, "macho"sv},
      {"\xCA\xFE\xBA\xBF"sv, "macho"sv},
      {"\x00"
       "asm"sv,
       "wasm"sv},
      {"7z\xBC\xAF\x27\x1C"sv, "7z"sv},
      {"\x04\x22\x4D\x18"sv, "lz4"sv},
      {"Rar!\x1A\x07"sv, "rar"sv},
      {"OggS\x00"sv, "ogg"sv},
      {"\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1"sv, "ole"sv},
  }};
  for (const auto& entry : kTable) {
    if (!entry.prefix.empty() && StartsWithBytes(b, 0U, entry.prefix)) {
      return entry.kind;
    }
  }
  if (StartsWithBytes(b, 0U, "\xCA\xFE\xBA\xBE"sv)) {
    if (b.size() >= 8U) {
      const std::uint32_t w = ReadU32Be(b, 4U);
      return (w >= 1U && w <= 32U) ? "macho"sv : "java_class"sv;
    }
    return "macho"sv;
  }
  if (b.size() >= 0x40U && StartsWithBytes(b, 0U, "MZ"sv)) {
    const std::uint32_t pe_off = ReadU32Le(b, 0x3CU);
    if (pe_off <= b.size() - 4U && StartsWithBytes(b, pe_off, "PE\x00\x00"sv)) {
      return "pe"sv;
    }
  }
  if (b.size() >= 10U && StartsWithBytes(b, 0U, "BZh"sv) &&
      ByteAt(b, 3U) >= '1' && ByteAt(b, 3U) <= '9' &&
      StartsWithBytes(b, 4U, "\x31\x41\x59\x26\x53\x59"sv)) {
    return "bzip2"sv;
  }
  if (b.size() >= 263U && StartsWithBytes(b, 257U, "ustar"sv)) {
    const std::uint8_t sep = ByteAt(b, 262U);
    if (sep == 0x00U || sep == ' ') return "tar"sv;
  }
  return std::nullopt;
}

constexpr bool IsC0Control(std::uint8_t c) noexcept {
  return (c >= 0x01U && c <= 0x08U) || (c >= 0x0EU && c <= 0x1FU);
}

constexpr bool IsAsciiText(std::uint8_t c) noexcept {
  return (c >= 0x20U && c <= 0x7EU) || (c >= 0x09U && c <= 0x0DU);
}

bool ValidateUtf16BomBody(std::span<const std::byte> body, bool be) noexcept {
  const std::size_t units = body.size() / 2U;
  if (units == 0U) return true;
  std::size_t ctrl = 0U;
  for (std::size_t i = 0U; i < units; ++i) {
    const std::uint16_t cu =
        be ? ReadU16Be(body, i * 2U) : ReadU16Le(body, i * 2U);
    if (cu == 0U) return false;
    if (cu <= 0x1FU && IsC0Control(static_cast<std::uint8_t>(cu))) ++ctrl;
  }
  return ctrl * 10U <= units;
}

std::optional<TextClass> DetectUtf16(std::span<const std::byte> b,
                                     std::uint64_t file_size) noexcept {
  using namespace std::string_view_literals;
  if (StartsWithBytes(b, 0U, "\xFF\xFE\x00\x00"sv)) return std::nullopt;
  if (StartsWithBytes(b, 0U, "\xFF\xFE"sv)) {
    return ValidateUtf16BomBody(b.subspan(2U), false)
               ? std::optional<TextClass>{TextClass{TextEncoding::kUtf16Le,
                                                    true}}
               : std::nullopt;
  }
  if (StartsWithBytes(b, 0U, "\xFE\xFF"sv)) {
    return ValidateUtf16BomBody(b.subspan(2U), true)
               ? std::optional<TextClass>{TextClass{TextEncoding::kUtf16Be,
                                                    true}}
               : std::nullopt;
  }
  if (file_size < 4U || (file_size % 2U) != 0U || b.size() < 4U ||
      (b.size() % 2U) != 0U) {
    return std::nullopt;
  }
  const std::size_t pairs = b.size() / 2U;
  std::size_t even_nul = 0, odd_nul = 0, le_ctrl = 0, be_ctrl = 0, le_ascii = 0,
              be_ascii = 0;
  for (std::size_t i = 0U; i < pairs; ++i) {
    const std::uint8_t ev = ByteAt(b, i * 2U);
    const std::uint8_t od = ByteAt(b, i * 2U + 1U);
    if (ev == 0U && od == 0U) return std::nullopt;
    if (od == 0U) {
      ++odd_nul;
      le_ascii += IsAsciiText(ev) ? 1U : 0U;
      le_ctrl += IsC0Control(ev) ? 1U : 0U;
    }
    if (ev == 0U) {
      ++even_nul;
      be_ascii += IsAsciiText(od) ? 1U : 0U;
      be_ctrl += IsC0Control(od) ? 1U : 0U;
    }
  }
  auto matches = [pairs](std::size_t dom, std::size_t other, std::size_t ctrl,
                         std::size_t ascii) noexcept {
    return dom >= 2U && dom * 10U >= pairs * 3U && other * 4U <= dom &&
           (pairs >= 8U || other == 0U) && ctrl * 10U <= pairs &&
           ascii * 10U >= dom * 8U;
  };
  if (matches(odd_nul, even_nul, le_ctrl, le_ascii)) {
    return TextClass{TextEncoding::kUtf16Le, false};
  }
  if (matches(even_nul, odd_nul, be_ctrl, be_ascii)) {
    return TextClass{TextEncoding::kUtf16Be, false};
  }
  return std::nullopt;
}

// --- Zero-Codec Image Validation ---

struct ImageDims {
  std::uint32_t width{0};
  std::uint32_t height{0};
};

bool IsJpegSof(std::uint8_t m) noexcept {
  return (m >= 0xC0U && m <= 0xC3U) || (m >= 0xC5U && m <= 0xC7U) ||
         (m >= 0xC9U && m <= 0xCBU) || (m >= 0xCDU && m <= 0xCFU);
}

std::optional<ImageDims> ParseWebpFirstChunk(std::span<const std::byte> b,
                                             std::uint32_t sz) noexcept {
  if (StartsWithBytes(b, 12U, "VP8X")) {
    if (sz < 10U || b.size() < 30U) return std::nullopt;
    return ImageDims{1U + ReadU24Le(b, 24U), 1U + ReadU24Le(b, 27U)};
  }
  if (StartsWithBytes(b, 12U, "VP8L")) {
    if (sz < 5U || b.size() < 25U || ByteAt(b, 20U) != 0x2FU) {
      return std::nullopt;
    }
    const std::uint32_t bits = ReadU32Le(b, 21U);
    return ImageDims{(bits & 0x3FFFU) + 1U, ((bits >> 14U) & 0x3FFFU) + 1U};
  }
  if (StartsWithBytes(b, 12U, "VP8 ")) {
    if (sz < 10U || b.size() < 30U || ByteAt(b, 23U) != 0x9DU ||
        ByteAt(b, 24U) != 0x01U || ByteAt(b, 25U) != 0x2AU) {
      return std::nullopt;
    }
    const std::uint32_t w = ReadU16Le(b, 26U) & 0x3FFFU;
    const std::uint32_t h = ReadU16Le(b, 28U) & 0x3FFFU;
    return (w > 0U && h > 0U) ? std::optional<ImageDims>{ImageDims{w, h}}
                              : std::nullopt;
  }
  return std::nullopt;
}

ImageDims BestEffortDims(std::span<const std::byte> b,
                         ImageMime mime) noexcept {
  if (mime == ImageMime::kPng && b.size() >= 24U && ReadU32Be(b, 8U) == 13U &&
      StartsWithBytes(b, 12U, "IHDR")) {
    return ImageDims{ReadU32Be(b, 16U), ReadU32Be(b, 20U)};
  }
  if (mime == ImageMime::kGif && b.size() >= 10U) {
    return ImageDims{ReadU16Le(b, 6U), ReadU16Le(b, 8U)};
  }
  if (mime == ImageMime::kWebp && b.size() >= 20U) {
    return ParseWebpFirstChunk(b, ReadU32Le(b, 16U)).value_or(ImageDims{});
  }
  if (mime == ImageMime::kJpeg && b.size() >= 4U && ByteAt(b, 0U) == 0xFFU &&
      ByteAt(b, 1U) == 0xD8U) {
    for (std::size_t pos = 2U; pos + 4U <= b.size();) {
      while (pos < b.size() && ByteAt(b, pos) != 0xFFU) ++pos;
      while (pos < b.size() && ByteAt(b, pos) == 0xFFU) ++pos;
      if (pos >= b.size()) break;
      const std::uint8_t m = ByteAt(b, pos++);
      if (m == 0xD9U || m == 0xDAU) break;
      if (m == 0x01U || (m >= 0xD0U && m <= 0xD7U)) continue;
      if (pos + 2U > b.size()) break;
      const std::uint16_t len = ReadU16Be(b, pos);
      if (len < 2U || pos + len > b.size()) break;
      if (IsJpegSof(m) && len >= 7U) {
        const std::uint32_t h = ReadU16Be(b, pos + 3U);
        const std::uint32_t w = ReadU16Be(b, pos + 5U);
        return (w > 0U && h > 0U) ? ImageDims{w, h} : ImageDims{};
      }
      pos += len;
    }
  }
  return {};
}

std::expected<ImageDims, MalformedImage> ValidatePng(
    std::span<const std::byte> b) {
  auto fail = [](const char* r) {
    return std::unexpected(
        MalformedImage{.mime = ImageMime::kPng, .reason = r});
  };
  if (b.size() < 33U || !StartsWithBytes(b, 0U, "\x89PNG\r\n\x1A\n")) {
    return fail("truncated PNG");
  }
  ImageDims dims{};
  bool saw_ihdr = false, saw_idat = false;
  for (std::size_t off = 8U; off < b.size();) {
    if (b.size() - off < 12U) return fail("truncated PNG chunk header");
    const std::uint32_t len = ReadU32Be(b, off);
    if (len > 0x7FFFFFFFU || len > b.size() - off - 12U) {
      return fail("truncated PNG chunk payload");
    }
    if (!saw_ihdr) {
      if (len != 13U || !StartsWithBytes(b, off + 4U, "IHDR")) {
        return fail("missing or invalid PNG IHDR");
      }
      dims = {ReadU32Be(b, off + 8U), ReadU32Be(b, off + 12U)};
      if (dims.width == 0U || dims.height == 0U || dims.width > 0x7FFFFFFFU ||
          dims.height > 0x7FFFFFFFU) {
        return fail("invalid PNG IHDR dimensions");
      }
      saw_ihdr = true;
    } else if (StartsWithBytes(b, off + 4U, "IDAT")) {
      saw_idat = true;
    } else if (StartsWithBytes(b, off + 4U, "IEND")) {
      if (len != 0U) return fail("non-empty PNG IEND chunk");
      if (!saw_idat) return fail("missing PNG IDAT image data");
      return dims;
    }
    off += 12U + static_cast<std::size_t>(len);
  }
  return fail("missing PNG IEND trailer");
}

bool SkipJpegEntropy(std::span<const std::byte> b, std::size_t& pos) noexcept {
  while (pos < b.size()) {
    if (ByteAt(b, pos) != 0xFFU) {
      ++pos;
      continue;
    }
    std::size_t next = pos + 1U;
    while (next < b.size() && ByteAt(b, next) == 0xFFU) {
      ++next;
    }
    if (next >= b.size()) {
      return false;
    }
    const std::uint8_t sm = ByteAt(b, next);
    if (sm == 0x00U || (sm >= 0xD0U && sm <= 0xD7U)) {
      pos = next + 1U;
      continue;
    }
    pos = next - 1U;
    return true;
  }
  return false;
}

std::expected<ImageDims, MalformedImage> ValidateJpeg(
    std::span<const std::byte> b) {
  auto fail = [](const char* r) {
    return std::unexpected(
        MalformedImage{.mime = ImageMime::kJpeg, .reason = r});
  };
  if (b.size() < 4U || !StartsWithBytes(b, 0U, "\xFF\xD8\xFF")) {
    return fail("invalid JPEG SOI header");
  }
  ImageDims dims{};
  bool saw_sof = false, saw_sos = false;
  for (std::size_t pos = 2U; pos < b.size();) {
    if (ByteAt(b, pos) != 0xFFU) return fail("expected JPEG marker prefix");
    while (pos < b.size() && ByteAt(b, pos) == 0xFFU) ++pos;
    if (pos >= b.size()) break;
    const std::uint8_t m = ByteAt(b, pos++);
    if (m == 0xD9U) {
      if (!saw_sof) return fail("missing JPEG SOF header");
      if (!saw_sos) return fail("missing JPEG SOS scan data");
      return dims;
    }
    if (m == 0x00U || m == 0xD8U) return fail("unexpected JPEG marker");
    if (m == 0x01U || (m >= 0xD0U && m <= 0xD7U)) continue;
    if (b.size() - pos < 2U) return fail("truncated JPEG segment length");
    const std::uint16_t len = ReadU16Be(b, pos);
    if (len < 2U || len > b.size() - pos) return fail("truncated JPEG segment");
    if (IsJpegSof(m)) {
      if (len < 7U) return fail("truncated JPEG SOF segment");
      const std::uint32_t h = ReadU16Be(b, pos + 3U);
      const std::uint32_t w = ReadU16Be(b, pos + 5U);
      if (w == 0U || h == 0U) return fail("invalid JPEG SOF dimensions");
      if (!saw_sof) {
        dims = {w, h};
        saw_sof = true;
      }
    }
    pos += len;
    if (m == 0xDAU) {
      saw_sos = true;
      if (!SkipJpegEntropy(b, pos)) {
        return fail("missing JPEG EOI (FF D9) trailer");
      }
    }
  }
  return fail("missing JPEG EOI (FF D9) trailer");
}

std::expected<ImageDims, MalformedImage> ValidateGif(
    std::span<const std::byte> b) {
  auto fail = [](const char* r) {
    return std::unexpected(
        MalformedImage{.mime = ImageMime::kGif, .reason = r});
  };
  if (b.size() < 14U || (!StartsWithBytes(b, 0U, "GIF87a") &&
                         !StartsWithBytes(b, 0U, "GIF89a"))) {
    return fail("truncated GIF");
  }
  const ImageDims dims{ReadU16Le(b, 6U), ReadU16Le(b, 8U)};
  if (dims.width == 0U || dims.height == 0U)
    return fail("invalid GIF dimensions");
  std::size_t pos = 13U;
  auto skip_ct = [&](std::uint8_t packed) {
    if ((packed & 0x80U) == 0U) return true;
    const std::size_t n = std::size_t{3U} << ((packed & 0x07U) + 1U);
    if (n > b.size() - pos) return false;
    pos += n;
    return true;
  };
  auto skip_sub = [&]() {
    while (pos < b.size()) {
      const std::uint8_t len = ByteAt(b, pos++);
      if (len == 0U) return true;
      if (len > b.size() - pos) return false;
      pos += len;
    }
    return false;
  };
  if (!skip_ct(ByteAt(b, 10U))) return fail("truncated GIF color table");
  while (pos < b.size()) {
    const std::uint8_t intro = ByteAt(b, pos++);
    if (intro == 0x3BU) return dims;
    if (intro == 0x21U) {
      if (pos >= b.size()) return fail("truncated GIF extension");
      ++pos;
      if (!skip_sub()) return fail("truncated GIF extension data");
    } else if (intro == 0x2CU) {
      if (b.size() - pos < 9U) return fail("truncated GIF image descriptor");
      const std::uint8_t lp = ByteAt(b, pos + 8U);
      pos += 9U;
      if (!skip_ct(lp)) return fail("truncated GIF local color table");
      if (pos >= b.size()) return fail("truncated GIF image data");
      ++pos;
      if (!skip_sub()) return fail("truncated GIF image blocks");
    } else {
      return fail("unexpected GIF block introducer");
    }
  }
  return fail("missing GIF trailer (0x3B)");
}

std::expected<ImageDims, MalformedImage> ValidateWebp(
    std::span<const std::byte> b) {
  auto fail = [](const char* r) {
    return std::unexpected(
        MalformedImage{.mime = ImageMime::kWebp, .reason = r});
  };
  if (b.size() < 12U || !StartsWithBytes(b, 0U, "RIFF") ||
      !StartsWithBytes(b, 8U, "WEBP")) {
    return fail("truncated WebP");
  }
  const std::uint32_t riff_sz = ReadU32Le(b, 4U);
  if (riff_sz < 4U || static_cast<std::uint64_t>(riff_sz) + 8U != b.size()) {
    return fail("WebP RIFF container length does not match file size");
  }
  std::optional<ImageDims> dims{};
  bool saw_stream = false;
  for (std::size_t pos = 12U; pos < b.size();) {
    if (b.size() - pos < 8U) return fail("truncated WebP chunk header");
    const std::uint32_t csz = ReadU32Le(b, pos + 4U);
    const std::uint64_t padded = static_cast<std::uint64_t>(csz) + (csz & 1U);
    if (padded > b.size() - pos - 8U)
      return fail("truncated WebP chunk payload");
    if (pos == 12U) {
      dims = ParseWebpFirstChunk(b, csz);
      if (!dims.has_value()) return fail("invalid or unsupported WebP header");
    }
    if (StartsWithBytes(b, pos, "VP8 ") || StartsWithBytes(b, pos, "VP8L") ||
        (pos > 12U && StartsWithBytes(b, pos, "ANMF"))) {
      saw_stream = true;
    }
    pos += 8U + static_cast<std::size_t>(padded);
  }
  if (!dims.has_value() || dims->width == 0U || dims->height == 0U) {
    return fail("missing WebP image chunk");
  }
  if (!saw_stream)
    return fail("WebP VP8X container missing image bitstream chunk");
  return *dims;
}

std::string ShellQuoteSingle(std::string_view v) {
  std::string out{"'"};
  for (const char c : v) {
    if (c == '\'')
      out += "'\\''";
    else
      out.push_back(c);
  }
  out.push_back('\'');
  return out;
}

std::string BuildResizeHint(std::string_view display_path, ImageMime mime) {
  static constexpr std::array<std::string_view, 4> kExt = {"png", "jpg", "gif",
                                                           "webp"};
  const std::string_view in = display_path.empty() ? "image" : display_path;
  const std::string out =
      pike::StrCat({in, "-resized.", kExt[static_cast<std::size_t>(mime)]});
  const std::string qi = ShellQuoteSingle(in);
  const std::string qo = ShellQuoteSingle(out);
  constexpr std::string_view kFfmpegFilter =
      " -vf \"scale='min(2000,iw)':'min(2000,ih)':"
      "force_original_aspect_ratio=decrease\" ";
  return pike::StrCat(
      {"resize to <=8000px and <=3.75 MiB before re-reading, e.g.: magick ", qi,
       " -resize '2000x2000>' ", qo, " (or ffmpeg -i ", qi, kFfmpegFilter, qo,
       ")"});
}

std::expected<std::vector<std::byte>, ReadError> ReadAllBytes(
    ByteSourceView source, std::vector<std::byte> prefix,
    std::uint64_t expected_size, const StopCheck& stop) {
  if (expected_size > prefix.size() &&
      expected_size <=
          static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
    prefix.reserve(static_cast<std::size_t>(
        std::min<std::uint64_t>(expected_size, kMaxImageBytes)));
  }
  std::vector<std::byte> chunk(kPeekChunkBytes);
  std::uint64_t offset = prefix.size();
  for (;;) {
    if (IsStopped(stop)) return std::unexpected(Cancelled{});
    auto n = source.ReadAt(offset, chunk);
    if (!n.has_value()) return std::unexpected(std::move(n.error()));
    if (*n == 0U) break;
    prefix.insert(prefix.end(), chunk.begin(),
                  chunk.begin() + static_cast<std::ptrdiff_t>(*n));
    offset += *n;
  }
  return prefix;
}

}  // namespace

FileClass ClassifyHeader(std::span<const std::byte> peek_bytes,
                         std::uint64_t file_size) {
  if (peek_bytes.empty()) return TextClass{};
  if (const auto mime = DetectImageMagic(peek_bytes); mime.has_value()) {
    return ImageClass{.mime = *mime};
  }
  if (const auto kind = DetectBinaryMagic(peek_bytes); kind.has_value()) {
    return BinaryClass{.detected_kind = std::string{*kind}};
  }
  if (const auto u16 = DetectUtf16(peek_bytes, file_size); u16.has_value()) {
    return *u16;
  }
  if (std::memchr(peek_bytes.data(), 0, peek_bytes.size()) != nullptr) {
    return BinaryClass{.detected_kind = "binary"};
  }
  std::size_t ctrl = 0U;
  for (const std::byte b : peek_bytes) {
    ctrl += IsC0Control(std::to_integer<std::uint8_t>(b)) ? 1U : 0U;
  }
  if (ctrl * 10U > peek_bytes.size()) {
    return BinaryClass{.detected_kind = "binary"};
  }
  return TextClass{.encoding = TextEncoding::kUtf8,
                   .has_bom = StartsWithBytes(peek_bytes, 0U, "\xEF\xBB\xBF")};
}

std::expected<ProjectedImageResult, ReadError> ProjectImage(
    ByteSourceView source, const FileIdentity& initial_identity,
    std::span<const std::byte> peek_bytes, ImageMime initial_mime,
    std::string_view display_path, const ReadCapabilities& capabilities,
    const StopCheck& stop) {
  if (!capabilities.image_input) {
    const ImageDims d = BestEffortDims(peek_bytes, initial_mime);
    return std::unexpected(CapabilityUnsupported{
        .mime = initial_mime,
        .width = d.width,
        .height = d.height,
        .size_bytes = initial_identity.size,
    });
  }

  FileIdentity id = initial_identity;
  std::vector<std::byte> bytes;
  ImageMime mime = initial_mime;

  for (int attempt = 0; attempt < 2; ++attempt) {
    std::vector<std::byte> prefix;
    if (attempt == 0) {
      prefix.assign(peek_bytes.begin(), peek_bytes.end());
      if (peek_bytes.size() < kPeekChunkBytes) {
        bytes = std::move(prefix);
      } else {
        auto full = ReadAllBytes(source, std::move(prefix), id.size, stop);
        if (!full.has_value()) return std::unexpected(std::move(full.error()));
        bytes = std::move(*full);
      }
    } else {
      auto full = ReadAllBytes(source, {}, id.size, stop);
      if (!full.has_value()) return std::unexpected(std::move(full.error()));
      bytes = std::move(*full);
    }

    auto post = source.Stat();
    if (!post.has_value()) return std::unexpected(std::move(post.error()));
    if (*post != id) {
      if (attempt == 0) {
        id = *post;
        continue;
      }
      return std::unexpected(ImageMutatedDuringRead{});
    }
    if (attempt > 0) {
      const auto redetected = DetectImageMagic(bytes);
      if (!redetected.has_value()) {
        return std::unexpected(MalformedImage{
            .mime = mime,
            .reason = "image header changed to non-image format on retry"});
      }
      mime = *redetected;
    }
    break;
  }

  std::expected<ImageDims, MalformedImage> dims = [&] {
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
    return std::expected<ImageDims, MalformedImage>{std::unexpected(
        MalformedImage{.mime = mime, .reason = "unsupported image format"})};
  }();
  if (!dims.has_value()) return std::unexpected(std::move(dims.error()));

  if (bytes.size() > kMaxImageBytes || dims->width > kMaxImageDimension ||
      dims->height > kMaxImageDimension) {
    return std::unexpected(ImageTooLarge{
        .mime = mime,
        .width = dims->width,
        .height = dims->height,
        .size_bytes = bytes.size(),
        .resize_hint = BuildResizeHint(display_path, mime),
    });
  }

  PageHasher hasher;
  hasher.Update(bytes);
  return ProjectedImageResult{
      .identity = id,
      .image =
          ImageProjection{
              .mime = mime,
              .width = dims->width,
              .height = dims->height,
              .page_hash = hasher.Finalize(),
              .bytes = std::move(bytes),
          },
  };
}

}  // namespace pike::tools::read_kernel
