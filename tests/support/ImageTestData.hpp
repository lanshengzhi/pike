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

}  // namespace pike::test
