#include "ImageTestData.hpp"
#include "PropertyTest.hpp"
#include "TestDsl.hpp"
#include "pike/support/ImageUtils.hpp"

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <array>
#include <cstring>

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::tools;

std::string EncodeUtf16(std::u16string_view units, bool be, bool bom) {
  std::string out;
  auto emit = [&](std::uint16_t u) {
    out.push_back(static_cast<char>(be ? (u >> 8U) : (u & 0xFFU)));
    out.push_back(static_cast<char>(be ? (u & 0xFFU) : (u >> 8U)));
  };
  if (bom) emit(0xFEFFU);
  for (const char16_t u : units) emit(static_cast<std::uint16_t>(u));
  return out;
}

void CheckReadFail(const ToolOutcome& out, ErrorCode code) {
  CHECK_FALSE(out.success);
  CHECK(out.error.code == code);
  CHECK(out.content_blocks.empty());
}

json::Value CheckReadOk(ToolHarness& f, std::string_view args,
                        std::string_view prefix, std::string_view stop,
                        std::initializer_list<std::string_view> has = {},
                        std::initializer_list<std::string_view> lacks = {}) {
  const auto out = f.Read(std::string{args});
  REQUIRE(out.success);
  CHECK(out.content.starts_with(prefix));
  CheckContainsAll(out.content, has);
  CheckContainsNone(out.content, lacks);
  const auto det = ToolDetails(out);
  CHECK(det.GetString("page_stop") == stop);
  return det;
}

// Compare each delivered fragment with the source, then follow the public
// cursor. Count columns independently by counting UTF-8 leading bytes.
std::optional<std::string> CheckPagedBytes(ToolHarness& f,
                                           const std::string& source,
                                           std::int64_t limit) {
  f.Write("pages.txt", source);
  std::string args = MakeReadArgs("pages.txt", 1, limit);
  std::string_view remaining{source};
  std::uint64_t line = 1;
  std::uint64_t column = 0;
  while (!remaining.empty()) {
    const auto out = f.Read(args);
    if (!out.success) return out.error.message;
    const auto details = ToolDetails(out);
    const auto* range = details.Find("range_returned");
    if (range == nullptr || range->GetUint64("start_line") != line) {
      return "wrong start line " + std::to_string(line);
    }
    const auto* next = details.Find("next_read");
    std::string_view rendered{out.content};
    const auto before = remaining.size();
    const auto count = range->GetUint64("line_count").value_or(0);
    for (std::uint64_t i = 0; i < count; ++i) {
      const auto end = rendered.find('\n');
      if (end == std::string_view::npos) return "missing displayed line";
      const auto row = rendered.substr(0, end);
      rendered.remove_prefix(end + 1);
      const auto expected = remaining.substr(0, remaining.find('\n'));
      const auto matched = std::ranges::mismatch(row, expected);
      const auto fragment =
          row.substr(0, static_cast<std::size_t>(matched.in1 - row.begin()));
      remaining.remove_prefix(fragment.size());
      if (fragment.size() != expected.size()) {
        if (i + 1 != count) return "page continued after partial line";
        if (details.GetString("page_stop") != "line_truncated") {
          return "partial line without a truncation stop";
        }
        column += static_cast<std::uint64_t>(std::ranges::count_if(
            fragment, [](unsigned char c) { return (c & 0xC0U) != 0x80U; }));
      } else {
        if (row != expected) return "changed bytes";
        remaining.remove_prefix(1);
        ++line;
        column = 0;
      }
    }
    if (before == remaining.size()) return "page made no progress";
    if (remaining.empty()) {
      if (next != nullptr) return "cursor after EOF";
      return std::nullopt;
    }
    if (next == nullptr) return "missing cursor";
    const auto actual = next->GetUint64("offset").value_or(0);
    const auto actual_column = next->GetUint64("column_offset").value_or(0);
    if (actual != line || actual_column != column) {
      return "expected cursor " + std::to_string(line) + ":" +
             std::to_string(column) + ", got " + std::to_string(actual) + ":" +
             std::to_string(actual_column);
    }
    args = json::Write(*next);
  }
  return std::nullopt;
}

}  // namespace

TEST_CASE("ReadTool: paged reads reconstruct every source byte") {
  ToolHarness f;
  using namespace pike::test::property;
  const Property<unsigned> pages{
      .generate = [](Rng& rng) { return rng.Below(6); },
      .run =
          [&](const std::vector<unsigned>& rows) {
            std::string source;
            for (const auto kind : rows) {
              if (kind != 0) source += std::to_string(source.size());
              if (kind == 2) source += std::string(2000, 'x');
              if (kind == 3) source += std::string(5000, 'y');
              if (kind == 4) {
                for (int i = 0; i < 2100; ++i) source += "𠮷";
              }
              if (kind == 5) source += std::string(1023, 'z');
              source += '\n';
            }
            return CheckPagedBytes(f, source, 4);
          },
      .print = [](unsigned kind) { return std::to_string(kind); },
  };
  CheckExhaustive(pages, {0, 1, 3}, Bound{.depth = 3});
  Check(pages, Budget{.max_ops = 8});

  std::string source;
  for (int i = 0; i < 100; ++i) {
    source += std::to_string(i) + std::string(1023, 'z') + '\n';
  }
  const auto failure = CheckPagedBytes(f, source, 100);
  CHECK_MESSAGE(!failure, failure.value_or(""));
}

TEST_CASE("Codemode: structured read resumes each partial line in order") {
  ToolHarness h;
  const std::string source =
      std::string(5000, 'a') + "\n" + std::string(5000, 'b') + "\nend\n";
  h.Write("pages.txt", source);
  const auto out = h.CodeJson(R"JS(
    const args = {path: 'pages.txt', structured: true, limit: 3};
    let bytes = '';
    for (let i = 0; i < 8; ++i) {
      const page = await tools.read(args);
      bytes += page.lines.join('\n');
      if (!page.next_column_offset) bytes += '\n';
      if (page.next_offset === undefined) return {bytes, truncated: page.truncated};
      if (!page.truncated) throw Error('cursor without truncation');
      args.offset = page.next_offset;
      args.column_offset = page.next_column_offset ?? 0;
    }
    throw Error('cursor failed to reach EOF');
  )JS");
  CHECK(out.GetBool("truncated") == false);
  CHECK(out.GetString("bytes") == source);
}

TEST_CASE("ReadTool: wrapper and nested reads stop at the first partial line") {
  ToolHarness h{
      ToolPipeline::Config{.selection = {.cli_tools = std::vector<std::string>{
                                             "+codemode", "+tool_call"}}}};
  h.Write("pages.txt", std::string(2001, 'x') + "\nlast\n");
  SUBCASE("tool_call") {
    const auto wrapped = h.Call(
        "tool_call", R"({"name":"read","arguments":{"path":"pages.txt"}})");
    REQUIRE(wrapped.success);
    CheckLacks(wrapped.content, "last\n");
    CheckHas(wrapped.content, "offset=1, column_offset=2000");
  }
  SUBCASE("raw script text") {
    const auto raw = h.Code("return await tools.read('pages.txt');");
    REQUIRE(raw.success);
    CheckLacks(raw.content, "last\n");
    CheckHas(raw.content, "offset=1, column_offset=2000");
  }
  SUBCASE("raw script distinguishes an empty file from past EOF") {
    h.Write("empty.txt", "");
    const auto result = h.CodeJson(R"JS(
      return {empty: await tools.read('empty.txt'),
              past: await tools.read('empty.txt', {offset: 2})};
    )JS");
    CHECK(result.GetString("empty") == "");
    CHECK(result.GetString("past").value_or("").contains("past EOF"));
  }
  SUBCASE("read_many") {
    const auto batch = h.CodeJson(R"JS(
      const [file] = await tools.read_many(['pages.txt']);
      return file;
    )JS");
    CHECK(batch.GetBool("truncated") == true);
    CheckUintFields(batch,
                    {{"next_offset", 1U}, {"next_column_offset", 2000U}});
    const auto& rows = RequireArray(batch, "lines", 1U);
    REQUIRE(rows[0].AsString() != nullptr);
    CHECK(*rows[0].AsString() == std::string(2000, 'x'));
  }
}

TEST_CASE("ReadTool: pagination, empty/EOF, negative offset, and budgets") {
  ToolHarness f;
  f.Write("notes.txt", "alpha\nbeta\ngamma\ndelta\n");
  f.Write("bare.txt", "one\ntwo");
  f.Write("empty.txt", "");
  f.Write("bom_only.txt", "\xEF\xBB\xBF");

  SUBCASE("full read, offset/limit, body-free details, and bare EOF") {
    const auto bad_zero_limit =
        f.Call("read", R"({"path":"notes.txt","limit":0})");
    CHECK_FALSE(bad_zero_limit.success);
    CHECK(bad_zero_limit.error.code == ErrorCode::kToolValidationFailed);

    for (const auto args :
         {R"({"path":"notes.txt","offset":0})",
          R"({"path":"notes.txt","offset":2147483648})",
          R"({"path":"notes.txt","offset":-2147483648})",
          R"({"path":"notes.txt","column_offset":2147483648})"}) {
      CheckReadFail(f.Read(args), ErrorCode::kToolValidationFailed);
    }
    CheckReadFail(f.Read(R"({"path":"notes.txt","column_offset":6})"),
                  ErrorCode::kToolValidationFailed);
    CheckReadFail(
        f.Read(R"({"path":"notes.txt","offset":-1,"column_offset":6})"),
        ErrorCode::kToolValidationFailed);
    CHECK(f.Read(R"({"path":"notes.txt","column_offset":5})")
              .content.starts_with("\nbeta\n"));
    const auto fd = CheckReadOk(f, R"({"path":"  notes.txt  "})", "alpha\n",
                                "end_of_file", {"alpha\nbeta\ngamma\ndelta\n"},
                                {"File:", "\xE2\x86\x92", "[Note:"});
    const auto& id = RequireField(fd, "file_identity");
    REQUIRE(id.IsObject());
    CHECK(id.Contains("dev"));
    CHECK(id.Contains("ino"));
    CHECK(id.GetUint64("size") == 23U);
    CHECK(id.Contains("mtime_ns"));
    const auto hash = fd.GetString("page_hash");
    REQUIRE(hash.has_value());
    CHECK_FALSE(hash->empty());
    CheckUintFields(
        RequireField(fd, "range_returned"),
        {{"start_line", 1U}, {"end_line", 4U}, {"total_lines", 4U}});
    CHECK_FALSE(fd.Contains("content"));

    const auto pd = CheckReadOk(
        f, R"({"path":"notes.txt","offset":2,"limit":2})", "beta\n",
        "line_limit_reached",
        {"beta\ngamma\n",
         "[Showing lines 2-3 of 4. Continue with offset=4, limit=2.]"},
        {"alpha\n", "delta\n", "\xE2\x86\x92"});
    CheckUintFields(
        RequireField(pd, "range_returned"),
        {{"start_line", 2U}, {"end_line", 3U}, {"total_lines", 4U}});
    const auto& cur = RequireField(pd, "next_read");
    CHECK(cur.GetString("path") == "notes.txt");
    CheckUintFields(cur, {{"offset", 4U}, {"limit", 2U}});

    (void)CheckReadOk(f, R"({"path":"bare.txt"})", "one\n", "end_of_file",
                      {"one\ntwo\n"}, {"File:", "\xE2\x86\x92"});
  }

  SUBCASE("empty files and soft past-EOF semantics") {
    struct Eof {
      std::string_view args, prefix, stop, past, needle;
      bool no_nl, bom;
      std::optional<std::uint64_t> lc, total;
    };
    const std::array<Eof, 5> cases{{
        {R"({"path":"empty.txt"})",
         "File: empty.txt (",
         "empty_file",
         "",
         "",
         true,
         false,
         0U,
         {}},
        {R"({"path":"empty.txt","offset":2})",
         "File: empty.txt (",
         "empty_file",
         "beyond_eof",
         "",
         true,
         false,
         {},
         {}},
        {R"({"path":"bom_only.txt"})",
         "File: bom_only.txt (",
         "empty_file",
         "",
         "",
         true,
         true,
         {},
         {}},
        {R"({"path":"notes.txt","offset":5})", "File: notes.txt (",
         "end_of_file", "at_eof", "", true, false, 0U, 4U},
        {R"({"path":"notes.txt","offset":99})", "File: notes.txt (",
         "end_of_file", "beyond_eof", "offset 99 is past EOF; file has 4 lines",
         true, false, 0U, 4U},
    }};
    for (const auto& tc : cases) {
      CAPTURE(tc.args);
      const auto out = f.Read(std::string{tc.args});
      REQUIRE(out.success);
      CHECK(out.content.starts_with(tc.prefix));
      if (tc.no_nl) CheckLacks(out.content, "\n");
      if (!tc.needle.empty()) CheckHas(out.content, tc.needle);
      const auto det = ToolDetails(out);
      CHECK(det.GetString("page_stop") == tc.stop);
      if (tc.bom) CHECK(det.GetBool("bom") == true);
      const auto& r = RequireField(det, "range_returned");
      if (!tc.past.empty()) CHECK(r.GetString("past_eof") == tc.past);
      if (tc.lc) CHECK(r.GetUint64("line_count") == *tc.lc);
      if (tc.total) CHECK(r.GetUint64("total_lines") == *tc.total);
    }
  }

  SUBCASE("negative offset tail, large offset, multi-budget caps, long line") {
    const auto td = CheckReadOk(
        f, R"({"path":"notes.txt","offset":-2})", "gamma\n", "end_of_file",
        {"gamma\ndelta\n", "[Lines 3-4 of 4 (end of file).]"},
        {"beta\n", "\xE2\x86\x92"});
    CheckUintFields(RequireField(td, "range_returned"),
                    {{"start_line", 3U}, {"end_line", 4U}});

    std::string big_t;
    big_t.reserve(4U * 1024U * 1024U + 8192U);
    int lines = 0;
    while (big_t.size() < 4U * 1024U * 1024U + 4096U)
      big_t += "tail_row_" + std::to_string(++lines) + "_" +
               std::string(48, 'z') + "\n";
    f.Write("big_tail.log", big_t);
    const auto big = f.Read(R"({"path":"big_tail.log","offset":-3})");
    REQUIRE(big.success);
    CheckHas(big.content, "line numbers omitted]");
    const auto bd = ToolDetails(big);
    CHECK(bd.GetString("page_stop") == "end_of_file");
    CHECK(RequireField(bd, "range_returned").GetBool("line_numbers_omitted") ==
          true);
    CheckLacks(big.content, "\xE2\x86\x92");
    for (int l = lines - 2; l <= lines; ++l)
      CheckHas(big.content, "tail_row_" + std::to_string(l) + "_");
    CheckContainsNone(
        big.content,
        {"tail_row_1_", "tail_row_" + std::to_string(lines - 3) + "_"});

    std::string huge, many, cjk;
    huge.reserve(25000U * 72U);
    for (int i = 1; i <= 25000; ++i)
      huge += "row_" + std::to_string(i) + "_" + std::string(58, 'x') + "\n";
    for (int i = 1; i <= 2500; ++i) many += "L" + std::to_string(i) + "\n";
    for (int i = 0; i < 600; ++i) {
      for (int j = 0; j < 40; ++j) cjk += "\xE4\xB8\xAD";
      cjk.push_back('\n');
    }
    f.Write("huge.log", huge);
    f.Write("many.txt", many);
    f.Write("cjk.txt", cjk);

    const auto md = CheckReadOk(
        f, R"({"path":"huge.log","offset":12000,"limit":50})", "row_12000_",
        "line_limit_reached",
        {"row_12000_", "row_12049_", "Continue with offset=12050, limit=50."},
        {"\xE2\x86\x92"});
    CheckUintFields(RequireField(md, "range_returned"),
                    {{"start_line", 12000U},
                     {"end_line", 12049U},
                     {"total_lines", 25000U}});
    CheckUintFields(RequireField(md, "next_read"),
                    {{"offset", 12050U}, {"limit", 50U}});

    const auto ld = CheckReadOk(
        f, R"({"path":"many.txt"})", "L1\n", "line_limit_reached",
        {"L1\n", "L2000\n",
         "[Showing lines 1-2000 of 2500. Continue with offset=2001.]"},
        {"L2001\n", "\xE2\x86\x92"});
    CheckUintFields(
        RequireField(ld, "range_returned"),
        {{"start_line", 1U}, {"end_line", 2000U}, {"total_lines", 2500U}});
    CHECK(RequireField(ld, "next_read").GetUint64("offset") == 2001U);

    for (const auto& [path, metric] :
         std::array<std::pair<const char*, const char*>, 2>{
             {{"huge.log", "chars"}, {"cjk.txt", "est_tokens"}}}) {
      CAPTURE(path);
      const auto d = CheckReadOk(f, MakeReadArgs(path), "", "budget_exhausted",
                                 {"Continue with offset="}, {"\xE2\x86\x92"});
      CHECK(RequireField(d, "next_read").GetUint64("offset").value_or(0U) > 1U);
      CHECK(RequireField(d, "budget_used").GetUint64(metric).value_or(0U) > 0U);
    }

    constexpr std::string_view kR = "\xF0\x9F\x9A\x80";
    std::string ll;
    for (int i = 0; i < 2100; ++i) ll += kR;
    f.Write("long.txt", ll + "\n");
    const auto soft = f.Read(R"({"path":"long.txt"})");
    REQUIRE(soft.success);
    CHECK(CountSubstr(soft.content, kR) == 2000U);
    CheckLacks(soft.content, "\xEF\xBF\xBD");
    CHECK(ToolDetails(soft).GetString("page_stop") == "line_truncated");
  }
}

TEST_CASE("ReadTool: encodings, binary, images, directories, special, cancel") {
  ToolHarness f;
  const ToolBatchContext vision{.supports_image_input = true};

  SUBCASE("UTF-8/16 encodings, line endings, and binary rejection") {
    f.Write("crlf.txt", "\xEF\xBB\xBFhello\r\nworld\r\n");
    const auto cd =
        CheckReadOk(f, R"({"path":"crlf.txt"})", "hello\n", "end_of_file",
                    {"hello\nworld\n", "[Note:"}, {"File:", "\xE2\x86\x92"});
    CheckStrFields(cd, {{"encoding", "utf-8"}, {"line_endings", "crlf"}});
    CHECK(cd.GetBool("bom") == true);

    f.Write("mixed.txt", "a\r\nb\nc\r");
    CHECK(CheckReadOk(f, R"({"path":"mixed.txt"})", "a\n", "end_of_file",
                      {"[Note:"})
              .GetString("line_endings") == "mixed");
    f.Write("lossy.txt", "caf\xE9\n\xC0\xAF\n");
    CHECK(CheckReadOk(f, R"({"path":"lossy.txt"})", "caf\xEF\xBF\xBD",
                      "end_of_file", {"caf\xEF\xBF\xBD"})
              .GetBool("lossy") == true);
    f.Write("chunk_utf8.txt", std::string(65534U, 'a') + "\xF0\x9F\x98\x80\n");
    CHECK(
        CheckReadOk(f, R"({"path":"chunk_utf8.txt"})", "aaaa", "line_truncated")
            .GetBool("lossy") == false);

    struct U16 {
      const char *name, *needle, *enc;
      std::string data;
      bool bom;
    };
    for (const auto& tc : std::vector<U16>{
             {"u16le.txt", "hi \xE4\xB8\xAD\n", "utf-16le",
              EncodeUtf16(u"hi \x4E2D\nnext\n", false, true), true},
             {"u16be.txt", "be\n", "utf-16be", EncodeUtf16(u"be\n", true, true),
              true},
             {"u16_nobom.txt", "plain ascii line one\n", "utf-16le",
              EncodeUtf16(u"plain ascii line one\nplain ascii line two\n",
                          false, false),
              false}}) {
      CAPTURE(tc.name);
      f.Write(tc.name, tc.data);
      const auto out = f.Read(MakeReadArgs(tc.name));
      REQUIRE(out.success);
      CheckHas(out.content, tc.needle);
      if (tc.bom && std::string_view{tc.enc} == "utf-16le")
        CheckHas(out.content, "UTF-8");
      const auto d = ToolDetails(out);
      CHECK(d.GetString("encoding") == tc.enc);
      CHECK(d.GetBool("bom") == tc.bom);
    }

    for (const auto& [name, data] :
         std::array<std::pair<const char*, std::string>, 4>{
             {{"bin.elf", std::string("\x7F"
                                      "ELF\x02\x01\x01\x00",
                                      8) +
                              std::string(32, '\0')},
              {"arc.zip", std::string("PK\x03\x04\x14\x00\x00\x00", 8)},
              {"nul.txt", std::string("abc\0def", 7)},
              {"ctl.txt", std::string(11, '\x01') + std::string(89, 'a')}}}) {
      CAPTURE(name);
      f.Write(name, data);
      CheckReadFail(f.Read(MakeReadArgs(name)),
                    ErrorCode::kToolExecutionFailed);
    }
    f.Write("ok_ctl.txt", std::string(10, '\x01') + std::string(90, 'a'));
    f.Write("mz_text.txt", "MZ is just initials\n");
    CHECK(f.Read(R"({"path":"ok_ctl.txt"})").success);
    CHECK(f.Read(R"({"path":"mz_text.txt"})").success);
  }

  SUBCASE("pdf: native DocumentBlock attachment and page-limit guard") {
    const std::string small_pdf =
        "%PDF-1.7\n1 0 obj\n<< /Type /Pages /Count 3 >>\nendobj\n%%EOF\n";
    f.Write("spec.pdf", small_pdf);
    const auto out = f.Read(R"({"path":"spec.pdf"})");
    REQUIRE(out.success);
    CheckContainsAll(out.content,
                     {"File: spec.pdf", "application/pdf", "3 pages"});
    REQUIRE(out.content_blocks.size() == 2U);
    const auto* doc = std::get_if<ai::DocumentBlock>(&out.content_blocks[1]);
    REQUIRE(doc != nullptr);
    CHECK(doc->media_type == "application/pdf");
    CHECK(doc->filename == "spec.pdf");
    CHECK(doc->page_count == std::optional<std::uint32_t>{3U});
    const auto decoded = Base64Decode(doc->data_base64);
    REQUIRE(decoded.has_value());
    CHECK(*decoded == small_pdf);
    const auto det = ToolDetails(out);
    const auto& meta = RequireField(det, "pdf_meta");
    CHECK(meta.GetString("mime_type") == "application/pdf");
    CHECK(meta.GetInt64("page_count") == 3);

    const std::string huge_pages_pdf =
        "%PDF-1.7\n1 0 obj\n<< /Type /Pages /Count 150 >>\nendobj\n%%EOF\n";
    f.Write("huge.pdf", huge_pages_pdf);
    const auto fail_pages = f.Read(R"({"path":"huge.pdf"})");
    CheckReadFail(fail_pages, ErrorCode::kToolExecutionFailed);
    CheckContainsAll(fail_pages.error.message, {"150 pages", "100-page"});
  }

  SUBCASE(
      "images: non-vision persistence, BMP transcode, formats, malformed, "
      "oversized") {
    f.Write("sample.dat", MakeMinimalPng(4, 2));
    // Non-vision context still persists ImageBlock for later model switching
    // (ContextPipeline filters per-request).
    const auto non_vision_out = f.Read(R"({"path":"sample.dat"})");
    REQUIRE(non_vision_out.success);
    REQUIRE(non_vision_out.content_blocks.size() == 2U);
    CHECK(std::holds_alternative<ai::ImageBlock>(
        non_vision_out.content_blocks[1]));

    f.Write("photo.jpg", MakeMinimalJpeg(6, 4));
    f.Write("anim.gif", MakeMinimalGif(3, 5));
    f.Write("vp8x.webp", MakeMinimalWebpVp8x(8, 5));
    f.Write("vp8l.webp", MakeMinimalWebpVp8l(7, 3));
    f.Write("vp8.webp", MakeMinimalWebpVp8(9, 4));
    for (const auto& [path, mime, dims] :
         std::array{std::array{"sample.dat", "image/png", "4x2"},
                    std::array{"photo.jpg", "image/jpeg", "6x4"},
                    std::array{"anim.gif", "image/gif", "3x5"},
                    std::array{"vp8x.webp", "image/webp", "8x5"},
                    std::array{"vp8l.webp", "image/webp", "7x3"},
                    std::array{"vp8.webp", "image/webp", "9x4"}}) {
      CAPTURE(path);
      const auto out = f.Read(MakeReadArgs(path), "r", vision);
      REQUIRE(out.success);
      CheckContainsAll(out.content, {mime, dims});
      REQUIRE(out.content_blocks.size() == 2U);
      const auto* img = std::get_if<ai::ImageBlock>(&out.content_blocks[1]);
      REQUIRE(img != nullptr);
      CHECK(img->mime_type == mime);
      const auto det = ToolDetails(out);
      const auto& meta = RequireField(det, "image_meta");
      CHECK(meta.GetString("mime_type") == mime);
      const auto w = meta.GetInt64("width"), ht = meta.GetInt64("height");
      REQUIRE(w.has_value());
      REQUIRE(ht.has_value());
      CHECK(std::to_string(*w) + "x" + std::to_string(*ht) == dims);
      CHECK_FALSE(meta.Contains("data"));
      CHECK_FALSE(det.Contains("data"));
    }

    // Valid 2x3 24-bit BMP is transcoded to PNG/JPEG cleanly.
    // Row stride for 2 pixels at 24bpp = 6 bytes, padded to 4-byte boundary = 8
    // bytes; 3 rows = 24 bytes; total = 54 + 24 = 78 bytes.
    std::string valid_bmp(78, '\0');
    valid_bmp[0] = 'B';
    valid_bmp[1] = 'M';
    valid_bmp[2] = 78;
    valid_bmp[10] = 54;
    valid_bmp[14] = 40;
    valid_bmp[18] = 2;
    valid_bmp[22] = 3;
    valid_bmp[26] = 1;
    valid_bmp[28] = 24;
    f.Write("valid.bmp", valid_bmp);
    const auto bmp_out = f.Read(R"({"path":"valid.bmp"})", "r", vision);
    REQUIRE(bmp_out.success);
    REQUIRE(bmp_out.content_blocks.size() == 2U);
    const auto* bmp_img =
        std::get_if<ai::ImageBlock>(&bmp_out.content_blocks[1]);
    REQUIRE(bmp_img != nullptr);
    CHECK((bmp_img->mime_type == "image/png" ||
           bmp_img->mime_type == "image/jpeg"));
    CheckHas(bmp_out.content, "2x3");

    std::string bad_riff = MakeMinimalWebpVp8x(8, 5);
    bad_riff[4] = '\x7F';
    // Truncated BMP (58 bytes for 2x3 24-bit needs 78 bytes).
    std::string bad_bmp(58, '\0');
    bad_bmp[0] = 'B';
    bad_bmp[1] = 'M';
    bad_bmp[2] = 58;
    bad_bmp[10] = 54;
    bad_bmp[14] = 40;
    bad_bmp[18] = 2;
    bad_bmp[22] = 3;
    bad_bmp[26] = 1;
    bad_bmp[28] = 24;
    for (const auto& [name, data] :
         std::array<std::pair<const char*, std::string>, 7>{
             {{"no_iend.png", MakeMinimalPng(4, 2, 0, false).substr(0, 29)},
              {"no_idat.png", MakeMinimalPng(4, 2, 0, false)},
              {"no_eoi.jpg", MakeMinimalJpeg(4, 4).substr(0, 20)},
              {"no_sos.jpg", MakeMinimalJpeg(4, 4, false)},
              {"no_trailer.gif", MakeMinimalGif(2, 2).substr(0, 12)},
              {"bad_riff.webp", bad_riff},
              {"bad.bmp", bad_bmp}}}) {
      CAPTURE(name);
      f.Write(name, data);
      CheckReadFail(f.Read(MakeReadArgs(name), "r", vision),
                    ErrorCode::kToolExecutionFailed);
    }

    f.Write("wide.png", MakeMinimalPng(8001, 2));
    const auto wide = f.Read(R"({"path":"wide.png"})", "r", vision);
    CheckReadFail(wide, ErrorCode::kToolExecutionFailed);
    CheckContainsAll(wide.error.message, {"8001x2", "magick"});
  }

  SUBCASE(
      "images: auto-resize oversized PNG and respect "
      "auto_resize_images=false") {
    f.Write("large_banner.png", MakeValidPng(2400, 400));
    const auto resized = f.Read(R"({"path":"large_banner.png"})", "r", vision);
    REQUIRE(resized.success);
    CheckContainsAll(
        resized.content,
        {"2000x333",
         "[Image: original 2400x400, displayed at 2000x333. Multiply "
         "coordinates by 1.20 to map to original image.]"});
    REQUIRE(resized.content_blocks.size() == 2U);
    const auto* img = std::get_if<ai::ImageBlock>(&resized.content_blocks[1]);
    REQUIRE(img != nullptr);
    CHECK((img->mime_type == "image/png" || img->mime_type == "image/jpeg"));
    const auto raw_out = Base64Decode(img->data);
    REQUIRE(raw_out.has_value());
    const auto dims = ParseImageDimensions(
        {reinterpret_cast<const std::uint8_t*>(raw_out->data()),
         raw_out->size()},
        img->mime_type);
    REQUIRE(dims.has_value());
    CHECK(dims->width <= 2000U);
    CHECK(dims->height <= 2000U);
    CHECK(dims->width == 2000U);
    CHECK(dims->height == 333U);
    const auto det = ToolDetails(resized);
    const auto& meta = RequireField(det, "image_meta");
    CHECK(meta.GetBool("resized") == true);
    CHECK(meta.GetInt64("original_width") == 2400);
    CHECK(meta.GetInt64("original_height") == 400);
    CHECK(meta.GetInt64("width") == 2000);
    CHECK(meta.GetInt64("height") == 333);

    // >3.75 MiB raw image succeeds when auto_resize_images=true, fails when
    // auto_resize_images=false.
    f.Write("over_raw_cap.png", MakeValidPng(2400, 600));
    const auto ok_over_cap =
        f.Read(R"({"path":"over_raw_cap.png"})", "r", vision);
    REQUIRE(ok_over_cap.success);
    CheckHas(ok_over_cap.content, "2000x500");

    ToolBatchContext no_resize = vision;
    no_resize.auto_resize_images = false;
    const auto fail_over_cap =
        f.Read(R"({"path":"over_raw_cap.png"})", "r", no_resize);
    CheckReadFail(fail_over_cap, ErrorCode::kToolExecutionFailed);
    CheckHas(fail_over_cap.error.message, "magick");

    f.Write("too_wide_no_resize.png", MakeMinimalPng(8001, 2));
    const auto fail_wide =
        f.Read(R"({"path":"too_wide_no_resize.png"})", "r", no_resize);
    CheckReadFail(fail_wide, ErrorCode::kToolExecutionFailed);
    CheckContainsAll(fail_wide.error.message, {"8001x2", "magick"});

    // Model-adaptive max_image_dimension override (e.g. Claude 1568px).
    ToolBatchContext claude_vision = vision;
    claude_vision.max_image_dimension = 1568U;
    const auto claude_resized =
        f.Read(R"({"path":"large_banner.png"})", "r", claude_vision);
    REQUIRE(claude_resized.success);
    CheckHas(claude_resized.content, "1568x261");
    const auto claude_det = ToolDetails(claude_resized);
    CHECK(RequireField(claude_det, "image_meta").GetInt64("width") == 1568);
  }

  SUBCASE("directories, special files, path recovery, and cancellation") {
    CreateDirectories(f.Path("sub/empty"));
    f.Write("sub/b.txt", "b\n");
    f.Write("sub/a.txt", "a\n");

    const auto dd = CheckReadOk(f, R"({"path":"sub"})", "Directory: sub (",
                                "end_of_file", {"\na.txt\nb.txt\nempty/\n"});
    CHECK(RequireField(dd, "range_returned").GetUint64("total_entries") == 3U);

    const auto pd = CheckReadOk(f, R"({"path":"sub","offset":2,"limit":1})",
                                "Directory: sub (", "line_limit_reached",
                                {"\nb.txt\n"}, {"empty/\n", "a.txt\n"});
    CheckUintFields(
        RequireField(pd, "range_returned"),
        {{"start_entry", 2U}, {"end_entry", 2U}, {"total_entries", 3U}});
    CheckUintFields(RequireField(pd, "next_read"),
                    {{"offset", 3U}, {"limit", 1U}});

    const auto ed =
        CheckReadOk(f, R"({"path":"sub/empty"})", "Directory: sub/empty (",
                    "empty_file", {}, {"\n"});
    CHECK(RequireField(ed, "range_returned").GetUint64("total_entries") == 0U);
    CheckReadFail(f.Read(R"({"path":"sub","offset":-1})"),
                  ErrorCode::kToolValidationFailed);

    const std::string fifo = f.Path("pipe.fifo"), sock = f.Path("s.sock");
    REQUIRE(::mkfifo(fifo.c_str(), 0644) == 0);
    UniqueFd rd(::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    UniqueFd wr(::open(fifo.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC));
    REQUIRE(rd.Valid());
    REQUIRE(wr.Valid());
    const auto t0 = std::chrono::steady_clock::now();
    CheckReadFail(f.Read(R"({"path":"pipe.fifo"})"),
                  ErrorCode::kInvalidArgument);
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds{5});

    UniqueFd sfd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    REQUIRE(sfd.Valid());
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock.c_str(), sock.size() + 1);
    REQUIRE(::bind(sfd.Get(), reinterpret_cast<const sockaddr*>(&addr),
                   sizeof(addr)) == 0);
    CheckReadFail(f.Read(R"({"path":"s.sock"})"), ErrorCode::kInvalidArgument);
    CheckReadFail(f.Read(R"({"path":"/dev/null"})"),
                  ErrorCode::kInvalidArgument);

    f.Write("src/Screen\xE2\x80\xAFShot.txt", "found\n");
    f.Write("src/ReadRender.hpp", "hdr\n");
    f.Write("src/ReadRender.cpp", "impl\n");
    (void)CheckReadOk(f, R"({"path":"src/Screen Shot.txt"})", "found\n",
                      "end_of_file", {"found\n"}, {"File:", "\xE2\x86\x92"});
    const auto sug = f.Read(R"({"path":"src/ReadRender.h"})");
    CheckReadFail(sug, ErrorCode::kNotFound);
    CheckContainsAll(sug.error.message,
                     {"src/ReadRender.hpp", "src/ReadRender.cpp"});

    f.Write("a.txt", "hi\n");
    CancelSource cs;
    cs.Cancel();
    const auto co = RunTaskSync(
        f.loop,
        f.pipeline.ExecuteBatch(
            std::vector<ToolCallRequest>{{.id = "c",
                                          .name = "read",
                                          .arguments = R"({"path":"a.txt"})"}},
            {}, cs.Token()),
        std::chrono::seconds{2});
    REQUIRE(co.size() == 1U);
    CheckReadFail(co[0], ErrorCode::kCancelled);
  }

  SUBCASE("large-offset ASCII skip and a partial line crossing chunks") {
    std::string big_log;
    big_log.reserve(400U * 1024U);
    for (int i = 1; i <= 5000; ++i) {
      big_log +=
          "line-" + std::to_string(i) + "-" + std::string(64U, 'x') + "\n";
    }
    f.Write("big_skip.log", big_log);
    const auto d = CheckReadOk(f, MakeReadArgs("big_skip.log", 4500, 3),
                               "line-4500-", "line_limit_reached",
                               {"line-4500-", "line-4502-"}, {"\xE2\x86\x92"});
    CheckStrFields(d, {{"encoding", "utf-8"}, {"line_endings", "lf"}});
    CHECK(d.GetBool("lossy") == false);

    std::string mega(320U * 1024U, 'm');
    mega += "\nsecond-line-ok\n";
    f.Write("mega_line.txt", mega);
    const auto md = CheckReadOk(
        f, MakeReadArgs("mega_line.txt", 1, 5), "mmmm", "line_truncated",
        {"mmmm", "Continue with offset=1, column_offset=2000"},
        {"second-line-ok", "\xE2\x86\x92"});
    CHECK(md.GetBool("lossy") == false);
    const auto rest = f.Read(
        R"({"path":"mega_line.txt","offset":1,"column_offset":326000,"limit":5})");
    REQUIRE(rest.success);
    CHECK(rest.content.starts_with(std::string(1680, 'm') +
                                   "\nsecond-line-ok\n"));
  }

  SUBCASE("large tail cursors resume partial lines from EOF") {
    std::string source(4U * 1024U * 1024U, 'a');
    source += "\n" + std::string(2001, 'b') + "\nend\n";
    f.Write("tail.txt", source);
    const auto page = f.Read(R"({"path":"tail.txt","offset":-2})");
    REQUIRE(page.success);
    CheckContainsAll(page.content,
                     {"Continue with offset=-2, column_offset=2000."});
    CheckLacks(page.content, "end\n");
    const auto details = ToolDetails(page);
    const auto rest = f.Read(json::Write(RequireField(details, "next_read")));
    REQUIRE(rest.success);
    CHECK(rest.content.starts_with("b\nend\n"));
  }

  SUBCASE("reverse scan reports an unresolved line start") {
    f.Write("tail.txt", std::string(8U * 1024U * 1024U + 1U, 'a'));
    const auto out = f.Read(R"({"path":"tail.txt","offset":-1})");
    CheckReadFail(out, ErrorCode::kToolValidationFailed);
    CheckHas(out.error.message, "incomplete reverse scan");
  }

  SUBCASE("column offset resumes a soft-capped line") {
    f.Write("unicode-long.txt", std::string(2200U, 'x') + "alpha\n");
    const auto first = f.Read(R"({"path":"unicode-long.txt","limit":1})");
    REQUIRE(first.success);

    CheckContainsAll(first.content,
                     {"Continue with offset=1, column_offset=2000, limit=1."});

    const auto rest = f.Read(
        R"({"path":"unicode-long.txt","offset":1,"column_offset":2000,"limit":1})");
    REQUIRE(rest.success);

    CHECK(rest.content.starts_with(std::string(200U, 'x') + "alpha\n"));
  }

  SUBCASE("raw un-prefixed read and truncated symbol jump-map") {
    std::string src;
    src += "// file header\n";
    src += "class EarlyClass {\n";
    src += "  int x;\n";
    src += "};\n";
    for (int i = 5; i <= 20; ++i) {
      src += "// filler line " + std::to_string(i) + "\n";
    }
    src += "class RemainingWidget {\n";
    src += "    def nested_method(self, arg):\n";
    src += "        def deeply_nested_ignored():\n";
    src += "            pass\n";
    src += "};\n";
    src += "export function buildPipeline(cfg) {\n";
    src += "  return cfg;\n";
    src += "}\n";
    src += "pub fn execute_plan() {\n";
    src += "}\n";
    f.Write("symbols.cpp", src);

    // Full read from line 1 emits strictly raw lines with no header or arrows.
    const auto full = f.Read(R"({"path":"symbols.cpp"})");
    REQUIRE(full.success);
    CHECK(full.content == src);
    CheckContainsNone(full.content,
                      {"File:", "\xE2\x86\x92", "[Remaining symbols:"});

    // Truncated read from line 1 appends [Remaining symbols: ...] for defs
    // strictly after the returned page, skipping >4-space nested defs.
    const auto trunc = f.Read(R"({"path":"symbols.cpp","limit":10})");
    REQUIRE(trunc.success);
    const std::size_t sym_pos = trunc.content.find("[Remaining symbols: ");
    REQUIRE(sym_pos != std::string::npos);
    const std::string_view sym_note =
        std::string_view{trunc.content}.substr(sym_pos);
    CheckContainsAll(sym_note, {"L21 class RemainingWidget",
                                "L22 def nested_method(self, arg)",
                                "L26 export function buildPipeline(cfg)",
                                "L29 pub fn execute_plan()"});
    CheckContainsNone(sym_note, {"EarlyClass", "deeply_nested_ignored"});
    CheckLacks(trunc.content, "\xE2\x86\x92");
  }

  SUBCASE(
      "adaptive blind large-file read preview (>24KB) and 24-symbol jump-map") {
    std::string big;
    for (int i = 1; i <= 700; ++i) {
      big += "const line_" + std::to_string(i) + " = \"" +
             std::string(30, 'a') + "\";\n";
    }
    // Add 20 top-level symbols strictly after line 500.
    for (int s = 1; s <= 20; ++s) {
      big += "export function sym_" + std::to_string(s) + "() {}\n";
    }
    REQUIRE(big.size() > 24'000U);
    f.Write("large.ts", big);

    // Blind read without limit or offset>1 caps at 500 lines / 20KB and emits
    // expanded [Remaining symbols: ...] with >12 symbols.
    const auto blind = f.Read(R"({"path":"large.ts"})");
    REQUIRE(blind.success);
    const auto blind_det = ToolDetails(blind);
    const auto end_line =
        RequireField(blind_det, "range_returned").GetUint64("end_line");
    REQUIRE(end_line.has_value());
    CHECK(*end_line <= 500U);
    CHECK(blind.content.size() <= 22'000U);
    const std::size_t sym_pos = blind.content.find("[Remaining symbols: ");
    REQUIRE(sym_pos != std::string::npos);
    const std::string_view sym_note =
        std::string_view{blind.content}.substr(sym_pos);
    CheckContainsAll(sym_note, {"sym_1()", "sym_13()", "sym_18()"});

    // Explicit limit bypasses blind preview cap and uses full 50K/2000 budget.
    const auto explicit_lim = f.Read(R"({"path":"large.ts","limit":800})");
    REQUIRE(explicit_lim.success);
    CHECK(RequireField(ToolDetails(explicit_lim), "range_returned")
              .GetUint64("end_line") == 720U);

    // Explicit offset != 1 also bypasses blind preview cap.
    const auto explicit_off = f.Read(R"({"path":"large.ts","offset":2})");
    REQUIRE(explicit_off.success);
    CHECK(RequireField(ToolDetails(explicit_off), "range_returned")
              .GetUint64("end_line") == 720U);
  }
}
