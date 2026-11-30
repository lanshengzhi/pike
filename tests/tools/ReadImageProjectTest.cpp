#include "ReadKernel.hpp"
#include "ReadRender.hpp"

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace pike::tools::read_kernel;

void AppendU16LE(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>(value & 0xFFU));
  out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
}

void AppendU16BE(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
  out.push_back(static_cast<char>(value & 0xFFU));
}

void AppendU24LE(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>(value & 0xFFU));
  out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
  out.push_back(static_cast<char>((value >> 16U) & 0xFFU));
}

void AppendU32LE(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>(value & 0xFFU));
  out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
  out.push_back(static_cast<char>((value >> 16U) & 0xFFU));
  out.push_back(static_cast<char>((value >> 24U) & 0xFFU));
}

void AppendU32BE(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>((value >> 24U) & 0xFFU));
  out.push_back(static_cast<char>((value >> 16U) & 0xFFU));
  out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
  out.push_back(static_cast<char>(value & 0xFFU));
}

std::string MakeMinimalPng(std::uint32_t width, std::uint32_t height,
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

std::string MakeMinimalJpeg(std::uint16_t width, std::uint16_t height,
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

std::string MakeMinimalGif(std::uint16_t width, std::uint16_t height) {
  std::string out;
  out.append("GIF89a", 6U);
  AppendU16LE(out, width);
  AppendU16LE(out, height);
  out.append("\x00\x00\x00", 3U);
  out.push_back('\x3B');  // GIF trailer
  return out;
}

std::string MakeMinimalWebpVp8x(std::uint32_t width, std::uint32_t height,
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

std::string MakeMinimalWebpVp8l(std::uint32_t width, std::uint32_t height) {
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

std::string MakeMinimalWebpVp8(std::uint16_t width, std::uint16_t height) {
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

class ScriptedImageSource {
 public:
  ScriptedImageSource(std::string data, FileIdentity initial_id)
      : data_(std::move(data)), identity_(initial_id) {
    identity_.size = data_.size();
  }

  void SetStatSequence(std::vector<FileIdentity> sequence) {
    stat_sequence_ = std::move(sequence);
  }

  void SetDataOnRead(std::size_t read_index, std::string replacement) {
    swap_at_read_ = read_index;
    replacement_data_ = std::move(replacement);
  }

  std::size_t ReadCallCount() const noexcept { return read_calls_; }
  std::uint64_t TotalBytesRead() const noexcept { return total_bytes_read_; }
  std::size_t StatCallCount() const noexcept { return stat_calls_; }

  std::expected<FileIdentity, ReadError> Stat() {
    const std::size_t idx = stat_calls_++;
    if (!stat_sequence_.empty()) {
      return stat_sequence_[std::min(idx, stat_sequence_.size() - 1U)];
    }
    return identity_;
  }

  std::expected<std::size_t, ReadError> ReadAt(std::uint64_t offset,
                                               std::span<std::byte> buf) {
    if (swap_at_read_.has_value() && read_calls_ == *swap_at_read_) {
      data_ = replacement_data_;
    }
    ++read_calls_;
    if (offset >= data_.size() || buf.empty()) {
      return std::size_t{0};
    }
    const std::size_t available =
        data_.size() - static_cast<std::size_t>(offset);
    const std::size_t count = std::min(available, buf.size());
    std::memcpy(buf.data(), data_.data() + offset, count);
    total_bytes_read_ += count;
    return count;
  }

 private:
  std::string data_{};
  FileIdentity identity_{};
  std::vector<FileIdentity> stat_sequence_{};
  std::optional<std::size_t> swap_at_read_{};
  std::string replacement_data_{};
  std::size_t read_calls_{0};
  std::uint64_t total_bytes_read_{0};
  std::size_t stat_calls_{0};
};

static_assert(ByteSource<ScriptedImageSource>);

}  // namespace

TEST_CASE(
    "ReadImageProject: vision gate rejects images when image_input is false "
    "with MIME, dimensions, and byte size") {
  const std::string png = MakeMinimalPng(640U, 480U);
  ScriptedImageSource src{
      png, FileIdentity{.dev = 5, .ino = 101, .size = 0, .mtime_ns = 900}};
  const ReadRequest req{.display_path = "diagram.png"};

  const auto res = ReadFromByteSource(src, "/work/diagram.png", req,
                                      ReadCapabilities{.image_input = false});
  REQUIRE(!res.has_value());
  const auto* err = std::get_if<CapabilityUnsupported>(&res.error());
  REQUIRE(err != nullptr);
  CHECK(err->mime == ImageMime::kPng);
  CHECK(err->width == 640U);
  CHECK(err->height == 480U);
  CHECK(err->size_bytes == png.size());

  const pike::Error rendered = RenderReadError(res.error(), req.display_path);
  CHECK(rendered.code == pike::ErrorCode::kToolExecutionFailed);
  CHECK(rendered.message.find("image/png") != std::string::npos);
  CHECK(rendered.message.find("640x480") != std::string::npos);
  CHECK(rendered.message.find(std::to_string(png.size())) != std::string::npos);

  SUBCASE(
      "JPEG with > 64 KiB APP1/APP2 metadata before SOF0 seeks segment headers "
      "and reports true dimensions without buffering the file") {
    std::string jpg;
    jpg.append("\xFF\xD8", 2U);
    // APP1 segment: length = 65535 (max 16-bit JPEG segment length -> pushes
    // past the initial 64 KiB peek).
    jpg.append("\xFF\xE1", 2U);
    AppendU16BE(jpg, 65535U);
    jpg.append(65533U, '\x00');
    // APP2 segment (e.g. ICC profile): length = 20000.
    jpg.append("\xFF\xE2", 2U);
    AppendU16BE(jpg, 20000U);
    jpg.append(19998U, '\x00');
    // SOF0 with real dimensions 1920x1080.
    jpg.append("\xFF\xC0", 2U);
    AppendU16BE(jpg, 11U);
    jpg.push_back('\x08');
    AppendU16BE(jpg, 1080U);  // height
    AppendU16BE(jpg, 1920U);  // width
    jpg.append("\x01\x01\x11\x00", 4U);
    // Trailing entropy payload so file is well over 100 KiB.
    jpg.append("\xFF\xDA", 2U);
    AppendU16BE(jpg, 6U);
    jpg.append("\x01\x01\x00\x3F", 4U);
    jpg.append(32768U, '\x11');
    jpg.append("\xFF\xD9", 2U);

    ScriptedImageSource jpg_src{
        jpg, FileIdentity{.dev = 5, .ino = 102, .size = 0, .mtime_ns = 901}};
    const ReadRequest jpg_req{.display_path = "exif_heavy.jpg"};
    const auto jpg_res =
        ReadFromByteSource(jpg_src, "/work/exif_heavy.jpg", jpg_req,
                           ReadCapabilities{.image_input = false});
    REQUIRE(!jpg_res.has_value());
    const auto* jpg_err = std::get_if<CapabilityUnsupported>(&jpg_res.error());
    REQUIRE(jpg_err != nullptr);
    CHECK(jpg_err->mime == ImageMime::kJpeg);
    CHECK(jpg_err->width == 1920U);
    CHECK(jpg_err->height == 1080U);
    CHECK(jpg_err->size_bytes == jpg.size());
    // Must seek past APP1/APP2 payloads rather than reading the whole file.
    CHECK(jpg_src.TotalBytesRead() < kPeekChunkBytes + 256U);
  }
}

TEST_CASE(
    "ReadImageProject: valid PNG, JPEG, GIF, and WebP succeed when "
    "image_input is true and emit body-free metadata") {
  const ReadCapabilities vision{.image_input = true};

  SUBCASE("PNG with arbitrary non-image extension uses magic bytes") {
    const std::string png = MakeMinimalPng(320U, 240U);
    ScriptedImageSource src{
        png, FileIdentity{.dev = 11, .ino = 202, .size = 0, .mtime_ns = 1234}};
    const ReadRequest req{.display_path = "misnamed.txt"};

    const auto res = ReadFromByteSource(src, "/work/misnamed.txt", req, vision);
    REQUIRE(res.has_value());
    CHECK(res->canonical_path == "/work/misnamed.txt");
    CHECK(res->identity.dev == 11U);
    CHECK(res->identity.ino == 202U);
    CHECK(res->identity.size == png.size());
    CHECK(res->mutated_during_read == false);

    const auto* img = std::get_if<ImageProjection>(&res->content);
    REQUIRE(img != nullptr);
    CHECK(img->mime == ImageMime::kPng);
    CHECK(img->width == 320U);
    CHECK(img->height == 240U);
    CHECK(img->bytes.size() == png.size());

    const auto mv_res = RenderModelView(*res, req);
    REQUIRE(mv_res.has_value());
    CHECK(*mv_res ==
          std::format("File: misnamed.txt (image/png, 320x240, {} bytes)",
                      png.size()));

    const auto structured_res = RenderStructuredJson(*res, req);
    REQUIRE(structured_res.has_value());
    const std::string& structured = *structured_res;
    glz::generic parsed{};
    REQUIRE(!glz::read_json(parsed, structured));
    REQUIRE(parsed.is_object());
    CHECK(parsed["canonical_path"].get_string() == "/work/misnamed.txt");
    CHECK(parsed["file_kind"].get_string() == "regular");
    CHECK(parsed["file_identity"]["dev"].as<std::uint64_t>() == 11U);
    CHECK(parsed["file_identity"]["ino"].as<std::uint64_t>() == 202U);
    CHECK(parsed["page_hash"].get_string().size() == 16U);
    CHECK(img->page_hash != 0U);
    CHECK(parsed["image_meta"]["mime_type"].get_string() == "image/png");
    CHECK(parsed["image_meta"]["width"].as<std::uint32_t>() == 320U);
    CHECK(parsed["image_meta"]["height"].as<std::uint32_t>() == 240U);
    CHECK(parsed["image_meta"]["byte_size"].as<std::uint64_t>() == png.size());
    CHECK(!parsed.contains("data"));
    CHECK(structured.find("\"data\"") == std::string::npos);
  }

  SUBCASE("JPEG") {
    const std::string jpg = MakeMinimalJpeg(64U, 32U);
    ScriptedImageSource src{jpg, FileIdentity{.dev = 1, .ino = 2}};
    const auto res = ReadFromByteSource(
        src, "/work/p.jpg", ReadRequest{.display_path = "p.jpg"}, vision);
    REQUIRE(res.has_value());
    const auto* img = std::get_if<ImageProjection>(&res->content);
    REQUIRE(img != nullptr);
    CHECK(img->mime == ImageMime::kJpeg);
    CHECK(img->width == 64U);
    CHECK(img->height == 32U);
  }

  SUBCASE("GIF") {
    const std::string gif = MakeMinimalGif(12U, 18U);
    ScriptedImageSource src{gif, FileIdentity{.dev = 1, .ino = 3}};
    const auto res = ReadFromByteSource(
        src, "/work/a.gif", ReadRequest{.display_path = "a.gif"}, vision);
    REQUIRE(res.has_value());
    const auto* img = std::get_if<ImageProjection>(&res->content);
    REQUIRE(img != nullptr);
    CHECK(img->mime == ImageMime::kGif);
    CHECK(img->width == 12U);
    CHECK(img->height == 18U);
  }

  SUBCASE("WebP VP8X") {
    const std::string webp = MakeMinimalWebpVp8x(80U, 45U);
    ScriptedImageSource src{webp, FileIdentity{.dev = 1, .ino = 4}};
    const auto res = ReadFromByteSource(
        src, "/work/b.webp", ReadRequest{.display_path = "b.webp"}, vision);
    REQUIRE(res.has_value());
    const auto* img = std::get_if<ImageProjection>(&res->content);
    REQUIRE(img != nullptr);
    CHECK(img->mime == ImageMime::kWebp);
    CHECK(img->width == 80U);
    CHECK(img->height == 45U);
  }

  SUBCASE("WebP VP8L and VP8") {
    const std::string vp8l = MakeMinimalWebpVp8l(120U, 90U);
    ScriptedImageSource src_l{vp8l, FileIdentity{.dev = 1, .ino = 5}};
    const auto res_l = ReadFromByteSource(
        src_l, "/work/l.webp", ReadRequest{.display_path = "l.webp"}, vision);
    REQUIRE(res_l.has_value());
    const auto& img_l = std::get<ImageProjection>(res_l->content);
    CHECK(img_l.width == 120U);
    CHECK(img_l.height == 90U);

    const std::string vp8 = MakeMinimalWebpVp8(200U, 150U);
    ScriptedImageSource src_v{vp8, FileIdentity{.dev = 1, .ino = 6}};
    const auto res_v = ReadFromByteSource(
        src_v, "/work/v.webp", ReadRequest{.display_path = "v.webp"}, vision);
    REQUIRE(res_v.has_value());
    const auto& img_v = std::get<ImageProjection>(res_v->content);
    CHECK(img_v.width == 200U);
    CHECK(img_v.height == 150U);
  }

  SUBCASE("JPEG with SOS entropy scan and stuffed FF 00 succeeds") {
    std::string jpg;
    jpg.append("\xFF\xD8", 2U);
    jpg.append("\xFF\xC0", 2U);
    AppendU16BE(jpg, 11U);
    jpg.push_back('\x08');
    AppendU16BE(jpg, 16U);
    AppendU16BE(jpg, 24U);
    jpg.append("\x01\x01\x11\x00", 4U);
    jpg.append("\xFF\xDA", 2U);          // SOS
    AppendU16BE(jpg, 6U);                // SOS header length
    jpg.append("\x01\x01\x00\x3F", 4U);  // SOS header payload
    jpg.append("\x12\xFF\x00\x34", 4U);  // Entropy data with stuffed FF 00
    jpg.append("\xFF\xD9", 2U);          // EOI

    ScriptedImageSource src{jpg, FileIdentity{.dev = 1, .ino = 7}};
    const auto res = ReadFromByteSource(
        src, "/work/scan.jpg", ReadRequest{.display_path = "scan.jpg"}, vision);
    REQUIRE(res.has_value());
    const auto& img = std::get<ImageProjection>(res->content);
    CHECK(img.mime == ImageMime::kJpeg);
    CHECK(img.width == 24U);
    CHECK(img.height == 16U);
  }
}

TEST_CASE(
    "ReadImageProject: truncated or structurally malformed images fail with "
    "MalformedImage") {
  const ReadCapabilities vision{.image_input = true};

  SUBCASE("PNG missing IEND trailer") {
    std::string png = MakeMinimalPng(10U, 10U);
    png.resize(png.size() - 12U);  // Strip IEND chunk.
    ScriptedImageSource src{png, FileIdentity{.dev = 1, .ino = 10}};
    const auto res = ReadFromByteSource(
        src, "/work/bad.png", ReadRequest{.display_path = "bad.png"}, vision);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<MalformedImage>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->mime == ImageMime::kPng);
  }

  SUBCASE("PNG with truncated IHDR/chunk") {
    const std::string png{
        "\x89PNG\r\n\x1a\n"
        "\x00\x00\x00\x0dIHDR"
        "\x00\x00\x00\x04\x00\x00\x00\x02\x08\x02\x00\x00\x00",
        29};
    ScriptedImageSource src{png, FileIdentity{.dev = 1, .ino = 11}};
    const auto res =
        ReadFromByteSource(src, "/work/trunc.png",
                           ReadRequest{.display_path = "trunc.png"}, vision);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<MalformedImage>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->mime == ImageMime::kPng);
  }

  SUBCASE("JPEG missing EOI trailer") {
    std::string jpg = MakeMinimalJpeg(16U, 12U);
    jpg.resize(jpg.size() - 2U);  // Strip FF D9.
    ScriptedImageSource src{jpg, FileIdentity{.dev = 1, .ino = 12}};
    const auto res = ReadFromByteSource(
        src, "/work/bad.jpg", ReadRequest{.display_path = "bad.jpg"}, vision);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<MalformedImage>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->mime == ImageMime::kJpeg);
  }

  SUBCASE("JPEG missing SOF header") {
    const std::string jpg{"\xFF\xD8\xFF\xD9", 4U};
    ScriptedImageSource src{jpg, FileIdentity{.dev = 1, .ino = 13}};
    const auto res =
        ReadFromByteSource(src, "/work/nosof.jpg",
                           ReadRequest{.display_path = "nosof.jpg"}, vision);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<MalformedImage>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->mime == ImageMime::kJpeg);
  }

  SUBCASE("GIF missing 0x3B trailer") {
    std::string gif = MakeMinimalGif(5U, 7U);
    gif.pop_back();  // Strip 0x3B.
    ScriptedImageSource src{gif, FileIdentity{.dev = 1, .ino = 14}};
    const auto res = ReadFromByteSource(
        src, "/work/bad.gif", ReadRequest{.display_path = "bad.gif"}, vision);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<MalformedImage>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->mime == ImageMime::kGif);
  }

  SUBCASE("PNG missing IDAT image data") {
    const std::string png =
        MakeMinimalPng(10U, 10U, 0U, /*include_idat=*/false);
    ScriptedImageSource src{png, FileIdentity{.dev = 1, .ino = 109}};
    const auto res =
        ReadFromByteSource(src, "/work/noidat.png",
                           ReadRequest{.display_path = "noidat.png"}, vision);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<MalformedImage>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->mime == ImageMime::kPng);
  }

  SUBCASE("JPEG missing SOS scan data") {
    const std::string jpg = MakeMinimalJpeg(16U, 12U, /*include_sos=*/false);
    ScriptedImageSource src{jpg, FileIdentity{.dev = 1, .ino = 110}};
    const auto res =
        ReadFromByteSource(src, "/work/nosos.jpg",
                           ReadRequest{.display_path = "nosos.jpg"}, vision);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<MalformedImage>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->mime == ImageMime::kJpeg);
  }

  SUBCASE("WebP VP8X without image bitstream chunk") {
    const std::string webp =
        MakeMinimalWebpVp8x(20U, 10U, /*include_bitstream=*/false);
    ScriptedImageSource src{webp, FileIdentity{.dev = 1, .ino = 111}};
    const auto res = ReadFromByteSource(
        src, "/work/vp8x_only.webp",
        ReadRequest{.display_path = "vp8x_only.webp"}, vision);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<MalformedImage>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->mime == ImageMime::kWebp);
  }

  SUBCASE("WebP with mismatched RIFF container length") {
    std::string webp = MakeMinimalWebpVp8x(20U, 10U);
    webp[4] = 40;  // Claim 40 bytes instead of 22.
    ScriptedImageSource src{webp, FileIdentity{.dev = 1, .ino = 15}};
    const auto res = ReadFromByteSource(
        src, "/work/bad.webp", ReadRequest{.display_path = "bad.webp"}, vision);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<MalformedImage>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->mime == ImageMime::kWebp);
  }

  SUBCASE("BMP is classified as BinaryFile rather than an image") {
    std::string bmp(58U, '\0');
    bmp[0] = 'B';
    bmp[1] = 'M';
    bmp[2] = 58;
    bmp[10] = 54;
    bmp[14] = 40;
    bmp[18] = 2;
    bmp[22] = 3;
    bmp[26] = 1;
    bmp[28] = 24;
    ScriptedImageSource src{bmp, FileIdentity{.dev = 1, .ino = 16}};
    const auto res = ReadFromByteSource(
        src, "/work/icon.bmp", ReadRequest{.display_path = "icon.bmp"}, vision);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<BinaryFile>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->size_bytes == 58U);
  }
}

TEST_CASE(
    "ReadImageProject: 3.75 MiB and 8000 px caps, resize hints, and "
    "ImageProcessor hook") {
  const ReadCapabilities vision{.image_input = true};

  SUBCASE("image at exact 3.75 MiB succeeds") {
    const std::string png = MakeMinimalPng(
        100U, 100U, static_cast<std::size_t>(kMaxImageBytes) - 57U);
    REQUIRE(png.size() == kMaxImageBytes);
    ScriptedImageSource src{png, FileIdentity{.dev = 2, .ino = 1}};
    const auto res =
        ReadFromByteSource(src, "/work/exact.png",
                           ReadRequest{.display_path = "exact.png"}, vision);
    REQUIRE(res.has_value());
    const auto& img = std::get<ImageProjection>(res->content);
    CHECK(img.bytes.size() == kMaxImageBytes);
  }

  SUBCASE("image at 3.75 MiB + 1 fails with ImageTooLarge and resize hint") {
    const std::string png = MakeMinimalPng(
        100U, 100U, static_cast<std::size_t>(kMaxImageBytes) + 1U - 57U);
    REQUIRE(png.size() == kMaxImageBytes + 1U);
    ScriptedImageSource src{png, FileIdentity{.dev = 2, .ino = 2}};
    const auto res = ReadFromByteSource(
        src, "/work/over.png", ReadRequest{.display_path = "over.png"}, vision);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<ImageTooLarge>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->mime == ImageMime::kPng);
    CHECK(err->width == 100U);
    CHECK(err->height == 100U);
    CHECK(err->size_bytes == kMaxImageBytes + 1U);
    CHECK(err->resize_hint.find("magick") != std::string::npos);
    CHECK(err->resize_hint.find("ffmpeg") != std::string::npos);
    CHECK(err->resize_hint.find("over.png") != std::string::npos);
  }

  SUBCASE("image at exact 8000x8000 px succeeds") {
    const std::string png = MakeMinimalPng(8000U, 8000U);
    ScriptedImageSource src{png, FileIdentity{.dev = 2, .ino = 3}};
    const auto res =
        ReadFromByteSource(src, "/work/maxdim.png",
                           ReadRequest{.display_path = "maxdim.png"}, vision);
    REQUIRE(res.has_value());
    const auto& img = std::get<ImageProjection>(res->content);
    CHECK(img.width == 8000U);
    CHECK(img.height == 8000U);
  }

  SUBCASE("image at 8001 px fails with ImageTooLarge and resize hint") {
    const std::string png = MakeMinimalPng(8001U, 200U);
    ScriptedImageSource src{png, FileIdentity{.dev = 2, .ino = 4}};
    const auto res = ReadFromByteSource(
        src, "/work/wide.png", ReadRequest{.display_path = "wide.png"}, vision);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<ImageTooLarge>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->width == 8001U);
    CHECK(err->height == 200U);
    CHECK(err->resize_hint.find("magick") != std::string::npos);
  }

  SUBCASE("injected stub ImageProcessor scales oversized image within bounds") {
    const std::string huge_png = MakeMinimalPng(9000U, 4500U);
    ScriptedImageSource src{huge_png, FileIdentity{.dev = 2, .ino = 5}};

    bool processor_called = false;
    ReadCapabilities caps{
        .image_input = true,
        .image_processor = [&processor_called](ImageProjection input,
                                               std::uint64_t max_bytes,
                                               std::uint32_t max_dim)
            -> std::expected<ImageProjection, ReadError> {
          processor_called = true;
          CHECK(input.width == 9000U);
          CHECK(input.height == 4500U);
          CHECK(max_bytes == kMaxImageBytes);
          CHECK(max_dim == kMaxImageDimension);
          const std::string scaled = MakeMinimalPng(2000U, 1000U);
          std::vector<std::byte> out_bytes(scaled.size());
          std::memcpy(out_bytes.data(), scaled.data(), scaled.size());
          return ImageProjection{
              .mime = ImageMime::kPng,
              .width = 2000U,
              .height = 1000U,
              .bytes = std::move(out_bytes),
          };
        },
    };

    const auto res = ReadFromByteSource(
        src, "/work/wide.png", ReadRequest{.display_path = "wide.png"}, caps);
    REQUIRE(processor_called);
    REQUIRE(res.has_value());
    const auto& img = std::get<ImageProjection>(res->content);
    CHECK(img.width == 2000U);
    CHECK(img.height == 1000U);
  }

  SUBCASE(
      "injected stub ImageProcessor scales 3.75 MiB + 1 byte image within "
      "bounds") {
    const std::string big_png = MakeMinimalPng(
        400U, 300U, static_cast<std::size_t>(kMaxImageBytes) + 1U - 57U);
    REQUIRE(big_png.size() == kMaxImageBytes + 1U);
    ScriptedImageSource src{big_png, FileIdentity{.dev = 2, .ino = 6}};

    ReadCapabilities caps{
        .image_input = true,
        .image_processor = [](ImageProjection /*input*/,
                              std::uint64_t /*max_bytes*/,
                              std::uint32_t /*max_dim*/)
            -> std::expected<ImageProjection, ReadError> {
          const std::string compact = MakeMinimalPng(400U, 300U);
          std::vector<std::byte> out_bytes(compact.size());
          std::memcpy(out_bytes.data(), compact.data(), compact.size());
          return ImageProjection{
              .mime = ImageMime::kPng,
              .width = 400U,
              .height = 300U,
              .bytes = std::move(out_bytes),
          };
        },
    };

    const auto res = ReadFromByteSource(
        src, "/work/over.png", ReadRequest{.display_path = "over.png"}, caps);
    REQUIRE(res.has_value());
    const auto& img = std::get<ImageProjection>(res->content);
    CHECK(img.bytes.size() < kMaxImageBytes);
    CHECK(img.width == 400U);
    CHECK(img.height == 300U);
  }

  SUBCASE(
      "> 32 MiB valid image invokes ImageProcessor instead of pre-read bypass "
      "and reports accurate dims without processor") {
    constexpr std::size_t kOver32MiB = std::size_t{33} * 1024U * 1024U;
    const std::string giant_png = MakeMinimalPng(1280U, 720U, kOver32MiB - 57U);
    REQUIRE(giant_png.size() == kOver32MiB);

    bool processor_called = false;
    ReadCapabilities caps{
        .image_input = true,
        .image_processor = [&processor_called, kOver32MiB](
                               ImageProjection input,
                               std::uint64_t /*max_bytes*/,
                               std::uint32_t /*max_dim*/)
            -> std::expected<ImageProjection, ReadError> {
          processor_called = true;
          CHECK(input.width == 1280U);
          CHECK(input.height == 720U);
          CHECK(input.bytes.size() == kOver32MiB);
          const std::string compact = MakeMinimalPng(640U, 360U);
          std::vector<std::byte> out_bytes(compact.size());
          std::memcpy(out_bytes.data(), compact.data(), compact.size());
          return ImageProjection{
              .mime = ImageMime::kPng,
              .width = 640U,
              .height = 360U,
              .bytes = std::move(out_bytes),
          };
        },
    };

    ScriptedImageSource src_proc{giant_png, FileIdentity{.dev = 2, .ino = 7}};
    const auto ok_res =
        ReadFromByteSource(src_proc, "/work/giant.png",
                           ReadRequest{.display_path = "giant.png"}, caps);
    REQUIRE(processor_called);
    REQUIRE(ok_res.has_value());
    const auto& img = std::get<ImageProjection>(ok_res->content);
    CHECK(img.width == 640U);
    CHECK(img.height == 360U);

    // Without ImageProcessor, returns ImageTooLarge with accurate dimensions.
    ScriptedImageSource src_no_proc{giant_png,
                                    FileIdentity{.dev = 2, .ino = 8}};
    const auto large_res =
        ReadFromByteSource(src_no_proc, "/work/giant.png",
                           ReadRequest{.display_path = "giant.png"}, vision);
    REQUIRE(!large_res.has_value());
    const auto* large_err = std::get_if<ImageTooLarge>(&large_res.error());
    REQUIRE(large_err != nullptr);
    CHECK(large_err->width == 1280U);
    CHECK(large_err->height == 720U);
    CHECK(large_err->size_bytes == kOver32MiB);
  }

  SUBCASE(
      "> 32 MiB corrupt image fails with MalformedImage not ImageTooLarge") {
    constexpr std::size_t kOver32MiB = std::size_t{33} * 1024U * 1024U;
    std::string corrupt_png = MakeMinimalPng(100U, 100U, kOver32MiB - 57U);
    // Strip the 12-byte IEND trailer to corrupt the > 32 MiB PNG.
    corrupt_png.resize(corrupt_png.size() - 12U);
    REQUIRE(corrupt_png.size() > std::size_t{32} * 1024U * 1024U);

    ScriptedImageSource src{corrupt_png, FileIdentity{.dev = 2, .ino = 9}};
    const auto res = ReadFromByteSource(
        src, "/work/corrupt_giant.png",
        ReadRequest{.display_path = "corrupt_giant.png"}, vision);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<MalformedImage>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->mime == ImageMime::kPng);
  }
}

TEST_CASE(
    "ReadImageProject: concurrent mutation retries once and fails on double "
    "mutation") {
  const ReadCapabilities vision{.image_input = true};

  SUBCASE("single mid-read mutation retries from offset 0 and succeeds") {
    const std::string png_v1 = MakeMinimalPng(10U, 10U);
    const std::string png_v2 = MakeMinimalPng(32U, 24U);
    const FileIdentity id_v1{
        .dev = 7, .ino = 70, .size = png_v1.size(), .mtime_ns = 100};
    const FileIdentity id_v2{
        .dev = 7, .ino = 70, .size = png_v2.size(), .mtime_ns = 200};

    ScriptedImageSource src{png_v1, id_v1};
    // Stat 0 (initial): id_v1.
    // Stat 1 (post attempt 0): id_v2 (mismatch -> triggers retry).
    // Stat 2 (post attempt 1): id_v2 (stable -> succeeds!).
    src.SetStatSequence({id_v1, id_v2, id_v2});
    // Swap file bytes right after the initial peek reads complete (attempt 1).
    src.SetDataOnRead(2U, png_v2);

    const auto res = ReadFromByteSource(
        src, "/work/live.png", ReadRequest{.display_path = "live.png"}, vision);
    REQUIRE(res.has_value());
    CHECK(res->identity == id_v2);
    CHECK(res->mutated_during_read == false);
    const auto& img = std::get<ImageProjection>(res->content);
    CHECK(img.width == 32U);
    CHECK(img.height == 24U);
    CHECK(src.StatCallCount() == 3U);
  }

  SUBCASE("double mid-read mutation fails with ImageMutatedDuringRead") {
    const std::string png = MakeMinimalPng(10U, 10U);
    const FileIdentity id_v1{
        .dev = 7, .ino = 71, .size = png.size(), .mtime_ns = 100};
    const FileIdentity id_v2{
        .dev = 7, .ino = 71, .size = png.size(), .mtime_ns = 200};
    const FileIdentity id_v3{
        .dev = 7, .ino = 71, .size = png.size(), .mtime_ns = 300};

    ScriptedImageSource src{png, id_v1};
    // Stat 0: id_v1 -> Stat 1: id_v2 (retry) -> Stat 2: id_v3 (mutated twice).
    src.SetStatSequence({id_v1, id_v2, id_v3});

    const auto res =
        ReadFromByteSource(src, "/work/churn.png",
                           ReadRequest{.display_path = "churn.png"}, vision);
    REQUIRE(!res.has_value());
    CHECK(std::holds_alternative<ImageMutatedDuringRead>(res.error()));
    CHECK(src.StatCallCount() == 3U);
  }

  SUBCASE("StopCheck cancels multi-chunk image reads cleanly") {
    const std::string big_png = MakeMinimalPng(64U, 64U, 200U * 1024U);
    ScriptedImageSource src{big_png, FileIdentity{.dev = 7, .ino = 72}};

    const auto res = ReadFromByteSource(
        src, "/work/big.png", ReadRequest{.display_path = "big.png"}, vision,
        [&src]() { return src.ReadCallCount() >= 2U; });
    REQUIRE(!res.has_value());
    CHECK(std::holds_alternative<Cancelled>(res.error()));
    CHECK(src.ReadCallCount() == 2U);
  }
}
