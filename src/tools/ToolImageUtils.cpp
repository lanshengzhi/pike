#include "ToolImageUtils.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace pike::tools::detail {
namespace {

constexpr std::array<std::uint8_t, 8> kPngSig{0x89, 0x50, 0x4E, 0x47,
                                              0x0D, 0x0A, 0x1A, 0x0A};

std::uint16_t ReadU16LE(std::span<const std::uint8_t> b, std::size_t off) {
  return static_cast<std::uint16_t>(
      static_cast<std::uint16_t>(b[off]) |
      (static_cast<std::uint16_t>(b[off + 1]) << 8U));
}

std::uint16_t ReadU16BE(std::span<const std::uint8_t> b, std::size_t off) {
  return static_cast<std::uint16_t>((static_cast<std::uint16_t>(b[off]) << 8U) |
                                    static_cast<std::uint16_t>(b[off + 1]));
}

std::uint32_t ReadU32LE(std::span<const std::uint8_t> b, std::size_t off) {
  return static_cast<std::uint32_t>(b[off]) |
         (static_cast<std::uint32_t>(b[off + 1]) << 8U) |
         (static_cast<std::uint32_t>(b[off + 2]) << 16U) |
         (static_cast<std::uint32_t>(b[off + 3]) << 24U);
}

std::uint32_t ReadU32BE(std::span<const std::uint8_t> b, std::size_t off) {
  return (static_cast<std::uint32_t>(b[off]) << 24U) |
         (static_cast<std::uint32_t>(b[off + 1]) << 16U) |
         (static_cast<std::uint32_t>(b[off + 2]) << 8U) |
         static_cast<std::uint32_t>(b[off + 3]);
}

bool StartsWithAscii(std::span<const std::uint8_t> b, std::size_t off,
                     std::string_view ascii) {
  if (b.size() < off + ascii.size()) {
    return false;
  }
  for (std::size_t i = 0; i < ascii.size(); ++i) {
    if (b[off + i] != static_cast<std::uint8_t>(ascii[i])) {
      return false;
    }
  }
  return true;
}

bool IsPng(std::span<const std::uint8_t> b) {
  return b.size() >= 16 && ReadU32BE(b, kPngSig.size()) == 13 &&
         StartsWithAscii(b, 12, "IHDR");
}

bool IsAnimatedPng(std::span<const std::uint8_t> b) {
  std::size_t offset = kPngSig.size();
  while (offset + 8 <= b.size()) {
    const std::uint32_t chunk_len = ReadU32BE(b, offset);
    if (StartsWithAscii(b, offset + 4, "acTL")) {
      return true;
    }
    if (StartsWithAscii(b, offset + 4, "IDAT")) {
      return false;
    }
    const std::size_t next =
        offset + 8 + static_cast<std::size_t>(chunk_len) + 4;
    if (next <= offset || next > b.size()) {
      return false;
    }
    offset = next;
  }
  return false;
}

bool IsBmp(std::span<const std::uint8_t> b) {
  if (b.size() < 26) {
    return false;
  }
  const std::uint32_t file_size = ReadU32LE(b, 2);
  const std::uint32_t pixel_off = ReadU32LE(b, 10);
  const std::uint32_t dib_size = ReadU32LE(b, 14);
  if (file_size != 0 && file_size < 26) {
    return false;
  }
  if (pixel_off < 14 + dib_size) {
    return false;
  }
  if (file_size != 0 && pixel_off >= file_size) {
    return false;
  }
  std::uint16_t planes = 0;
  std::uint16_t bpp = 0;
  if (dib_size == 12) {
    planes = ReadU16LE(b, 22);
    bpp = ReadU16LE(b, 24);
  } else if (dib_size >= 40 && dib_size <= 124) {
    if (b.size() < 30) {
      return false;
    }
    planes = ReadU16LE(b, 26);
    bpp = ReadU16LE(b, 28);
  } else {
    return false;
  }
  return planes == 1 && (bpp == 1 || bpp == 4 || bpp == 8 || bpp == 16 ||
                         bpp == 24 || bpp == 32);
}

std::optional<ImageDimensions> ParseJpegDimensions(
    std::span<const std::uint8_t> b) {
  if (b.size() < 4 || b[0] != 0xFF || b[1] != 0xD8) {
    return std::nullopt;
  }
  std::size_t pos = 2;
  while (pos + 4 <= b.size()) {
    while (pos < b.size() && b[pos] != 0xFF) {
      ++pos;
    }
    while (pos < b.size() && b[pos] == 0xFF) {
      ++pos;
    }
    if (pos >= b.size()) {
      break;
    }
    const std::uint8_t marker = b[pos++];
    if (marker == 0xD9 || marker == 0xDA) {
      break;
    }
    if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
      continue;
    }
    if (pos + 2 > b.size()) {
      break;
    }
    const std::uint16_t seg_len = ReadU16BE(b, pos);
    if (seg_len < 2 || pos + seg_len > b.size()) {
      break;
    }
    const bool is_sof = (marker >= 0xC0 && marker <= 0xC3) ||
                        (marker >= 0xC5 && marker <= 0xC7) ||
                        (marker >= 0xC9 && marker <= 0xCB) ||
                        (marker >= 0xCD && marker <= 0xCF);
    if (is_sof && seg_len >= 7) {
      const std::uint16_t height = ReadU16BE(b, pos + 3);
      const std::uint16_t width = ReadU16BE(b, pos + 5);
      if (width > 0 && height > 0) {
        return ImageDimensions{.width = width, .height = height};
      }
      return std::nullopt;
    }
    pos += seg_len;
  }
  return std::nullopt;
}

std::optional<ImageDimensions> ParseWebpDimensions(
    std::span<const std::uint8_t> b) {
  if (b.size() < 30 || !StartsWithAscii(b, 0, "RIFF") ||
      !StartsWithAscii(b, 8, "WEBP")) {
    return std::nullopt;
  }
  if (StartsWithAscii(b, 12, "VP8X") && b.size() >= 30) {
    const std::uint32_t w = 1U + (static_cast<std::uint32_t>(b[24]) |
                                  (static_cast<std::uint32_t>(b[25]) << 8U) |
                                  (static_cast<std::uint32_t>(b[26]) << 16U));
    const std::uint32_t h = 1U + (static_cast<std::uint32_t>(b[27]) |
                                  (static_cast<std::uint32_t>(b[28]) << 8U) |
                                  (static_cast<std::uint32_t>(b[29]) << 16U));
    return ImageDimensions{.width = w, .height = h};
  }
  if (StartsWithAscii(b, 12, "VP8L") && b.size() >= 25 && b[20] == 0x2F) {
    const std::uint32_t bits = ReadU32LE(b, 21);
    const std::uint32_t w = (bits & 0x3FFFU) + 1U;
    const std::uint32_t h = ((bits >> 14U) & 0x3FFFU) + 1U;
    return ImageDimensions{.width = w, .height = h};
  }
  if (StartsWithAscii(b, 12, "VP8 ") && b.size() >= 30 && b[23] == 0x9D &&
      b[24] == 0x01 && b[25] == 0x2A) {
    const std::uint32_t w = ReadU16LE(b, 26) & 0x3FFFU;
    const std::uint32_t h = ReadU16LE(b, 28) & 0x3FFFU;
    if (w > 0 && h > 0) {
      return ImageDimensions{.width = w, .height = h};
    }
  }
  return std::nullopt;
}

constexpr std::string_view kBase64Alphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int Base64Value(unsigned char c) noexcept {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

}  // namespace

std::optional<std::string> DetectSupportedImageMimeType(
    std::span<const std::uint8_t> bytes) {
  if (bytes.size() >= 4 && bytes[0] == 0xFF && bytes[1] == 0xD8 &&
      bytes[2] == 0xFF) {
    if (bytes[3] == 0xF7) {
      return std::nullopt;  // JPEG-LS unsupported
    }
    return std::string{"image/jpeg"};
  }
  if (bytes.size() >= kPngSig.size() &&
      std::equal(kPngSig.begin(), kPngSig.end(), bytes.begin())) {
    if (IsPng(bytes) && !IsAnimatedPng(bytes)) {
      return std::string{"image/png"};
    }
    return std::nullopt;
  }
  if (StartsWithAscii(bytes, 0, "GIF87a") ||
      StartsWithAscii(bytes, 0, "GIF89a")) {
    return std::string{"image/gif"};
  }
  if (StartsWithAscii(bytes, 0, "RIFF") && StartsWithAscii(bytes, 8, "WEBP")) {
    return std::string{"image/webp"};
  }
  if (StartsWithAscii(bytes, 0, "BM") && IsBmp(bytes)) {
    return std::string{"image/bmp"};
  }
  return std::nullopt;
}

std::optional<ImageDimensions> ParseImageDimensions(
    std::span<const std::uint8_t> bytes, std::string_view mime_type) {
  if (mime_type == "image/png" && bytes.size() >= 24) {
    const std::uint32_t w = ReadU32BE(bytes, 16);
    const std::uint32_t h = ReadU32BE(bytes, 20);
    if (w > 0 && h > 0) {
      return ImageDimensions{.width = w, .height = h};
    }
  } else if (mime_type == "image/gif" && bytes.size() >= 10) {
    const std::uint32_t w = ReadU16LE(bytes, 6);
    const std::uint32_t h = ReadU16LE(bytes, 8);
    if (w > 0 && h > 0) {
      return ImageDimensions{.width = w, .height = h};
    }
  } else if (mime_type == "image/jpeg") {
    return ParseJpegDimensions(bytes);
  } else if (mime_type == "image/webp") {
    return ParseWebpDimensions(bytes);
  } else if (mime_type == "image/bmp" && bytes.size() >= 26) {
    const std::uint32_t dib = ReadU32LE(bytes, 14);
    if (dib == 12) {
      return ImageDimensions{.width = ReadU16LE(bytes, 18),
                             .height = ReadU16LE(bytes, 20)};
    }
    if (dib >= 40) {
      const std::uint32_t raw_w = ReadU32LE(bytes, 18);
      const std::uint32_t raw_h = ReadU32LE(bytes, 22);
      const std::uint32_t abs_w =
          (raw_w & 0x80000000U) != 0U ? (0U - raw_w) : raw_w;
      const std::uint32_t abs_h =
          (raw_h & 0x80000000U) != 0U ? (0U - raw_h) : raw_h;
      if (abs_w > 0 && abs_h > 0) {
        return ImageDimensions{.width = abs_w, .height = abs_h};
      }
    }
  }
  return std::nullopt;
}

std::string Base64Encode(std::span<const std::uint8_t> bytes) {
  std::string out;
  out.reserve(((bytes.size() + 2U) / 3U) * 4U);
  std::size_t i = 0;
  while (i + 3U <= bytes.size()) {
    const std::uint32_t block =
        (static_cast<std::uint32_t>(bytes[i]) << 16U) |
        (static_cast<std::uint32_t>(bytes[i + 1U]) << 8U) |
        static_cast<std::uint32_t>(bytes[i + 2U]);
    out.push_back(kBase64Alphabet[(block >> 18U) & 0x3FU]);
    out.push_back(kBase64Alphabet[(block >> 12U) & 0x3FU]);
    out.push_back(kBase64Alphabet[(block >> 6U) & 0x3FU]);
    out.push_back(kBase64Alphabet[block & 0x3FU]);
    i += 3U;
  }
  const std::size_t rem = bytes.size() - i;
  if (rem == 1U) {
    const std::uint32_t block = static_cast<std::uint32_t>(bytes[i]) << 16U;
    out.push_back(kBase64Alphabet[(block >> 18U) & 0x3FU]);
    out.push_back(kBase64Alphabet[(block >> 12U) & 0x3FU]);
    out.push_back('=');
    out.push_back('=');
  } else if (rem == 2U) {
    const std::uint32_t block =
        (static_cast<std::uint32_t>(bytes[i]) << 16U) |
        (static_cast<std::uint32_t>(bytes[i + 1U]) << 8U);
    out.push_back(kBase64Alphabet[(block >> 18U) & 0x3FU]);
    out.push_back(kBase64Alphabet[(block >> 12U) & 0x3FU]);
    out.push_back(kBase64Alphabet[(block >> 6U) & 0x3FU]);
    out.push_back('=');
  }
  return out;
}

pike::Result<std::string> Base64Decode(std::string_view encoded) {
  std::string cleaned;
  cleaned.reserve(encoded.size());
  for (const char c : encoded) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      continue;
    }
    cleaned.push_back(c);
  }
  if (cleaned.empty() || (cleaned.size() % 4U) != 0U) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "invalid base64 length");
  }
  std::string out;
  out.reserve((cleaned.size() / 4U) * 3U);
  for (std::size_t i = 0; i < cleaned.size(); i += 4U) {
    const bool pad2 = (cleaned[i + 2U] == '=');
    const bool pad3 = (cleaned[i + 3U] == '=');
    if ((pad2 && !pad3) || ((pad2 || pad3) && i + 4U != cleaned.size())) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "invalid base64 padding");
    }
    const int v0 = Base64Value(static_cast<unsigned char>(cleaned[i]));
    const int v1 = Base64Value(static_cast<unsigned char>(cleaned[i + 1U]));
    const int v2 =
        pad2 ? 0 : Base64Value(static_cast<unsigned char>(cleaned[i + 2U]));
    const int v3 =
        pad3 ? 0 : Base64Value(static_cast<unsigned char>(cleaned[i + 3U]));
    if (v0 < 0 || v1 < 0 || v2 < 0 || v3 < 0) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "invalid base64 character");
    }
    const std::uint32_t block = (static_cast<std::uint32_t>(v0) << 18U) |
                                (static_cast<std::uint32_t>(v1) << 12U) |
                                (static_cast<std::uint32_t>(v2) << 6U) |
                                static_cast<std::uint32_t>(v3);
    out.push_back(static_cast<char>((block >> 16U) & 0xFFU));
    if (!pad2) {
      out.push_back(static_cast<char>((block >> 8U) & 0xFFU));
    }
    if (!pad3) {
      out.push_back(static_cast<char>(block & 0xFFU));
    }
  }
  return out;
}

std::string FormatImageReadNote(std::string_view mime_type,
                                std::optional<ImageDimensions> dims,
                                std::size_t byte_size, bool auto_resize_hint) {
  std::string note = "Read image file [";
  note.append(mime_type.data(), mime_type.size());
  note.push_back(']');
  constexpr std::uint32_t kMaxInlineDim = 2000;
  constexpr std::size_t kMaxInlineBytes = std::size_t{4500} * 1024;
  if (dims.has_value()) {
    if (auto_resize_hint &&
        (dims->width > kMaxInlineDim || dims->height > kMaxInlineDim ||
         byte_size > kMaxInlineBytes)) {
      note += std::format(
          "\n[Image dimensions: {}x{} ({} bytes); exceeds {}px/{:.1f}MB "
          "resize hint threshold]",
          dims->width, dims->height, byte_size, kMaxInlineDim,
          static_cast<double>(kMaxInlineBytes) / (1024.0 * 1024.0));
    } else {
      note +=
          std::format("\n[Image dimensions: {}x{}]", dims->width, dims->height);
    }
  }
  return note;
}

pike::Result<std::string> WriteTempOutputFile(std::string_view prefix,
                                              std::string_view extension,
                                              std::string_view data) {
  std::string tmpl = "/tmp/";
  tmpl.append(prefix.data(), prefix.size());
  tmpl += "-XXXXXX";
  tmpl.append(extension.data(), extension.size());
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  const int suffix_len = static_cast<int>(extension.size());
  const int fd = ::mkstemps(buf.data(), suffix_len);
  if (fd < 0) {
    return pike::Fail(
        pike::ErrorCode::kIoError,
        std::string{"cannot create temp file: "} + std::strerror(errno));
  }
  std::size_t written = 0;
  while (written < data.size()) {
    const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int saved = errno;
      ::close(fd);
      (void)::unlink(buf.data());
      return pike::Fail(
          pike::ErrorCode::kIoError,
          std::string{"cannot write temp file: "} + std::strerror(saved));
    }
    written += static_cast<std::size_t>(n);
  }
  ::close(fd);
  return std::string{buf.data()};
}

}  // namespace pike::tools::detail
