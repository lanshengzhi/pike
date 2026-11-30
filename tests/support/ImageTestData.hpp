#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace pike::test {

inline void AppendU16LE(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>(value & 0xFFU));
  out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
}

inline void AppendU16BE(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
  out.push_back(static_cast<char>(value & 0xFFU));
}

inline void AppendU24LE(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>(value & 0xFFU));
  out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
  out.push_back(static_cast<char>((value >> 16U) & 0xFFU));
}

inline void AppendU32LE(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>(value & 0xFFU));
  out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
  out.push_back(static_cast<char>((value >> 16U) & 0xFFU));
  out.push_back(static_cast<char>((value >> 24U) & 0xFFU));
}

inline void AppendU32BE(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>((value >> 24U) & 0xFFU));
  out.push_back(static_cast<char>((value >> 16U) & 0xFFU));
  out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
  out.push_back(static_cast<char>(value & 0xFFU));
}

inline std::string MakeMinimalPng(std::uint32_t width, std::uint32_t height,
                                  std::size_t idat_payload_bytes = 1U,
                                  bool include_idat = true) {
  std::string out;
  out.reserve(57U + idat_payload_bytes);
  out.append("\x89PNG\r\n\x1a\n", 8U);
  AppendU32BE(out, 13U);
  out.append("IHDR", 4U);
  AppendU32BE(out, width);
  AppendU32BE(out, height);
  out.append("\x08\x02\x00\x00\x00", 5U);
  AppendU32BE(out, 0U);  // IHDR CRC placeholder.
  if (include_idat) {
    AppendU32BE(out, static_cast<std::uint32_t>(idat_payload_bytes));
    out.append("IDAT", 4U);
    out.append(idat_payload_bytes, '\x00');
    AppendU32BE(out, 0U);  // IDAT CRC placeholder.
  }
  out.append("\x00\x00\x00\x00IEND\xAE\x42\x60\x82", 12U);
  return out;
}

inline std::string MakeMinimalJpeg(std::uint16_t width, std::uint16_t height,
                                   bool include_sos = true) {
  std::string out;
  out.append("\xFF\xD8", 2U);          // SOI
  out.append("\xFF\xC0", 2U);          // SOF0
  AppendU16BE(out, 11U);               // segment length
  out.push_back('\x08');               // precision
  AppendU16BE(out, height);            // height
  AppendU16BE(out, width);             // width
  out.append("\x01\x01\x11\x00", 4U);  // 1 component
  if (include_sos) {
    out.append("\xFF\xDA", 2U);  // SOS
    AppendU16BE(out, 8U);        // SOS header length
    out.append("\x01\x01\x00\x00\x3F\x00", 6U);
    out.push_back('\x00');  // entropy-coded scan byte
  }
  out.append("\xFF\xD9", 2U);  // EOI
  return out;
}

inline std::string MakeMinimalGif(std::uint16_t width, std::uint16_t height) {
  std::string out;
  out.append("GIF89a", 6U);
  AppendU16LE(out, width);
  AppendU16LE(out, height);
  out.append("\x00\x00\x00", 3U);
  out.push_back('\x3B');  // GIF trailer
  return out;
}

inline std::string MakeMinimalWebpVp8x(std::uint32_t width,
                                       std::uint32_t height,
                                       bool include_bitstream = true) {
  std::string out;
  out.append("RIFF", 4U);
  AppendU32LE(out, include_bitstream ? 36U : 22U);
  out.append("WEBP", 4U);
  out.append("VP8X", 4U);
  AppendU32LE(out, 10U);
  out.append("\x00\x00\x00\x00", 4U);
  AppendU24LE(out, width - 1U);
  AppendU24LE(out, height - 1U);
  if (include_bitstream) {
    out.append("VP8L", 4U);
    AppendU32LE(out, 5U);
    out.push_back('\x2F');
    const std::uint32_t bits =
        ((width - 1U) & 0x3FFFU) | (((height - 1U) & 0x3FFFU) << 14U);
    AppendU32LE(out, bits);
    out.push_back('\x00');  // RIFF odd-size pad byte
  }
  return out;
}

inline std::string MakeMinimalWebpVp8l(std::uint32_t width,
                                       std::uint32_t height) {
  std::string out;
  out.append("RIFF", 4U);
  AppendU32LE(out, 18U);  // total size (26) - 8 (chunk_size=5 + 1 pad byte)
  out.append("WEBP", 4U);
  out.append("VP8L", 4U);
  AppendU32LE(out, 5U);
  out.push_back('\x2F');
  const std::uint32_t bits =
      ((width - 1U) & 0x3FFFU) | (((height - 1U) & 0x3FFFU) << 14U);
  AppendU32LE(out, bits);
  out.push_back('\x00');  // RIFF odd-size pad byte
  return out;
}

inline std::string MakeMinimalWebpVp8(std::uint16_t width,
                                      std::uint16_t height) {
  std::string out;
  out.append("RIFF", 4U);
  AppendU32LE(out, 22U);  // total size (30) - 8
  out.append("WEBP", 4U);
  out.append("VP8 ", 4U);
  AppendU32LE(out, 10U);
  out.append("\x00\x00\x00", 3U);  // frame tag
  out.append("\x9D\x01\x2A", 3U);  // VP8 keyframe start code
  AppendU16LE(out, width);
  AppendU16LE(out, height);
  return out;
}

}  // namespace pike::test
