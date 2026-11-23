#include <doctest/doctest.h>

#include "BashOutput.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace {

using pike::ProcDriver;
using pike::tools::detail::BashOutputAccumulator;
using pike::tools::detail::BashOutputLimits;
using pike::tools::detail::BashOutputResult;
using pike::tools::detail::CapLineLengths;
using pike::tools::detail::CreateTrackedTempFile;
using pike::tools::detail::FormatByteSize;
using pike::tools::detail::RemoveTrackedSpillFile;
using pike::tools::detail::SanitizeBashText;
using pike::tools::detail::SanitizeUtf8;

std::string ReadWholePath(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  REQUIRE(fd >= 0);
  std::string out;
  char buf[4096];
  ssize_t n = 0;
  while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
    out.append(buf, static_cast<std::size_t>(n));
  }
  REQUIRE(::close(fd) == 0);
  return out;
}

bool IsValidUtf8NoNul(std::string_view s) {
  std::size_t i = 0;
  while (i < s.size()) {
    const auto b0 = static_cast<unsigned char>(s[i]);
    if (b0 == 0) {
      return false;
    }
    if (b0 < 0x80u) {
      ++i;
      continue;
    }
    std::size_t len = 0;
    std::uint32_t cp = 0;
    std::uint32_t min_cp = 0;
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
      len = 2;
      cp = b0 & 0x1Fu;
      min_cp = 0x80u;
    } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
      len = 3;
      cp = b0 & 0x0Fu;
      min_cp = 0x800u;
    } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
      len = 4;
      cp = b0 & 0x07u;
      min_cp = 0x10000u;
    } else {
      return false;
    }
    if (i + len > s.size()) {
      return false;
    }
    for (std::size_t j = 1; j < len; ++j) {
      const auto bj = static_cast<unsigned char>(s[i + j]);
      if ((bj & 0xC0u) != 0x80u) {
        return false;
      }
      cp = (cp << 6u) | (bj & 0x3Fu);
    }
    if (cp < min_cp || (cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu) {
      return false;
    }
    i += len;
  }
  return true;
}

}  // namespace

TEST_CASE("BashOutput UTF-8 sanitization follows RFC 3629") {
  SUBCASE("preserves ASCII and valid 2-, 3-, and 4-byte codepoints") {
    const std::string valid =
        "hello caf\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC \xF0\x9F\x9A\x80\n";
    CHECK(SanitizeUtf8(valid) == valid);
    CHECK(IsValidUtf8NoNul(SanitizeUtf8(valid)));
  }

  SUBCASE(
      "replaces embedded NUL, invalid leads, overlongs, surrogates, and "
      "truncated tails") {
    const std::string raw{
        "a\0b\xFF"
        "\xC0\xAF"          // overlong '/'
        "\xED\xA0\x80"      // UTF-16 high surrogate
        "\xF4\x90\x80\x80"  // > U+10FFFF
        "\xE2\x82",         // truncated 3-byte sequence at EOF
        16};
    const std::string clean = SanitizeUtf8(raw);
    CHECK(IsValidUtf8NoNul(clean));
    CHECK(clean.find('\0') == std::string::npos);
    CHECK(
        clean.starts_with("a\xEF\xBF\xBD"
                          "b\xEF\xBF\xBD"));
    // Every invalid byte becomes U+FFFD.
    CHECK(clean.find("\xEF\xBF\xBD") != std::string::npos);
  }
}

TEST_CASE("BashOutput line capping preserves newlines and UTF-8 boundaries") {
  SUBCASE("leaves short lines untouched") {
    const std::string input = "line1\nline2\n";
    CHECK(CapLineLengths(input, 50) == input);
  }

  SUBCASE("caps overly long lines while keeping newline structure") {
    const std::string input = "short\n" + std::string(120, 'x') + "\nafter\n";
    const std::string capped = SanitizeBashText(input, 40);
    CHECK(capped ==
          "short\n" + std::string(40, 'x') + "... [line truncated]\nafter\n");
  }

  SUBCASE(
      "never splits a multi-byte UTF-8 codepoint at the line-width boundary") {
    // 3 ASCII bytes + 3-byte CJK character ('日' = E6 97 A5) + tail = 10 bytes.
    // Cutting at max_line_bytes = 5 lands inside '日' and must back up to 3.
    const std::string input = "abc\xE6\x97\xA5zzzz";
    const std::string sanitized = SanitizeBashText(input, 5);
    CHECK(IsValidUtf8NoNul(sanitized));
    CHECK(sanitized == "abc... [line truncated]");
    CHECK(sanitized.find("\xEF\xBF\xBD") == std::string::npos);

    // 4-byte emoji ('🚀' = F0 9F 9A 80) starting at offset 2, cut at 4.
    const std::string emoji = "hi\xF0\x9F\x9A\x80tail";
    const std::string capped_emoji = SanitizeBashText(emoji, 4);
    CHECK(IsValidUtf8NoNul(capped_emoji));
    CHECK(capped_emoji == "hi... [line truncated]");
    CHECK(capped_emoji.find("\xEF\xBF\xBD") == std::string::npos);
  }
}

TEST_CASE("BashOutput byte-size formatting covers B, K, and M ranges") {
  CHECK(FormatByteSize(0) == "0B");
  CHECK(FormatByteSize(512) == "512B");
  CHECK(FormatByteSize(1536) == "1.5K");
  CHECK(FormatByteSize(12 * 1024) == "12K");
  CHECK(FormatByteSize(2 * 1024 * 1024 + 512 * 1024) == "2.5M");
  CHECK(FormatByteSize(16 * 1024 * 1024) == "16M");
}

TEST_CASE(
    "BashOutputAccumulator keeps small output in memory without spill files") {
  BashOutputAccumulator acc(BashOutputLimits{
      .max_bytes = 4096,
      .max_lines = 100,
      .max_line_bytes = 500,
  });
  acc.Append(ProcDriver::Stream::kStdout, "hello stdout\n");
  acc.Append(ProcDriver::Stream::kStderr, "hello stderr\n");

  CHECK_FALSE(acc.HasSpilled());
  CHECK_FALSE(acc.IsBinary());
  CHECK_FALSE(acc.DrainLimitReached());

  const BashOutputResult res = acc.Finish();
  CHECK_FALSE(res.truncated);
  CHECK_FALSE(res.binary);
  CHECK_FALSE(res.spill_path.has_value());
  CHECK(res.body == "hello stdout\n[stderr]\nhello stderr\n");
  CHECK(res.combined_output == "hello stdout\nhello stderr\n");
}

TEST_CASE(
    "BashOutputAccumulator spills oversized output by bytes with head/tail "
    "slicing") {
  BashOutputAccumulator acc(BashOutputLimits{
      .max_bytes = 512,
      .max_lines = 2000,
      .max_line_bytes = 500,
  });

  std::string expected_full;
  for (int i = 1; i <= 120; ++i) {
    const std::string line = "line-" + std::to_string(i) + "-payload\n";
    expected_full += line;
    acc.Append(ProcDriver::Stream::kStdout, line);
  }

  CHECK(acc.HasSpilled());
  const BashOutputResult res = acc.Finish();
  CHECK(res.truncated);
  CHECK_FALSE(res.binary);
  REQUIRE(res.spill_path.has_value());

  const std::string spill_path = *res.spill_path;
  CHECK(spill_path.starts_with("/tmp/pike-bash-"));
  CHECK(spill_path.ends_with(".log"));
  CHECK(ReadWholePath(spill_path) == expected_full);

  // Body starts with head lines, contains omission notice + spill path, and
  // ends with tail lines.
  CHECK(res.body.find("line-1-payload\n") == 0);
  CHECK(res.body.find("[output truncated:") != std::string::npos);
  CHECK(res.body.find(spill_path) != std::string::npos);
  CHECK(res.body.find("line-120-payload\n") != std::string::npos);
  CHECK(res.body.find("line-60-payload\n") == std::string::npos);

  RemoveTrackedSpillFile(spill_path);
  CHECK(::access(spill_path.c_str(), F_OK) != 0);
}

TEST_CASE("BashOutputAccumulator spills oversized output by line count") {
  BashOutputAccumulator acc(BashOutputLimits{
      .max_bytes = 1u << 20,
      .max_lines = 40,
      .max_line_bytes = 500,
  });

  std::string expected_full;
  for (int i = 1; i <= 100; ++i) {
    const std::string line = "L" + std::to_string(i) + "\n";
    expected_full += line;
    acc.Append(ProcDriver::Stream::kStdout, line);
  }

  CHECK(acc.HasSpilled());
  const BashOutputResult res = acc.Finish();
  CHECK(res.truncated);
  REQUIRE(res.spill_path.has_value());
  CHECK(ReadWholePath(*res.spill_path) == expected_full);

  CHECK(res.body.find("L1\n") == 0);
  CHECK(res.body.find("omitted 60 of 100 lines") != std::string::npos);
  CHECK(res.body.find(*res.spill_path) != std::string::npos);
  CHECK(res.body.find("L100\n") != std::string::npos);
  CHECK(res.body.find("\nL50\n") == std::string::npos);

  RemoveTrackedSpillFile(*res.spill_path);
}

TEST_CASE(
    "BashOutputAccumulator falls back to tail-only when a single giant line "
    "blocks head slicing") {
  BashOutputAccumulator acc(BashOutputLimits{
      .max_bytes = 256,
      .max_lines = 100,
      .max_line_bytes = 80,
  });

  const std::string giant = "HEAD_" + std::string(1000, 'A') + "_TAIL";
  acc.Append(ProcDriver::Stream::kStdout, giant);

  CHECK(acc.HasSpilled());
  const BashOutputResult res = acc.Finish();
  CHECK(res.truncated);
  REQUIRE(res.spill_path.has_value());
  CHECK(ReadWholePath(*res.spill_path) == giant);

  CHECK(res.body.find("[line truncated]") != std::string::npos);
  CHECK(res.body.find("_TAIL") != std::string::npos);
  CHECK(res.body.find("HEAD_") == std::string::npos);
  CHECK(res.body.find("[output truncated: last 1 of 1 lines") !=
        std::string::npos);
  CHECK(res.body.find(*res.spill_path) != std::string::npos);

  RemoveTrackedSpillFile(*res.spill_path);
}

TEST_CASE(
    "BashOutputAccumulator giant-line UTF-8 tail preserves valid codepoints "
    "and SanitizeBashText bounds invalid-byte expansion") {
  SUBCASE("multi-byte UTF-8 giant line tail produces no spurious U+FFFD") {
    BashOutputAccumulator acc(BashOutputLimits{
        .max_bytes = 128,
        .max_lines = 100,
        .max_line_bytes = 60,
    });
    std::string utf8_giant;
    for (int i = 0; i < 120; ++i) {
      utf8_giant += "\xE4\xB8\xAD";  // 3-byte '中'
    }
    utf8_giant += "END";
    acc.Append(ProcDriver::Stream::kStdout, utf8_giant);
    REQUIRE(acc.HasSpilled());
    const BashOutputResult res = acc.Finish();
    REQUIRE(res.spill_path.has_value());
    CHECK(res.body.find("\xEF\xBF\xBD") == std::string::npos);
    CHECK(res.body.find("END") != std::string::npos);
    RemoveTrackedSpillFile(*res.spill_path);
  }

  SUBCASE("invalid UTF-8 bytes do not expand past max_line_bytes") {
    const std::string bad(30, '\xFF');
    const std::string out = SanitizeBashText(bad, /*max_line_bytes=*/12);
    const std::size_t marker = out.find("... [line truncated]");
    REQUIRE(marker != std::string::npos);
    CHECK(marker <= 12);
    CHECK(marker % 3 == 0);
  }

  SUBCASE("unterminated stdout and stderr do not fuse on spill") {
    BashOutputAccumulator acc(BashOutputLimits{
        .max_bytes = 64,
        .max_lines = 100,
        .max_line_bytes = 500,
    });
    acc.Append(ProcDriver::Stream::kStdout, "stdout-no-nl");
    acc.Append(ProcDriver::Stream::kStderr, "stderr-no-nl");
    acc.Append(ProcDriver::Stream::kStdout,
               "\n" + std::string(100, 'z') + "\n");
    REQUIRE(acc.HasSpilled());
    const BashOutputResult res = acc.Finish();
    REQUIRE(res.spill_path.has_value());
    const std::string full = ReadWholePath(*res.spill_path);
    CHECK(full.find("stdout-no-nl\nstderr-no-nl") != std::string::npos);
    RemoveTrackedSpillFile(*res.spill_path);
  }
}

TEST_CASE(
    "BashOutputAccumulator suppresses binary output and unlinks spill files") {
  SUBCASE("binary detected before spilling") {
    BashOutputAccumulator acc(BashOutputLimits{.max_bytes = 4096});
    acc.Append(ProcDriver::Stream::kStdout, std::string_view{"abc\0def", 7});
    CHECK(acc.IsBinary());
    const BashOutputResult res = acc.Finish();
    CHECK(res.binary);
    CHECK_FALSE(res.spill_path.has_value());
    CHECK(res.body == "[binary output suppressed: 7B]");
  }

  SUBCASE("binary detected after spilling unlinks the spill file") {
    BashOutputAccumulator acc(BashOutputLimits{.max_bytes = 64});
    acc.Append(ProcDriver::Stream::kStdout, std::string(128, 'a'));
    REQUIRE(acc.HasSpilled());
    acc.Append(ProcDriver::Stream::kStdout, std::string_view{"\0binary", 7});
    CHECK(acc.IsBinary());
    const BashOutputResult res = acc.Finish();
    CHECK(res.binary);
    CHECK_FALSE(res.spill_path.has_value());
    CHECK(res.body == "[binary output suppressed: 135B]");
  }
}

TEST_CASE("BashOutputAccumulator enforces the hard drain limit") {
  BashOutputAccumulator acc(BashOutputLimits{
      .max_bytes = 256,
      .max_lines = 2000,
      .max_line_bytes = 500,
      .hard_drain_limit_bytes = 2048,
  });

  const std::string chunk(1024, 'x');
  acc.Append(ProcDriver::Stream::kStdout, chunk);
  CHECK_FALSE(acc.DrainLimitReached());
  acc.Append(ProcDriver::Stream::kStdout, chunk);
  CHECK(acc.DrainLimitReached());
  acc.Append(ProcDriver::Stream::kStdout, chunk);

  const BashOutputResult res = acc.Finish();
  CHECK(res.drain_limit_reached);
  CHECK(res.truncated);
  REQUIRE(res.spill_path.has_value());
  // Spill file on disk was capped at hard_drain_limit_bytes (2048).
  CHECK(ReadWholePath(*res.spill_path).size() == 2048);
  CHECK(res.body.find("drain limit") != std::string::npos);

  RemoveTrackedSpillFile(*res.spill_path);
}

TEST_CASE(
    "CreateTrackedTempFile sets FD_CLOEXEC and supports custom "
    "prefix/extension") {
  std::string path;
  const int fd = CreateTrackedTempFile("pike-codemode", ".txt", path);
  REQUIRE(fd >= 0);
  CHECK(path.starts_with("/tmp/pike-codemode-"));
  CHECK(path.ends_with(".txt"));
  const int flags = ::fcntl(fd, F_GETFD);
  CHECK(flags >= 0);
  CHECK((flags & FD_CLOEXEC) != 0);
  REQUIRE(::close(fd) == 0);
  CHECK(::access(path.c_str(), F_OK) == 0);

  RemoveTrackedSpillFile(path);
  CHECK(::access(path.c_str(), F_OK) != 0);
}
