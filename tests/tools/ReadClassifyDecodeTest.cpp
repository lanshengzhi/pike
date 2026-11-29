#include "ReadKernel.hpp"
#include "ReadRender.hpp"
#include "ToolsTestHelpers.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace pike::tools::read_kernel;

std::string MustRenderModelView(const ReadOutcome& outcome,
                                const ReadRequest& req) {
  auto rendered = RenderModelView(outcome, req);
  REQUIRE(rendered.has_value());
  return std::move(*rendered);
}

std::string MustRenderStructuredJson(const ReadOutcome& outcome,
                                     const ReadRequest& req) {
  auto rendered = RenderStructuredJson(outcome, req);
  REQUIRE(rendered.has_value());
  return std::move(*rendered);
}

class MemoryByteSource {
 public:
  explicit MemoryByteSource(std::string data, FileIdentity id = {})
      : data_(std::move(data)), identity_(id) {
    identity_.size = data_.size();
  }

  std::expected<FileIdentity, ReadError> Stat() { return identity_; }

  std::expected<std::size_t, ReadError> ReadAt(std::uint64_t offset,
                                               std::span<std::byte> buf) {
    if (offset >= data_.size() || buf.empty()) {
      return std::size_t{0};
    }
    const std::size_t available =
        data_.size() - static_cast<std::size_t>(offset);
    const std::size_t count = std::min(available, buf.size());
    std::memcpy(buf.data(), data_.data() + offset, count);
    return count;
  }

 private:
  std::string data_{};
  FileIdentity identity_{};
};

static_assert(ByteSource<MemoryByteSource>);

struct TestTempDir {
  std::string path{};

  TestTempDir() {
    std::array<char, 48> tmpl = {"/tmp/pike-read-classify-test-XXXXXX"};
    if (char* made = ::mkdtemp(tmpl.data()); made != nullptr) {
      path = made;
    }
  }

  ~TestTempDir() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  }

  TestTempDir(const TestTempDir&) = delete;
  TestTempDir& operator=(const TestTempDir&) = delete;
};

void WriteBytes(const std::string& path, std::string_view bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  REQUIRE(out.good());
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  REQUIRE(out.good());
}

pike::tools::ToolOutcome RunReadViaPipeline(const std::string& workspace,
                                            std::string_view args_json) {
  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline(
      loop, pike::tools::ToolPipeline::Config{.workspace_root = workspace});
  const std::array<pike::tools::ToolCallRequest, 1> calls = {
      pike::tools::ToolCallRequest{
          .id = "call-1",
          .name = "read",
          .arguments = std::string{args_json},
      }};
  auto outcomes = pike::test::ExecuteBatchSync(loop, pipeline, calls);
  REQUIRE(outcomes.size() == 1U);
  return std::move(outcomes[0]);
}

std::string MakePeHeader() {
  // Minimal DOS header ("MZ") with e_lfanew at 0x3C pointing to "PE\0\0" at
  // offset 0x40.
  std::string bytes(0x48U, '\0');
  bytes[0] = 'M';
  bytes[1] = 'Z';
  bytes[0x3C] = static_cast<char>(0x40U);
  bytes[0x40] = 'P';
  bytes[0x41] = 'E';
  bytes[0x42] = '\0';
  bytes[0x43] = '\0';
  return bytes;
}

// Independent RFC 3629 strict UTF-8 validator for test assertions.
bool IsStrictlyValidUtf8(std::string_view text) noexcept {
  std::size_t i = 0;
  while (i < text.size()) {
    const auto b0 = static_cast<std::uint8_t>(text[i]);
    if (b0 <= 0x7FU) {
      ++i;
      continue;
    }
    if (b0 >= 0xC2U && b0 <= 0xDFU) {
      if (i + 1U >= text.size()) {
        return false;
      }
      const auto b1 = static_cast<std::uint8_t>(text[i + 1U]);
      if (b1 < 0x80U || b1 > 0xBFU) {
        return false;
      }
      i += 2U;
      continue;
    }
    if (b0 >= 0xE0U && b0 <= 0xEFU) {
      if (i + 2U >= text.size()) {
        return false;
      }
      const auto b1 = static_cast<std::uint8_t>(text[i + 1U]);
      const auto b2 = static_cast<std::uint8_t>(text[i + 2U]);
      const std::uint8_t lo1 = (b0 == 0xE0U) ? 0xA0U : 0x80U;
      const std::uint8_t hi1 = (b0 == 0xEDU) ? 0x9FU : 0xBFU;
      if (b1 < lo1 || b1 > hi1 || b2 < 0x80U || b2 > 0xBFU) {
        return false;
      }
      i += 3U;
      continue;
    }
    if (b0 >= 0xF0U && b0 <= 0xF4U) {
      if (i + 3U >= text.size()) {
        return false;
      }
      const auto b1 = static_cast<std::uint8_t>(text[i + 1U]);
      const auto b2 = static_cast<std::uint8_t>(text[i + 2U]);
      const auto b3 = static_cast<std::uint8_t>(text[i + 3U]);
      const std::uint8_t lo1 = (b0 == 0xF0U) ? 0x90U : 0x80U;
      const std::uint8_t hi1 = (b0 == 0xF4U) ? 0x8FU : 0xBFU;
      if (b1 < lo1 || b1 > hi1 || b2 < 0x80U || b2 > 0xBFU || b3 < 0x80U ||
          b3 > 0xBFU) {
        return false;
      }
      i += 4U;
      continue;
    }
    return false;
  }
  return true;
}

}  // namespace

TEST_CASE(
    "ReadClassify: known binary formats rejected by magic regardless of "
    "extension") {
  struct MagicCase {
    std::string_view name;
    std::string bytes;
    std::string_view expected_kind;
  };

  const std::vector<MagicCase> cases = {
      {.name = "elf.txt",
       .bytes = std::string("\x7F"
                            "ELF\x02\x01\x01\x00",
                            8U),
       .expected_kind = "elf"},
      {.name = "doc.txt",
       .bytes = "%PDF-1.7\n%clean-ascii\n",
       .expected_kind = "pdf"},
      {.name = "archive.txt",
       .bytes = std::string("PK\x03\x04\x14\x00\x00\x00", 8U),
       .expected_kind = "zip"},
      {.name = "compressed.txt",
       .bytes = std::string("\x1F\x8B\x08\x00\x00\x00\x00\x00", 8U),
       .expected_kind = "gzip"},
      {.name = "zstd.txt",
       .bytes = std::string("\x28\xB5\x2F\xFD\x20\x00\x01\x00", 8U),
       .expected_kind = "zstd"},
      {.name = "xz.txt",
       .bytes = std::string("\xFD"
                            "7zXZ\x00\x00\x01",
                            8U),
       .expected_kind = "xz"},
      {.name = "db.txt",
       .bytes = std::string("SQLite format 3\0\x10\x00", 18U),
       .expected_kind = "sqlite"},
      {.name = "macho64.txt",
       .bytes = std::string("\xCF\xFA\xED\xFE\x07\x00\x00\x01", 8U),
       .expected_kind = "macho"},
      {.name = "macho32be.txt",
       .bytes = std::string("\xFE\xED\xFA\xCE\x00\x00\x00\x07", 8U),
       .expected_kind = "macho"},
      {.name = "machofat.txt",
       .bytes = std::string("\xCA\xFE\xBA\xBE\x00\x00\x00\x02", 8U),
       .expected_kind = "macho"},
      {.name = "pe.txt", .bytes = MakePeHeader(), .expected_kind = "pe"},
      {.name = "module.txt",
       .bytes = std::string("\x00"
                            "asm\x01\x00\x00\x00",
                            8U),
       .expected_kind = "wasm"},
  };

  TestTempDir dir;
  REQUIRE(!dir.path.empty());

  for (const MagicCase& tc : cases) {
    CAPTURE(tc.name);
    MemoryByteSource src{tc.bytes, FileIdentity{.dev = 1, .ino = 1}};
    const auto res =
        ReadFromByteSource(src, "/work/" + std::string{tc.name},
                           ReadRequest{.display_path = std::string{tc.name}});
    REQUIRE(!res.has_value());
    const auto* bin = std::get_if<BinaryFile>(&res.error());
    REQUIRE(bin != nullptr);
    CHECK(bin->size_bytes == tc.bytes.size());
    CHECK(bin->detected_kind == tc.expected_kind);

    const std::string file_path = dir.path + "/" + std::string{tc.name};
    WriteBytes(file_path, tc.bytes);
    const auto outcome = RunReadViaPipeline(
        dir.path, std::string(R"({"path":")") + std::string{tc.name} + "\"}");
    CHECK(outcome.success == false);
    CHECK(outcome.error.code == pike::ErrorCode::kToolExecutionFailed);
    CHECK(outcome.error.message.find(std::string{tc.expected_kind}) !=
          std::string::npos);
  }

  SUBCASE("plain text starting with MZ is not misclassified as PE") {
    const std::string text_mz = "MZ is a plain text note\nsecond line\n";
    WriteBytes(dir.path + "/mz_note.txt", text_mz);
    const auto outcome =
        RunReadViaPipeline(dir.path, R"({"path":"mz_note.txt"})");
    CHECK(outcome.success == true);
    CHECK(outcome.content ==
          "1\xE2\x86\x92"
          "MZ is a plain text note\n2\xE2\x86\x92"
          "second line\n");
  }
}

TEST_CASE(
    "ReadClassify: >10% non-whitespace C0 controls rejected, <=10% and "
    "whitespace pass") {
  auto make_c0_payload = [](std::size_t ctrl_count, std::size_t total_len) {
    std::string data;
    data.reserve(total_len);
    static constexpr std::array<char, 8> kControls = {0x01, 0x02, 0x07, 0x08,
                                                      0x0E, 0x1B, 0x1E, 0x1F};
    for (std::size_t i = 0; i < ctrl_count; ++i) {
      data.push_back(kControls[i % kControls.size()]);
    }
    data.append(total_len - ctrl_count, 'a');
    return data;
  };

  SUBCASE("11% non-whitespace C0 control bytes rejected as BinaryFile") {
    const std::string eleven_pct = make_c0_payload(11U, 100U);
    MemoryByteSource src{eleven_pct, FileIdentity{.dev = 1, .ino = 2}};
    const auto res = ReadFromByteSource(
        src, "/work/ctrl11.txt", ReadRequest{.display_path = "ctrl11.txt"});
    REQUIRE(!res.has_value());
    const auto* bin = std::get_if<BinaryFile>(&res.error());
    REQUIRE(bin != nullptr);
    CHECK(bin->size_bytes == 100U);
    CHECK(bin->detected_kind == "binary");
  }

  SUBCASE("9% and exact 10% non-whitespace C0 control bytes pass as text") {
    for (const std::size_t ctrl_count : {std::size_t{9}, std::size_t{10}}) {
      CAPTURE(ctrl_count);
      const std::string payload = make_c0_payload(ctrl_count, 100U);
      MemoryByteSource src{payload, FileIdentity{.dev = 1, .ino = 3}};
      const auto res = ReadFromByteSource(
          src, "/work/ctrl_ok.txt", ReadRequest{.display_path = "ctrl_ok.txt"});
      REQUIRE(res.has_value());
      const auto* text = std::get_if<TextProjection>(&res->content);
      REQUIRE(text != nullptr);
      CHECK(text->encoding == TextEncoding::kUtf8);
      CHECK(text->lossy == false);
    }
  }

  SUBCASE("whitespace C0 bytes (tab, LF, VT, FF, CR) do not trigger binary") {
    std::string ws(80U, '\t');
    ws += "\n\v\f\rhello\n";
    MemoryByteSource src{ws, FileIdentity{.dev = 1, .ino = 4}};
    const auto res = ReadFromByteSource(src, "/work/ws.txt",
                                        ReadRequest{.display_path = "ws.txt"});
    REQUIRE(res.has_value());
  }
}

TEST_CASE("ReadDecode: streaming UTF-8 lossy DFA replaces invalid sequences") {
  constexpr std::string_view kReplacement = "\xEF\xBF\xBD";

  SUBCASE("legacy Latin-1 bytes decode with U+FFFD and disclose lossy=true") {
    TestTempDir dir;
    REQUIRE(!dir.path.empty());
    // "café\n" in Latin-1: 0xE9 is invalid UTF-8 lead before '\n'.
    const std::string latin1 = "caf\xE9\nline2\n";
    WriteBytes(dir.path + "/latin1.txt", latin1);

    const auto outcome =
        RunReadViaPipeline(dir.path, R"({"path":"latin1.txt"})");
    REQUIRE(outcome.success == true);
    CHECK(IsStrictlyValidUtf8(outcome.content));
    CHECK(outcome.content == std::string("1\xE2\x86\x92"
                                         "caf") +
                                 std::string{kReplacement} +
                                 "\n2\xE2\x86\x92"
                                 "line2\n<read_meta>lossy=true</read_meta>");

    REQUIRE(outcome.structured_json.has_value());
    glz::generic parsed{};
    REQUIRE(!glz::read_json(parsed, *outcome.structured_json));
    CHECK(parsed["encoding"].get_string() == "utf-8");
    CHECK(parsed["lossy"].get_boolean() == true);
  }

  SUBCASE("overlong, surrogate, out-of-range, and truncated UTF-8 replaced") {
    // 1) Overlong '/': C0 AF -> 2x U+FFFD
    // 2) UTF-8 surrogate U+D800: ED A0 80 -> 3x U+FFFD
    // 3) Out-of-range > U+10FFFF: F4 90 80 80 -> 4x U+FFFD
    // 4) Truncated 3-byte sequence at EOF: E2 82 -> 1x U+FFFD
    const std::string bad =
        "a\xC0\xAF"
        "b\xED\xA0\x80"
        "c\xF4\x90\x80\x80"
        "d\xE2\x82";
    MemoryByteSource src{bad, FileIdentity{.dev = 2, .ino = 10}};
    const ReadRequest req{.display_path = "bad.txt"};
    const auto res = ReadFromByteSource(src, "/work/bad.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.lossy == true);
    const std::string mv = MustRenderModelView(*res, req);
    CHECK(IsStrictlyValidUtf8(mv));
    const std::string r{kReplacement};
    CHECK(mv ==
          "1\xE2\x86\x92"
          "a" +
              r + r + "b" + r + r + r + "c" + r + r + r + r + "d" + r +
              "\n<read_meta>lossy=true</read_meta>");
  }

  SUBCASE("valid 4-byte UTF-8 straddling 64 KiB boundary decodes losslessly") {
    // Build lines so a 4-byte emoji (F0 9F 98 80) starts at offset 65534
    // (2 bytes in chunk 0, 2 bytes in chunk 1).
    std::string data;
    data.reserve(kPeekChunkBytes + 32U);
    while (data.size() + 64U < kPeekChunkBytes) {
      data.append(63U, 'x');
      data.push_back('\n');
    }
    const std::size_t pad = (kPeekChunkBytes - 2U) - data.size();
    data.append(pad, 'y');
    data += "\xF0\x9F\x98\x80";  // 😀 split 2+2 across 64 KiB boundary.
    data += "end\n";
    REQUIRE(data.size() > kPeekChunkBytes);

    MemoryByteSource src{data, FileIdentity{.dev = 2, .ino = 11}};
    const ReadRequest req{
        .display_path = "split_ok.txt", .line_offset = 1020, .limit = 20};
    const auto res = ReadFromByteSource(src, "/work/split_ok.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.lossy == false);
    const std::string mv = MustRenderModelView(*res, req);
    CHECK(IsStrictlyValidUtf8(mv));
    CHECK(mv.find("\xF0\x9F\x98\x80"
                  "end\n") != std::string::npos);
    CHECK(mv.find("<read_meta>") == std::string::npos);
  }

  SUBCASE(
      "invalid truncated sequence straddling 64 KiB boundary emits U+FFFD") {
    std::string data;
    data.reserve(kPeekChunkBytes + 16U);
    while (data.size() + 64U < kPeekChunkBytes) {
      data.append(63U, 'x');
      data.push_back('\n');
    }
    const std::size_t pad = (kPeekChunkBytes - 2U) - data.size();
    data.append(pad, 'y');
    // 2 bytes of a 3-byte sequence at 65534..65535, followed by ASCII 'Z' at
    // 65536 -> maximal subpart E2 82 becomes one U+FFFD, then 'Z' preserved.
    data += "\xE2\x82";
    data += "Z\n";

    MemoryByteSource src{data, FileIdentity{.dev = 2, .ino = 12}};
    const ReadRequest req{
        .display_path = "split_bad.txt", .line_offset = 1020, .limit = 20};
    const auto res = ReadFromByteSource(src, "/work/split_bad.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.lossy == true);
    const std::string mv = MustRenderModelView(*res, req);
    CHECK(IsStrictlyValidUtf8(mv));
    CHECK(mv.find(std::string{kReplacement} + "Z\n") != std::string::npos);
    CHECK(mv.find("<read_meta>lossy=true</read_meta>") != std::string::npos);
  }
}

namespace {

std::string EncodeUtf16Units(std::span<const std::uint16_t> units,
                             bool big_endian) {
  std::string bytes;
  bytes.reserve(units.size() * 2U);
  for (const std::uint16_t cu : units) {
    const auto lo = static_cast<char>(cu & 0xFFU);
    const auto hi = static_cast<char>((cu >> 8U) & 0xFFU);
    if (big_endian) {
      bytes.push_back(hi);
      bytes.push_back(lo);
    } else {
      bytes.push_back(lo);
      bytes.push_back(hi);
    }
  }
  return bytes;
}

std::string EncodeAsciiUtf16(std::string_view ascii, bool big_endian,
                             bool with_bom) {
  std::vector<std::uint16_t> units;
  units.reserve(ascii.size() + (with_bom ? 1U : 0U));
  if (with_bom) {
    units.push_back(0xFEFFU);
  }
  for (const char ch : ascii) {
    units.push_back(static_cast<std::uint8_t>(ch));
  }
  return EncodeUtf16Units(units, big_endian);
}

}  // namespace

TEST_CASE(
    "ReadDecode UTF-16: BOM, BOM-less, chunked surrogates, unpaired "
    "surrogates, and pagination") {
  constexpr std::string_view kReplacement = "\xEF\xBF\xBD";

  SUBCASE(
      "UTF-16LE with BOM transcodes CJK+emoji, strips BOM, preserves in raw") {
    TestTempDir dir;
    REQUIRE(!dir.path.empty());
    // BOM + "hi 中 😀\r\nnext\r\n"
    const std::vector<std::uint16_t> units = {
        0xFEFFU, 'h',  'i', ' ', 0x4E2DU, ' ', 0xD83DU, 0xDE00U,
        '\r',    '\n', 'n', 'e', 'x',     't', '\r',    '\n'};
    WriteBytes(dir.path + "/utf16le.txt",
               EncodeUtf16Units(units, /*big_endian=*/false));

    const auto mv_outcome =
        RunReadViaPipeline(dir.path, R"({"path":"utf16le.txt"})");
    REQUIRE(mv_outcome.success == true);
    CHECK(IsStrictlyValidUtf8(mv_outcome.content));
    CHECK(
        mv_outcome.content ==
        "1\xE2\x86\x92"
        "hi \xE4\xB8\xAD \xF0\x9F\x98\x80\n"
        "2\xE2\x86\x92"
        "next\n"
        "<read_meta>encoding=utf-16le bom=true line_endings=crlf</read_meta>");

    REQUIRE(mv_outcome.structured_json.has_value());
    glz::generic parsed{};
    REQUIRE(!glz::read_json(parsed, *mv_outcome.structured_json));
    CHECK(parsed["encoding"].get_string() == "utf-16le");
    CHECK(parsed["bom"].get_boolean() == true);
    CHECK(parsed["line_endings"].get_string() == "crlf");
    CHECK(parsed["lossy"].get_boolean() == false);

    const auto raw_outcome =
        RunReadViaPipeline(dir.path, R"({"path":"utf16le.txt","raw":true})");
    REQUIRE(raw_outcome.success == true);
    CHECK(IsStrictlyValidUtf8(raw_outcome.content));
    CHECK(raw_outcome.content.starts_with(
        "\xEF\xBB\xBF"
        "hi \xE4\xB8\xAD \xF0\x9F\x98\x80\r\nnext\r\n"));
    CHECK(raw_outcome.content.find("\xE2\x86\x92") == std::string::npos);
  }

  SUBCASE("UTF-16BE with BOM transcodes cleanly and discloses encoding+bom") {
    TestTempDir dir;
    REQUIRE(!dir.path.empty());
    const std::vector<std::uint16_t> units = {0xFEFFU, 'B',  'E', ' ',
                                              0x4E2DU, '\n', '2', '\n'};
    WriteBytes(dir.path + "/utf16be.txt",
               EncodeUtf16Units(units, /*big_endian=*/true));

    const auto outcome =
        RunReadViaPipeline(dir.path, R"({"path":"utf16be.txt"})");
    REQUIRE(outcome.success == true);
    CHECK(outcome.content ==
          "1\xE2\x86\x92"
          "BE \xE4\xB8\xAD\n"
          "2\xE2\x86\x92"
          "2\n"
          "<read_meta>encoding=utf-16be bom=true</read_meta>");
  }

  SUBCASE(
      "BOM-less UTF-16LE and UTF-16BE detected via alternating-NUL heuristic") {
    const std::vector<std::uint16_t> mixed_units = {'k', 'e', 'y', '=', 0x4E00U,
                                                    ' ', 'v', 'a', 'l', '\n'};
    {
      MemoryByteSource le_src{
          EncodeUtf16Units(mixed_units, /*big_endian=*/false),
          FileIdentity{.dev = 3, .ino = 1}};
      const ReadRequest req{.display_path = "bomless_le.txt"};
      const auto res = ReadFromByteSource(le_src, "/work/bomless_le.txt", req);
      REQUIRE(res.has_value());
      const auto& text = std::get<TextProjection>(res->content);
      CHECK(text.encoding == TextEncoding::kUtf16Le);
      CHECK(text.has_bom == false);
      CHECK(text.lossy == false);
      CHECK(MustRenderModelView(*res, req) ==
            "1\xE2\x86\x92"
            "key=\xE4\xB8\x80 val\n"
            "<read_meta>encoding=utf-16le</read_meta>");
    }
    {
      MemoryByteSource be_src{
          EncodeAsciiUtf16("hello\nworld\n", /*big_endian=*/true,
                           /*with_bom=*/false),
          FileIdentity{.dev = 3, .ino = 2}};
      const ReadRequest req{.display_path = "bomless_be.txt"};
      const auto res = ReadFromByteSource(be_src, "/work/bomless_be.txt", req);
      REQUIRE(res.has_value());
      const auto& text = std::get<TextProjection>(res->content);
      CHECK(text.encoding == TextEncoding::kUtf16Be);
      CHECK(text.has_bom == false);
      CHECK(MustRenderModelView(*res, req) ==
            "1\xE2\x86\x92"
            "hello\n2\xE2\x86\x92"
            "world\n"
            "<read_meta>encoding=utf-16be</read_meta>");
    }
  }

  SUBCASE(
      "surrogate pair straddling 64 KiB chunk boundary decodes losslessly") {
    for (const bool big_endian : {false, true}) {
      CAPTURE(big_endian);
      // 32,768 UTF-16 code units = 65,536 bytes (exact 64 KiB peek boundary).
      // Place BOM at index 0, lines of ASCII up to index 32,766, then high
      // surrogate at index 32,767 (bytes 65534..65535) and low surrogate at
      // index 32,768 (bytes 65536..65537).
      std::vector<std::uint16_t> units;
      units.reserve(32780U);
      units.push_back(0xFEFFU);
      while (units.size() + 64U < 32767U) {
        for (int i = 0; i < 63; ++i) {
          units.push_back('a');
        }
        units.push_back('\n');
      }
      while (units.size() < 32767U) {
        units.push_back('b');
      }
      units.push_back(0xD83DU);  // High surrogate at end of chunk 0.
      units.push_back(0xDE00U);  // Low surrogate at start of chunk 1.
      units.push_back('!');
      units.push_back('\n');

      MemoryByteSource src{EncodeUtf16Units(units, big_endian),
                           FileIdentity{.dev = 3, .ino = 3}};
      const ReadRequest req{
          .display_path = "split_u16.txt", .line_offset = 510, .limit = 20};
      const auto res = ReadFromByteSource(src, "/work/split_u16.txt", req);
      REQUIRE(res.has_value());
      const auto& text = std::get<TextProjection>(res->content);
      CHECK(text.encoding ==
            (big_endian ? TextEncoding::kUtf16Be : TextEncoding::kUtf16Le));
      CHECK(text.lossy == false);
      const std::string mv = MustRenderModelView(*res, req);
      CHECK(IsStrictlyValidUtf8(mv));
      CHECK(mv.find("\xF0\x9F\x98\x80!\n") != std::string::npos);
    }
  }

  SUBCASE(
      "unpaired surrogates and odd trailing byte emit U+FFFD + lossy=true") {
    // BOM + unpaired high + 'A' + unpaired low + 'B' + unpaired high at EOF
    const std::vector<std::uint16_t> units = {0xFEFFU, 0xD800U, 'A',
                                              0xDC00U, 'B',     0xDBFFU};
    std::string bytes = EncodeUtf16Units(units, /*big_endian=*/false);
    bytes.push_back('x');  // Odd trailing byte at EOF.

    MemoryByteSource src{bytes, FileIdentity{.dev = 3, .ino = 4}};
    const ReadRequest req{.display_path = "broken_u16.txt"};
    const auto res = ReadFromByteSource(src, "/work/broken_u16.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.lossy == true);
    const std::string mv = MustRenderModelView(*res, req);
    CHECK(IsStrictlyValidUtf8(mv));
    const std::string r{kReplacement};
    CHECK(mv ==
          "1\xE2\x86\x92" + r + "A" + r + "B" + r + r +
              "\n<read_meta>encoding=utf-16le bom=true lossy=true</read_meta>");
  }

  SUBCASE("UTF-16 pagination reports exact total_lines across CRLF lines") {
    const std::string u16 =
        EncodeAsciiUtf16("L1\r\nL2\r\nL3\r\nL4\r\nL5\r\n", /*big_endian=*/false,
                         /*with_bom=*/true);
    MemoryByteSource src{u16, FileIdentity{.dev = 3, .ino = 5}};
    const ReadRequest req{
        .display_path = "paged_u16.txt", .line_offset = 1, .limit = 2};
    const auto res = ReadFromByteSource(src, "/work/paged_u16.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(std::holds_alternative<LineLimitReached>(text.stop));
    CHECK(text.total_lines == 5U);
  }

  SUBCASE("BOM-only UTF-8 and UTF-16 files return EmptyFile in default mode") {
    const std::array<std::pair<std::string, TextEncoding>, 3> bom_files = {{
        {"\xEF\xBB\xBF", TextEncoding::kUtf8},
        {"\xFF\xFE", TextEncoding::kUtf16Le},
        {"\xFE\xFF", TextEncoding::kUtf16Be},
    }};
    for (const auto& [bytes, enc] : bom_files) {
      MemoryByteSource src{bytes, FileIdentity{.dev = 3, .ino = 6}};
      const ReadRequest req{.display_path = "bom_only.txt", .raw = false};
      const auto res = ReadFromByteSource(src, "/work/bom_only.txt", req);
      REQUIRE(res.has_value());
      const auto& text = std::get<TextProjection>(res->content);
      CHECK(text.encoding == enc);
      CHECK(text.has_bom == true);
      CHECK(std::holds_alternative<EmptyFile>(text.stop));
      CHECK(text.total_lines == 0U);
      const std::string mv = MustRenderModelView(*res, req);
      CHECK(mv.find("status=empty_file") != std::string::npos);
      CHECK(mv.find("bom=true") != std::string::npos);

      const ReadRequest raw_req{.display_path = "bom_only.txt", .raw = true};
      const auto raw_res =
          ReadFromByteSource(src, "/work/bom_only.txt", raw_req);
      REQUIRE(raw_res.has_value());
      CHECK(MustRenderModelView(*raw_res, raw_req).starts_with("\xEF\xBB\xBF"));

      const ReadRequest neg_req{
          .display_path = "bom_only.txt", .line_offset = -5, .raw = false};
      const auto neg_res =
          ReadFromByteSource(src, "/work/bom_only.txt", neg_req);
      REQUIRE(neg_res.has_value());
      const auto& neg_text = std::get<TextProjection>(neg_res->content);
      CHECK(neg_text.encoding == enc);
      CHECK(neg_text.has_bom == true);
      CHECK(neg_text.bytes_scanned == bytes.size());
      CHECK(std::holds_alternative<EmptyFile>(neg_text.stop));
      CHECK(neg_text.total_lines == 0U);
      const std::string neg_mv = MustRenderModelView(*neg_res, neg_req);
      CHECK(neg_mv.find("status=empty_file") != std::string::npos);
      CHECK(neg_mv.find("bom=true") != std::string::npos);
    }
  }

  SUBCASE("UTF-32LE BOM and embedded UTF-16 NUL code units are rejected") {
    const std::string utf32le(
        "\xFF\xFE\x00\x00"
        "A\x00\x00\x00",
        8U);
    MemoryByteSource src{utf32le, FileIdentity{.dev = 3, .ino = 7}};
    const auto res = ReadFromByteSource(
        src, "/work/utf32.bin", ReadRequest{.display_path = "utf32.bin"});
    REQUIRE(!res.has_value());
    CHECK(std::holds_alternative<BinaryFile>(res.error()));
  }

  SUBCASE("streaming UTF-16 has no whole-file size cap in ToolPipeline") {
    TestTempDir dir;
    REQUIRE(!dir.path.empty());
    // 160 KiB UTF-16LE file (4,000 lines of 20 chars) with max_read_bytes=1024.
    std::string ascii;
    ascii.reserve(80'000U);
    for (int i = 1; i <= 4000; ++i) {
      ascii += "row-";
      ascii += std::to_string(i);
      ascii += "-padding\n";
    }
    const std::string u16 =
        EncodeAsciiUtf16(ascii, /*big_endian=*/false, /*with_bom=*/true);
    REQUIRE(u16.size() > 2U * kPeekChunkBytes);
    WriteBytes(dir.path + "/huge_u16.txt", u16);

    pike::EventLoop loop;
    pike::tools::ToolPipeline pipeline(loop, pike::tools::ToolPipeline::Config{
                                                 .workspace_root = dir.path,
                                                 .max_read_bytes = 1024U,
                                             });
    const std::array<pike::tools::ToolCallRequest, 1> calls = {
        pike::tools::ToolCallRequest{
            .id = "big-u16",
            .name = "read",
            .arguments =
                R"({"path":"huge_u16.txt","line_offset":3999,"limit":5})",
        }};
    auto outcomes = pike::test::ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(outcomes.size() == 1U);
    REQUIRE(outcomes[0].success == true);
    CHECK(outcomes[0].content ==
          "3999\xE2\x86\x92"
          "row-3999-padding\n"
          "4000\xE2\x86\x92"
          "row-4000-padding\n"
          "<read_meta>encoding=utf-16le bom=true</read_meta>");
  }
}

TEST_CASE(
    "ReadTextProject & Render: LineEndings disclosure, BOM handling, and raw "
    "mode") {
  SUBCASE("single-line no-terminator (none) and clean LF omit read_meta") {
    for (const auto& [payload, expected_eol] :
         std::array<std::pair<std::string, std::string_view>, 2>{
             {{"solo", "none"}, {"a\nb\n", "lf"}}}) {
      MemoryByteSource src{payload, FileIdentity{.dev = 4, .ino = 1}};
      const ReadRequest req{.display_path = "clean.txt"};
      const auto res = ReadFromByteSource(src, "/work/clean.txt", req);
      REQUIRE(res.has_value());
      CHECK(MustRenderModelView(*res, req).find("<read_meta>") ==
            std::string::npos);

      glz::generic parsed{};
      REQUIRE(!glz::read_json(parsed, MustRenderStructuredJson(*res, req)));
      CHECK(parsed["line_endings"].get_string() == expected_eol);
      CHECK(parsed["bom"].get_boolean() == false);
      CHECK(parsed["lossy"].get_boolean() == false);
    }
  }

  SUBCASE(
      "CR-only and Mixed line endings disclosed and preserved in raw mode") {
    const std::string cr_only = "one\rtwo\rthree\r";
    {
      MemoryByteSource src{cr_only, FileIdentity{.dev = 4, .ino = 2}};
      const ReadRequest req{.display_path = "mac.txt"};
      const auto res = ReadFromByteSource(src, "/work/mac.txt", req);
      REQUIRE(res.has_value());
      const auto& text = std::get<TextProjection>(res->content);
      CHECK(text.line_endings == LineEndings::kCr);
      CHECK(text.total_lines == 3U);
      CHECK(MustRenderModelView(*res, req) ==
            "1\xE2\x86\x92"
            "one\n2\xE2\x86\x92"
            "two\n3\xE2\x86\x92"
            "three\n"
            "<read_meta>line_endings=cr</read_meta>");

      const ReadRequest raw_req{.display_path = "mac.txt", .raw = true};
      const auto raw_res = ReadFromByteSource(src, "/work/mac.txt", raw_req);
      REQUIRE(raw_res.has_value());
      CHECK(MustRenderModelView(*raw_res, raw_req).starts_with(cr_only));
    }

    const std::string mixed =
        "\xEF\xBB\xBF"
        "a\r\nb\nc\rd";
    {
      MemoryByteSource src{mixed, FileIdentity{.dev = 4, .ino = 3}};
      const ReadRequest req{.display_path = "mixed.txt"};
      const auto res = ReadFromByteSource(src, "/work/mixed.txt", req);
      REQUIRE(res.has_value());
      const auto& text = std::get<TextProjection>(res->content);
      CHECK(text.has_bom == true);
      CHECK(text.line_endings == LineEndings::kMixed);
      CHECK(text.total_lines == 4U);
      CHECK(MustRenderModelView(*res, req) ==
            "1\xE2\x86\x92"
            "a\n2\xE2\x86\x92"
            "b\n3\xE2\x86\x92"
            "c\n4\xE2\x86\x92"
            "d\n"
            "<read_meta>bom=true line_endings=mixed</read_meta>");

      glz::generic parsed{};
      REQUIRE(!glz::read_json(parsed, MustRenderStructuredJson(*res, req)));
      CHECK(parsed["bom"].get_boolean() == true);
      CHECK(parsed["line_endings"].get_string() == "mixed");

      const ReadRequest raw_req{.display_path = "mixed.txt", .raw = true};
      const auto raw_res = ReadFromByteSource(src, "/work/mixed.txt", raw_req);
      REQUIRE(raw_res.has_value());
      CHECK(MustRenderModelView(*raw_res, raw_req).starts_with(mixed));
    }
  }

  SUBCASE("CRLF straddling 64 KiB boundary remains pure crlf, not mixed") {
    std::string data;
    data.reserve(kPeekChunkBytes + 32U);
    while (data.size() + 64U < kPeekChunkBytes) {
      data.append(62U, 'c');
      data += "\r\n";
    }
    const std::size_t pad = (kPeekChunkBytes - 1U) - data.size();
    data.append(pad, 'd');
    data.push_back('\r');  // Byte 65535 (end of chunk 0).
    data.push_back('\n');  // Byte 65536 (start of chunk 1).
    data += "tail\r\n";

    MemoryByteSource src{data, FileIdentity{.dev = 4, .ino = 4}};
    const ReadRequest req{
        .display_path = "split_crlf.txt", .line_offset = 1020, .limit = 20};
    const auto res = ReadFromByteSource(src, "/work/split_crlf.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.line_endings == LineEndings::kCrLf);
    const std::string mv = MustRenderModelView(*res, req);
    CHECK(mv.find("<read_meta>line_endings=crlf</read_meta>") !=
          std::string::npos);
  }
}

namespace {

class ChunkedMemoryByteSource {
 public:
  ChunkedMemoryByteSource(std::string data, std::size_t max_read_size)
      : data_(std::move(data)),
        max_read_size_(std::max<std::size_t>(1U, max_read_size)) {
    identity_.dev = 9;
    identity_.ino = 77;
    identity_.size = data_.size();
  }

  std::expected<FileIdentity, ReadError> Stat() { return identity_; }

  std::expected<std::size_t, ReadError> ReadAt(std::uint64_t offset,
                                               std::span<std::byte> buf) {
    if (offset >= data_.size() || buf.empty()) {
      return std::size_t{0};
    }
    const std::size_t available =
        data_.size() - static_cast<std::size_t>(offset);
    const std::size_t count = std::min({available, buf.size(), max_read_size_});
    std::memcpy(buf.data(), data_.data() + offset, count);
    return count;
  }

 private:
  std::string data_{};
  std::size_t max_read_size_{65536};
  FileIdentity identity_{};
};

static_assert(ByteSource<ChunkedMemoryByteSource>);

std::uint64_t NextRng(std::uint64_t& state) noexcept {
  state += 0x9E3779B97F4A7C15ULL;
  std::uint64_t z = state;
  z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31U);
}

std::string GenerateAdversarialBuffer(std::uint64_t& rng, int mode,
                                      std::size_t len) {
  std::string buf;
  buf.reserve(len + 4U);
  if (mode == 0) {
    // Pure arbitrary bytes 0x00..0xFF.
    for (std::size_t i = 0; i < len; ++i) {
      buf.push_back(static_cast<char>(NextRng(rng) & 0xFFU));
    }
    return buf;
  }
  if (mode == 1) {
    // High-bit-biased non-NUL stream exercising UTF-8 DFA, overlongs,
    // surrogates, BOMs, and mixed line endings.
    if ((NextRng(rng) % 4U) == 0U) {
      buf += "\xEF\xBB\xBF";
    }
    for (std::size_t i = 0; i < len; ++i) {
      const std::uint64_t r = NextRng(rng);
      const std::uint64_t bucket = r % 16U;
      if (bucket < 5U) {
        buf.push_back(static_cast<char>(0x20U + ((r >> 8U) % 95U)));
      } else if (bucket == 5U) {
        buf.push_back(((r >> 8U) & 1U) != 0U ? '\n' : '\r');
      } else {
        buf.push_back(static_cast<char>(0x80U + ((r >> 8U) % 128U)));
      }
    }
    return buf;
  }
  // Mode 2: UTF-16LE / UTF-16BE with BOM + surrogates + random BMP + odd tail.
  const bool big_endian = (NextRng(rng) & 1U) != 0U;
  buf.push_back(big_endian ? static_cast<char>(0xFEU)
                           : static_cast<char>(0xFFU));
  buf.push_back(big_endian ? static_cast<char>(0xFFU)
                           : static_cast<char>(0xFEU));
  const std::size_t units = len / 2U;
  for (std::size_t i = 0; i < units; ++i) {
    const std::uint64_t r = NextRng(rng);
    std::uint16_t cu = 'a';
    switch (r % 6U) {
      case 0:
        cu = static_cast<std::uint16_t>(0x20U + ((r >> 8U) % 95U));
        break;
      case 1:
        cu = ((r >> 8U) & 1U) != 0U ? '\n' : '\r';
        break;
      case 2:
        cu = static_cast<std::uint16_t>(0xD800U + ((r >> 8U) % 0x0400U));
        break;
      case 3:
        cu = static_cast<std::uint16_t>(0xDC00U + ((r >> 8U) % 0x0400U));
        break;
      case 4:
        cu = static_cast<std::uint16_t>(0x4E00U + ((r >> 8U) % 0x0100U));
        break;
      default:
        cu = static_cast<std::uint16_t>(0x0080U + ((r >> 8U) % 0xD700U));
        break;
    }
    const auto lo = static_cast<char>(cu & 0xFFU);
    const auto hi = static_cast<char>((cu >> 8U) & 0xFFU);
    buf.push_back(big_endian ? hi : lo);
    buf.push_back(big_endian ? lo : hi);
  }
  if ((NextRng(rng) % 3U) == 0U) {
    buf.push_back(static_cast<char>(0x41U + (NextRng(rng) % 26U)));
  }
  return buf;
}

}  // namespace

TEST_CASE(
    "ReadDecode Property/Fuzz: ModelView is always strictly valid UTF-8 on "
    "arbitrary bytes") {
  std::uint64_t rng = 0x50494B453430ULL;
  std::size_t succeeded_reads = 0;

  for (int iter = 0; iter < 360; ++iter) {
    const int mode = iter % 3;
    const std::size_t len = static_cast<std::size_t>(NextRng(rng) % 513U);
    const std::string data = GenerateAdversarialBuffer(rng, mode, len);

    // Exercise arbitrary small chunk sizes (including odd sizes) to stress
    // streaming carry across chunk boundaries.
    const std::size_t chunk_sz =
        static_cast<std::size_t>(1U + (NextRng(rng) % 63U));
    ChunkedMemoryByteSource src{data, chunk_sz};

    for (const bool raw : {false, true}) {
      const std::uint64_t max_chars = (iter % 5 == 0) ? 17U : kDefaultMaxChars;
      const ReadRequest req{.display_path = "fuzz.bin",
                            .line_offset = 1,
                            .limit = 64,
                            .max_chars = max_chars,
                            .raw = raw};
      const auto res = ReadFromByteSource(src, "/work/fuzz.bin", req);
      if (!res.has_value()) {
        continue;
      }
      ++succeeded_reads;
      const std::string mv = MustRenderModelView(*res, req);
      REQUIRE(IsStrictlyValidUtf8(mv));
      const std::string structured = MustRenderStructuredJson(*res, req);
      REQUIRE(IsStrictlyValidUtf8(structured));
      glz::generic parsed{};
      REQUIRE(!glz::read_json(parsed, structured));
    }
  }

  // Also test >64 KiB adversarial UTF-8 and UTF-16 buffers with odd read sizes.
  for (const int mode : {1, 2}) {
    const std::string large =
        GenerateAdversarialBuffer(rng, mode, kPeekChunkBytes + 517U);
    ChunkedMemoryByteSource src{large, /*max_read_size=*/16'381U};
    const ReadRequest req{.display_path = "fuzz_large.bin",
                          .line_offset = 1,
                          .limit = 200,
                          .max_chars = 8192U,
                          .raw = false};
    const auto res = ReadFromByteSource(src, "/work/fuzz_large.bin", req);
    REQUIRE(res.has_value());
    ++succeeded_reads;
    const std::string mv = MustRenderModelView(*res, req);
    REQUIRE(IsStrictlyValidUtf8(mv));
    const std::string structured = MustRenderStructuredJson(*res, req);
    REQUIRE(IsStrictlyValidUtf8(structured));
    glz::generic parsed{};
    REQUIRE(!glz::read_json(parsed, structured));
  }

  CHECK(succeeded_reads > 300U);
}
