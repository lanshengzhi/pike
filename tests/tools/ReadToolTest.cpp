#include "ImageTestData.hpp"
#include "JsonTestHelpers.hpp"
#include "TestUtils.hpp"
#include "ToolsTestHelpers.hpp"

#include <doctest/doctest.h>

#include <pike/support/EventLoop.hpp>
#include <pike/support/Json.hpp>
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

pike::json::Value ReadDetails(const ToolOutcome& outcome) {
  REQUIRE(outcome.structured_json.has_value());
  return pike::test::ParseJson(*outcome.structured_json);
}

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
    CHECK(full.content.starts_with("File: notes.txt ("));
    CHECK(full.content.find("\n1\xE2\x86\x92"
                            "alpha\n2\xE2\x86\x92"
                            "beta\n3\xE2\x86\x92"
                            "gamma\n4\xE2\x86\x92"
                            "delta\n") != std::string::npos);
    CHECK(full.content.find("[Note:") == std::string::npos);
    const auto full_details = ReadDetails(full);
    const auto& identity =
        pike::test::RequireField(full_details, "file_identity");
    REQUIRE(identity.IsObject());
    CHECK(identity.Contains("dev"));
    CHECK(identity.Contains("ino"));
    CHECK(identity.GetUint64("size") == 23U);
    CHECK(identity.Contains("mtime_ns"));
    const auto page_hash = full_details.GetString("page_hash");
    REQUIRE(page_hash.has_value());
    CHECK_FALSE(page_hash->empty());
    CHECK(full_details.GetString("page_stop") == "end_of_file");
    const auto& full_range =
        pike::test::RequireField(full_details, "range_returned");
    CHECK(full_range.GetUint64("start_line") == 1U);
    CHECK(full_range.GetUint64("end_line") == 4U);
    CHECK(full_range.GetUint64("total_lines") == 4U);
    CHECK_FALSE(full_details.Contains("content"));

    const ToolOutcome page =
        f.Read(R"({"path":"notes.txt","offset":2,"limit":2})");
    REQUIRE(page.success);
    CHECK(page.content.starts_with("File: notes.txt ("));
    CHECK(page.content.find("\n2\xE2\x86\x92"
                            "beta\n3\xE2\x86\x92"
                            "gamma\n") != std::string::npos);
    CHECK(page.content.find("1\xE2\x86\x92") == std::string::npos);
    CHECK(page.content.find("4\xE2\x86\x92") == std::string::npos);
    const auto page_details = ReadDetails(page);
    CHECK(page_details.GetString("page_stop") == "line_limit_reached");
    const auto& page_range =
        pike::test::RequireField(page_details, "range_returned");
    CHECK(page_range.GetUint64("start_line") == 2U);
    CHECK(page_range.GetUint64("end_line") == 3U);
    CHECK(page_range.GetUint64("total_lines") == 4U);
    const auto& cursor = pike::test::RequireField(page_details, "next_read");
    CHECK(cursor.GetString("path") == "notes.txt");
    CHECK(cursor.GetUint64("offset") == 4U);
    CHECK(cursor.GetUint64("limit") == 2U);

    const ToolOutcome bare = f.Read(R"({"path":"bare.txt"})");
    REQUIRE(bare.success);
    CHECK(bare.content.starts_with("File: bare.txt ("));
    CHECK(bare.content.find("\n1\xE2\x86\x92one\n2\xE2\x86\x92two\n") !=
          std::string::npos);
    CHECK(ReadDetails(bare).GetString("page_stop") == "end_of_file");
  }

  SUBCASE("empty files and soft past-EOF semantics") {
    const ToolOutcome empty = f.Read(R"({"path":"empty.txt"})");
    REQUIRE(empty.success);
    CHECK(empty.content.starts_with("File: empty.txt ("));
    CHECK(empty.content.find('\n') == std::string::npos);
    const auto empty_details = ReadDetails(empty);
    CHECK(empty_details.GetString("page_stop") == "empty_file");
    CHECK(pike::test::RequireField(empty_details, "range_returned")
              .GetUint64("line_count") == 0U);

    const ToolOutcome empty_past = f.Read(R"({"path":"empty.txt","offset":2})");
    REQUIRE(empty_past.success);
    CHECK(empty_past.content.starts_with("File: empty.txt ("));
    CHECK(empty_past.content.find('\n') == std::string::npos);
    const auto empty_past_details = ReadDetails(empty_past);
    CHECK(empty_past_details.GetString("page_stop") == "empty_file");
    CHECK(pike::test::RequireField(empty_past_details, "range_returned")
              .GetString("past_eof") == "at_eof");

    const ToolOutcome bom_only = f.Read(R"({"path":"bom_only.txt"})");
    REQUIRE(bom_only.success);
    const auto bom_details = ReadDetails(bom_only);
    CHECK(bom_details.GetString("page_stop") == "empty_file");
    CHECK(bom_details.GetBool("bom") == true);

    const ToolOutcome at_eof = f.Read(R"({"path":"notes.txt","offset":5})");
    REQUIRE(at_eof.success);
    CHECK(at_eof.content.starts_with("File: notes.txt ("));
    CHECK(at_eof.content.find('\n') == std::string::npos);
    const auto at_eof_details = ReadDetails(at_eof);
    CHECK(at_eof_details.GetString("page_stop") == "end_of_file");
    const auto& at_eof_range =
        pike::test::RequireField(at_eof_details, "range_returned");
    CHECK(at_eof_range.GetString("past_eof") == "at_eof");
    CHECK(at_eof_range.GetUint64("total_lines") == 4U);
    CHECK(at_eof_range.GetUint64("line_count") == 0U);

    const ToolOutcome past_eof = f.Read(R"({"path":"notes.txt","offset":99})");
    REQUIRE(past_eof.success);
    CHECK(past_eof.content.starts_with("File: notes.txt ("));
    CHECK(past_eof.content.find("4\xE2\x86\x92"
                                "delta\n") != std::string::npos);
    const auto past_eof_details = ReadDetails(past_eof);
    CHECK(past_eof_details.GetString("page_stop") == "end_of_file");
    const auto& past_eof_range =
        pike::test::RequireField(past_eof_details, "range_returned");
    CHECK(past_eof_range.GetString("past_eof") == "tail_fallback");
    CHECK(past_eof_range.GetUint64("total_lines") == 4U);
  }

  SUBCASE("negative offset reads tail on small and >4 MiB files") {
    const ToolOutcome tail = f.Read(R"({"path":"notes.txt","offset":-2})");
    REQUIRE(tail.success);
    CHECK(tail.content.starts_with("File: notes.txt ("));
    CHECK(tail.content.find("\n3\xE2\x86\x92gamma\n4\xE2\x86\x92"
                            "delta\n") != std::string::npos);
    CHECK(tail.content.find("2\xE2\x86\x92") == std::string::npos);
    const auto tail_details = ReadDetails(tail);
    CHECK(tail_details.GetString("page_stop") == "end_of_file");
    const auto& tail_range =
        pike::test::RequireField(tail_details, "range_returned");
    CHECK(tail_range.GetUint64("start_line") == 3U);
    CHECK(tail_range.GetUint64("end_line") == 4U);

    std::string huge;
    huge.reserve(4U * 1024U * 1024U + 8192U);
    int line_count = 0;
    while (huge.size() < 4U * 1024U * 1024U + 4096U) {
      ++line_count;
      huge += "tail_row_" + std::to_string(line_count) + "_" +
              std::string(48, 'z') + "\n";
    }
    WriteFile(f.Path("big_tail.log"), huge);
    const ToolOutcome big_tail =
        f.Read(R"({"path":"big_tail.log","offset":-3})");
    REQUIRE(big_tail.success);
    CHECK(big_tail.content.starts_with("File: big_tail.log ("));
    const auto big_tail_details = ReadDetails(big_tail);
    CHECK(big_tail_details.GetString("page_stop") == "end_of_file");
    CHECK(pike::test::RequireField(big_tail_details, "range_returned")
              .GetBool("line_numbers_omitted") == true);
    CHECK(big_tail.content.find("\xE2\x86\x92") == std::string::npos);
    for (int line = line_count - 2; line <= line_count; ++line) {
      const std::string marker = "tail_row_" + std::to_string(line) + "_";
      CAPTURE(marker);
      CHECK(big_tail.content.find(marker) != std::string::npos);
    }
    CHECK(big_tail.content.find("tail_row_1_") == std::string::npos);
    const std::string before_tail =
        "tail_row_" + std::to_string(line_count - 3) + "_";
    CHECK(big_tail.content.find(before_tail) == std::string::npos);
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

  SUBCASE("paginates a file from a large positive offset") {
    const ToolOutcome mid =
        f.Read(R"({"path":"huge.log","offset":12000,"limit":50})");
    REQUIRE(mid.success);
    CHECK(mid.content.starts_with("File: huge.log ("));
    CHECK(mid.content.find("\n12000\xE2\x86\x92row_12000_") !=
          std::string::npos);
    CHECK(mid.content.find("\n12049\xE2\x86\x92row_12049_") !=
          std::string::npos);
    const auto mid_details = ReadDetails(mid);
    CHECK(mid_details.GetString("page_stop") == "line_limit_reached");
    const auto& mid_range =
        pike::test::RequireField(mid_details, "range_returned");
    CHECK(mid_range.GetUint64("start_line") == 12000U);
    CHECK(mid_range.GetUint64("end_line") == 12049U);
    CHECK(mid_range.GetUint64("total_lines") == 25000U);
    const auto& mid_next = pike::test::RequireField(mid_details, "next_read");
    CHECK(mid_next.GetUint64("offset") == 12050U);
    CHECK(mid_next.GetUint64("limit") == 50U);
  }

  SUBCASE("caps the number of lines returned by default") {
    std::string many_lines;
    for (int i = 1; i <= 2500; ++i) {
      many_lines += "L" + std::to_string(i) + "\n";
    }
    WriteFile(f.Path("many.txt"), many_lines);

    const ToolOutcome line_cap = f.Read(R"({"path":"many.txt"})");
    REQUIRE(line_cap.success);
    CHECK(line_cap.content.starts_with("File: many.txt ("));
    CHECK(line_cap.content.find("\n1\xE2\x86\x92L1\n") != std::string::npos);
    CHECK(line_cap.content.find("\n2000\xE2\x86\x92L2000\n") !=
          std::string::npos);
    CHECK(line_cap.content.find("\n2001\xE2\x86\x92") == std::string::npos);
    const auto cap_details = ReadDetails(line_cap);
    CHECK(cap_details.GetString("page_stop") == "line_limit_reached");
    const auto& cap_range =
        pike::test::RequireField(cap_details, "range_returned");
    CHECK(cap_range.GetUint64("start_line") == 1U);
    CHECK(cap_range.GetUint64("end_line") == 2000U);
    CHECK(cap_range.GetUint64("total_lines") == 2500U);
    CHECK(pike::test::RequireField(cap_details, "next_read")
              .GetUint64("offset") == 2001U);
  }

  SUBCASE("stops at the character budget") {
    const ToolOutcome char_cap = f.Read(R"({"path":"huge.log"})");
    REQUIRE(char_cap.success);
    const auto details = ReadDetails(char_cap);
    CHECK(details.GetString("page_stop") == "budget_exhausted");
    CHECK(pike::test::RequireField(details, "next_read")
              .GetUint64("offset")
              .value_or(0U) > 1U);
    CHECK(pike::test::RequireField(details, "budget_used")
              .GetUint64("chars")
              .value_or(0U) > 0U);
  }

  SUBCASE("stops at the token budget on dense Unicode text") {
    // CJK text exercises the token budget well before the 50k char cap.
    std::string cjk;
    for (int i = 0; i < 600; ++i) {
      for (int j = 0; j < 40; ++j) {
        cjk += "\xE4\xB8\xAD";  // '中'
      }
      cjk.push_back('\n');
    }
    WriteFile(f.Path("cjk.txt"), cjk);

    const ToolOutcome cjk_cap = f.Read(R"({"path":"cjk.txt"})");
    REQUIRE(cjk_cap.success);
    const auto details = ReadDetails(cjk_cap);
    CHECK(details.GetString("page_stop") == "budget_exhausted");
    CHECK(pike::test::RequireField(details, "next_read")
              .GetUint64("offset")
              .value_or(0U) > 1U);
    CHECK(pike::test::RequireField(details, "budget_used")
              .GetUint64("est_tokens")
              .value_or(0U) > 0U);
  }

  SUBCASE("truncates a long line at a Unicode character boundary") {
    // Long UTF-8 line exercises per_line_soft_cap (2000 codepoints) cleanly.
    constexpr std::string_view kRocket = "\xF0\x9F\x9A\x80";
    std::string long_line;
    for (int i = 0; i < 2100; ++i) {
      long_line += kRocket;  // rocket emoji (4-byte UTF-8)
    }
    long_line.push_back('\n');
    WriteFile(f.Path("long.txt"), long_line);

    const ToolOutcome soft = f.Read(R"({"path":"long.txt"})");
    REQUIRE(soft.success);
    std::size_t rocket_count = 0U;
    std::size_t pos = 0U;
    while ((pos = soft.content.find(kRocket, pos)) != std::string::npos) {
      ++rocket_count;
      pos += kRocket.size();
    }
    CHECK(rocket_count == 2000U);
    CHECK(soft.content.find("\xEF\xBF\xBD") == std::string::npos);
    CHECK(ReadDetails(soft).GetString("page_stop") == "end_of_file");
  }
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
    const auto crlf_details = ReadDetails(crlf);
    CHECK(crlf_details.GetString("encoding") == "utf-8");
    CHECK(crlf_details.GetBool("bom") == true);
    CHECK(crlf_details.GetString("line_endings") == "crlf");

    WriteFile(f.Path("mixed.txt"), "a\r\nb\nc\r");
    const ToolOutcome mixed = f.Read(R"({"path":"mixed.txt"})");
    REQUIRE(mixed.success);
    CHECK(mixed.content.find("[Note:") != std::string::npos);
    CHECK(ReadDetails(mixed).GetString("line_endings") == "mixed");

    // Invalid Latin-1 bytes + valid 4-byte emoji straddling 64 KiB chunk.
    WriteFile(f.Path("lossy.txt"), "caf\xE9\n\xC0\xAF\n");
    const ToolOutcome lossy = f.Read(R"({"path":"lossy.txt"})");
    REQUIRE(lossy.success);
    CHECK(lossy.content.find("caf\xEF\xBF\xBD") != std::string::npos);
    CHECK(ReadDetails(lossy).GetBool("lossy") == true);

    std::string chunked(65534U, 'a');
    chunked += "\xF0\x9F\x98\x80\n";  // straddles 65536 boundary
    WriteFile(f.Path("chunk_utf8.txt"), chunked);
    const ToolOutcome ok_chunk = f.Read(R"({"path":"chunk_utf8.txt"})");
    REQUIRE(ok_chunk.success);
    CHECK(ReadDetails(ok_chunk).GetBool("lossy") == false);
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
    CHECK(le.content.find("UTF-8") != std::string::npos);
    const auto le_details = ReadDetails(le);
    CHECK(le_details.GetString("encoding") == "utf-16le");
    CHECK(le_details.GetBool("bom") == true);

    const ToolOutcome be = f.Read(R"({"path":"u16be.txt"})");
    REQUIRE(be.success);
    CHECK(be.content.find("1\xE2\x86\x92"
                          "be\n") != std::string::npos);
    const auto be_details = ReadDetails(be);
    CHECK(be_details.GetString("encoding") == "utf-16be");
    CHECK(be_details.GetBool("bom") == true);

    const ToolOutcome nobom = f.Read(R"({"path":"u16_nobom.txt"})");
    REQUIRE(nobom.success);
    CHECK(nobom.content.find("1\xE2\x86\x92plain ascii line one\n") !=
          std::string::npos);
    const auto nobom_details = ReadDetails(nobom);
    CHECK(nobom_details.GetString("encoding") == "utf-16le");
    CHECK(nobom_details.GetBool("bom") == false);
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
      CHECK(out.content_blocks.empty());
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
    "ReadTool: returns supported images only for models with image input") {
  ReadFixture f;
  const ToolBatchContext vision{.supports_image_input = true};

  SUBCASE("rejects images when the model lacks image input") {
    WriteFile(f.Path("sample.dat"), MakeMinimalPng(4, 2));
    // Vision gate is fail-closed by default.
    const ToolOutcome gated = f.Read(R"({"path":"sample.dat"})");
    CHECK_FALSE(gated.success);
    CHECK(gated.error.code == pike::ErrorCode::kToolExecutionFailed);
    CHECK(gated.content_blocks.empty());
  }

  SUBCASE("returns image blocks and metadata for PNG, JPEG, GIF and WebP") {
    const std::string png = MakeMinimalPng(4, 2);
    WriteFile(f.Path("sample.dat"), png);  // magic bytes, not extension
    WriteFile(f.Path("photo.jpg"), MakeMinimalJpeg(6, 4));
    WriteFile(f.Path("anim.gif"), MakeMinimalGif(3, 5));
    WriteFile(f.Path("vp8x.webp"), MakeMinimalWebpVp8x(8, 5));
    WriteFile(f.Path("vp8l.webp"), MakeMinimalWebpVp8l(7, 3));
    WriteFile(f.Path("vp8.webp"), MakeMinimalWebpVp8(9, 4));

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
      const auto* img =
          std::get_if<pike::ai::ImageBlock>(&out.content_blocks[1]);
      REQUIRE(img != nullptr);
      CHECK(img->mime_type == mime);
      const auto details = ReadDetails(out);
      const auto& metadata = pike::test::RequireField(details, "image_meta");
      CHECK(metadata.GetString("mime_type") == mime);
      const auto width = metadata.GetInt64("width");
      const auto height = metadata.GetInt64("height");
      REQUIRE(width.has_value());
      REQUIRE(height.has_value());
      CHECK(std::to_string(*width) + "x" + std::to_string(*height) == dims);
      CHECK_FALSE(metadata.Contains("data"));
      CHECK_FALSE(details.Contains("data"));
    }
  }

  SUBCASE("rejects malformed or incomplete images") {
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
      CHECK(out.error.code == pike::ErrorCode::kToolExecutionFailed);
      CHECK(out.content_blocks.empty());
    }
  }

  SUBCASE("rejects unsupported binary image formats") {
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
    CHECK(bmp_out.error.code == pike::ErrorCode::kToolExecutionFailed);
    CHECK(bmp_out.content_blocks.empty());
  }

  SUBCASE(
      "rejects images above the dimension limit and provides a resize hint") {
    WriteFile(f.Path("wide.png"), MakeMinimalPng(8001, 2));
    const ToolOutcome too_wide = f.Read(R"({"path":"wide.png"})", vision);
    CHECK_FALSE(too_wide.success);
    CHECK(too_wide.error.code == pike::ErrorCode::kToolExecutionFailed);
    CHECK(too_wide.content_blocks.empty());
    CHECK(too_wide.error.message.find("8001x2") != std::string::npos);
    CHECK(too_wide.error.message.find("magick") != std::string::npos);
  }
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
    CHECK(dir.content.starts_with("Directory: sub ("));
    CHECK(dir.content.find("\nempty/\na.txt\nb.txt\n") != std::string::npos);
    const auto dir_details = ReadDetails(dir);
    CHECK(dir_details.GetString("page_stop") == "end_of_file");
    CHECK(pike::test::RequireField(dir_details, "range_returned")
              .GetUint64("total_entries") == 3U);

    const ToolOutcome page = f.Read(R"({"path":"sub","offset":2,"limit":1})");
    REQUIRE(page.success);
    CHECK(page.content.starts_with("Directory: sub ("));
    CHECK(page.content.find("\na.txt\n") != std::string::npos);
    CHECK(page.content.find("empty/\n") == std::string::npos);
    CHECK(page.content.find("b.txt\n") == std::string::npos);
    const auto page_details = ReadDetails(page);
    CHECK(page_details.GetString("page_stop") == "line_limit_reached");
    const auto& dir_page_range =
        pike::test::RequireField(page_details, "range_returned");
    CHECK(dir_page_range.GetUint64("start_entry") == 2U);
    CHECK(dir_page_range.GetUint64("end_entry") == 2U);
    CHECK(dir_page_range.GetUint64("total_entries") == 3U);
    const auto& dir_next = pike::test::RequireField(page_details, "next_read");
    CHECK(dir_next.GetUint64("offset") == 3U);
    CHECK(dir_next.GetUint64("limit") == 1U);

    const ToolOutcome empty_dir = f.Read(R"({"path":"sub/empty"})");
    REQUIRE(empty_dir.success);
    CHECK(empty_dir.content.starts_with("Directory: sub/empty ("));
    CHECK(empty_dir.content.find('\n') == std::string::npos);
    const auto empty_dir_details = ReadDetails(empty_dir);
    CHECK(empty_dir_details.GetString("page_stop") == "empty_file");
    CHECK(pike::test::RequireField(empty_dir_details, "range_returned")
              .GetUint64("total_entries") == 0U);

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
    CHECK(dev_out.content_blocks.empty());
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

  SUBCASE("pre-cancelled read aborts immediately") {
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
