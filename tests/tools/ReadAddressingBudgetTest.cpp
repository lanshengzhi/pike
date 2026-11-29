#include "ReadKernel.hpp"
#include "ReadRender.hpp"
#include "ToolsTestHelpers.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::tools::ToolCallRequest;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;
using namespace pike::tools::read_kernel;

struct ScopedTempDir {
  std::string path{};

  ScopedTempDir() {
    std::array<char, 48> tmpl = {"/tmp/pike-read-budget-test-XXXXXX"};
    if (char* made = ::mkdtemp(tmpl.data()); made != nullptr) {
      path = made;
    }
  }

  ~ScopedTempDir() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  }

  ScopedTempDir(const ScopedTempDir&) = delete;
  ScopedTempDir& operator=(const ScopedTempDir&) = delete;
};

void WriteBytes(const std::string& path, std::string_view content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

ToolOutcome RunRead(pike::EventLoop& loop, ToolPipeline& pipeline,
                    std::string id, std::string args_json) {
  const std::array<ToolCallRequest, 1> calls{{
      ToolCallRequest{
          .id = std::move(id),
          .name = "read",
          .arguments = std::move(args_json),
      },
  }};
  auto outcomes = pike::test::ExecuteBatchSync(loop, pipeline, calls);
  REQUIRE(outcomes.size() == 1U);
  return std::move(outcomes[0]);
}

}  // namespace

TEST_CASE(
    "ReadAddressing: 6-field ReadArgs schema and pre-FS validation rules") {
  pike::EventLoop loop;
  ScopedTempDir dir;
  REQUIRE(!dir.path.empty());
  ToolPipeline pipeline{loop, {.workspace_root = dir.path}};

  SUBCASE("published read schema exposes all 6 snake_case fields") {
    const auto schemas = pipeline.ToolSchemas();
    const auto it = std::ranges::find_if(
        schemas, [](const auto& s) { return s.name == "read"; });
    REQUIRE(it != schemas.end());

    glz::generic parsed{};
    REQUIRE(!glz::read_json(parsed, it->parameters_json));
    const auto& props = parsed["properties"];
    CHECK(props.contains("path"));
    CHECK(props.contains("line_offset"));
    CHECK(props.contains("column_offset"));
    CHECK(props.contains("limit"));
    CHECK(props.contains("max_chars"));
    CHECK(props.contains("raw"));
    CHECK_FALSE(props.contains("offset"));
    // line_offset allows negative tail addressing so it must not declare
    // minimum=1.
    CHECK_FALSE(props["line_offset"].contains("minimum"));
    CHECK(props["column_offset"]["minimum"].as<std::uint64_t>() == 1U);
    CHECK(props["limit"]["minimum"].as<std::uint64_t>() == 1U);
    CHECK(props["max_chars"]["minimum"].as<std::uint64_t>() == 1U);
    CHECK(props["max_chars"]["maximum"].as<std::uint64_t>() == 200'000U);
  }

  SUBCASE("rejects invalid addressing and budget values before touching FS") {
    // Non-existent path ensures validation fails with kToolValidationFailed,
    // NOT kNotFound from touching the filesystem.
    const std::string missing = "does-not-exist.txt";

    const auto check_invalid = [&](const std::string& id,
                                   const std::string& args) {
      const ToolOutcome out = RunRead(loop, pipeline, id, args);
      CHECK(out.success == false);
      CHECK(out.error.code == pike::ErrorCode::kToolValidationFailed);
    };

    check_invalid("zero_line",
                  R"({"path":")" + missing + R"(","line_offset":0})");
    check_invalid("zero_col",
                  R"({"path":")" + missing + R"(","column_offset":0})");
    check_invalid("zero_limit", R"({"path":")" + missing + R"(","limit":0})");
    check_invalid("zero_max_chars",
                  R"({"path":")" + missing + R"(","max_chars":0})");
    check_invalid("over_max_chars",
                  R"({"path":")" + missing + R"(","max_chars":200001})");
    check_invalid(
        "neg_line_and_col",
        R"({"path":")" + missing + R"(","line_offset":-5,"column_offset":2})");
  }

  SUBCASE("accepts valid 6-field combinations at boundary values") {
    WriteBytes(dir.path + "/ok.txt", "abcdef\n");
    const ToolOutcome out = RunRead(
        loop, pipeline, "ok_bounds",
        R"({"path":"ok.txt","line_offset":1,"column_offset":1,"limit":1,"max_chars":200000,"raw":false})");
    REQUIRE(out.success);
    CHECK(out.content ==
          "1\xE2\x86\x92"
          "abcdef\n");
  }
}

TEST_CASE(
    "ReadAddressing: multi-dimensional ReadBudget enforces CJK-fair tokens and "
    "unbounded short-line limits") {
  pike::EventLoop loop;
  ScopedTempDir dir;
  REQUIRE(!dir.path.empty());
  ToolPipeline pipeline{loop, {.workspace_root = dir.path}};

  SUBCASE(
      "ASCII and CJK files respect proportional max_est_tokens = "
      "ceil(max_chars / 4)") {
    // 60 lines x 20 ASCII chars = 1200 chars.
    std::string ascii_doc;
    for (int i = 0; i < 60; ++i) {
      ascii_doc.append(20U, 'a');
      ascii_doc.push_back('\n');
    }
    WriteBytes(dir.path + "/ascii.txt", ascii_doc);

    // 60 lines x 20 CJK chars ("中") = 1200 codepoints (~1200 est-tokens).
    std::string cjk_doc;
    for (int i = 0; i < 60; ++i) {
      for (int j = 0; j < 20; ++j) {
        cjk_doc += "\xE4\xB8\xAD";
      }
      cjk_doc.push_back('\n');
    }
    WriteBytes(dir.path + "/cjk.txt", cjk_doc);

    // max_chars=1000 -> max_est_tokens=250.
    // ASCII: 50 lines * 20 chars = 1000 chars = 250 est-tokens.
    const ToolOutcome ascii_out =
        RunRead(loop, pipeline, "ascii_budget",
                R"({"path":"ascii.txt","limit":500,"max_chars":1000})");
    REQUIRE(ascii_out.success);
    REQUIRE(ascii_out.structured_json.has_value());
    glz::generic ascii_meta{};
    REQUIRE(!glz::read_json(ascii_meta, *ascii_out.structured_json));
    CHECK(ascii_meta["page_stop"].get_string() == "budget_exhausted");
    CHECK(ascii_meta["range_returned"]["line_count"].as<std::uint64_t>() ==
          50U);
    CHECK(ascii_meta["budget_used"]["chars"].as<std::uint64_t>() == 1000U);
    CHECK(ascii_meta["budget_used"]["est_tokens"].as<std::uint64_t>() == 250U);
    CHECK(ascii_meta["next_read"]["line_offset"].as<std::int64_t>() == 51LL);
    CHECK(ascii_meta["next_read"]["max_chars"].as<std::uint64_t>() == 1000U);

    // CJK: 12 lines * 20 CJK chars = 240 chars = 240 est-tokens <= 250;
    // 13th line would be 260 est-tokens > 250 -> stops cleanly before line 13.
    const ToolOutcome cjk_out =
        RunRead(loop, pipeline, "cjk_budget",
                R"({"path":"cjk.txt","limit":500,"max_chars":1000})");
    REQUIRE(cjk_out.success);
    REQUIRE(cjk_out.structured_json.has_value());
    glz::generic cjk_meta{};
    REQUIRE(!glz::read_json(cjk_meta, *cjk_out.structured_json));
    CHECK(cjk_meta["page_stop"].get_string() == "budget_exhausted");
    CHECK(cjk_meta["range_returned"]["line_count"].as<std::uint64_t>() == 12U);
    CHECK(cjk_meta["budget_used"]["chars"].as<std::uint64_t>() == 240U);
    CHECK(cjk_meta["budget_used"]["est_tokens"].as<std::uint64_t>() == 240U);
    CHECK(cjk_meta["next_read"]["line_offset"].as<std::int64_t>() == 13LL);
    CHECK(cjk_meta["next_read"]["max_chars"].as<std::uint64_t>() == 1000U);
  }

  SUBCASE(
      "max_chars override up to 200,000 scales max_est_tokens proportionally") {
    // 15,000 CJK chars across 150 lines (100 CJK chars/line).
    // Default max_est_tokens (12,500) would stop at 125 lines; max_chars=80000
    // yields max_est_tokens=20,000 so all 150 lines fit in one page.
    std::string cjk_large;
    cjk_large.reserve(150U * 301U);
    for (int i = 0; i < 150; ++i) {
      for (int j = 0; j < 100; ++j) {
        cjk_large += "\xE4\xB8\xAD";
      }
      cjk_large.push_back('\n');
    }
    WriteBytes(dir.path + "/cjk_large.txt", cjk_large);

    const ToolOutcome default_out =
        RunRead(loop, pipeline, "cjk_def", R"({"path":"cjk_large.txt"})");
    REQUIRE(default_out.success);
    glz::generic def_meta{};
    REQUIRE(!glz::read_json(def_meta, *default_out.structured_json));
    CHECK(def_meta["page_stop"].get_string() == "budget_exhausted");
    CHECK(def_meta["range_returned"]["line_count"].as<std::uint64_t>() == 125U);

    const ToolOutcome raised_out =
        RunRead(loop, pipeline, "cjk_raised",
                R"({"path":"cjk_large.txt","max_chars":80000})");
    REQUIRE(raised_out.success);
    glz::generic raised_meta{};
    REQUIRE(!glz::read_json(raised_meta, *raised_out.structured_json));
    CHECK(raised_meta["page_stop"].get_string() == "end_of_file");
    CHECK(raised_meta["range_returned"]["line_count"].as<std::uint64_t>() ==
          150U);
    CHECK(raised_meta["budget_used"]["est_tokens"].as<std::uint64_t>() ==
          15000U);
  }

  SUBCASE("limit above 2,000 succeeds when short lines fit char/token budget") {
    std::string short_lines;
    short_lines.reserve(3500U * 2U);
    for (int i = 0; i < 3500; ++i) {
      short_lines += "x\n";
    }
    WriteBytes(dir.path + "/short.txt", short_lines);

    const ToolOutcome out = RunRead(loop, pipeline, "high_limit",
                                    R"({"path":"short.txt","limit":5000})");
    REQUIRE(out.success);
    REQUIRE(out.structured_json.has_value());
    glz::generic meta{};
    REQUIRE(!glz::read_json(meta, *out.structured_json));
    CHECK(meta["page_stop"].get_string() == "end_of_file");
    CHECK(meta["range_returned"]["line_count"].as<std::uint64_t>() == 3500U);
    CHECK(meta["range_returned"]["total_lines"].as<std::uint64_t>() == 3500U);
    CHECK(out.content.find("<read_meta>") == std::string::npos);
  }

  SUBCASE(
      "next_read round-trips verbatim through ToolPipeline to reconstruct CJK "
      "file losslessly") {
    std::string cjk_doc;
    for (int i = 1; i <= 25; ++i) {
      cjk_doc += std::to_string(i);
      cjk_doc += ":";
      for (int j = 0; j < 10; ++j) {
        cjk_doc += "\xE6\xB5\x8B";  // "测"
      }
      cjk_doc.push_back('\n');
    }
    WriteBytes(dir.path + "/roundtrip_cjk.txt", cjk_doc);

    std::string current_args =
        R"({"path":"roundtrip_cjk.txt","limit":50,"max_chars":200,"raw":true})";
    std::string reconstructed;
    int pages = 0;
    bool finished = false;
    for (int iter = 0; iter < 64; ++iter) {
      const ToolOutcome out =
          RunRead(loop, pipeline, "rt_" + std::to_string(iter), current_args);
      REQUIRE(out.success);
      ++pages;

      // Strip trailing <read_meta> if present to get raw text slice.
      const std::size_t meta_pos = out.content.find("<read_meta>");
      std::string slice = (meta_pos == std::string::npos)
                              ? out.content
                              : out.content.substr(0U, meta_pos);
      reconstructed += slice;

      REQUIRE(out.structured_json.has_value());
      glz::generic meta{};
      REQUIRE(!glz::read_json(meta, *out.structured_json));
      if (meta["page_stop"].get_string() == "end_of_file") {
        finished = true;
        break;
      }
      REQUIRE(meta.contains("next_read"));
      std::string next_json;
      REQUIRE(!glz::write_json(meta["next_read"], next_json));
      current_args = std::move(next_json);
    }
    CHECK(finished);
    CHECK(pages > 1);
    CHECK(reconstructed == cjk_doc);
  }
}

TEST_CASE(
    "ReadAddressing: per_line_soft_cap, lifting rules, and column_offset "
    "intra-line continuation") {
  pike::EventLoop loop;
  ScopedTempDir dir;
  REQUIRE(!dir.path.empty());
  ToolPipeline pipeline{loop, {.workspace_root = dir.path}};

  // Line 1: "before"
  // Line 2: 2000 'a' + 500 'b' + 1000 'c' = 3500 ASCII codepoints
  // Line 3: exact 2000 'd' (must NOT be soft-truncated)
  // Line 4: "after"
  const std::string long_line = std::string(2000U, 'a') +
                                std::string(500U, 'b') +
                                std::string(1000U, 'c');
  const std::string exact_cap_line(2000U, 'd');
  WriteBytes(dir.path + "/mixed_lines.txt",
             "before\n" + long_line + "\n" + exact_cap_line + "\nafter\n");

  SUBCASE(
      "multi-line scan soft-caps >2000-codepoint line with inline hint and "
      "continues reading") {
    const ToolOutcome out =
        RunRead(loop, pipeline, "soft_cap", R"({"path":"mixed_lines.txt"})");
    REQUIRE(out.success);
    CHECK(out.content.find("1\xE2\x86\x92"
                           "before\n") == 0U);
    CHECK(out.content.find("2\xE2\x86\x92" + std::string(2000U, 'a')) !=
          std::string::npos);
    // The 2001st char ('b') must not appear on line 2.
    CHECK(out.content.find(std::string(2000U, 'a') + "b") == std::string::npos);
    // Inline continuation hint must give exact line_offset=2 and
    // column_offset=2001.
    CHECK(out.content.find("line_offset=2") != std::string::npos);
    CHECK(out.content.find("column_offset=2001") != std::string::npos);
    // Exact 2000-codepoint line 3 must NOT be soft-truncated.
    CHECK(out.content.find("3\xE2\x86\x92" + exact_cap_line + "\n") !=
          std::string::npos);
    // Line 4 must still be read after the soft-capped line 2.
    CHECK(out.content.find("4\xE2\x86\x92"
                           "after\n") != std::string::npos);
    CHECK(out.content.find("<read_meta>") != std::string::npos);
    CHECK(out.content.find("soft_truncated_lines=1") != std::string::npos);

    REQUIRE(out.structured_json.has_value());
    glz::generic meta{};
    REQUIRE(!glz::read_json(meta, *out.structured_json));
    CHECK(meta["page_stop"].get_string() == "end_of_file");
    CHECK(meta["range_returned"]["line_count"].as<std::uint64_t>() == 4U);
  }

  SUBCASE("limit=1 lifts per_line_soft_cap and reads entire 3500-char line") {
    const ToolOutcome out =
        RunRead(loop, pipeline, "lift_limit_1",
                R"({"path":"mixed_lines.txt","line_offset":2,"limit":1})");
    REQUIRE(out.success);
    CHECK(out.content.starts_with("2\xE2\x86\x92" + long_line + "\n"));
    CHECK(out.content.find("column_offset=2001") == std::string::npos);
    REQUIRE(out.structured_json.has_value());
    glz::generic meta{};
    REQUIRE(!glz::read_json(meta, *out.structured_json));
    CHECK(meta["page_stop"].get_string() == "line_limit_reached");
    CHECK(meta["next_read"]["line_offset"].as<std::int64_t>() == 3LL);
  }

  SUBCASE(
      "column_offset > 1 lifts per_line_soft_cap, emits {line}:{col}→, and "
      "continues to next lines") {
    const ToolOutcome out = RunRead(
        loop, pipeline, "lift_col",
        R"({"path":"mixed_lines.txt","line_offset":2,"column_offset":2001,"limit":10})");
    REQUIRE(out.success);
    const std::string expected_tail =
        std::string(500U, 'b') + std::string(1000U, 'c');
    CHECK(out.content.find("2:2001\xE2\x86\x92" + expected_tail + "\n") == 0U);
    CHECK(out.content.find("3\xE2\x86\x92" + exact_cap_line + "\n") !=
          std::string::npos);
    CHECK(out.content.find("4\xE2\x86\x92"
                           "after\n") != std::string::npos);
    // Clean UTF-8 LF EOF read with column_offset > 1 must emit zero-noise
    // output (no <read_meta>) because {line}:{col}→ already carries the offset.
    CHECK(out.content.find("<read_meta>") == std::string::npos);
    REQUIRE(out.structured_json.has_value());
    glz::generic meta{};
    REQUIRE(!glz::read_json(meta, *out.structured_json));
    CHECK(meta["range_returned"]["start_col"].as<std::uint64_t>() == 2001U);
    CHECK(meta["page_stop"].get_string() == "end_of_file");
  }

  SUBCASE("raw=true lifts per_line_soft_cap and preserves verbatim lines") {
    const ToolOutcome out = RunRead(loop, pipeline, "lift_raw",
                                    R"({"path":"mixed_lines.txt","raw":true})");
    REQUIRE(out.success);
    CHECK(out.content ==
          "before\n" + long_line + "\n" + exact_cap_line + "\nafter\n");
    CHECK(out.content.find("<read_meta>") == std::string::npos);
  }

  SUBCASE(
      "LineTruncated splits oversized UTF-8/emoji line on scalar boundaries "
      "and round-trips via next_read") {
    // 20 repetitions of ("A" + "中" + "😀") = 60 codepoints on line 1, plus
    // line 2 "done".
    std::string utf8_line;
    for (int i = 0; i < 20; ++i) {
      utf8_line += "A\xE4\xB8\xAD\xF0\x9F\x98\x80";
    }
    WriteBytes(dir.path + "/minified_utf8.txt", utf8_line + "\ndone\n");

    // max_chars=24 -> max_est_tokens=6 -> fits at most ~2 triplets per page
    // (1+4+4=9 quarters each, 2 triplets = 18q <= 24q, 3 triplets = 27q > 24q).
    std::string args =
        R"({"path":"minified_utf8.txt","line_offset":1,"limit":1,"max_chars":24})";
    std::string rebuilt_line1;
    std::string rebuilt_line2;
    bool saw_col_prefix = false;
    bool finished = false;
    for (int iter = 0; iter < 64; ++iter) {
      const ToolOutcome out =
          RunRead(loop, pipeline, "min_" + std::to_string(iter), args);
      REQUIRE(out.success);

      const std::size_t meta_pos = out.content.find("<read_meta>");
      const std::string body = (meta_pos == std::string::npos)
                                   ? out.content
                                   : out.content.substr(0U, meta_pos);
      const std::size_t arrow_pos = body.find("\xE2\x86\x92");
      REQUIRE(arrow_pos != std::string::npos);
      const std::string prefix = body.substr(0U, arrow_pos);
      std::string payload = body.substr(arrow_pos + 3U);
      if (!payload.empty() && payload.back() == '\n') {
        payload.pop_back();
      }
      if (prefix.starts_with("1:")) {
        saw_col_prefix = true;
      }
      if (prefix == "1" || prefix.starts_with("1:")) {
        rebuilt_line1 += payload;
      } else {
        CHECK(prefix == "2");
        rebuilt_line2 += payload;
      }

      glz::generic meta{};
      REQUIRE(!glz::read_json(meta, *out.structured_json));
      if (meta["page_stop"].get_string() == "end_of_file") {
        finished = true;
        break;
      }
      REQUIRE(meta.contains("next_read"));
      std::string next_json;
      REQUIRE(!glz::write_json(meta["next_read"], next_json));
      args = std::move(next_json);
    }
    CHECK(finished);
    CHECK(saw_col_prefix);
    CHECK(rebuilt_line1 == utf8_line);
    CHECK(rebuilt_line2 == "done");
  }
}

namespace {

// Deterministic synthetic ByteSource generating fixed-width numbered lines
// (`L00000001:...\n`) on the fly without allocating multi-megabyte buffers.
class SyntheticLineByteSource {
 public:
  SyntheticLineByteSource(std::uint64_t line_count, std::size_t line_bytes,
                          bool crlf = false, bool utf16le = false,
                          bool trailing_odd_byte = false)
      : line_count_(line_count),
        line_bytes_(line_bytes),
        crlf_(crlf),
        utf16le_(utf16le),
        trailing_odd_byte_(trailing_odd_byte) {
    const std::uint64_t unit_bytes = utf16le_ ? 2U : 1U;
    const std::uint64_t bom_bytes = utf16le_ ? 2U : 0U;
    identity_ = FileIdentity{
        .dev = 77,
        .ino = 8888,
        .size = bom_bytes + line_count_ * line_bytes_ * unit_bytes +
                (trailing_odd_byte_ ? 1U : 0U),
        .mtime_ns = 1700000000,
    };
  }

  std::expected<FileIdentity, ReadError> Stat() { return identity_; }

  std::expected<std::size_t, ReadError> ReadAt(std::uint64_t offset,
                                               std::span<std::byte> buf) {
    ++read_calls_;
    if (buf.size() == 1U) {
      saw_one_byte_peek_ = true;
    }
    if (offset >= identity_.size || buf.empty()) {
      return std::size_t{0};
    }
    const std::size_t to_read = static_cast<std::size_t>(
        std::min<std::uint64_t>(identity_.size - offset, buf.size()));
    total_bytes_read_ += to_read;
    read_offsets_.push_back({offset, to_read});

    for (std::size_t i = 0; i < to_read; ++i) {
      buf[i] = ByteAt(offset + i);
    }
    return to_read;
  }

  std::string LineText(std::uint64_t one_based_line) const {
    const std::size_t nl_len = crlf_ ? 2U : 1U;
    const std::size_t body_len = line_bytes_ - nl_len;
    std::string prefix = "L" + std::to_string(one_based_line) + ":";
    if (prefix.size() >= body_len) {
      return prefix.substr(0U, body_len);
    }
    prefix.append(body_len - prefix.size(), 'x');
    return prefix;
  }

  std::size_t ReadCalls() const noexcept { return read_calls_; }
  std::uint64_t TotalBytesRead() const noexcept { return total_bytes_read_; }
  bool SawOneBytePeek() const noexcept { return saw_one_byte_peek_; }
  const std::vector<std::pair<std::uint64_t, std::size_t>>& ReadOffsets()
      const noexcept {
    return read_offsets_;
  }
  std::uint64_t Size() const noexcept { return identity_.size; }

 private:
  std::byte ByteAt(std::uint64_t file_pos) const noexcept {
    if (trailing_odd_byte_ && file_pos + 1U == identity_.size) {
      return std::byte{0x41};
    }
    if (utf16le_) {
      if (file_pos == 0U) {
        return std::byte{0xFF};
      }
      if (file_pos == 1U) {
        return std::byte{0xFE};
      }
      const std::uint64_t rel = file_pos - 2U;
      if ((rel & 1U) == 1U) {
        return std::byte{0x00};
      }
      return static_cast<std::byte>(AsciiCharAt(rel / 2U));
    }
    return static_cast<std::byte>(AsciiCharAt(file_pos));
  }

  char AsciiCharAt(std::uint64_t char_pos) const noexcept {
    const std::uint64_t line_idx = char_pos / line_bytes_;
    const std::size_t col = static_cast<std::size_t>(char_pos % line_bytes_);
    if (crlf_) {
      if (col + 2U == line_bytes_) {
        return '\r';
      }
      if (col + 1U == line_bytes_) {
        return '\n';
      }
    } else if (col + 1U == line_bytes_) {
      return '\n';
    }
    // Format "L<1-based>:" in a stack buffer without heap allocation.
    std::array<char, 32> header{};
    header[0] = 'L';
    std::uint64_t v = line_idx + 1U;
    std::array<char, 24> digits{};
    std::size_t dlen = 0;
    do {
      digits[dlen++] = static_cast<char>('0' + (v % 10U));
      v /= 10U;
    } while (v != 0U);
    std::size_t hlen = 1U;
    for (std::size_t i = dlen; i > 0U; --i) {
      header[hlen++] = digits[i - 1U];
    }
    header[hlen++] = ':';
    if (col < hlen) {
      return header[col];
    }
    return 'x';
  }

  std::uint64_t line_count_{0};
  std::size_t line_bytes_{0};
  bool crlf_{false};
  bool utf16le_{false};
  bool trailing_odd_byte_{false};
  FileIdentity identity_{};
  std::size_t read_calls_{0};
  std::uint64_t total_bytes_read_{0};
  bool saw_one_byte_peek_{false};
  std::vector<std::pair<std::uint64_t, std::size_t>> read_offsets_{};
};

static_assert(ByteSource<SyntheticLineByteSource>);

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

}  // namespace

TEST_CASE(
    "ReadAddressing: real-file <= 4 MiB negative tail and exact total_lines") {
  pike::EventLoop loop;
  ScopedTempDir dir;
  REQUIRE(!dir.path.empty());
  ToolPipeline pipeline{loop, {.workspace_root = dir.path}};

  SUBCASE("negative line_offset on 0-byte empty file returns EmptyFile") {
    WriteBytes(dir.path + "/empty.txt", "");
    const ToolOutcome out =
        RunRead(loop, pipeline, "neg_empty",
                R"({"path":"empty.txt","line_offset":-10})");
    REQUIRE(out.success);
    CHECK(out.content ==
          "<read_meta>status=empty_file total_lines=0</read_meta>");
    REQUIRE(out.structured_json.has_value());
    glz::generic meta{};
    REQUIRE(!glz::read_json(meta, *out.structured_json));
    CHECK(meta["page_stop"].get_string() == "empty_file");
    CHECK(meta["range_returned"]["total_lines"].as<std::uint64_t>() == 0U);
  }

  SUBCASE(
      "negative line_offset on <= 4 MiB file reports exact 1-based line "
      "numbers and clamps abs > total_lines to line 1") {
    std::string ten_lines;
    for (int i = 1; i <= 10; ++i) {
      ten_lines += "row-" + std::to_string(i) + "\n";
    }
    WriteBytes(dir.path + "/ten.txt", ten_lines);

    // Last 3 lines -> exact 1-based lines 8, 9, 10.
    const ToolOutcome tail3 = RunRead(loop, pipeline, "tail3",
                                      R"({"path":"ten.txt","line_offset":-3})");
    REQUIRE(tail3.success);
    CHECK(
        tail3.content.starts_with("8\xE2\x86\x92"
                                  "row-8\n9\xE2\x86\x92"
                                  "row-9\n10\xE2\x86\x92"
                                  "row-10\n"));
    CHECK(tail3.content.find("<read_meta>") != std::string::npos);
    CHECK(tail3.content.find("total_lines=10") != std::string::npos);
    REQUIRE(tail3.structured_json.has_value());
    glz::generic m3{};
    REQUIRE(!glz::read_json(m3, *tail3.structured_json));
    CHECK(m3["page_stop"].get_string() == "end_of_file");
    CHECK(m3["range_returned"]["start_line"].as<std::int64_t>() == 8LL);
    CHECK(m3["range_returned"]["end_line"].as<std::int64_t>() == 10LL);
    CHECK(m3["range_returned"]["total_lines"].as<std::uint64_t>() == 10U);
    CHECK(m3["range_returned"]["relative_tail_lines"].get_boolean() == false);

    // abs(line_offset) > total_lines clamps to line 1.
    const ToolOutcome clamp = RunRead(
        loop, pipeline, "clamp", R"({"path":"ten.txt","line_offset":-50})");
    REQUIRE(clamp.success);
    CHECK(
        clamp.content.starts_with("1\xE2\x86\x92"
                                  "row-1\n"));
    glz::generic mc{};
    REQUIRE(!glz::read_json(mc, *clamp.structured_json));
    CHECK(mc["range_returned"]["start_line"].as<std::int64_t>() == 1LL);
    CHECK(mc["range_returned"]["end_line"].as<std::int64_t>() == 10LL);
    CHECK(mc["range_returned"]["total_lines"].as<std::uint64_t>() == 10U);

    // Negative line_offset with limit paginates forward via exact 1-based
    // next_read.
    const ToolOutcome paged =
        RunRead(loop, pipeline, "tail_paged",
                R"({"path":"ten.txt","line_offset":-5,"limit":2})");
    REQUIRE(paged.success);
    CHECK(
        paged.content.starts_with("6\xE2\x86\x92"
                                  "row-6\n7\xE2\x86\x92"
                                  "row-7\n"));
    glz::generic mp{};
    REQUIRE(!glz::read_json(mp, *paged.structured_json));
    CHECK(mp["page_stop"].get_string() == "line_limit_reached");
    CHECK(mp["next_read"]["line_offset"].as<std::int64_t>() == 8LL);
    CHECK(mp["range_returned"]["total_lines"].as<std::uint64_t>() == 10U);
  }

  SUBCASE(
      "UTF-16LE <= 4 MiB negative tail reports exact 1-based line numbers") {
    std::string u16;
    u16.push_back(static_cast<char>(0xFF));
    u16.push_back(static_cast<char>(0xFE));
    for (int i = 1; i <= 5; ++i) {
      const std::string line = "u" + std::to_string(i) + "\n";
      for (const char ch : line) {
        u16.push_back(ch);
        u16.push_back('\0');
      }
    }
    WriteBytes(dir.path + "/u16.txt", u16);

    const ToolOutcome out = RunRead(loop, pipeline, "u16_tail",
                                    R"({"path":"u16.txt","line_offset":-2})");
    REQUIRE(out.success);
    CHECK(
        out.content.starts_with("4\xE2\x86\x92"
                                "u4\n5\xE2\x86\x92"
                                "u5\n"));
    glz::generic meta{};
    REQUIRE(!glz::read_json(meta, *out.structured_json));
    CHECK(meta["encoding"].get_string() == "utf-16le");
    CHECK(meta["bom"].get_boolean() == true);
    CHECK(meta["range_returned"]["total_lines"].as<std::uint64_t>() == 5U);
  }
}

TEST_CASE(
    "ReadAddressing scale: > 4 MiB O(page) early stop, 1-byte peek, relative "
    "tail, 8 MiB cap, and StopCheck") {
  SUBCASE(
      "> 4 MiB forward truncation stops in O(page) with total_lines=nullopt") {
    // 80,000 lines x 64 bytes = 5,120,000 bytes (~4.88 MiB > 4 MiB).
    SyntheticLineByteSource src{80'000U, 64U};
    REQUIRE(src.Size() > kSmallFileLineCountThreshold);

    const ReadRequest req{
        .display_path = "huge.log", .line_offset = 1, .limit = 10};
    const auto res = ReadFromByteSource(src, "/work/huge.log", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(std::holds_alternative<LineLimitReached>(text.stop));
    CHECK(text.has_more == true);
    CHECK_FALSE(text.total_lines.has_value());
    CHECK(text.page.lines.size() == 10U);
    CHECK(src.TotalBytesRead() == kPeekChunkBytes);
    CHECK(src.ReadCalls() == 1U);

    const std::string mv = MustRenderModelView(*res, req);
    CHECK(mv.find("bytes_scanned=65536/" + std::to_string(src.Size())) !=
          std::string::npos);
    CHECK(mv.find("total_lines=") == std::string::npos);
  }

  SUBCASE(
      "> 4 MiB exact 64 KiB boundary uses 1-byte lookahead peek for exact "
      "has_more") {
    // 1024 lines per 64 KiB chunk (64 bytes/line). 80,000 lines = ~4.88 MiB.
    // Requesting limit=1024 lands on exact byte 65536 (end of first chunk) and
    // must confirm has_more=true via a single 1-byte ReadAt(65536, 1) peek.
    SyntheticLineByteSource more_src{80'000U, 64U};
    const ReadRequest req_more{.display_path = "boundary.log",
                               .line_offset = 1,
                               .limit = 1024,
                               .max_chars = 100'000};
    const auto res_more =
        ReadFromByteSource(more_src, "/work/boundary.log", req_more);
    REQUIRE(res_more.has_value());
    const auto& text_more = std::get<TextProjection>(res_more->content);
    CHECK(std::holds_alternative<LineLimitReached>(text_more.stop));
    CHECK(text_more.has_more == true);
    CHECK_FALSE(text_more.total_lines.has_value());
    CHECK(more_src.SawOneBytePeek() == true);
    CHECK(more_src.TotalBytesRead() == kPeekChunkBytes + 1U);

    // Exact EOF at > 4 MiB boundary: 65 lines x 65536 bytes/line = 4,259,840
    // bytes. limit=65 with max_chars=200000 and raw=false (soft-capped at
    // 2000/line -> 65 * 2000 = 130,000 chars <= 200,000!) hits EOF at exact
    // chunk boundary!
    SyntheticLineByteSource exact_src{65U, kPeekChunkBytes};
    REQUIRE(exact_src.Size() > kSmallFileLineCountThreshold);
    const ReadRequest req_exact{.display_path = "exact_eof.log",
                                .line_offset = 1,
                                .limit = 65,
                                .max_chars = 200'000};
    const auto res_exact =
        ReadFromByteSource(exact_src, "/work/exact_eof.log", req_exact);
    REQUIRE(res_exact.has_value());
    const auto& text_exact = std::get<TextProjection>(res_exact->content);
    CHECK(std::holds_alternative<EndOfFile>(text_exact.stop));
    CHECK(text_exact.has_more == false);
    CHECK(text_exact.page.lines.size() == 65U);
    CHECK(exact_src.SawOneBytePeek() == true);
  }

  SUBCASE(
      "> 4 MiB negative tail scans reverse 64 KiB chunks with relative -N→ "
      "coordinates and replayable next_read") {
    // 80,000 lines x 64 bytes = ~4.88 MiB > 4 MiB (with CRLF to verify CRLF
    // too).
    SyntheticLineByteSource src{80'000U, 64U, /*crlf=*/true};
    const ReadRequest req{
        .display_path = "huge_tail.log", .line_offset = -5, .limit = 10};
    const auto res = ReadFromByteSource(src, "/work/huge_tail.log", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.relative_tail_lines == true);
    CHECK_FALSE(text.total_lines.has_value());
    CHECK(std::holds_alternative<EndOfFile>(text.stop));
    REQUIRE(text.page.lines.size() == 5U);
    CHECK(text.page.lines[0].line_number == -5);
    CHECK(text.page.lines[4].line_number == -1);

    const std::string mv = MustRenderModelView(*res, req);
    CHECK(mv.starts_with("-5\xE2\x86\x92" + src.LineText(79'996U) + "\n"));
    CHECK(mv.find("-1\xE2\x86\x92" + src.LineText(80'000U) + "\n") !=
          std::string::npos);
    CHECK(mv.find("relative_tail_lines=true") != std::string::npos);
    // Only initial peek (64 KiB) + 1 reverse chunk (64 KiB) needed!
    CHECK(src.TotalBytesRead() <= 2U * kPeekChunkBytes);

    // Paged relative tail: -5 with limit=2 -> emits -5, -4 and next_read
    // line_offset=-3.
    SyntheticLineByteSource paged_src{80'000U, 64U};
    const ReadRequest paged_req{
        .display_path = "huge_tail.log", .line_offset = -5, .limit = 2};
    const auto paged_res =
        ReadFromByteSource(paged_src, "/work/huge_tail.log", paged_req);
    REQUIRE(paged_res.has_value());
    const auto& paged_text = std::get<TextProjection>(paged_res->content);
    const auto* stop = std::get_if<LineLimitReached>(&paged_text.stop);
    REQUIRE(stop != nullptr);
    CHECK(stop->next == ReadCursor{.line_offset = -3, .column_offset = 1});
  }

  SUBCASE(
      "> 8 MiB negative tail caps reverse scan strictly at 8 MiB "
      "(kMaxReverseScanBytes)") {
    // 160,000 lines x 64 bytes = 10,240,000 bytes (~9.77 MiB > 8 MiB).
    SyntheticLineByteSource src{160'000U, 64U};
    REQUIRE(src.Size() > kMaxReverseScanBytes);

    const ReadRequest req{
        .display_path = "ten_mb.log", .line_offset = -1'000'000, .limit = 5};
    const auto res = ReadFromByteSource(src, "/work/ten_mb.log", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.relative_tail_lines == true);
    CHECK_FALSE(text.total_lines.has_value());
    CHECK(text.bytes_scanned <= kMaxReverseScanBytes);
    CHECK(text.page.lines.size() == 5U);
    CHECK(text.page.lines[0].line_number < 0);

    // Verify no reverse read touched the region between initial_peek and
    // (file_size - 8 MiB).
    const std::uint64_t lower_bound = src.Size() - kMaxReverseScanBytes;
    for (const auto& [off, len] : src.ReadOffsets()) {
      const bool in_initial_peek = (off == 0U && len <= kPeekChunkBytes);
      CHECK((in_initial_peek || off >= lower_bound));
    }
  }

  SUBCASE(
      "StopCheck cancels > 4 MiB reverse tail scan at exact 64 KiB chunk "
      "boundary") {
    SyntheticLineByteSource src{160'000U, 64U};
    const ReadRequest req{
        .display_path = "ten_mb.log", .line_offset = -50'000, .limit = 10};
    const auto res =
        ReadFromByteSource(src, "/work/ten_mb.log", req, ReadCapabilities{},
                           [&src]() { return src.ReadCalls() >= 4U; });
    REQUIRE(!res.has_value());
    CHECK(std::holds_alternative<Cancelled>(res.error()));
    CHECK(src.ReadCalls() == 4U);
  }

  SUBCASE("> 4 MiB UTF-16LE negative tail decodes cleanly with relative -N→") {
    // 40,000 lines x 64 UTF-16 code units (128 bytes/line) = ~4.88 MiB > 4 MiB.
    SyntheticLineByteSource src{40'000U, 64U, /*crlf=*/false, /*utf16le=*/true};
    REQUIRE(src.Size() > kSmallFileLineCountThreshold);
    const ReadRequest req{
        .display_path = "huge_u16.txt", .line_offset = -3, .limit = 10};
    const auto res = ReadFromByteSource(src, "/work/huge_u16.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.encoding == TextEncoding::kUtf16Le);
    CHECK(text.relative_tail_lines == true);
    REQUIRE(text.page.lines.size() == 3U);
    CHECK(text.page.lines[0].line_number == -3);
    CHECK(text.page.lines[2].line_number == -1);
    const std::string mv = MustRenderModelView(*res, req);
    CHECK(mv.starts_with("-3\xE2\x86\x92" + src.LineText(39'998U) + "\n"));
    CHECK(mv.find("-1\xE2\x86\x92" + src.LineText(40'000U) + "\n") !=
          std::string::npos);
  }

  SUBCASE(
      "> 4 MiB BOM UTF-16LE negative tail preserves trailing odd byte as "
      "U+FFFD with lossy=true") {
    SyntheticLineByteSource src{40'000U, 64U, /*crlf=*/false,
                                /*utf16le=*/true,
                                /*trailing_odd_byte=*/true};
    REQUIRE(src.Size() > kSmallFileLineCountThreshold);
    REQUIRE((src.Size() % 2U) == 1U);
    const ReadRequest req{
        .display_path = "huge_u16_odd.txt", .line_offset = -2, .limit = 10};
    const auto res = ReadFromByteSource(src, "/work/huge_u16_odd.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.encoding == TextEncoding::kUtf16Le);
    CHECK(text.has_bom == true);
    CHECK(text.lossy == true);
    CHECK(text.relative_tail_lines == true);
    REQUIRE(text.page.lines.size() == 2U);
    CHECK(text.page.lines[0].line_number == -2);
    CHECK(text.page.lines[1].line_number == -1);
    const auto mv = RenderModelView(*res, req);
    REQUIRE(mv.has_value());
    CHECK(mv->find("-1\xE2\x86\x92\xEF\xBF\xBD\n") != std::string::npos);
    CHECK(mv->find("lossy=true") != std::string::npos);
  }

  SUBCASE(
      "> 4 MiB relative tail LineTruncated omits invalid negative cursor and "
      "emits explanatory read_meta note") {
    // 80,000 lines x 64 bytes = ~4.88 MiB > 4 MiB; max_chars=20 forces
    // LineTruncated on the very first emitted relative tail line (-5).
    SyntheticLineByteSource src{80'000U, 64U};
    REQUIRE(src.Size() > kSmallFileLineCountThreshold);
    const ReadRequest req{.display_path = "huge_tail_trunc.log",
                          .line_offset = -5,
                          .limit = 1,
                          .max_chars = 20};
    const auto res = ReadFromByteSource(src, "/work/huge_tail_trunc.log", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.relative_tail_lines == true);
    const auto* stop = std::get_if<LineTruncated>(&text.stop);
    REQUIRE(stop != nullptr);
    CHECK_FALSE(stop->next.has_value());

    const std::string mv = MustRenderModelView(*res, req);
    CHECK(mv.find("<read_meta>") != std::string::npos);
    CHECK(mv.find("stop=line_truncated") != std::string::npos);
    CHECK(mv.find("relative_tail_lines=true") != std::string::npos);
    CHECK(mv.find("next_read=") == std::string::npos);
    CHECK(mv.find("note=") != std::string::npos);
    CHECK(mv.find("column_offset") != std::string::npos);

    const std::string structured = MustRenderStructuredJson(*res, req);
    glz::generic meta{};
    REQUIRE(!glz::read_json(meta, structured));
    CHECK(meta["page_stop"].get_string() == "line_truncated");
    CHECK_FALSE(meta.contains("next_read"));
  }
}
