#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace pike::test {

inline void AppendLE(std::string& o, std::uint32_t v, int bytes) {
  for (int i = 0; i < bytes; ++i)
    o.push_back(static_cast<char>((v >> (8 * i)) & 0xFFU));
}
inline void AppendBE(std::string& o, std::uint32_t v, int bytes) {
  for (int i = bytes - 1; i >= 0; --i)
    o.push_back(static_cast<char>((v >> (8 * i)) & 0xFFU));
}

inline std::string MakeMinimalPng(std::uint32_t w, std::uint32_t h,
                                  std::size_t idat_bytes = 1U,
                                  bool include_idat = true) {
  std::string o;
  o.reserve(57U + idat_bytes);
  o.append("\x89PNG\r\n\x1a\n", 8U);
  AppendBE(o, 13U, 4);
  o.append("IHDR", 4U);
  AppendBE(o, w, 4);
  AppendBE(o, h, 4);
  o.append("\x08\x02\x00\x00\x00", 5U);
  AppendBE(o, 0U, 4);
  if (include_idat) {
    AppendBE(o, static_cast<std::uint32_t>(idat_bytes), 4);
    o.append("IDAT", 4U);
    o.append(idat_bytes, '\x00');
    AppendBE(o, 0U, 4);
  }
  o.append("\x00\x00\x00\x00IEND\xAE\x42\x60\x82", 12U);
  return o;
}

inline std::string MakeMinimalJpeg(std::uint16_t w, std::uint16_t h,
                                   bool include_sos = true) {
  std::string o;
  o.append("\xFF\xD8\xFF\xC0", 4U);
  AppendBE(o, 11U, 2);
  o.push_back('\x08');
  AppendBE(o, h, 2);
  AppendBE(o, w, 2);
  o.append("\x01\x01\x11\x00", 4U);
  if (include_sos) {
    o.append("\xFF\xDA", 2U);
    AppendBE(o, 8U, 2);
    o.append("\x01\x01\x00\x00\x3F\x00\x00", 7U);
  }
  o.append("\xFF\xD9", 2U);
  return o;
}

inline std::string MakeMinimalGif(std::uint16_t w, std::uint16_t h) {
  std::string o;
  o.append("GIF89a", 6U);
  AppendLE(o, w, 2);
  AppendLE(o, h, 2);
  o.append("\x00\x00\x00\x3B", 4U);
  return o;
}

inline void AppendVp8lChunk(std::string& o, std::uint32_t w, std::uint32_t h) {
  o.append("VP8L", 4U);
  AppendLE(o, 5U, 4);
  o.push_back('\x2F');
  AppendLE(o, ((w - 1U) & 0x3FFFU) | (((h - 1U) & 0x3FFFU) << 14U), 4);
  o.push_back('\x00');
}

inline std::string MakeMinimalWebpVp8x(std::uint32_t w, std::uint32_t h,
                                       bool include_bitstream = true) {
  std::string o;
  o.append("RIFF", 4U);
  AppendLE(o, include_bitstream ? 36U : 22U, 4);
  o.append("WEBPVP8X", 8U);
  AppendLE(o, 10U, 4);
  o.append("\x00\x00\x00\x00", 4U);
  AppendLE(o, w - 1U, 3);
  AppendLE(o, h - 1U, 3);
  if (include_bitstream) AppendVp8lChunk(o, w, h);
  return o;
}

inline std::string MakeMinimalWebpVp8l(std::uint32_t w, std::uint32_t h) {
  std::string o;
  o.append("RIFF", 4U);
  AppendLE(o, 18U, 4);
  o.append("WEBP", 4U);
  AppendVp8lChunk(o, w, h);
  return o;
}

inline std::string MakeMinimalWebpVp8(std::uint16_t w, std::uint16_t h) {
  std::string o;
  o.append("RIFF", 4U);
  AppendLE(o, 22U, 4);
  o.append("WEBPVP8 ", 8U);
  AppendLE(o, 10U, 4);
  o.append("\x00\x00\x00\x9D\x01\x2A", 6U);
  AppendLE(o, w, 2);
  AppendLE(o, h, 2);
  return o;
}

inline std::uint32_t PngCrc32(const unsigned char* data,
                              std::size_t len) noexcept {
  std::uint32_t crc = 0xFFFFFFFFU;
  for (std::size_t i = 0U; i < len; ++i) {
    crc ^= data[i];
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc & 1U) != 0U ? ((crc >> 1U) ^ 0xEDB88320U) : (crc >> 1U);
    }
  }
  return crc ^ 0xFFFFFFFFU;
}

inline void AppendPngChunk(std::string& out, const char type[4],
                           std::string_view payload) {
  AppendBE(out, static_cast<std::uint32_t>(payload.size()), 4);
  const std::size_t type_off = out.size();
  out.append(type, 4U);
  out.append(payload.data(), payload.size());
  const std::uint32_t crc =
      PngCrc32(reinterpret_cast<const unsigned char*>(out.data() + type_off),
               4U + payload.size());
  AppendBE(out, crc, 4);
}

// Generates a spec-compliant uncompressed PNG (stored DEFLATE blocks) with
// deterministic RGB or RGBA pixel content for testing without binary fixtures.
inline std::string MakeValidPng(std::uint32_t w, std::uint32_t h,
                                bool rgba = false, bool noisy = false) {
  const std::size_t channels = rgba ? 4U : 3U;
  const std::size_t row_bytes = 1U + static_cast<std::size_t>(w) * channels;
  const std::size_t raw_size = row_bytes * static_cast<std::size_t>(h);

  std::string raw;
  raw.resize(raw_size);
  std::uint32_t rng = 0x12345678U;
  auto next_byte = [&]() noexcept -> unsigned char {
    rng ^= rng << 13U;
    rng ^= rng >> 17U;
    rng ^= rng << 5U;
    return static_cast<unsigned char>(rng & 0xFFU);
  };

  for (std::uint32_t y = 0U; y < h; ++y) {
    const std::size_t row_off = static_cast<std::size_t>(y) * row_bytes;
    raw[row_off] = '\x00';  // Filter type 0 (None)
    for (std::uint32_t x = 0U; x < w; ++x) {
      const std::size_t px =
          row_off + 1U + static_cast<std::size_t>(x) * channels;
      if (noisy) {
        raw[px] = static_cast<char>(next_byte());
        raw[px + 1U] = static_cast<char>(next_byte());
        raw[px + 2U] = static_cast<char>(next_byte());
        if (rgba) {
          raw[px + 3U] = static_cast<char>((x < w / 2U) ? 128U : 255U);
        }
      } else {
        raw[px] = static_cast<char>(w > 1U ? (x * 255U) / (w - 1U) : 200U);
        raw[px + 1U] = static_cast<char>(h > 1U ? (y * 255U) / (h - 1U) : 100U);
        raw[px + 2U] = static_cast<char>(((x + y) * 17U) & 0xFFU);
        if (rgba) {
          raw[px + 3U] = static_cast<char>((x < w / 2U) ? 128U : 255U);
        }
      }
    }
  }

  std::uint32_t s1 = 1U;
  std::uint32_t s2 = 0U;
  for (const char ch : raw) {
    s1 = (s1 + static_cast<unsigned char>(ch)) % 65521U;
    s2 = (s2 + s1) % 65521U;
  }

  std::string zlib;
  zlib.reserve(raw_size + (raw_size / 65535U + 2U) * 5U + 8U);
  zlib.push_back('\x78');
  zlib.push_back('\x01');
  std::size_t pos = 0U;
  while (pos < raw_size) {
    const std::size_t block = std::min<std::size_t>(65535U, raw_size - pos);
    const bool last = (pos + block == raw_size);
    zlib.push_back(last ? '\x01' : '\x00');
    const auto len16 = static_cast<std::uint16_t>(block);
    const auto nlen16 = static_cast<std::uint16_t>(~len16);
    AppendLE(zlib, len16, 2);
    AppendLE(zlib, nlen16, 2);
    zlib.append(raw.data() + pos, block);
    pos += block;
  }
  AppendBE(zlib, (s2 << 16U) | s1, 4);

  std::string ihdr;
  ihdr.reserve(13U);
  AppendBE(ihdr, w, 4);
  AppendBE(ihdr, h, 4);
  ihdr.push_back('\x08');
  ihdr.push_back(rgba ? '\x06' : '\x02');
  ihdr.append("\x00\x00\x00", 3U);

  std::string png;
  png.reserve(zlib.size() + 64U);
  png.append("\x89PNG\r\n\x1A\n", 8U);
  AppendPngChunk(png, "IHDR", ihdr);
  AppendPngChunk(png, "IDAT", zlib);
  AppendPngChunk(png, "IEND", {});
  return png;
}

inline std::string MakeValidBmp24(std::uint32_t w, std::uint32_t h) {
  const std::uint32_t row_stride = ((w * 3U + 3U) / 4U) * 4U;
  const std::uint32_t pixel_bytes = row_stride * h;
  const std::uint32_t file_size = 54U + pixel_bytes;

  std::string bmp;
  bmp.reserve(file_size);
  bmp.append("BM", 2U);
  AppendLE(bmp, file_size, 4);
  AppendLE(bmp, 0U, 4);
  AppendLE(bmp, 54U, 4);
  AppendLE(bmp, 40U, 4);
  AppendLE(bmp, w, 4);
  AppendLE(bmp, h, 4);
  AppendLE(bmp, 1U, 2);
  AppendLE(bmp, 24U, 2);
  AppendLE(bmp, 0U, 4);
  AppendLE(bmp, pixel_bytes, 4);
  AppendLE(bmp, 2835U, 4);
  AppendLE(bmp, 2835U, 4);
  AppendLE(bmp, 0U, 4);
  AppendLE(bmp, 0U, 4);

  for (std::uint32_t y = 0U; y < h; ++y) {
    for (std::uint32_t x = 0U; x < w; ++x) {
      bmp.push_back(static_cast<char>((x * 29U) & 0xFFU));
      bmp.push_back(static_cast<char>((y * 41U) & 0xFFU));
      bmp.push_back(static_cast<char>(((x + y) * 17U) & 0xFFU));
    }
    const std::uint32_t pad = row_stride - w * 3U;
    bmp.append(pad, '\x00');
  }
  return bmp;
}

}  // namespace pike::test
