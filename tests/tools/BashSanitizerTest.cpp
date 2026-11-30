#include "BashSanitizer.hpp"

#include <doctest/doctest.h>

#include <string>
#include <string_view>

namespace {

using pike::tools::bash_kernel::BashSanitizer;

std::string SanitizeChunks(std::initializer_list<std::string_view> chunks,
                           BashSanitizer& sanitizer) {
  std::string out;
  for (const std::string_view chunk : chunks) {
    out += sanitizer.Feed(chunk);
  }
  out += sanitizer.Flush();
  return out;
}

}  // namespace

TEST_CASE("BashSanitizer: streaming RFC 3629 UTF-8 DFA and lossy reporting") {
  SUBCASE(
      "multi-byte UTF-8 split across arbitrary chunk boundaries decodes "
      "losslessly") {
    BashSanitizer sanitizer;
    // "日本語🙂\n" split byte-by-byte across chunks.
    const std::string input =
        "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xF0\x9F\x99\x82\n";
    std::string out;
    for (const char ch : input) {
      out += sanitizer.Feed(std::string_view{&ch, 1U});
    }
    out += sanitizer.Flush();

    CHECK(out == input);
    CHECK_FALSE(sanitizer.IsLossy());
    CHECK_FALSE(sanitizer.IsBinary());
    CHECK(sanitizer.TotalBytes() == input.size());
  }

  SUBCASE("invalid UTF-8 sequences are replaced with U+FFFD and mark lossy") {
    BashSanitizer sanitizer;
    // Overlong 2-byte, lone continuation, UTF-16 surrogate, and truncated tail.
    const std::string out = SanitizeChunks(
        {"ok-", "\xC0\xAF", "-", "\x80", "-", "\xED\xA0\x80", "-", "\xE2\x82"},
        sanitizer);
    CHECK(out ==
          "ok-\xEF\xBF\xBD\xEF\xBF\xBD-\xEF\xBF\xBD-\xEF\xBF\xBD\xEF\xBF\xBD"
          "\xEF\xBF\xBD-\xEF\xBF\xBD");
    CHECK(sanitizer.IsLossy());
    CHECK_FALSE(sanitizer.IsBinary());
  }
}

TEST_CASE(
    "BashSanitizer: strips ANSI CSI, OSC, 2-byte ESC, and C0 controls across "
    "chunk boundaries") {
  SUBCASE("strips CSI SGR and cursor sequences split byte-by-byte") {
    BashSanitizer sanitizer;
    const std::string input = "\x1B[31;1merror\x1B[0m: \x1B[2K\x1B[?25hready\n";
    std::string out;
    for (const char ch : input) {
      out += sanitizer.Feed(std::string_view{&ch, 1U});
    }
    out += sanitizer.Flush();
    CHECK(out == "error: ready\n");
    CHECK_FALSE(sanitizer.IsLossy());
  }

  SUBCASE("strips OSC terminated by BEL and by ST split across chunks") {
    BashSanitizer sanitizer;
    const std::string out = SanitizeChunks(
        {"\x1B]0;window ", "title\x07hello ", "\x1B]8;;https://example.com",
         "\x1B", "\\link\x1B]8;;\x1B\\\n"},
        sanitizer);
    CHECK(out == "hello link\n");
    CHECK_FALSE(sanitizer.IsLossy());
  }

  SUBCASE("strips 2-byte and charset ESC sequences and non-whitespace C0") {
    BashSanitizer sanitizer;
    const std::string out = SanitizeChunks(
        {"\x1B", "M\x1B(B\x01\x02\x07\x08\x0B\x0C\x7F", "a\tb\nc\x1F"},
        sanitizer);
    CHECK(out == "a\tb\nc");
    CHECK_FALSE(sanitizer.IsLossy());
  }
}

TEST_CASE(
    "BashSanitizer: normalizes CRLF and collapses bare CR progress "
    "overwrites") {
  SUBCASE("normalizes CRLF including across chunk boundaries") {
    BashSanitizer sanitizer;
    const std::string out =
        SanitizeChunks({"line1\r", "\nline2\r\n", "line3\r"}, sanitizer);
    CHECK(out == "line1\nline2\nline3");
  }

  SUBCASE("collapses intra-line bare CR progress bars across chunks and ANSI") {
    BashSanitizer sanitizer;
    const std::string out = SanitizeChunks(
        {"10%", "\r\x1B[32m50%\x1B[0m", "\r100%", "\nnext\r\n"}, sanitizer);
    CHECK(out == "100%\nnext\n");
  }

  SUBCASE("flushes mega-lines without splitting multi-byte UTF-8 codepoints") {
    BashSanitizer sanitizer;
    // Emit > kMaxSanitizerPendingLineBytes of 3-byte UTF-8 ('あ' = 3 bytes)
    // with no newline, ensuring incremental emission stays valid UTF-8.
    std::string chunk;
    for (int i = 0; i < 6000; ++i) {
      chunk += "\xE3\x81\x82";
    }
    const std::string first = sanitizer.Feed(chunk);
    CHECK(!first.empty());
    // Every emitted boundary must decode cleanly with zero lossy replacements.
    BashSanitizer verify_first;
    std::string verified = verify_first.Feed(first);
    verified += verify_first.Flush();
    CHECK(verified == first);
    CHECK_FALSE(verify_first.IsLossy());

    const std::string rest = sanitizer.Flush();
    CHECK(first + rest == chunk);
  }
}

TEST_CASE(
    "BashSanitizer: first NUL byte triggers binary mode and halts emission") {
  SUBCASE("NUL in first chunk emits nothing and preserves total_bytes") {
    BashSanitizer sanitizer;
    const std::string_view raw{"abc\0def\0ghi", 11U};
    CHECK(sanitizer.Feed(raw).empty());
    CHECK(sanitizer.IsBinary());
    CHECK(sanitizer.Feed("more text\n").empty());
    CHECK(sanitizer.Flush().empty());
    CHECK(sanitizer.TotalBytes() == 21U);
  }

  SUBCASE(
      "NUL mid-stream halts subsequent emission while keeping total_bytes") {
    BashSanitizer sanitizer;
    CHECK(sanitizer.Feed("first line\n") == "first line\n");
    CHECK_FALSE(sanitizer.IsBinary());

    const std::string_view bin_chunk{"prefix\0binary", 13U};
    CHECK(sanitizer.Feed(bin_chunk).empty());
    CHECK(sanitizer.IsBinary());
    CHECK(sanitizer.Feed("after\n").empty());
    CHECK(sanitizer.Flush().empty());
    CHECK(sanitizer.TotalBytes() == 11U + 13U + 6U);
  }

  SUBCASE("live_delta streams partial lines immediately without duplication") {
    BashSanitizer sanitizer;
    std::string live1;
    CHECK(sanitizer.Feed("\x1B[32mfirst", &live1).empty());
    CHECK(live1 == "first");

    std::string live2;
    CHECK(sanitizer.Feed("-second\x1B[0m", &live2).empty());
    CHECK(live2 == "-second");

    std::string live_end;
    CHECK(sanitizer.Flush(&live_end) == "first-second");
    CHECK(live_end.empty());
  }
}
