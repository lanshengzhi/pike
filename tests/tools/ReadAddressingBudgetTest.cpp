#include "ReadKernel.hpp"
#include "ReadRender.hpp"
#include "ReadTextProject.hpp"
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

class MemoryByteSource {
 public:
  MemoryByteSource(std::string data, FileIdentity id)
      : data_(std::move(data)), identity_(id) {
    identity_.size = data_.size();
  }

  std::expected<FileIdentity, ReadError> Stat() { return identity_; }

  std::expected<std::size_t, ReadError> ReadAt(std::uint64_t offset,
                                               std::span<std::byte> buf) {
    if (offset >= data_.size() || buf.empty()) {
      return std::size_t{0};
    }
    const std::size_t avail = data_.size() - static_cast<std::size_t>(offset);
    const std::size_t n = std::min(avail, buf.size());
    std::memcpy(buf.data(), data_.data() + offset, n);
    return n;
  }

 private:
  std::string data_{};
  FileIdentity identity_{};
};

static_assert(ByteSource<MemoryByteSource>);

}  // namespace

TEST_CASE(
    "ReadAddressing: 3-field ReadArgs schema and forgiving normalization") {
  pike::EventLoop loop;
  ScopedTempDir dir;
  REQUIRE(!dir.path.empty());
  ToolPipeline pipeline{loop, {.workspace_root = dir.path}};

  SUBCASE("published read schema exposes only path, offset, limit") {
    const auto schemas = pipeline.ToolSchemas();
    const auto it = std::ranges::find_if(
        schemas, [](const auto& s) { return s.name == "read"; });
    REQUIRE(it != schemas.end());

    glz::generic parsed{};
    REQUIRE(!glz::read_json(parsed, it->parameters_json));
    const auto& props = parsed["properties"];
    CHECK(props.contains("path"));
    CHECK(props.contains("offset"));
    CHECK(props.contains("limit"));
    CHECK_FALSE(props.contains("line_offset"));
    CHECK_FALSE(props.contains("column_offset"));
    CHECK_FALSE(props.contains("max_chars"));
    CHECK_FALSE(props.contains("raw"));
    // offset allows negative tail addressing so it must not declare minimum=1.
    CHECK_FALSE(props["offset"].contains("minimum"));
    CHECK(props["limit"]["minimum"].as<std::uint64_t>() == 0U);
  }

  SUBCASE("rejects empty/whitespace path and unknown keys before touching FS") {
    const auto check_invalid = [&](const std::string& id,
                                   const std::string& args) {
      const ToolOutcome out = RunRead(loop, pipeline, id, args);
      CHECK(out.success == false);
      CHECK(out.error.code == pike::ErrorCode::kToolValidationFailed);
    };

    check_invalid("empty_path", R"({"path":""})");
    check_invalid("blank_path", R"({"path":"   \t\n\u000b\u000c\r  "})");
    check_invalid("unknown_key", R"({"path":"ok.txt","line_offset":1})");
    check_invalid("negative_limit", R"({"path":"ok.txt","limit":-1})");
  }

  SUBCASE("normalizes offset=0, limit=0, and trims whitespace on path") {
    WriteBytes(dir.path + "/ok.txt", "abcdef\nsecond\n");
    const ToolOutcome out =
        RunRead(loop, pipeline, "forgive",
                R"({"path":" \u000b ok.txt \u000c ","offset":0,"limit":0})");
    REQUIRE(out.success);
    CHECK(out.content ==
          "File: ok.txt (lines 1-2 of 2)\n"
          "1\xE2\x86\x92"
          "abcdef\n2\xE2\x86\x92"
          "second\n");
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
    // 60 lines x 20 CJK chars ("中") = 1200 codepoints (~1200 est-tokens).
    std::string cjk_doc;
    for (int i = 0; i < 60; ++i) {
      for (int j = 0; j < 20; ++j) {
        cjk_doc += "\xE4\xB8\xAD";
      }
      cjk_doc.push_back('\n');
    }

    const ReadBudget small_budget{
        .max_lines = 500U,
        .max_chars = 1000U,
        .max_est_tokens = 250U,
        .per_line_soft_cap = kDefaultPerLineSoftCap,
    };

    // ASCII: rendered lines include "{line}→" prefix (2-3 chars, 3-4 quarters);
    // 42 lines = 957 chars and 999 quarters (250 est-tokens <= 250).
    MemoryByteSource ascii_src{ascii_doc, FileIdentity{.dev = 1, .ino = 1}};
    const std::span<const std::byte> ascii_peek{
        reinterpret_cast<const std::byte*>(ascii_doc.data()), ascii_doc.size()};
    const auto ascii_proj = ProjectText(
        ByteSourceView{ascii_src}, *ascii_src.Stat(), ascii_peek, TextClass{},
        ReadRequest{.display_path = "ascii.txt"}, small_budget);
    REQUIRE(ascii_proj.has_value());
    const auto* ascii_stop = std::get_if<BudgetExhausted>(&ascii_proj->stop);
    REQUIRE(ascii_stop != nullptr);
    CHECK(ascii_proj->page.lines.size() == 42U);
    CHECK(ascii_proj->budget_used.chars == 957U);
    CHECK(ascii_proj->budget_used.est_tokens == 250U);
    CHECK(ascii_stop->next == ReadCursor{.offset = 43});

    // CJK: 12 lines * 20 CJK chars + 12 line prefixes = 267 chars,
    // 999 quarters (250 est-tokens <= 250); 13th line exceeds budget.
    MemoryByteSource cjk_src{cjk_doc, FileIdentity{.dev = 1, .ino = 2}};
    const std::span<const std::byte> cjk_peek{
        reinterpret_cast<const std::byte*>(cjk_doc.data()), cjk_doc.size()};
    const auto cjk_proj = ProjectText(
        ByteSourceView{cjk_src}, *cjk_src.Stat(), cjk_peek, TextClass{},
        ReadRequest{.display_path = "cjk.txt"}, small_budget);
    REQUIRE(cjk_proj.has_value());
    const auto* cjk_stop = std::get_if<BudgetExhausted>(&cjk_proj->stop);
    REQUIRE(cjk_stop != nullptr);
    CHECK(cjk_proj->page.lines.size() == 12U);
    CHECK(cjk_proj->budget_used.chars == 267U);
    CHECK(cjk_proj->budget_used.est_tokens == 250U);
    CHECK(cjk_stop->next == ReadCursor{.offset = 13});
  }

  SUBCASE(
      "default ToolPipeline budget enforces 12,500 est-token cap on CJK file "
      "and round-trips via next_read") {
    // 15,000 CJK chars across 150 lines (100 CJK chars/line).
    // Default max_est_tokens (12,500, including rendered line prefixes) stops
    // at 123 lines; next_read finishes the remaining 27 lines.
    std::string cjk_large;
    cjk_large.reserve(150U * 301U);
    for (int i = 0; i < 150; ++i) {
      for (int j = 0; j < 100; ++j) {
        cjk_large += "\xE4\xB8\xAD";
      }
      cjk_large.push_back('\n');
    }
    WriteBytes(dir.path + "/cjk_large.txt", cjk_large);

    const ToolOutcome page1 =
        RunRead(loop, pipeline, "cjk_p1", R"({"path":"cjk_large.txt"})");
    REQUIRE(page1.success);
    glz::generic m1{};
    REQUIRE(!glz::read_json(m1, *page1.structured_json));
    CHECK(m1["page_stop"].get_string() == "budget_exhausted");
    CHECK(m1["range_returned"]["line_count"].as<std::uint64_t>() == 123U);
    CHECK(m1["next_read"]["offset"].as<std::int64_t>() == 124LL);
    CHECK(page1.content.find("Continue with offset=124.") != std::string::npos);

    std::string next_args;
    REQUIRE(!glz::write_json(m1["next_read"], next_args));
    const ToolOutcome page2 = RunRead(loop, pipeline, "cjk_p2", next_args);
    REQUIRE(page2.success);
    glz::generic m2{};
    REQUIRE(!glz::read_json(m2, *page2.structured_json));
    CHECK(m2["page_stop"].get_string() == "end_of_file");
    CHECK(m2["range_returned"]["start_line"].as<std::int64_t>() == 124LL);
    CHECK(m2["range_returned"]["end_line"].as<std::int64_t>() == 150LL);
    CHECK(page2.content.find("lines 124-150 of 150, end of file") !=
          std::string::npos);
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
    CHECK(out.content.starts_with("File: short.txt (lines 1-3500 of 3500)\n"));
  }
}

TEST_CASE("ReadAddressing: per_line_soft_cap truncates long lines cleanly") {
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
      "scan soft-caps >2000-codepoint line with shell hint and continues "
      "reading") {
    const ToolOutcome out =
        RunRead(loop, pipeline, "soft_cap", R"({"path":"mixed_lines.txt"})");
    REQUIRE(out.success);
    CHECK(out.content.starts_with(
        "File: mixed_lines.txt (lines 1-4 of 4)\n1\xE2\x86\x92"
        "before\n"));
    CHECK(out.content.find("2\xE2\x86\x92" + std::string(2000U, 'a')) !=
          std::string::npos);
    // The 2001st char ('b') must not appear on line 2.
    CHECK(out.content.find(std::string(2000U, 'a') + "b") == std::string::npos);
    CHECK(
        out.content.find("line truncated at 2000 chars; inspect full line with "
                         "bash/jq/python") != std::string::npos);
    // Exact 2000-codepoint line 3 must NOT be soft-truncated.
    CHECK(out.content.find("3\xE2\x86\x92" + exact_cap_line + "\n") !=
          std::string::npos);
    // Line 4 must still be read after the soft-capped line 2.
    CHECK(out.content.find("4\xE2\x86\x92"
                           "after\n") != std::string::npos);

    REQUIRE(out.structured_json.has_value());
    glz::generic meta{};
    REQUIRE(!glz::read_json(meta, *out.structured_json));
    CHECK(meta["page_stop"].get_string() == "end_of_file");
    CHECK(meta["range_returned"]["line_count"].as<std::uint64_t>() == 4U);
  }

  SUBCASE("single-line read still respects per_line_soft_cap") {
    const ToolOutcome out =
        RunRead(loop, pipeline, "single_long",
                R"({"path":"mixed_lines.txt","offset":2,"limit":1})");
    REQUIRE(out.success);
    CHECK(out.content.find(std::string(2000U, 'a') + "b") == std::string::npos);
    CHECK(out.content.find("line truncated at 2000 chars") !=
          std::string::npos);
    CHECK(out.content.find("Continue with offset=3, limit=1.") !=
          std::string::npos);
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

}  // namespace

TEST_CASE(
    "ReadAddressing: real-file <= 4 MiB negative tail and exact total_lines") {
  pike::EventLoop loop;
  ScopedTempDir dir;
  REQUIRE(!dir.path.empty());
  ToolPipeline pipeline{loop, {.workspace_root = dir.path}};

  SUBCASE("negative offset on 0-byte empty file returns EmptyFile") {
    WriteBytes(dir.path + "/empty.txt", "");
    const ToolOutcome out = RunRead(loop, pipeline, "neg_empty",
                                    R"({"path":"empty.txt","offset":-10})");
    REQUIRE(out.success);
    CHECK(out.content == "File: empty.txt (empty file, 0 lines)");
    REQUIRE(out.structured_json.has_value());
    glz::generic meta{};
    REQUIRE(!glz::read_json(meta, *out.structured_json));
    CHECK(meta["page_stop"].get_string() == "empty_file");
    CHECK(meta["range_returned"]["total_lines"].as<std::uint64_t>() == 0U);
  }

  SUBCASE(
      "negative offset on <= 4 MiB file reports exact 1-based line numbers and "
      "clamps abs > total_lines to line 1") {
    std::string ten_lines;
    for (int i = 1; i <= 10; ++i) {
      ten_lines += "row-" + std::to_string(i) + "\n";
    }
    WriteBytes(dir.path + "/ten.txt", ten_lines);

    const ToolOutcome tail3 =
        RunRead(loop, pipeline, "tail3", R"({"path":"ten.txt","offset":-3})");
    REQUIRE(tail3.success);
    CHECK(tail3.content ==
          "File: ten.txt (lines 8-10 of 10, end of file)\n"
          "8\xE2\x86\x92"
          "row-8\n9\xE2\x86\x92"
          "row-9\n10\xE2\x86\x92"
          "row-10\n");
    REQUIRE(tail3.structured_json.has_value());
    glz::generic m3{};
    REQUIRE(!glz::read_json(m3, *tail3.structured_json));
    CHECK(m3["page_stop"].get_string() == "end_of_file");
    CHECK(m3["range_returned"]["start_line"].as<std::int64_t>() == 8LL);
    CHECK(m3["range_returned"]["end_line"].as<std::int64_t>() == 10LL);
    CHECK(m3["range_returned"]["total_lines"].as<std::uint64_t>() == 10U);
    CHECK(m3["range_returned"]["line_numbers_omitted"].get_boolean() == false);

    // abs(offset) > total_lines clamps to line 1.
    const ToolOutcome clamp =
        RunRead(loop, pipeline, "clamp", R"({"path":"ten.txt","offset":-50})");
    REQUIRE(clamp.success);
    CHECK(clamp.content.starts_with(
        "File: ten.txt (lines 1-10 of 10)\n1\xE2\x86\x92"
        "row-1\n"));
    glz::generic mc{};
    REQUIRE(!glz::read_json(mc, *clamp.structured_json));
    CHECK(mc["range_returned"]["start_line"].as<std::int64_t>() == 1LL);
    CHECK(mc["range_returned"]["end_line"].as<std::int64_t>() == 10LL);

    // Negative offset with limit paginates forward via exact 1-based next_read.
    const ToolOutcome paged =
        RunRead(loop, pipeline, "tail_paged",
                R"({"path":"ten.txt","offset":-5,"limit":2})");
    REQUIRE(paged.success);
    CHECK(paged.content ==
          "File: ten.txt (lines 6-7 of 10, truncated)\n"
          "6\xE2\x86\x92"
          "row-6\n7\xE2\x86\x92"
          "row-7\n"
          "[Line limit reached. Continue with offset=8, limit=2.]");
    glz::generic mp{};
    REQUIRE(!glz::read_json(mp, *paged.structured_json));
    CHECK(mp["page_stop"].get_string() == "line_limit_reached");
    CHECK(mp["next_read"]["offset"].as<std::int64_t>() == 8LL);
    CHECK(mp["range_returned"]["total_lines"].as<std::uint64_t>() == 10U);
  }

  SUBCASE(
      "UTF-16LE <= 4 MiB negative tail reports exact 1-based line numbers and "
      "UTF-8 edit note") {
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
                                    R"({"path":"u16.txt","offset":-2})");
    REQUIRE(out.success);
    CHECK(out.content ==
          "File: u16.txt (lines 4-5 of 5, end of file)\n"
          "4\xE2\x86\x92"
          "u4\n5\xE2\x86\x92"
          "u5\n"
          "[Note: decoded from utf-16le; edit/write expect UTF-8.]");
    glz::generic meta{};
    REQUIRE(!glz::read_json(meta, *out.structured_json));
    CHECK(meta["encoding"].get_string() == "utf-16le");
    CHECK(meta["bom"].get_boolean() == true);
    CHECK(meta["range_returned"]["total_lines"].as<std::uint64_t>() == 5U);
  }
}

TEST_CASE(
    "ReadAddressing scale: > 4 MiB O(page) early stop, 1-byte peek, tail with "
    "omitted line numbers, 8 MiB cap, and StopCheck") {
  SUBCASE(
      "> 4 MiB forward truncation stops in O(page) with total_lines=nullopt") {
    // 80,000 lines x 64 bytes = 5,120,000 bytes (~4.88 MiB > 4 MiB).
    SyntheticLineByteSource src{80'000U, 64U};
    REQUIRE(src.Size() > kSmallFileLineCountThreshold);

    const ReadRequest req{.display_path = "huge.log", .offset = 1, .limit = 10};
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
    CHECK(mv.starts_with(
        "File: huge.log (lines 1-10 of 4.9 MB file, truncated)\n"));
    CHECK(mv.find("Continue with offset=11, limit=10.") != std::string::npos);
  }

  SUBCASE(
      "> 4 MiB exact 64 KiB boundary uses 1-byte lookahead peek for exact "
      "has_more") {
    // 1024 lines per 64 KiB chunk (64 bytes/line). 80,000 lines = ~4.88 MiB.
    SyntheticLineByteSource more_src{80'000U, 64U};
    std::vector<std::byte> peek_buf(kPeekChunkBytes);
    REQUIRE(more_src.ReadAt(0U, peek_buf).has_value());
    const ReadRequest req_more{
        .display_path = "boundary.log", .offset = 1, .limit = 1024};
    const ReadBudget wide_budget{
        .max_lines = 1024U,
        .max_chars = 100'000U,
        .max_est_tokens = 25'000U,
        .per_line_soft_cap = kDefaultPerLineSoftCap,
    };
    const auto proj_more =
        ProjectText(ByteSourceView{more_src}, *more_src.Stat(), peek_buf,
                    TextClass{}, req_more, wide_budget);
    REQUIRE(proj_more.has_value());
    CHECK(std::holds_alternative<LineLimitReached>(proj_more->stop));
    CHECK(proj_more->has_more == true);
    CHECK_FALSE(proj_more->total_lines.has_value());
    CHECK(more_src.SawOneBytePeek() == true);
    CHECK(more_src.TotalBytesRead() == kPeekChunkBytes + 1U);

    // Exact EOF at > 4 MiB boundary: 65 lines x 65536 bytes/line = 4,259,840
    // bytes; soft-capped at 2000/line -> 65 * 2000 = 130,000 chars <= 200,000.
    SyntheticLineByteSource exact_src{65U, kPeekChunkBytes};
    REQUIRE(exact_src.Size() > kSmallFileLineCountThreshold);
    std::vector<std::byte> exact_peek(kPeekChunkBytes);
    REQUIRE(exact_src.ReadAt(0U, exact_peek).has_value());
    const ReadRequest req_exact{
        .display_path = "exact_eof.log", .offset = 1, .limit = 65};
    const ReadBudget exact_budget{
        .max_lines = 65U,
        .max_chars = 200'000U,
        .max_est_tokens = 50'000U,
        .per_line_soft_cap = kDefaultPerLineSoftCap,
    };
    const auto proj_exact =
        ProjectText(ByteSourceView{exact_src}, *exact_src.Stat(), exact_peek,
                    TextClass{}, req_exact, exact_budget);
    REQUIRE(proj_exact.has_value());
    CHECK(std::holds_alternative<EndOfFile>(proj_exact->stop));
    CHECK(proj_exact->has_more == false);
    CHECK(proj_exact->page.lines.size() == 65U);
    CHECK(exact_src.SawOneBytePeek() == true);
  }

  SUBCASE(
      "> 4 MiB negative tail scans reverse 64 KiB chunks, omits line numbers, "
      "and supports paged continuation") {
    SyntheticLineByteSource src{80'000U, 64U, /*crlf=*/true};
    const ReadRequest req{
        .display_path = "huge_tail.log", .offset = -5, .limit = 10};
    const auto res = ReadFromByteSource(src, "/work/huge_tail.log", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.line_numbers_omitted == true);
    CHECK_FALSE(text.total_lines.has_value());
    CHECK(std::holds_alternative<EndOfFile>(text.stop));
    REQUIRE(text.page.lines.size() == 5U);
    CHECK(text.page.lines[0].line_number == 0);
    CHECK(text.page.lines[4].line_number == 0);

    const std::string mv = MustRenderModelView(*res, req);
    CHECK(mv.starts_with(
        "File: huge_tail.log (last 5 lines of 4.9 MB file; line numbers "
        "omitted)\n" +
        src.LineText(79'996U) + "\n"));
    CHECK(mv.find("-5\xE2\x86\x92") == std::string::npos);
    CHECK(mv.find(src.LineText(80'000U) + "\n") != std::string::npos);
    CHECK(src.TotalBytesRead() <= 2U * kPeekChunkBytes);

    // Paged tail: -5 with limit=2 -> emits first 2 tail lines and next
    // offset=-3.
    SyntheticLineByteSource paged_src{80'000U, 64U};
    const ReadRequest paged_req{
        .display_path = "huge_tail.log", .offset = -5, .limit = 2};
    const auto paged_res =
        ReadFromByteSource(paged_src, "/work/huge_tail.log", paged_req);
    REQUIRE(paged_res.has_value());
    const auto& paged_text = std::get<TextProjection>(paged_res->content);
    const auto* stop = std::get_if<LineLimitReached>(&paged_text.stop);
    REQUIRE(stop != nullptr);
    CHECK(stop->next == ReadCursor{.offset = -3});
    const std::string paged_mv = MustRenderModelView(*paged_res, paged_req);
    CHECK(paged_mv.find("Continue with offset=-3, limit=2.") !=
          std::string::npos);
  }

  SUBCASE(
      "> 8 MiB negative tail caps reverse scan strictly at 8 MiB "
      "(kMaxReverseScanBytes)") {
    SyntheticLineByteSource src{160'000U, 64U};
    REQUIRE(src.Size() > kMaxReverseScanBytes);

    const ReadRequest req{
        .display_path = "ten_mb.log", .offset = -1'000'000, .limit = 5};
    const auto res = ReadFromByteSource(src, "/work/ten_mb.log", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.line_numbers_omitted == true);
    CHECK_FALSE(text.total_lines.has_value());
    CHECK(text.bytes_scanned <= kMaxReverseScanBytes);
    CHECK(text.page.lines.size() == 5U);
    CHECK(text.page.lines[0].line_number == 0);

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
        .display_path = "ten_mb.log", .offset = -50'000, .limit = 10};
    const auto res =
        ReadFromByteSource(src, "/work/ten_mb.log", req, ReadCapabilities{},
                           [&src]() { return src.ReadCalls() >= 4U; });
    REQUIRE(!res.has_value());
    CHECK(std::holds_alternative<Cancelled>(res.error()));
    CHECK(src.ReadCalls() == 4U);
  }

  SUBCASE("> 4 MiB UTF-16LE negative tail decodes cleanly omitting numbers") {
    SyntheticLineByteSource src{40'000U, 64U, /*crlf=*/false, /*utf16le=*/true};
    REQUIRE(src.Size() > kSmallFileLineCountThreshold);
    const ReadRequest req{
        .display_path = "huge_u16.txt", .offset = -3, .limit = 10};
    const auto res = ReadFromByteSource(src, "/work/huge_u16.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.encoding == TextEncoding::kUtf16Le);
    CHECK(text.line_numbers_omitted == true);
    REQUIRE(text.page.lines.size() == 3U);
    const std::string mv = MustRenderModelView(*res, req);
    CHECK(mv.find(src.LineText(39'998U) + "\n") != std::string::npos);
    CHECK(mv.find(src.LineText(40'000U) + "\n") != std::string::npos);
    CHECK(mv.find("decoded from utf-16le; edit/write expect UTF-8") !=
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
        .display_path = "huge_u16_odd.txt", .offset = -2, .limit = 10};
    const auto res = ReadFromByteSource(src, "/work/huge_u16_odd.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.encoding == TextEncoding::kUtf16Le);
    CHECK(text.has_bom == true);
    CHECK(text.lossy == true);
    CHECK(text.line_numbers_omitted == true);
    REQUIRE(text.page.lines.size() == 2U);
    const std::string mv = MustRenderModelView(*res, req);
    CHECK(mv.find("\xEF\xBF\xBD\n") != std::string::npos);
    CHECK(mv.find("U+FFFD") != std::string::npos);
  }

  SUBCASE(
      "> 4 MiB past-EOF tail fallback omits line numbers instead of "
      "fabricating them") {
    SyntheticLineByteSource src{80'000U, 64U};
    REQUIRE(src.Size() > kSmallFileLineCountThreshold);
    const ReadRequest req{
        .display_path = "huge_past.log", .offset = 90'000, .limit = 5};
    const auto res = ReadFromByteSource(src, "/work/huge_past.log", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.past_eof == PastEofKind::kTailFallback);
    CHECK(text.line_numbers_omitted == true);
    CHECK(text.total_lines == 80'000U);
    REQUIRE(text.page.lines.size() == 5U);
    CHECK(text.page.lines.front().line_number == 0);
    CHECK(text.page.lines.back().line_number == 0);
    const std::string mv = MustRenderModelView(*res, req);
    CHECK(mv.starts_with(
        "File: huge_past.log (offset 90000 is past EOF; file has 80000 lines "
        "\xE2\x80\x94 showing last 5 lines; line numbers omitted)\n"));
    CHECK(mv.find(src.LineText(80'000U) + "\n") != std::string::npos);
  }
}
