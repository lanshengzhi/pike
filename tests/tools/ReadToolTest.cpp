#include "ImageTestData.hpp"
#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using pike::ErrorCode;
using pike::test::CheckContainsAll;
using pike::test::CheckContainsNone;
using pike::test::MakeMinimalGif;
using pike::test::MakeMinimalJpeg;
using pike::test::MakeMinimalPng;
using pike::test::MakeMinimalWebpVp8;
using pike::test::MakeMinimalWebpVp8l;
using pike::test::MakeMinimalWebpVp8x;
using pike::test::MakeReadArgs;
using pike::test::RequireField;
using pike::test::RunTaskSync;
using pike::test::ToolDetails;
using pike::test::ToolHarness;
using pike::tools::ToolBatchContext;
using pike::tools::ToolCallRequest;
using pike::tools::ToolOutcome;

std::string EncodeUtf16(std::u16string_view units, bool big_endian,
                        bool with_bom) {
  std::string out;
  auto emit = [&](std::uint16_t u) {
    const auto hi = static_cast<char>((u >> 8U) & 0xFFU);
    const auto lo = static_cast<char>(u & 0xFFU);
    out.push_back(big_endian ? hi : lo);
    out.push_back(big_endian ? lo : hi);
  };
  if (with_bom) emit(0xFEFFU);
  for (const char16_t u : units) emit(static_cast<std::uint16_t>(u));
  return out;
}

}  // namespace

TEST_CASE("ReadTool: pagination, normalization, empty files, and past-EOF") {
  ToolHarness f;
  f.Write("notes.txt", "alpha\nbeta\ngamma\ndelta\n");
  f.Write("bare.txt", "one\ntwo");
  f.Write("empty.txt", "");
  f.Write("bom_only.txt", "\xEF\xBB\xBF");

  SUBCASE("full read, offset, limit, body-free structured_json, and bare EOF") {
    const auto full =
        f.Read(R"({"path":"  notes.txt  ","offset":0,"limit":0})");
    REQUIRE(full.success);
    CHECK(full.content.starts_with("File: notes.txt ("));
    CHECK(full.content.find("\n1\xE2\x86\x92"
                            "alpha\n2\xE2\x86\x92"
                            "beta\n3\xE2\x86\x92"
                            "gamma\n4\xE2\x86\x92"
                            "delta\n") != std::string::npos);
    CHECK(full.content.find("[Note:") == std::string::npos);
    const auto full_det = ToolDetails(full);
    const auto& id = RequireField(full_det, "file_identity");
    REQUIRE(id.IsObject());
    CHECK(id.Contains("dev"));
    CHECK(id.Contains("ino"));
    CHECK(id.GetUint64("size") == 23U);
    CHECK(id.Contains("mtime_ns"));
    const auto hash = full_det.GetString("page_hash");
    REQUIRE(hash.has_value());
    CHECK_FALSE(hash->empty());
    CHECK(full_det.GetString("page_stop") == "end_of_file");
    const auto& range = RequireField(full_det, "range_returned");
    CHECK(range.GetUint64("start_line") == 1U);
    CHECK(range.GetUint64("end_line") == 4U);
    CHECK(range.GetUint64("total_lines") == 4U);
    CHECK_FALSE(full_det.Contains("content"));

    const auto page = f.Read(R"({"path":"notes.txt","offset":2,"limit":2})");
    REQUIRE(page.success);
    CHECK(page.content.starts_with("File: notes.txt ("));
    CHECK(page.content.find("\n2\xE2\x86\x92"
                            "beta\n3\xE2\x86\x92"
                            "gamma\n") != std::string::npos);
    CheckContainsNone(page.content, {"1\xE2\x86\x92", "4\xE2\x86\x92"});
    const auto page_det = ToolDetails(page);
    CHECK(page_det.GetString("page_stop") == "line_limit_reached");
    const auto& pr = RequireField(page_det, "range_returned");
    CHECK(pr.GetUint64("start_line") == 2U);
    CHECK(pr.GetUint64("end_line") == 3U);
    CHECK(pr.GetUint64("total_lines") == 4U);
    const auto& cur = RequireField(page_det, "next_read");
    CHECK(cur.GetString("path") == "notes.txt");
    CHECK(cur.GetUint64("offset") == 4U);
    CHECK(cur.GetUint64("limit") == 2U);

    const auto bare = f.Read(R"({"path":"bare.txt"})");
    REQUIRE(bare.success);
    CHECK(bare.content.starts_with("File: bare.txt ("));
    CHECK(bare.content.find("\n1\xE2\x86\x92one\n2\xE2\x86\x92two\n") !=
          std::string::npos);
    CHECK(ToolDetails(bare).GetString("page_stop") == "end_of_file");
  }

  SUBCASE("empty files and soft past-EOF semantics") {
    struct EofCase {
      std::string_view args;
      std::string_view prefix;
      std::string_view page_stop;
      std::string_view past_eof;
      bool no_newline;
      bool expect_bom;
      std::optional<std::uint64_t> line_count;
      std::optional<std::uint64_t> total_lines;
      std::string_view must_contain;
    };
    const std::vector<EofCase> cases{
        {R"({"path":"empty.txt"})", "File: empty.txt (", "empty_file", "", true,
         false, 0U, std::nullopt, ""},
        {R"({"path":"empty.txt","offset":2})", "File: empty.txt (",
         "empty_file", "at_eof", true, false, std::nullopt, std::nullopt, ""},
        {R"({"path":"bom_only.txt"})", "File: bom_only.txt (", "empty_file", "",
         true, true, std::nullopt, std::nullopt, ""},
        {R"({"path":"notes.txt","offset":5})", "File: notes.txt (",
         "end_of_file", "at_eof", true, false, 0U, 4U, ""},
        {R"({"path":"notes.txt","offset":99})", "File: notes.txt (",
         "end_of_file", "tail_fallback", false, false, std::nullopt, 4U,
         "4\xE2\x86\x92"
         "delta\n"},
    };
    for (const auto& tc : cases) {
      CAPTURE(tc.args);
      const auto out = f.Read(std::string{tc.args});
      REQUIRE(out.success);
      CHECK(out.content.starts_with(tc.prefix));
      if (tc.no_newline) CHECK(out.content.find('\n') == std::string::npos);
      if (!tc.must_contain.empty()) {
        CHECK(out.content.find(tc.must_contain) != std::string::npos);
      }
      const auto det = ToolDetails(out);
      CHECK(det.GetString("page_stop") == tc.page_stop);
      if (tc.expect_bom) CHECK(det.GetBool("bom") == true);
      const auto& range = RequireField(det, "range_returned");
      if (!tc.past_eof.empty())
        CHECK(range.GetString("past_eof") == tc.past_eof);
      if (tc.line_count) CHECK(range.GetUint64("line_count") == *tc.line_count);
      if (tc.total_lines) {
        CHECK(range.GetUint64("total_lines") == *tc.total_lines);
      }
    }
  }

  SUBCASE("negative offset reads tail on small and >4 MiB files") {
    const auto tail = f.Read(R"({"path":"notes.txt","offset":-2})");
    REQUIRE(tail.success);
    CHECK(tail.content.starts_with("File: notes.txt ("));
    CHECK(tail.content.find("\n3\xE2\x86\x92gamma\n4\xE2\x86\x92"
                            "delta\n") != std::string::npos);
    CHECK(tail.content.find("2\xE2\x86\x92") == std::string::npos);
    const auto tdet = ToolDetails(tail);
    CHECK(tdet.GetString("page_stop") == "end_of_file");
    const auto& tr = RequireField(tdet, "range_returned");
    CHECK(tr.GetUint64("start_line") == 3U);
    CHECK(tr.GetUint64("end_line") == 4U);

    std::string huge;
    huge.reserve(4U * 1024U * 1024U + 8192U);
    int lines = 0;
    while (huge.size() < 4U * 1024U * 1024U + 4096U) {
      huge += "tail_row_" + std::to_string(++lines) + "_" +
              std::string(48, 'z') + "\n";
    }
    f.Write("big_tail.log", huge);
    const auto big = f.Read(R"({"path":"big_tail.log","offset":-3})");
    REQUIRE(big.success);
    CHECK(big.content.starts_with("File: big_tail.log ("));
    const auto bdet = ToolDetails(big);
    CHECK(bdet.GetString("page_stop") == "end_of_file");
    CHECK(
        RequireField(bdet, "range_returned").GetBool("line_numbers_omitted") ==
        true);
    CHECK(big.content.find("\xE2\x86\x92") == std::string::npos);
    for (int l = lines - 2; l <= lines; ++l) {
      const std::string marker = "tail_row_" + std::to_string(l) + "_";
      CAPTURE(marker);
      CHECK(big.content.find(marker) != std::string::npos);
    }
    CheckContainsNone(
        big.content,
        {"tail_row_1_", "tail_row_" + std::to_string(lines - 3) + "_"});
  }
}

TEST_CASE("ReadTool: multi-budget caps, long-line truncation, and streaming") {
  ToolHarness f;
  std::string huge;
  huge.reserve(25000U * 72U);
  for (int i = 1; i <= 25000; ++i) {
    huge += "row_" + std::to_string(i) + "_" + std::string(58, 'x') + "\n";
  }
  f.Write("huge.log", huge);

  SUBCASE("paginates a file from a large positive offset") {
    const auto mid = f.Read(R"({"path":"huge.log","offset":12000,"limit":50})");
    REQUIRE(mid.success);
    CHECK(mid.content.starts_with("File: huge.log ("));
    CheckContainsAll(mid.content, {"\n12000\xE2\x86\x92row_12000_",
                                   "\n12049\xE2\x86\x92row_12049_"});
    const auto det = ToolDetails(mid);
    CHECK(det.GetString("page_stop") == "line_limit_reached");
    const auto& r = RequireField(det, "range_returned");
    CHECK(r.GetUint64("start_line") == 12000U);
    CHECK(r.GetUint64("end_line") == 12049U);
    CHECK(r.GetUint64("total_lines") == 25000U);
    const auto& next = RequireField(det, "next_read");
    CHECK(next.GetUint64("offset") == 12050U);
    CHECK(next.GetUint64("limit") == 50U);
  }

  SUBCASE("caps lines, chars, and CJK tokens via multi-budget stops") {
    std::string many;
    for (int i = 1; i <= 2500; ++i) many += "L" + std::to_string(i) + "\n";
    f.Write("many.txt", many);
    const auto lcap = f.Read(R"({"path":"many.txt"})");
    REQUIRE(lcap.success);
    CHECK(lcap.content.starts_with("File: many.txt ("));
    CheckContainsAll(lcap.content,
                     {"\n1\xE2\x86\x92L1\n", "\n2000\xE2\x86\x92L2000\n"});
    CHECK(lcap.content.find("\n2001\xE2\x86\x92") == std::string::npos);
    const auto ldet = ToolDetails(lcap);
    CHECK(ldet.GetString("page_stop") == "line_limit_reached");
    const auto& lr = RequireField(ldet, "range_returned");
    CHECK(lr.GetUint64("start_line") == 1U);
    CHECK(lr.GetUint64("end_line") == 2000U);
    CHECK(lr.GetUint64("total_lines") == 2500U);
    CHECK(RequireField(ldet, "next_read").GetUint64("offset") == 2001U);

    std::string cjk;
    for (int i = 0; i < 600; ++i) {
      for (int j = 0; j < 40; ++j) cjk += "\xE4\xB8\xAD";
      cjk.push_back('\n');
    }
    f.Write("cjk.txt", cjk);
    for (const auto& [path, metric] :
         std::array<std::pair<const char*, const char*>, 2>{
             {{"huge.log", "chars"}, {"cjk.txt", "est_tokens"}}}) {
      CAPTURE(path);
      const auto cap = f.Read(MakeReadArgs(path));
      REQUIRE(cap.success);
      const auto det = ToolDetails(cap);
      CHECK(det.GetString("page_stop") == "budget_exhausted");
      CHECK(RequireField(det, "next_read").GetUint64("offset").value_or(0U) >
            1U);
      CHECK(RequireField(det, "budget_used").GetUint64(metric).value_or(0U) >
            0U);
    }
  }

  SUBCASE("truncates a long line at a Unicode character boundary") {
    constexpr std::string_view kRocket = "\xF0\x9F\x9A\x80";
    std::string long_line;
    for (int i = 0; i < 2100; ++i) long_line += kRocket;
    long_line.push_back('\n');
    f.Write("long.txt", long_line);
    const auto soft = f.Read(R"({"path":"long.txt"})");
    REQUIRE(soft.success);
    CHECK(pike::test::CountSubstr(soft.content, kRocket) == 2000U);
    CHECK(soft.content.find("\xEF\xBF\xBD") == std::string::npos);
    CHECK(ToolDetails(soft).GetString("page_stop") == "end_of_file");
  }
}

TEST_CASE("ReadTool: encodings, line endings, and binary classification") {
  ToolHarness f;

  SUBCASE("UTF-8 BOM, CRLF/CR/Mixed notes, and lossy UTF-8 streaming") {
    f.Write("crlf.txt", "\xEF\xBB\xBFhello\r\nworld\r\n");
    const auto crlf = f.Read(R"({"path":"crlf.txt"})");
    REQUIRE(crlf.success);
    CheckContainsAll(crlf.content,
                     {"1\xE2\x86\x92hello\n2\xE2\x86\x92world\n", "[Note:"});
    const auto cdet = ToolDetails(crlf);
    CHECK(cdet.GetString("encoding") == "utf-8");
    CHECK(cdet.GetBool("bom") == true);
    CHECK(cdet.GetString("line_endings") == "crlf");

    f.Write("mixed.txt", "a\r\nb\nc\r");
    const auto mixed = f.Read(R"({"path":"mixed.txt"})");
    REQUIRE(mixed.success);
    CHECK(mixed.content.find("[Note:") != std::string::npos);
    CHECK(ToolDetails(mixed).GetString("line_endings") == "mixed");

    f.Write("lossy.txt", "caf\xE9\n\xC0\xAF\n");
    const auto lossy = f.Read(R"({"path":"lossy.txt"})");
    REQUIRE(lossy.success);
    CHECK(lossy.content.find("caf\xEF\xBF\xBD") != std::string::npos);
    CHECK(ToolDetails(lossy).GetBool("lossy") == true);

    std::string chunked(65534U, 'a');
    chunked += "\xF0\x9F\x98\x80\n";
    f.Write("chunk_utf8.txt", chunked);
    const auto ok_chunk = f.Read(R"({"path":"chunk_utf8.txt"})");
    REQUIRE(ok_chunk.success);
    CHECK(ToolDetails(ok_chunk).GetBool("lossy") == false);
  }

  SUBCASE("UTF-16LE/BE with BOM and BOM-less heuristic") {
    struct Utf16Case {
      const char* name;
      std::string data;
      const char* needle;
      const char* encoding;
      bool bom;
    };
    const std::vector<Utf16Case> cases{
        {"u16le.txt", EncodeUtf16(u"hi \x4E2D\nnext\n", false, true),
         "1\xE2\x86\x92hi \xE4\xB8\xAD\n", "utf-16le", true},
        {"u16be.txt", EncodeUtf16(u"be\n", true, true),
         "1\xE2\x86\x92"
         "be\n",
         "utf-16be", true},
        {"u16_nobom.txt",
         EncodeUtf16(u"plain ascii line one\nplain ascii line two\n", false,
                     false),
         "1\xE2\x86\x92plain ascii line one\n", "utf-16le", false},
    };
    for (const auto& tc : cases) {
      CAPTURE(tc.name);
      f.Write(tc.name, tc.data);
      const auto out = f.Read(MakeReadArgs(tc.name));
      REQUIRE(out.success);
      CHECK(out.content.find(tc.needle) != std::string::npos);
      if (tc.bom && std::string_view{tc.encoding} == "utf-16le") {
        CHECK(out.content.find("UTF-8") != std::string::npos);
      }
      const auto det = ToolDetails(out);
      CHECK(det.GetString("encoding") == tc.encoding);
      CHECK(det.GetBool("bom") == tc.bom);
    }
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
        {"ctl.txt", std::string(11, '\x01') + std::string(89, 'a')},
    }};
    for (const auto& [name, data] : binaries) {
      CAPTURE(name);
      f.Write(name, data);
      const auto out = f.Read(MakeReadArgs(name));
      CHECK_FALSE(out.success);
      CHECK(out.error.code == ErrorCode::kToolExecutionFailed);
      CHECK(out.content_blocks.empty());
    }
    f.Write("ok_ctl.txt", std::string(10, '\x01') + std::string(90, 'a'));
    f.Write("mz_text.txt", "MZ is just initials\n");
    CHECK(f.Read(R"({"path":"ok_ctl.txt"})").success);
    CHECK(f.Read(R"({"path":"mz_text.txt"})").success);
  }
}

TEST_CASE(
    "ReadTool: returns supported images only for models with image input") {
  ToolHarness f;
  const ToolBatchContext vision{.supports_image_input = true};

  SUBCASE("rejects images when the model lacks image input") {
    f.Write("sample.dat", MakeMinimalPng(4, 2));
    const auto gated = f.Read(R"({"path":"sample.dat"})");
    CHECK_FALSE(gated.success);
    CHECK(gated.error.code == ErrorCode::kToolExecutionFailed);
    CHECK(gated.content_blocks.empty());
  }

  SUBCASE("returns image blocks and metadata for PNG, JPEG, GIF and WebP") {
    f.Write("sample.dat", MakeMinimalPng(4, 2));
    f.Write("photo.jpg", MakeMinimalJpeg(6, 4));
    f.Write("anim.gif", MakeMinimalGif(3, 5));
    f.Write("vp8x.webp", MakeMinimalWebpVp8x(8, 5));
    f.Write("vp8l.webp", MakeMinimalWebpVp8l(7, 3));
    f.Write("vp8.webp", MakeMinimalWebpVp8(9, 4));
    for (const auto& [path, mime, dims] : std::array{
             std::array{"sample.dat", "image/png", "4x2"},
             std::array{"photo.jpg", "image/jpeg", "6x4"},
             std::array{"anim.gif", "image/gif", "3x5"},
             std::array{"vp8x.webp", "image/webp", "8x5"},
             std::array{"vp8l.webp", "image/webp", "7x3"},
             std::array{"vp8.webp", "image/webp", "9x4"},
         }) {
      CAPTURE(path);
      const auto out = f.Read(MakeReadArgs(path), "r", vision);
      REQUIRE(out.success);
      CheckContainsAll(out.content, {mime, dims});
      REQUIRE(out.content_blocks.size() == 2U);
      const auto* img =
          std::get_if<pike::ai::ImageBlock>(&out.content_blocks[1]);
      REQUIRE(img != nullptr);
      CHECK(img->mime_type == mime);
      const auto det = ToolDetails(out);
      const auto& meta = RequireField(det, "image_meta");
      CHECK(meta.GetString("mime_type") == mime);
      const auto w = meta.GetInt64("width"), h = meta.GetInt64("height");
      REQUIRE(w.has_value());
      REQUIRE(h.has_value());
      CHECK(std::to_string(*w) + "x" + std::to_string(*h) == dims);
      CHECK_FALSE(meta.Contains("data"));
      CHECK_FALSE(det.Contains("data"));
    }
  }

  SUBCASE("rejects malformed, unsupported, and oversized images") {
    std::string bad_riff = MakeMinimalWebpVp8x(8, 5);
    bad_riff[4] = '\x7F';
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
    const std::array<std::pair<const char*, std::string>, 7> bad_imgs{{
        {"no_iend.png", MakeMinimalPng(4, 2, 0, false).substr(0, 29)},
        {"no_idat.png", MakeMinimalPng(4, 2, 0, false)},
        {"no_eoi.jpg", MakeMinimalJpeg(4, 4).substr(0, 20)},
        {"no_sos.jpg", MakeMinimalJpeg(4, 4, false)},
        {"no_trailer.gif", MakeMinimalGif(2, 2).substr(0, 12)},
        {"bad_riff.webp", bad_riff},
        {"icon.bmp", bmp},
    }};
    for (const auto& [name, data] : bad_imgs) {
      CAPTURE(name);
      f.Write(name, data);
      const auto out = f.Read(MakeReadArgs(name), "r", vision);
      CHECK_FALSE(out.success);
      CHECK(out.error.code == ErrorCode::kToolExecutionFailed);
      CHECK(out.content_blocks.empty());
    }

    f.Write("wide.png", MakeMinimalPng(8001, 2));
    const auto wide = f.Read(R"({"path":"wide.png"})", "r", vision);
    CHECK_FALSE(wide.success);
    CHECK(wide.error.code == ErrorCode::kToolExecutionFailed);
    CHECK(wide.content_blocks.empty());
    CheckContainsAll(wide.error.message, {"8001x2", "magick"});
  }
}

TEST_CASE(
    "ReadTool: directories, special files, path recovery, and cancellation") {
  ToolHarness f;

  SUBCASE("directories sort dirs first, paginate, and reject negative offset") {
    pike::test::CreateDirectories(f.Path("sub/empty"));
    f.Write("sub/b.txt", "b\n");
    f.Write("sub/a.txt", "a\n");

    const auto dir = f.Read(R"({"path":"sub"})");
    REQUIRE(dir.success);
    CHECK(dir.content.starts_with("Directory: sub ("));
    CHECK(dir.content.find("\nempty/\na.txt\nb.txt\n") != std::string::npos);
    const auto ddet = ToolDetails(dir);
    CHECK(ddet.GetString("page_stop") == "end_of_file");
    CHECK(RequireField(ddet, "range_returned").GetUint64("total_entries") ==
          3U);

    const auto page = f.Read(R"({"path":"sub","offset":2,"limit":1})");
    REQUIRE(page.success);
    CHECK(page.content.starts_with("Directory: sub ("));
    CHECK(page.content.find("\na.txt\n") != std::string::npos);
    CheckContainsNone(page.content, {"empty/\n", "b.txt\n"});
    const auto pdet = ToolDetails(page);
    CHECK(pdet.GetString("page_stop") == "line_limit_reached");
    const auto& pr = RequireField(pdet, "range_returned");
    CHECK(pr.GetUint64("start_entry") == 2U);
    CHECK(pr.GetUint64("end_entry") == 2U);
    CHECK(pr.GetUint64("total_entries") == 3U);
    const auto& next = RequireField(pdet, "next_read");
    CHECK(next.GetUint64("offset") == 3U);
    CHECK(next.GetUint64("limit") == 1U);

    const auto empty = f.Read(R"({"path":"sub/empty"})");
    REQUIRE(empty.success);
    CHECK(empty.content.starts_with("Directory: sub/empty ("));
    CHECK(empty.content.find('\n') == std::string::npos);
    const auto edet = ToolDetails(empty);
    CHECK(edet.GetString("page_stop") == "empty_file");
    CHECK(RequireField(edet, "range_returned").GetUint64("total_entries") ==
          0U);

    const auto neg = f.Read(R"({"path":"sub","offset":-1})");
    CHECK_FALSE(neg.success);
    CHECK(neg.error.code == ErrorCode::kToolValidationFailed);
  }

  SUBCASE("FIFO, Unix socket, and /dev/null fail non-blockingly") {
    const std::string fifo = f.Path("pipe.fifo");
    REQUIRE(::mkfifo(fifo.c_str(), 0644) == 0);
    pike::UniqueFd rd(::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    pike::UniqueFd wr(::open(fifo.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC));
    REQUIRE(rd.Valid());
    REQUIRE(wr.Valid());
    const auto t0 = std::chrono::steady_clock::now();
    const auto fifo_out = f.Read(R"({"path":"pipe.fifo"})");
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds{5});
    CHECK_FALSE(fifo_out.success);
    CHECK(fifo_out.error.code == ErrorCode::kInvalidArgument);

    const std::string sock = f.Path("s.sock");
    pike::UniqueFd sfd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    REQUIRE(sfd.Valid());
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock.c_str(), sock.size() + 1);
    REQUIRE(::bind(sfd.Get(), reinterpret_cast<const sockaddr*>(&addr),
                   sizeof(addr)) == 0);
    const auto sock_out = f.Read(R"({"path":"s.sock"})");
    CHECK_FALSE(sock_out.success);
    CHECK(sock_out.error.code == ErrorCode::kInvalidArgument);

    const auto dev_out = f.Read(R"({"path":"/dev/null"})");
    CHECK_FALSE(dev_out.success);
    CHECK(dev_out.error.code == ErrorCode::kInvalidArgument);
    CHECK(dev_out.content_blocks.empty());
  }

  SUBCASE(
      "canonical look-alike sibling recovery and Did-you-mean suggestions") {
    f.Write("src/Screen\xE2\x80\xAFShot.txt", "found\n");
    f.Write("src/ReadRender.hpp", "hdr\n");
    f.Write("src/ReadRender.cpp", "impl\n");

    const auto rec = f.Read(R"({"path":"src/Screen Shot.txt"})");
    REQUIRE(rec.success);
    CHECK(rec.content.find("1\xE2\x86\x92"
                           "found\n") != std::string::npos);

    const auto sug = f.Read(R"({"path":"src/ReadRender.h"})");
    CHECK_FALSE(sug.success);
    CHECK(sug.error.code == ErrorCode::kNotFound);
    CheckContainsAll(sug.error.message,
                     {"src/ReadRender.hpp", "src/ReadRender.cpp"});
  }

  SUBCASE("pre-cancelled read aborts immediately") {
    f.Write("a.txt", "hi\n");
    pike::CancelSource cancel_src;
    cancel_src.Cancel();
    const std::vector<ToolCallRequest> calls{
        {.id = "c", .name = "read", .arguments = R"({"path":"a.txt"})"}};
    const auto out = RunTaskSync(
        f.loop, f.pipeline.ExecuteBatch(calls, {}, cancel_src.Token()),
        std::chrono::seconds{2});
    REQUIRE(out.size() == 1U);
    CHECK_FALSE(out[0].success);
    CHECK(out[0].error.code == ErrorCode::kCancelled);
  }
}
