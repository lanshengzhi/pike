#include "ReadKernel.hpp"
#include "ReadRender.hpp"
#include "ReadTextProject.hpp"
#include "pike/support/UniqueFd.hpp"

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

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

class MemoryByteSource {
 public:
  MemoryByteSource(std::string data, FileIdentity initial_id)
      : data_(std::move(data)), identity_(initial_id) {
    identity_.size = data_.size();
  }

  void MutateAfterReads(std::size_t read_threshold, FileIdentity mutated_id) {
    mutate_after_reads_ = read_threshold;
    mutated_identity_ = mutated_id;
  }

  void FailStatAfterReads(std::size_t read_threshold, int err_no) {
    fail_stat_after_reads_ = read_threshold;
    fail_stat_errno_ = err_no;
  }

  std::size_t ReadCallCount() const noexcept { return read_calls_; }

  std::expected<FileIdentity, ReadError> Stat() {
    if (fail_stat_after_reads_.has_value() &&
        read_calls_ >= *fail_stat_after_reads_) {
      return std::unexpected(IoError{.err_no = fail_stat_errno_});
    }
    if (mutate_after_reads_.has_value() &&
        read_calls_ >= *mutate_after_reads_) {
      return mutated_identity_;
    }
    return identity_;
  }

  std::expected<std::size_t, ReadError> ReadAt(std::uint64_t offset,
                                               std::span<std::byte> buf) {
    ++read_calls_;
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
  std::optional<std::size_t> mutate_after_reads_{};
  FileIdentity mutated_identity_{};
  std::optional<std::size_t> fail_stat_after_reads_{};
  int fail_stat_errno_{0};
  std::size_t read_calls_{0};
};

static_assert(ByteSource<MemoryByteSource>);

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

struct KernelTempDir {
  std::string path{};
  KernelTempDir() {
    std::array<char, 40> tmpl = {"/tmp/pike-read-kernel-test-XXXXXX"};
    if (char* made = ::mkdtemp(tmpl.data()); made != nullptr) {
      path = made;
    }
  }
  ~KernelTempDir() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  }
  KernelTempDir(const KernelTempDir&) = delete;
  KernelTempDir& operator=(const KernelTempDir&) = delete;
};

void WriteBytes(const std::string& path, std::string_view content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  REQUIRE(out.good());
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  REQUIRE(out.good());
}

}  // namespace

TEST_CASE(
    "ReadKernel: clean UTF-8 LF read emits header, numbered lines, and "
    "body-free metadata") {
  MemoryByteSource source{
      "alpha\nbeta\n",
      FileIdentity{.dev = 42, .ino = 1001, .size = 0, .mtime_ns = 1700000000}};
  const ReadRequest req{.display_path = "notes.txt"};

  const auto result = ReadFromByteSource(source, "/work/notes.txt", req,
                                         ReadCapabilities{}, {});
  REQUIRE(result.has_value());
  CHECK(result->canonical_path == "/work/notes.txt");
  CHECK(result->file_kind == FileKind::kRegular);
  CHECK(result->identity.dev == 42);
  CHECK(result->identity.ino == 1001);
  CHECK(result->identity.size == 11);
  CHECK(result->identity.mtime_ns == 1700000000);
  CHECK(result->mutated_during_read == false);

  const auto* text = std::get_if<TextProjection>(&result->content);
  REQUIRE(text != nullptr);
  CHECK(text->encoding == TextEncoding::kUtf8);
  CHECK(text->line_endings == LineEndings::kLf);
  CHECK(text->has_bom == false);
  CHECK(text->lossy == false);
  CHECK(text->total_lines == 2U);
  CHECK(std::holds_alternative<EndOfFile>(text->stop));
  CHECK(text->page_hash != 0U);

  const std::string model_view = MustRenderModelView(*result, req);
  CHECK(model_view ==
        "File: notes.txt (lines 1-2 of 2)\n"
        "1\xE2\x86\x92"
        "alpha\n2\xE2\x86\x92"
        "beta\n");
  CHECK(model_view.find("[Note:") == std::string::npos);

  const std::string structured = MustRenderStructuredJson(*result, req);
  glz::generic parsed{};
  REQUIRE(!glz::read_json(parsed, structured));
  REQUIRE(parsed.is_object());
  CHECK(parsed["canonical_path"].get_string() == "/work/notes.txt");
  CHECK(parsed["file_kind"].get_string() == "regular");
  CHECK(parsed["mutated_during_read"].get_boolean() == false);
  CHECK(parsed["page_stop"].get_string() == "end_of_file");
  CHECK(parsed["file_identity"]["dev"].as<std::uint64_t>() == 42U);
  CHECK(parsed["file_identity"]["ino"].as<std::uint64_t>() == 1001U);
  CHECK(parsed["file_identity"]["size"].as<std::uint64_t>() == 11U);
  CHECK(parsed["file_identity"]["mtime_ns"].as<std::int64_t>() == 1700000000LL);
  CHECK(!parsed["page_hash"].get_string().empty());
  CHECK(parsed["range_returned"]["start_line"].as<std::int64_t>() == 1LL);
  CHECK(parsed["range_returned"]["end_line"].as<std::int64_t>() == 2LL);
  CHECK(parsed["range_returned"]["line_count"].as<std::uint64_t>() == 2U);
  CHECK(parsed["range_returned"]["total_lines"].as<std::uint64_t>() == 2U);
  CHECK(parsed["range_returned"]["past_eof"].get_string() == "none");
  // Structured JSON must never duplicate the projected text body.
  CHECK(structured.find("alpha") == std::string::npos);
  CHECK(structured.find("beta") == std::string::npos);
}

TEST_CASE("ReadKernel: BOM and CRLF are stripped and disclosed via note") {
  const std::string payload =
      "\xEF\xBB\xBF"
      "first\r\nsecond";
  MemoryByteSource source{payload, FileIdentity{.dev = 1, .ino = 2}};

  const ReadRequest req{.display_path = "win.txt"};
  const auto res = ReadFromByteSource(source, "/work/win.txt", req);
  REQUIRE(res.has_value());
  const auto& text = std::get<TextProjection>(res->content);
  CHECK(text.has_bom == true);
  CHECK(text.line_endings == LineEndings::kCrLf);
  CHECK(text.total_lines == 2U);

  const std::string mv = MustRenderModelView(*res, req);
  CHECK(mv ==
        "File: win.txt (lines 1-2 of 2)\n"
        "1\xE2\x86\x92"
        "first\n2\xE2\x86\x92"
        "second\n"
        "[Note: file has a UTF-8 BOM; file uses crlf line endings.]");
}

TEST_CASE("ReadKernel: empty file and soft past-EOF semantics") {
  MemoryByteSource empty{"", FileIdentity{.dev = 7, .ino = 8}};

  SUBCASE("0-byte file at default offset=1 succeeds with EmptyFile") {
    const ReadRequest req{.display_path = "empty.txt"};
    const auto res = ReadFromByteSource(empty, "/work/empty.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(std::holds_alternative<EmptyFile>(text.stop));
    CHECK(text.total_lines == 0U);
    CHECK(text.past_eof == PastEofKind::kNone);
    CHECK(MustRenderModelView(*res, req) ==
          "File: empty.txt (empty file, 0 lines)");

    const std::string structured = MustRenderStructuredJson(*res, req);
    glz::generic parsed{};
    REQUIRE(!glz::read_json(parsed, structured));
    CHECK(parsed["page_stop"].get_string() == "empty_file");
    CHECK(parsed["range_returned"]["total_lines"].as<std::uint64_t>() == 0U);
  }

  SUBCASE("0-byte file at offset=2 discloses past EOF cleanly") {
    const ReadRequest req{.display_path = "empty.txt", .offset = 2};
    const auto res = ReadFromByteSource(empty, "/work/empty.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(std::holds_alternative<EmptyFile>(text.stop));
    CHECK(text.past_eof == PastEofKind::kAtEof);
    CHECK(MustRenderModelView(*res, req) ==
          "File: empty.txt (offset 2 is past EOF; empty file, 0 lines)");
  }

  SUBCASE("offset == total_lines + 1 returns explicit at-EOF header only") {
    MemoryByteSource src{"a\nb\nc\n", FileIdentity{.dev = 7, .ino = 9}};
    const ReadRequest req{.display_path = "abc.txt", .offset = 4};
    const auto res = ReadFromByteSource(src, "/work/abc.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.past_eof == PastEofKind::kAtEof);
    CHECK(text.page.lines.empty());
    CHECK(text.total_lines == 3U);
    CHECK(MustRenderModelView(*res, req) ==
          "File: abc.txt (offset 4 is past EOF; file has 3 lines)");
  }

  SUBCASE("offset > total_lines + 1 returns disclosed tail fallback") {
    MemoryByteSource src{"a\nb\nc\n", FileIdentity{.dev = 7, .ino = 10}};
    const ReadRequest req{.display_path = "abc.txt", .offset = 99};
    const auto res = ReadFromByteSource(src, "/work/abc.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.past_eof == PastEofKind::kTailFallback);
    CHECK(text.page.lines.size() == 3U);
    CHECK(text.total_lines == 3U);
    CHECK(MustRenderModelView(*res, req) ==
          "File: abc.txt (offset 99 is past EOF; file has 3 lines — showing "
          "lines 1-3)\n"
          "1\xE2\x86\x92"
          "a\n2\xE2\x86\x92"
          "b\n3\xE2\x86\x92"
          "c\n");
  }
}

TEST_CASE(
    "ReadKernel: line limit, budget exhaustion, and UTF-8 boundary "
    "truncation") {
  SUBCASE("exact EOF at limit emits EndOfFile with clean full header") {
    MemoryByteSource src{"a\nb\n", FileIdentity{.dev = 1, .ino = 10}};
    const ReadRequest req{.display_path = "two.txt", .offset = 1, .limit = 2};
    const auto res = ReadFromByteSource(src, "/work/two.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(std::holds_alternative<EndOfFile>(text.stop));
    CHECK(MustRenderModelView(*res, req) ==
          "File: two.txt (lines 1-2 of 2)\n"
          "1\xE2\x86\x92"
          "a\n2\xE2\x86\x92"
          "b\n");
  }

  SUBCASE("LineLimitReached emits continuation cue and structured next_read") {
    MemoryByteSource src{"a\nb\nc\nd\n", FileIdentity{.dev = 1, .ino = 11}};
    const ReadRequest req{.display_path = "four.txt", .offset = 2, .limit = 2};
    const auto res = ReadFromByteSource(src, "/work/four.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    const auto* stop = std::get_if<LineLimitReached>(&text.stop);
    REQUIRE(stop != nullptr);
    CHECK(stop->next == ReadCursor{.offset = 4});
    CHECK(text.total_lines == 4U);

    const std::string mv = MustRenderModelView(*res, req);
    CHECK(mv ==
          "File: four.txt (lines 2-3 of 4, truncated)\n"
          "2\xE2\x86\x92"
          "b\n3\xE2\x86\x92"
          "c\n"
          "[Line limit reached. Continue with offset=4, limit=2.]");

    const std::string structured = MustRenderStructuredJson(*res, req);
    glz::generic parsed{};
    REQUIRE(!glz::read_json(parsed, structured));
    CHECK(parsed["page_stop"].get_string() == "line_limit_reached");
    CHECK(parsed["next_read"]["path"].get_string() == "four.txt");
    CHECK(parsed["next_read"]["offset"].as<std::int64_t>() == 4LL);
    CHECK(parsed["next_read"]["limit"].as<std::uint64_t>() == 2U);
  }

  SUBCASE("BudgetExhausted stops cleanly before overflowing line") {
    const std::string payload = "aaaa\nbbbb\ncccc\n";
    MemoryByteSource src{payload, FileIdentity{.dev = 1, .ino = 12}};
    const std::span<const std::byte> peek{
        reinterpret_cast<const std::byte*>(payload.data()), payload.size()};
    const ReadRequest req{.display_path = "cap.txt", .offset = 1, .limit = 10};
    // "1→aaaa" = 6 chars / 7 quarters; "2→bbbb" = 6 chars / 7 quarters.
    // Total for 2 lines = 12 chars / 14 quarters (4 est-tokens).
    const ReadBudget budget{
        .max_lines = 10U,
        .max_chars = 12U,
        .max_est_tokens = 4U,
        .per_line_soft_cap = kDefaultPerLineSoftCap,
    };
    const auto proj = ProjectText(ByteSourceView{src}, *src.Stat(), peek,
                                  TextClass{}, req, budget);
    REQUIRE(proj.has_value());
    const auto* stop = std::get_if<BudgetExhausted>(&proj->stop);
    REQUIRE(stop != nullptr);
    CHECK(stop->next == ReadCursor{.offset = 3});
    CHECK(proj->page.lines.size() == 2U);
    CHECK(proj->total_lines == 3U);
  }

  SUBCASE("LineTruncated splits strictly on UTF-8 codepoint boundaries") {
    // 5 three-byte CJK characters ("中" = E4 B8 AD) = 15 bytes, 5 codepoints.
    // Line 1 prefix "1→" takes 3 quarters; remaining 9 quarters fit 2 CJK
    // chars (8 quarters -> 11 quarters = 3 est-tokens).
    const std::string cjk =
        "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\n";
    MemoryByteSource src{cjk, FileIdentity{.dev = 1, .ino = 13}};
    const std::span<const std::byte> peek{
        reinterpret_cast<const std::byte*>(cjk.data()), cjk.size()};
    const ReadRequest req{.display_path = "cjk.txt", .offset = 1, .limit = 10};
    const ReadBudget budget{
        .max_lines = 10U,
        .max_chars = 12U,
        .max_est_tokens = 3U,
        .per_line_soft_cap = kDefaultPerLineSoftCap,
    };
    const auto proj = ProjectText(ByteSourceView{src}, *src.Stat(), peek,
                                  TextClass{}, req, budget);
    REQUIRE(proj.has_value());
    const auto* stop = std::get_if<LineTruncated>(&proj->stop);
    REQUIRE(stop != nullptr);
    CHECK(proj->page.arena == "\xE4\xB8\xAD\xE4\xB8\xAD");
    CHECK(proj->total_lines == 1U);
  }
}

TEST_CASE(
    "ReadKernel: post-read Stat mutation guard sets advisory flag on text") {
  MemoryByteSource src{
      "line1\nline2\n",
      FileIdentity{.dev = 9, .ino = 99, .size = 12, .mtime_ns = 100}};
  src.MutateAfterReads(
      1U, FileIdentity{.dev = 9, .ino = 99, .size = 18, .mtime_ns = 200});

  const ReadRequest req{.display_path = "live.log"};
  const auto res = ReadFromByteSource(src, "/work/live.log", req);
  REQUIRE(res.has_value());
  CHECK(res->mutated_during_read == true);

  const std::string mv = MustRenderModelView(*res, req);
  CHECK(mv ==
        "File: live.log (lines 1-2 of 2)\n"
        "1\xE2\x86\x92"
        "line1\n2\xE2\x86\x92"
        "line2\n"
        "[Note: file was modified externally during read.]");

  const auto structured = RenderStructuredJson(*res, req);
  REQUIRE(structured.has_value());
  glz::generic parsed{};
  REQUIRE(!glz::read_json(parsed, *structured));
  CHECK(parsed["mutated_during_read"].get_boolean() == true);

  SUBCASE("failed post-read Stat propagates IoError instead of silent false") {
    MemoryByteSource failing_src{
        "line1\nline2\n",
        FileIdentity{.dev = 9, .ino = 100, .size = 12, .mtime_ns = 100}};
    failing_src.FailStatAfterReads(1U, EIO);
    const auto fail_res =
        ReadFromByteSource(failing_src, "/work/live.log", req);
    REQUIRE(!fail_res.has_value());
    const auto* io_err = std::get_if<IoError>(&fail_res.error());
    REQUIRE(io_err != nullptr);
    CHECK(io_err->err_no == EIO);
  }
}

TEST_CASE("ReadKernel: StopCheck cancels at 64 KiB chunk boundaries") {
  // 200 KiB of text -> requires multiple 64 KiB chunks.
  std::string payload;
  payload.reserve(200U * 1024U);
  for (int i = 0; i < 4000; ++i) {
    payload += "01234567890123456789012345678901234567890123456789\n";
  }

  SUBCASE("pre-cancelled StopCheck returns Cancelled without reading") {
    MemoryByteSource src{payload, FileIdentity{.dev = 1, .ino = 20}};
    const ReadRequest req{.display_path = "big.txt"};
    const auto res = ReadFromByteSource(
        src, "/work/big.txt", req, ReadCapabilities{}, []() { return true; });
    REQUIRE(!res.has_value());
    CHECK(std::holds_alternative<Cancelled>(res.error()));
    CHECK(src.ReadCallCount() == 0U);
    const pike::Error rendered = RenderReadError(res.error(), req.display_path);
    CHECK(rendered.code == pike::ErrorCode::kCancelled);
    CHECK(rendered.message == "Operation aborted");
  }

  SUBCASE("mid-stream StopCheck interrupts after the first 64 KiB peek") {
    MemoryByteSource src{payload, FileIdentity{.dev = 1, .ino = 21}};
    const ReadRequest req{.display_path = "big.txt", .offset = 3000};
    const auto res =
        ReadFromByteSource(src, "/work/big.txt", req, ReadCapabilities{},
                           [&src]() { return src.ReadCallCount() >= 2U; });
    REQUIRE(!res.has_value());
    CHECK(std::holds_alternative<Cancelled>(res.error()));
    CHECK(src.ReadCallCount() == 2U);
  }
}

TEST_CASE("ReadKernel: NUL bytes are rejected with BinaryFile") {
  std::string bin = "abc";
  bin.push_back('\0');
  bin += "def";
  MemoryByteSource src{bin, FileIdentity{.dev = 1, .ino = 30}};
  const ReadRequest req{.display_path = "blob.bin"};
  const auto res = ReadFromByteSource(src, "/work/blob.bin", req);
  REQUIRE(!res.has_value());
  const auto* err = std::get_if<BinaryFile>(&res.error());
  REQUIRE(err != nullptr);
  CHECK(err->size_bytes == 7U);
  CHECK(err->detected_kind == "binary");
}

TEST_CASE(
    "ReadKernel OS Acquire: real-FS FIFO, directory, socket, and symlink "
    "semantics") {
  KernelTempDir dir;
  REQUIRE(!dir.path.empty());

  SUBCASE(
      "FIFO with live writer fails non-blockingly with "
      "UnsupportedFileKind(kFifo)") {
    const std::string fifo = dir.path + "/live.fifo";
    REQUIRE(::mkfifo(fifo.c_str(), 0644) == 0);
    pike::UniqueFd reader{
        ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC)};
    REQUIRE(static_cast<bool>(reader));
    pike::UniqueFd writer{
        ::open(fifo.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC)};
    REQUIRE(static_cast<bool>(writer));

    const auto started = std::chrono::steady_clock::now();
    const auto res = ReadFromPath(fifo, PathPolicy::Unrestricted(),
                                  ReadRequest{.display_path = "live.fifo"});
    const auto elapsed = std::chrono::steady_clock::now() - started;

    REQUIRE(!res.has_value());
    const auto* err = std::get_if<UnsupportedFileKind>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->kind == FileKind::kFifo);
    CHECK(elapsed < std::chrono::seconds{2});
  }

  SUBCASE("directory lists sorted entries with pagination and rejects neg") {
    const std::string subdir = dir.path + "/subdir";
    REQUIRE(::mkdir(subdir.c_str(), 0755) == 0);
    REQUIRE(::mkdir((subdir + "/nested").c_str(), 0755) == 0);
    WriteBytes(subdir + "/b.txt", "b\n");
    WriteBytes(subdir + "/A.txt", "a\n");

    const ReadRequest req{.display_path = "subdir"};
    const auto res = ReadFromPath(subdir, PathPolicy::Unrestricted(), req);
    REQUIRE(res.has_value());
    CHECK(res->file_kind == FileKind::kDirectory);
    const auto* dir_proj = std::get_if<DirectoryProjection>(&res->content);
    REQUIRE(dir_proj != nullptr);
    REQUIRE(dir_proj->entries.size() == 3U);
    CHECK(dir_proj->entries[0] == "nested/");
    CHECK(dir_proj->entries[1] == "A.txt");
    CHECK(dir_proj->entries[2] == "b.txt");
    CHECK(MustRenderModelView(*res, req) ==
          "Directory: subdir (entries 1-3 of 3)\n"
          "nested/\nA.txt\nb.txt\n");

    const ReadRequest page1_req{
        .display_path = "subdir", .offset = 1, .limit = 2};
    const auto page1 =
        ReadFromPath(subdir, PathPolicy::Unrestricted(), page1_req);
    REQUIRE(page1.has_value());
    CHECK(MustRenderModelView(*page1, page1_req) ==
          "Directory: subdir (entries 1-2 of 3, truncated)\n"
          "nested/\nA.txt\n"
          "[Entry limit reached. Continue with offset=3, limit=2.]");

    const ReadRequest past_req{.display_path = "subdir", .offset = 10};
    const auto past =
        ReadFromPath(subdir, PathPolicy::Unrestricted(), past_req);
    REQUIRE(past.has_value());
    CHECK(MustRenderModelView(*past, past_req) ==
          "Directory: subdir (offset 10 is past the end; directory has 3 "
          "entries)");

    const auto neg =
        ReadFromPath(subdir, PathPolicy::Unrestricted(),
                     ReadRequest{.display_path = "subdir", .offset = -5});
    REQUIRE(!neg.has_value());
    CHECK(std::holds_alternative<InvalidArgument>(neg.error()));
  }

  SUBCASE("unix domain socket fails with UnsupportedFileKind(kSocket)") {
    const std::string sock_path = dir.path + "/ipc.sock";
    pike::UniqueFd sock{::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    REQUIRE(static_cast<bool>(sock));
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    REQUIRE(sock_path.size() < sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1U);
    REQUIRE(::bind(sock.Get(), reinterpret_cast<const sockaddr*>(&addr),
                   sizeof(addr)) == 0);

    const auto res = ReadFromPath(sock_path, PathPolicy::Unrestricted(),
                                  ReadRequest{.display_path = "ipc.sock"});
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<UnsupportedFileKind>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->kind == FileKind::kSocket);
  }

  SUBCASE("character device node fails with UnsupportedFileKind(kCharDevice)") {
    const auto res = ReadFromPath("/dev/null", PathPolicy::Unrestricted(),
                                  ReadRequest{.display_path = "/dev/null"});
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<UnsupportedFileKind>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->kind == FileKind::kCharDevice);
  }

  SUBCASE("symlink to regular file follows under PathPolicy::Unrestricted") {
    KernelTempDir outside;
    REQUIRE(!outside.path.empty());
    const std::string target = outside.path + "/real.txt";
    WriteBytes(target, "followed\n");
    const std::string link = dir.path + "/link.txt";
    REQUIRE(::symlink(target.c_str(), link.c_str()) == 0);

    const ReadRequest req{.display_path = "link.txt"};
    const auto res = ReadFromPath(link, PathPolicy::Unrestricted(), req);
    REQUIRE(res.has_value());
    CHECK(MustRenderModelView(*res, req) ==
          "File: link.txt (lines 1-1 of 1)\n"
          "1\xE2\x86\x92"
          "followed\n");
    CHECK(res->canonical_path.ends_with("/real.txt"));
    CHECK(res->identity.ino != 0U);
    CHECK(res->identity.size == 9U);
  }
}

TEST_CASE(
    "ReadKernel Path Recovery: canonical sibling, Did-you-mean, UTF-8, and "
    "cancellation") {
  KernelTempDir sandbox;
  REQUIRE(!sandbox.path.empty());

  const std::string repo = sandbox.path + "/repo";
  REQUIRE(::mkdir(repo.c_str(), 0755) == 0);
  REQUIRE(::mkdir((repo + "/src").c_str(), 0755) == 0);
  WriteBytes(repo + "/src/ReadRender.hpp", "hdr\n");
  WriteBytes(repo + "/src/ReadRender.cpp", "impl\n");
  WriteBytes(repo + "/src/README.md", "docs\n");
  // Filename with U+202F narrow no-break space (macOS screenshot style).
  const std::string nbsp_name = "Screen\xE2\x80\xAFShot.txt";
  WriteBytes(repo + "/src/" + nbsp_name, "recovered\n");

  SUBCASE("silently recovers unique canonical look-alike sibling") {
    const ReadRequest req{.display_path = "src/Screen Shot.txt"};
    const auto res = ReadFromPath(repo + "/src/Screen Shot.txt",
                                  PathPolicy::Unrestricted(), req);
    REQUIRE(res.has_value());
    CHECK(res->resolved_display_path == "src/" + nbsp_name);
    const std::string mv = MustRenderModelView(*res, req);
    CHECK(mv.starts_with("File: src/" + nbsp_name + " (lines 1-1 of 1)\n"));
    CHECK(mv.find("recovered") != std::string::npos);
  }

  SUBCASE("NotFound suggests case-insensitive, same-stem, and typo siblings") {
    const ReadRequest req{.display_path = "src/ReadRender.h"};
    const auto res = ReadFromPath(repo + "/src/ReadRender.h",
                                  PathPolicy::Unrestricted(), req);
    REQUIRE(!res.has_value());
    const pike::Error err = RenderReadError(res.error(), req.display_path);
    CHECK(err.code == pike::ErrorCode::kNotFound);
    CHECK(err.message.find("Did you mean one of these?") != std::string::npos);
    CHECK(err.message.find("src/ReadRender.hpp") != std::string::npos);
    CHECK(err.message.find("src/ReadRender.cpp") != std::string::npos);
  }

  SUBCASE(
      "look-alike FIFO sibling does not suppress unique regular-file "
      "recovery") {
    // Same canonical form as Screen Shot.txt using U+00A0 NBSP, but a FIFO.
    const std::string fifo_name = repo + "/src/Screen\xC2\xA0Shot.txt";
    REQUIRE(::mkfifo(fifo_name.c_str(), 0600) == 0);

    const ReadRequest req{.display_path = "src/Screen Shot.txt"};
    const auto res = ReadFromPath(repo + "/src/Screen Shot.txt",
                                  PathPolicy::Unrestricted(), req);
    REQUIRE(res.has_value());
    CHECK(res->resolved_display_path == "src/" + nbsp_name);
  }

  SUBCASE("StopCheck cancellation during recovery returns Cancelled") {
    int checks = 0;
    const StopCheck cancel_during_recovery = [&checks]() {
      // First check happens in ReadFromPath entry; second triggers inside
      // recovery listing.
      return ++checks >= 2;
    };
    const ReadRequest req{.display_path = "src/Screen Shot.txt"};
    const auto res =
        ReadFromPath(repo + "/src/Screen Shot.txt", PathPolicy::Unrestricted(),
                     req, {}, cancel_during_recovery);
    REQUIRE(!res.has_value());
    CHECK(std::holds_alternative<Cancelled>(res.error()));
  }

  SUBCASE("non-UTF-8 filenames are sanitized in directory views and recovery") {
    const std::string bad_dir = sandbox.path + "/nonutf8";
    REQUIRE(::mkdir(bad_dir.c_str(), 0755) == 0);
    // Raw 0xFF byte in filename is valid on Linux ext4/tmpfs but invalid UTF-8.
    const std::string bad_name = "note_\xFF.txt";
    WriteBytes(bad_dir + "/" + bad_name, "ok\n");

    const ReadRequest dir_req{.display_path = "nonutf8"};
    const auto dir_res =
        ReadFromPath(bad_dir, PathPolicy::Unrestricted(), dir_req);
    REQUIRE(dir_res.has_value());
    const std::string dir_mv = MustRenderModelView(*dir_res, dir_req);
    CHECK(dir_mv.find('\xFF') == std::string::npos);
    CHECK(dir_mv.find("note_\xEF\xBF\xBD.txt") != std::string::npos);
    const auto dir_json = RenderStructuredJson(*dir_res, dir_req);
    REQUIRE(dir_json.has_value());
    CHECK(dir_json->find('\xFF') == std::string::npos);

    const ReadRequest miss_req{.display_path = "nonutf8/note_X.txt"};
    const auto miss_res = ReadFromPath(bad_dir + "/note_X.txt",
                                       PathPolicy::Unrestricted(), miss_req);
    REQUIRE(!miss_res.has_value());
    const pike::Error err = RenderReadError(miss_res.error(), "nonutf8/\xFF");
    CHECK(err.message.find('\xFF') == std::string::npos);
    CHECK(err.message.find("note_\xEF\xBF\xBD.txt") != std::string::npos);
  }

  SUBCASE("at-EOF on UTF-16 BOM file emits strictly header-only output") {
    const std::string u16_bytes(
        "\xFF\xFE"
        "a\x00\n\x00"
        "b\x00\n\x00",
        10U);
    MemoryByteSource src{u16_bytes, FileIdentity{.dev = 1, .ino = 91}};
    const ReadRequest req{.display_path = "u16.txt", .offset = 3};
    const auto res = ReadFromByteSource(src, "/work/u16.txt", req);
    REQUIRE(res.has_value());
    const std::string mv = MustRenderModelView(*res, req);
    CHECK(mv == "File: u16.txt (offset 3 is past EOF; file has 2 lines)");
    CHECK(mv.find("[Note:") == std::string::npos);
  }
}
