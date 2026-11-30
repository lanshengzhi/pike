#include "ImageTestData.hpp"
#include "ReadKernel.hpp"
#include "TestUtils.hpp"
#include "ToolsTestHelpers.hpp"

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace read_kernel = pike::tools::read_kernel;

using pike::test::MakeMinimalGif;
using pike::test::MakeMinimalJpeg;
using pike::test::MakeMinimalPng;
using pike::test::MakeMinimalWebpVp8;
using pike::test::MakeMinimalWebpVp8l;
using pike::test::MakeMinimalWebpVp8x;
using pike::test::TempDir;
using pike::test::WriteFile;
using pike::tools::ToolBatchContext;
using pike::tools::ToolCallRequest;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;

struct ReadFixture {
  pike::EventLoop loop;
  TempDir workspace;
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  std::string Path(std::string_view rel) const {
    return workspace.Path() + "/" + std::string{rel};
  }

  ToolOutcome Read(std::string args, ToolBatchContext ctx = {}) {
    const std::vector<ToolCallRequest> calls{
        ToolCallRequest{
            .id = "r", .name = "read", .arguments = std::move(args)},
    };
    const auto outcomes =
        pike::test::ExecuteBatchSync(loop, pipeline, calls, std::move(ctx));
    REQUIRE(outcomes.size() == 1);
    return outcomes[0];
  }
};

std::string EncodeUtf16(std::u16string_view units, bool big_endian,
                        bool with_bom) {
  std::string out;
  auto emit = [&](std::uint16_t u) {
    if (big_endian) {
      out.push_back(static_cast<char>((u >> 8U) & 0xFFU));
      out.push_back(static_cast<char>(u & 0xFFU));
    } else {
      out.push_back(static_cast<char>(u & 0xFFU));
      out.push_back(static_cast<char>((u >> 8U) & 0xFFU));
    }
  };
  if (with_bom) {
    emit(0xFEFFU);
  }
  for (const char16_t u : units) {
    emit(static_cast<std::uint16_t>(u));
  }
  return out;
}

class ScriptedByteSource {
 public:
  explicit ScriptedByteSource(std::string data,
                              read_kernel::FileIdentity id = {})
      : data_(std::move(data)), id_(id) {
    id_.size = data_.size();
  }

  void MutateAfter(std::size_t reads, read_kernel::FileIdentity next_id) {
    mutate_after_ = reads;
    mutated_id_ = next_id;
  }

  std::size_t Reads() const noexcept { return reads_; }

  std::expected<read_kernel::FileIdentity, read_kernel::ReadError> Stat() {
    if (mutate_after_.has_value() && reads_ >= *mutate_after_) {
      return mutated_id_;
    }
    return id_;
  }

  std::expected<std::size_t, read_kernel::ReadError> ReadAt(
      std::uint64_t offset, std::span<std::byte> buf) {
    ++reads_;
    if (offset >= data_.size() || buf.empty()) {
      return std::size_t{0};
    }
    const std::size_t n =
        std::min(data_.size() - static_cast<std::size_t>(offset), buf.size());
    std::memcpy(buf.data(), data_.data() + offset, n);
    return n;
  }

 private:
  std::string data_{};
  read_kernel::FileIdentity id_{};
  std::optional<std::size_t> mutate_after_{};
  read_kernel::FileIdentity mutated_id_{};
  std::size_t reads_{0};
};

}  // namespace

TEST_CASE("ReadTool: pagination, normalization, empty files, and past-EOF") {
  ReadFixture f;
  WriteFile(f.Path("notes.txt"), "alpha\nbeta\ngamma\ndelta\n");
  WriteFile(f.Path("bare.txt"), "one\ntwo");
  WriteFile(f.Path("empty.txt"), "");
  WriteFile(f.Path("bom_only.txt"), "\xEF\xBB\xBF");

  SUBCASE("full read, offset, limit, body-free structured_json, and bare EOF") {
    const ToolOutcome full =
        f.Read(R"({"path":"  notes.txt  ","offset":0,"limit":0})");
    REQUIRE(full.success);
    CHECK(full.content ==
          "File: notes.txt (lines 1-4 of 4)\n"
          "1\xE2\x86\x92"
          "alpha\n2\xE2\x86\x92"
          "beta\n"
          "3\xE2\x86\x92gamma\n4\xE2\x86\x92"
          "delta\n");
    CHECK(full.content.find("[Note:") == std::string::npos);
    REQUIRE(full.structured_json.has_value());
    CHECK(full.structured_json->find("\"file_identity\"") != std::string::npos);
    CHECK(full.structured_json->find("\"page_hash\"") != std::string::npos);
    CHECK(full.structured_json->find("\"page_stop\":\"end_of_file\"") !=
          std::string::npos);
    CHECK(full.structured_json->find("alpha") == std::string::npos);

    const ToolOutcome page =
        f.Read(R"({"path":"notes.txt","offset":2,"limit":2})");
    REQUIRE(page.success);
    CHECK(page.content ==
          "File: notes.txt (lines 2-3 of 4, truncated)\n"
          "2\xE2\x86\x92"
          "beta\n3\xE2\x86\x92gamma\n"
          "[Line limit reached. Continue with offset=4, limit=2.]");
    REQUIRE(page.structured_json.has_value());
    CHECK(page.structured_json->find(
              R"("next_read":{"path":"notes.txt","offset":4,"limit":2})") !=
          std::string::npos);

    const ToolOutcome bare = f.Read(R"({"path":"bare.txt"})");
    REQUIRE(bare.success);
    CHECK(bare.content ==
          "File: bare.txt (lines 1-2 of "
          "2)\n1\xE2\x86\x92one\n2\xE2\x86\x92two\n");
  }

  SUBCASE("empty files and soft past-EOF semantics") {
    const ToolOutcome empty = f.Read(R"({"path":"empty.txt"})");
    REQUIRE(empty.success);
    CHECK(empty.content == "File: empty.txt (empty file, 0 lines)");
    REQUIRE(empty.structured_json.has_value());
    CHECK(empty.structured_json->find("\"page_stop\":\"empty_file\"") !=
          std::string::npos);

    const ToolOutcome empty_past = f.Read(R"({"path":"empty.txt","offset":2})");
    REQUIRE(empty_past.success);
    CHECK(empty_past.content ==
          "File: empty.txt (offset 2 is past EOF; empty file, 0 lines)");

    const ToolOutcome bom_only = f.Read(R"({"path":"bom_only.txt"})");
    REQUIRE(bom_only.success);
    REQUIRE(bom_only.structured_json.has_value());
    CHECK(bom_only.structured_json->find("\"page_stop\":\"empty_file\"") !=
          std::string::npos);

    const ToolOutcome at_eof = f.Read(R"({"path":"notes.txt","offset":5})");
    REQUIRE(at_eof.success);
    CHECK(at_eof.content ==
          "File: notes.txt (offset 5 is past EOF; file has 4 lines)");

    const ToolOutcome past_eof = f.Read(R"({"path":"notes.txt","offset":99})");
    REQUIRE(past_eof.success);
    CHECK(past_eof.content.starts_with(
        "File: notes.txt (offset 99 is past EOF; file has 4 lines"));
    CHECK(past_eof.content.find("4\xE2\x86\x92"
                                "delta\n") != std::string::npos);
  }

  SUBCASE("negative offset reads tail on small and >4 MiB files") {
    const ToolOutcome tail = f.Read(R"({"path":"notes.txt","offset":-2})");
    REQUIRE(tail.success);
    CHECK(tail.content ==
          "File: notes.txt (lines 3-4 of 4, end of file)\n"
          "3\xE2\x86\x92gamma\n4\xE2\x86\x92"
          "delta\n");

    std::string huge;
    huge.reserve(4U * 1024U * 1024U + 8192U);
    for (int i = 1; huge.size() < 4U * 1024U * 1024U + 4096U; ++i) {
      huge +=
          "tail_row_" + std::to_string(i) + "_" + std::string(48, 'z') + "\n";
    }
    WriteFile(f.Path("big_tail.log"), huge);
    const ToolOutcome big_tail =
        f.Read(R"({"path":"big_tail.log","offset":-3})");
    REQUIRE(big_tail.success);
    CHECK(big_tail.content.find("line numbers omitted") != std::string::npos);
    CHECK(big_tail.content.find("tail_row_") != std::string::npos);
  }
}

TEST_CASE("ReadTool: multi-budget caps, long-line truncation, and streaming") {
  ReadFixture f;

  std::string huge;
  huge.reserve(25000U * 72U);
  for (int i = 1; i <= 25000; ++i) {
    huge += "row_" + std::to_string(i) + "_" + std::string(58, 'x') + "\n";
  }
  WriteFile(f.Path("huge.log"), huge);

  std::string many_lines;
  for (int i = 1; i <= 2500; ++i) {
    many_lines += "L" + std::to_string(i) + "\n";
  }
  WriteFile(f.Path("many.txt"), many_lines);

  // CJK text exercises the token budget well before the 50k char cap.
  std::string cjk;
  for (int i = 0; i < 600; ++i) {
    for (int j = 0; j < 40; ++j) {
      cjk += "\xE4\xB8\xAD";  // '中'
    }
    cjk.push_back('\n');
  }
  WriteFile(f.Path("cjk.txt"), cjk);

  // Long UTF-8 line exercises per_line_soft_cap (2000 codepoints) cleanly.
  std::string long_line;
  for (int i = 0; i < 2100; ++i) {
    long_line += "\xF0\x9F\x9A\x80";  // rocket emoji (4-byte UTF-8)
  }
  long_line.push_back('\n');
  WriteFile(f.Path("long.txt"), long_line);

  const ToolOutcome mid =
      f.Read(R"({"path":"huge.log","offset":12000,"limit":50})");
  REQUIRE(mid.success);
  CHECK(
      mid.content.starts_with("File: huge.log (lines 12000-12049 of 25000, "
                              "truncated)\n12000\xE2\x86\x92row_12000_"));
  CHECK(mid.content.find("Continue with offset=12050, limit=50.") !=
        std::string::npos);

  const ToolOutcome line_cap = f.Read(R"({"path":"many.txt"})");
  REQUIRE(line_cap.success);
  CHECK(line_cap.content.starts_with(
      "File: many.txt (lines 1-2000 of 2500, truncated)\n"));
  CHECK(line_cap.content.find("Continue with offset=2001.") !=
        std::string::npos);

  const ToolOutcome char_cap = f.Read(R"({"path":"huge.log"})");
  REQUIRE(char_cap.success);
  CHECK(char_cap.content.find("Truncated at budget limit.") !=
        std::string::npos);
  REQUIRE(char_cap.structured_json.has_value());
  CHECK(char_cap.structured_json->find("\"page_stop\":\"budget_exhausted\"") !=
        std::string::npos);

  const ToolOutcome cjk_cap = f.Read(R"({"path":"cjk.txt"})");
  REQUIRE(cjk_cap.success);
  REQUIRE(cjk_cap.structured_json.has_value());
  CHECK(cjk_cap.structured_json->find("\"page_stop\":\"budget_exhausted\"") !=
        std::string::npos);

  const ToolOutcome soft = f.Read(R"({"path":"long.txt"})");
  REQUIRE(soft.success);
  CHECK(soft.content.find("line truncated at 2000 chars") != std::string::npos);
  CHECK(soft.content.find("\xEF\xBF\xBD") == std::string::npos);
}

TEST_CASE("ReadTool: encodings, line endings, and binary classification") {
  ReadFixture f;

  SUBCASE("UTF-8 BOM, CRLF/CR/Mixed notes, and lossy UTF-8 streaming") {
    WriteFile(f.Path("crlf.txt"), "\xEF\xBB\xBFhello\r\nworld\r\n");
    const ToolOutcome crlf = f.Read(R"({"path":"crlf.txt"})");
    REQUIRE(crlf.success);
    CHECK(crlf.content.find("1\xE2\x86\x92hello\n2\xE2\x86\x92world\n") !=
          std::string::npos);
    CHECK(crlf.content.find("[Note:") != std::string::npos);
    CHECK(crlf.content.find("UTF-8 BOM") != std::string::npos);
    REQUIRE(crlf.structured_json.has_value());
    CHECK(crlf.structured_json->find(R"("line_endings":"crlf")") !=
          std::string::npos);

    WriteFile(f.Path("mixed.txt"), "a\r\nb\nc\r");
    const ToolOutcome mixed = f.Read(R"({"path":"mixed.txt"})");
    REQUIRE(mixed.success);
    CHECK(mixed.content.find("mixed line endings") != std::string::npos);

    // Invalid Latin-1 bytes + valid 4-byte emoji straddling 64 KiB chunk.
    WriteFile(f.Path("lossy.txt"), "caf\xE9\n\xC0\xAF\n");
    const ToolOutcome lossy = f.Read(R"({"path":"lossy.txt"})");
    REQUIRE(lossy.success);
    CHECK(lossy.content.find("caf\xEF\xBF\xBD") != std::string::npos);
    REQUIRE(lossy.structured_json.has_value());
    CHECK(lossy.structured_json->find("\"lossy\":true") != std::string::npos);

    std::string chunked(65534U, 'a');
    chunked += "\xF0\x9F\x98\x80\n";  // straddles 65536 boundary
    WriteFile(f.Path("chunk_utf8.txt"), chunked);
    const ToolOutcome ok_chunk = f.Read(R"({"path":"chunk_utf8.txt"})");
    REQUIRE(ok_chunk.success);
    REQUIRE(ok_chunk.structured_json.has_value());
    CHECK(ok_chunk.structured_json->find("\"lossy\":true") ==
          std::string::npos);
  }

  SUBCASE("UTF-16LE/BE with BOM and BOM-less heuristic") {
    WriteFile(f.Path("u16le.txt"),
              EncodeUtf16(u"hi \x4E2D\nnext\n", false, true));
    WriteFile(f.Path("u16be.txt"), EncodeUtf16(u"be\n", true, true));
    WriteFile(f.Path("u16_nobom.txt"),
              EncodeUtf16(u"plain ascii line one\nplain ascii line two\n",
                          false, false));

    const ToolOutcome le = f.Read(R"({"path":"u16le.txt"})");
    REQUIRE(le.success);
    CHECK(le.content.find("1\xE2\x86\x92hi \xE4\xB8\xAD\n") !=
          std::string::npos);
    CHECK(le.content.find("edit/write expect UTF-8") != std::string::npos);

    const ToolOutcome be = f.Read(R"({"path":"u16be.txt"})");
    REQUIRE(be.success);
    CHECK(be.content.find("1\xE2\x86\x92"
                          "be\n") != std::string::npos);

    const ToolOutcome nobom = f.Read(R"({"path":"u16_nobom.txt"})");
    REQUIRE(nobom.success);
    CHECK(nobom.content.find("1\xE2\x86\x92plain ascii line one\n") !=
          std::string::npos);
  }

  SUBCASE("binary magic, NUL bytes, and C0 control ratio") {
    const std::array<std::pair<const char*, std::string>, 5> binaries{{
        {"bin.elf", std::string("\x7F"
                                "ELF\x02\x01\x01\x00",
                                8) +
                        std::string(32, '\0')},
        {"doc.pdf", "%PDF-1.7\nbody\n"},
        {"arc.zip", std::string("PK\x03\x04\x14\x00\x00\x00", 8)},
        {"nul.txt", std::string("abc\0def", 7)},
        {"ctl.txt", std::string(11, '\x01') + std::string(89, 'a')},  // 11% C0
    }};
    for (const auto& [name, data] : binaries) {
      CAPTURE(name);
      WriteFile(f.Path(name), data);
      const ToolOutcome out =
          f.Read(std::string{R"({"path":")"} + name + R"("})");
      CHECK_FALSE(out.success);
      CHECK(out.error.code == pike::ErrorCode::kToolExecutionFailed);
      CHECK(out.error.message.find("binary file") != std::string::npos);
    }

    // <=10% C0 control bytes and plain text starting with "MZ" pass as text.
    WriteFile(f.Path("ok_ctl.txt"),
              std::string(10, '\x01') + std::string(90, 'a'));
    WriteFile(f.Path("mz_text.txt"), "MZ is just initials\n");
    CHECK(f.Read(R"({"path":"ok_ctl.txt"})").success);
    CHECK(f.Read(R"({"path":"mz_text.txt"})").success);
  }
}

TEST_CASE(
    "ReadTool: zero-codec image gate, validation, limits, and processor") {
  ReadFixture f;
  const ToolBatchContext vision{.supports_image_input = true};

  const std::string png = MakeMinimalPng(4, 2);
  WriteFile(f.Path("sample.dat"), png);  // magic bytes, not extension
  WriteFile(f.Path("photo.jpg"), MakeMinimalJpeg(6, 4));
  WriteFile(f.Path("anim.gif"), MakeMinimalGif(3, 5));
  WriteFile(f.Path("vp8x.webp"), MakeMinimalWebpVp8x(8, 5));
  WriteFile(f.Path("vp8l.webp"), MakeMinimalWebpVp8l(7, 3));
  WriteFile(f.Path("vp8.webp"), MakeMinimalWebpVp8(9, 4));

  // Vision gate is fail-closed by default.
  const ToolOutcome gated = f.Read(R"({"path":"sample.dat"})");
  CHECK_FALSE(gated.success);
  CHECK(gated.error.message.find("does not support image input") !=
        std::string::npos);

  // Valid PNG/JPEG/GIF/WebP succeed and emit body-free structured_json.
  for (const auto& [path, mime, dims] : std::array{
           std::array{"sample.dat", "image/png", "4x2"},
           std::array{"photo.jpg", "image/jpeg", "6x4"},
           std::array{"anim.gif", "image/gif", "3x5"},
           std::array{"vp8x.webp", "image/webp", "8x5"},
           std::array{"vp8l.webp", "image/webp", "7x3"},
           std::array{"vp8.webp", "image/webp", "9x4"},
       }) {
    CAPTURE(path);
    const ToolOutcome out =
        f.Read(std::string{R"({"path":")"} + path + R"("})", vision);
    REQUIRE(out.success);
    CHECK(out.content.find(mime) != std::string::npos);
    CHECK(out.content.find(dims) != std::string::npos);
    REQUIRE(out.content_blocks.size() == 2U);
    const auto* img = std::get_if<pike::ai::ImageBlock>(&out.content_blocks[1]);
    REQUIRE(img != nullptr);
    CHECK(img->mime_type == mime);
    REQUIRE(out.structured_json.has_value());
    CHECK(out.structured_json->find(img->data) == std::string::npos);
  }

  // Malformed/truncated images fail cleanly; BMP is rejected as BinaryFile.
  std::string bad_riff = MakeMinimalWebpVp8x(8, 5);
  bad_riff[4] = '\x7F';
  const std::array<std::pair<const char*, std::string>, 6> malformed{{
      {"no_iend.png", MakeMinimalPng(4, 2, 0, false).substr(0, 29)},
      {"no_idat.png", MakeMinimalPng(4, 2, 0, false)},
      {"no_eoi.jpg", MakeMinimalJpeg(4, 4).substr(0, 20)},
      {"no_sos.jpg", MakeMinimalJpeg(4, 4, false)},
      {"no_trailer.gif", MakeMinimalGif(2, 2).substr(0, 12)},
      {"bad_riff.webp", bad_riff},
  }};
  for (const auto& [name, data] : malformed) {
    CAPTURE(name);
    WriteFile(f.Path(name), data);
    const ToolOutcome out =
        f.Read(std::string{R"({"path":")"} + name + R"("})", vision);
    CHECK_FALSE(out.success);
    CHECK(out.error.message.find("malformed image") != std::string::npos);
  }

  std::string bmp(58, '\0');
  bmp[0] = 'B';
  bmp[1] = 'M';
  bmp[2] = 58;
  bmp[10] = 54;
  bmp[14] = 40;
  bmp[18] = 2;
  bmp[22] = 3;
  bmp[26] = 1;
  bmp[28] = 24;
  WriteFile(f.Path("icon.bmp"), bmp);
  const ToolOutcome bmp_out = f.Read(R"({"path":"icon.bmp"})", vision);
  CHECK_FALSE(bmp_out.success);
  CHECK(bmp_out.error.message.find("binary file") != std::string::npos);

  // 8001 px fails with resize hint; read_image_processor downscales or cancels.
  WriteFile(f.Path("wide.png"), MakeMinimalPng(8001, 2));
  const ToolOutcome too_wide = f.Read(R"({"path":"wide.png"})", vision);
  CHECK_FALSE(too_wide.success);
  CHECK(too_wide.error.message.find("8001x2") != std::string::npos);
  CHECK(too_wide.error.message.find("magick") != std::string::npos);

  const std::string resized = MakeMinimalPng(32, 16);
  const ToolBatchContext resize_ctx{
      .supports_image_input = true,
      .read_image_processor =
          std::make_shared<const pike::tools::ReadImageProcessor>(
              [resized](pike::tools::ReadImagePayload, std::uint64_t,
                        std::uint32_t)
                  -> pike::Result<pike::tools::ReadImagePayload> {
                std::vector<std::byte> bytes(resized.size());
                std::memcpy(bytes.data(), resized.data(), resized.size());
                return pike::tools::ReadImagePayload{
                    .mime_type = "image/png",
                    .width = 32U,
                    .height = 16U,
                    .bytes = std::move(bytes),
                };
              }),
  };
  const ToolOutcome ok_resized = f.Read(R"({"path":"wide.png"})", resize_ctx);
  REQUIRE(ok_resized.success);
  CHECK(ok_resized.content.find("32x16") != std::string::npos);

  const ToolBatchContext cancel_ctx{
      .supports_image_input = true,
      .read_image_processor =
          std::make_shared<const pike::tools::ReadImageProcessor>(
              [](pike::tools::ReadImagePayload, std::uint64_t,
                 std::uint32_t) -> pike::Result<pike::tools::ReadImagePayload> {
                return pike::Fail(pike::ErrorCode::kCancelled,
                                  "Operation aborted");
              }),
  };
  const ToolOutcome aborted = f.Read(R"({"path":"sample.dat"})", cancel_ctx);
  CHECK_FALSE(aborted.success);
  CHECK(aborted.error.code == pike::ErrorCode::kCancelled);
  CHECK(aborted.error.message == "Operation aborted");
}

TEST_CASE(
    "ReadTool: directories, special files, path recovery, and cancellation") {
  ReadFixture f;

  SUBCASE("directories sort dirs first, paginate, and reject negative offset") {
    REQUIRE(::mkdir(f.Path("sub").c_str(), 0755) == 0);
    REQUIRE(::mkdir(f.Path("sub/empty").c_str(), 0755) == 0);
    WriteFile(f.Path("sub/b.txt"), "b\n");
    WriteFile(f.Path("sub/a.txt"), "a\n");

    const ToolOutcome dir = f.Read(R"({"path":"sub"})");
    REQUIRE(dir.success);
    CHECK(dir.content ==
          "Directory: sub (entries 1-3 of 3)\nempty/\na.txt\nb.txt\n");

    const ToolOutcome page = f.Read(R"({"path":"sub","offset":2,"limit":1})");
    REQUIRE(page.success);
    CHECK(page.content.find("a.txt\n") != std::string::npos);
    CHECK(page.content.find("Continue with offset=3, limit=1.") !=
          std::string::npos);

    const ToolOutcome empty_dir = f.Read(R"({"path":"sub/empty"})");
    REQUIRE(empty_dir.success);
    CHECK(empty_dir.content ==
          "Directory: sub/empty (empty directory, 0 entries)");

    const ToolOutcome neg = f.Read(R"({"path":"sub","offset":-1})");
    CHECK_FALSE(neg.success);
    CHECK(neg.error.code == pike::ErrorCode::kToolValidationFailed);
  }

  SUBCASE("FIFO, Unix socket, and /dev/null fail non-blockingly") {
    const std::string fifo = f.Path("pipe.fifo");
    REQUIRE(::mkfifo(fifo.c_str(), 0644) == 0);
    const int rd = ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    const int wr = ::open(fifo.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    REQUIRE(rd >= 0);
    REQUIRE(wr >= 0);
    const auto t0 = std::chrono::steady_clock::now();
    const ToolOutcome fifo_out = f.Read(R"({"path":"pipe.fifo"})");
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds{5});
    REQUIRE(::close(wr) == 0);
    REQUIRE(::close(rd) == 0);
    CHECK_FALSE(fifo_out.success);
    CHECK(fifo_out.error.code == pike::ErrorCode::kInvalidArgument);

    const std::string sock = f.Path("s.sock");
    const int sfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    REQUIRE(sfd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock.c_str(), sock.size() + 1);
    REQUIRE(::bind(sfd, reinterpret_cast<const sockaddr*>(&addr),
                   sizeof(addr)) == 0);
    const ToolOutcome sock_out = f.Read(R"({"path":"s.sock"})");
    REQUIRE(::close(sfd) == 0);
    CHECK_FALSE(sock_out.success);
    CHECK(sock_out.error.code == pike::ErrorCode::kInvalidArgument);

    const ToolOutcome dev_out = f.Read(R"({"path":"/dev/null"})");
    CHECK_FALSE(dev_out.success);
    CHECK(dev_out.error.code == pike::ErrorCode::kInvalidArgument);
    CHECK(dev_out.error.message.find("char_device") != std::string::npos);
  }

  SUBCASE(
      "canonical look-alike sibling recovery and Did-you-mean suggestions") {
    REQUIRE(::mkdir(f.Path("src").c_str(), 0755) == 0);
    WriteFile(f.Path("src/Screen\xE2\x80\xAFShot.txt"), "found\n");
    WriteFile(f.Path("src/ReadRender.hpp"), "hdr\n");
    WriteFile(f.Path("src/ReadRender.cpp"), "impl\n");

    const ToolOutcome recovered = f.Read(R"({"path":"src/Screen Shot.txt"})");
    REQUIRE(recovered.success);
    CHECK(recovered.content.find("1\xE2\x86\x92"
                                 "found\n") != std::string::npos);

    const ToolOutcome suggest = f.Read(R"({"path":"src/ReadRender.h"})");
    CHECK_FALSE(suggest.success);
    CHECK(suggest.error.code == pike::ErrorCode::kNotFound);
    CHECK(suggest.error.message.find("src/ReadRender.hpp") !=
          std::string::npos);
    CHECK(suggest.error.message.find("src/ReadRender.cpp") !=
          std::string::npos);
  }

  SUBCASE("CancelToken pre-cancellation aborts read with kCancelled") {
    WriteFile(f.Path("a.txt"), "hi\n");
    pike::CancelSource cancel_src;
    cancel_src.Cancel();
    std::vector<ToolOutcome> outcomes;
    const std::vector<ToolCallRequest> calls{ToolCallRequest{
        .id = "c", .name = "read", .arguments = R"({"path":"a.txt"})"}};
    auto op = pike::StartTask(
        f.loop, f.pipeline.ExecuteBatch(calls, {}, cancel_src.Token()),
        [&outcomes](std::vector<ToolOutcome> res) {
          outcomes = std::move(res);
        });
    REQUIRE(
        f.loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
    REQUIRE(outcomes.size() == 1U);
    CHECK_FALSE(outcomes[0].success);
    CHECK(outcomes[0].error.code == pike::ErrorCode::kCancelled);
  }
}

TEST_CASE("ReadTool kernel guards: mid-read mutation and chunk StopCheck") {
  SUBCASE("text mutation sets advisory flag") {
    ScriptedByteSource src{"a\nb\n",
                           {.dev = 1, .ino = 1, .size = 4, .mtime_ns = 1}};
    src.MutateAfter(1, {.dev = 1, .ino = 1, .size = 4, .mtime_ns = 2});
    const auto res = read_kernel::ReadFromByteSource(src, "/t.txt",
                                                     {.display_path = "t.txt"});
    REQUIRE(res.has_value());
    CHECK(res->mutated_during_read);
  }

  SUBCASE("image mutation retries once and fails on double mutation") {
    const std::string png = MakeMinimalPng(4, 2, 16);
    ScriptedByteSource once{
        png, {.dev = 1, .ino = 2, .size = png.size(), .mtime_ns = 1}};
    once.MutateAfter(1,
                     {.dev = 1, .ino = 2, .size = png.size(), .mtime_ns = 2});
    // Second attempt sees the new mtime_ns consistently and succeeds.
    const auto ok = read_kernel::ReadFromByteSource(
        once, "/a.png", {.display_path = "a.png"}, {.image_input = true});
    REQUIRE(ok.has_value());

    // Always-changing stat fails with ImageMutatedDuringRead.
    struct AlwaysMutatingSource {
      std::string data;
      std::int64_t ticks{0};
      std::expected<read_kernel::FileIdentity, read_kernel::ReadError> Stat() {
        return read_kernel::FileIdentity{
            .dev = 1, .ino = 3, .size = data.size(), .mtime_ns = ++ticks};
      }
      std::expected<std::size_t, read_kernel::ReadError> ReadAt(
          std::uint64_t off, std::span<std::byte> buf) const {
        if (off >= data.size()) return std::size_t{0};
        const std::size_t n =
            std::min(data.size() - static_cast<std::size_t>(off), buf.size());
        std::memcpy(buf.data(), data.data() + off, n);
        return n;
      }
    };
    AlwaysMutatingSource always{.data = png};
    const auto fail = read_kernel::ReadFromByteSource(
        always, "/b.png", {.display_path = "b.png"}, {.image_input = true});
    REQUIRE_FALSE(fail.has_value());
    CHECK(std::holds_alternative<read_kernel::ImageMutatedDuringRead>(
        fail.error()));
  }

  SUBCASE("StopCheck interrupts streaming at 64 KiB chunk boundaries") {
    std::string big(256U * 1024U, 'a');
    big.push_back('\n');
    ScriptedByteSource src{big};
    const auto res = read_kernel::ReadFromByteSource(
        src, "/big.txt", {.display_path = "big.txt"}, {},
        [&src]() noexcept { return src.Reads() >= 2U; });
    REQUIRE_FALSE(res.has_value());
    CHECK(std::holds_alternative<read_kernel::Cancelled>(res.error()));
    CHECK(src.Reads() <= 3U);
  }
}
