#include "ReadKernel.hpp"
#include "ReadRender.hpp"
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

}  // namespace

TEST_CASE(
    "ReadKernel: clean UTF-8 LF read emits numbered lines and body-free "
    "metadata") {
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
        "1\xE2\x86\x92"
        "alpha\n2\xE2\x86\x92"
        "beta\n");
  CHECK(model_view.find("<read_meta>") == std::string::npos);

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
  // Structured JSON must never duplicate the projected text body.
  CHECK(structured.find("alpha") == std::string::npos);
  CHECK(structured.find("beta") == std::string::npos);
}

TEST_CASE(
    "ReadKernel: raw mode preserves verbatim bytes, BOM, and line endings") {
  const std::string payload =
      "\xEF\xBB\xBF"
      "first\r\nsecond";
  MemoryByteSource source{payload, FileIdentity{.dev = 1, .ino = 2}};

  SUBCASE("default ModelView strips BOM and CRLF and discloses metadata") {
    const ReadRequest req{.display_path = "win.txt", .raw = false};
    const auto res = ReadFromByteSource(source, "/work/win.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(text.has_bom == true);
    CHECK(text.line_endings == LineEndings::kCrLf);
    CHECK(text.total_lines == 2U);

    const std::string mv = MustRenderModelView(*res, req);
    CHECK(mv ==
          "1\xE2\x86\x92"
          "first\n2\xE2\x86\x92"
          "second\n"
          "<read_meta>bom=true line_endings=crlf</read_meta>");
  }

  SUBCASE("raw mode omits line prefixes and preserves BOM and CRLF verbatim") {
    const ReadRequest req{.display_path = "win.txt", .raw = true};
    const auto res = ReadFromByteSource(source, "/work/win.txt", req);
    REQUIRE(res.has_value());
    const std::string mv = MustRenderModelView(*res, req);
    CHECK(mv.starts_with(payload));
    CHECK(mv.find("\xE2\x86\x92") == std::string::npos);
    CHECK(mv.find("<read_meta>bom=true line_endings=crlf</read_meta>") !=
          std::string::npos);
  }

  SUBCASE("raw mode on clean UTF-8 LF emits verbatim text with no read_meta") {
    MemoryByteSource clean{"one\ntwo", FileIdentity{.dev = 1, .ino = 3}};
    const ReadRequest req{.display_path = "clean.txt", .raw = true};
    const auto res = ReadFromByteSource(clean, "/work/clean.txt", req);
    REQUIRE(res.has_value());
    CHECK(MustRenderModelView(*res, req) == "one\ntwo");
  }
}

TEST_CASE("ReadKernel: empty file and OffsetOutOfRange semantics") {
  MemoryByteSource empty{"", FileIdentity{.dev = 7, .ino = 8}};

  SUBCASE("0-byte file at default line_offset=1 succeeds with EmptyFile") {
    const ReadRequest req{.display_path = "empty.txt"};
    const auto res = ReadFromByteSource(empty, "/work/empty.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(std::holds_alternative<EmptyFile>(text.stop));
    CHECK(text.total_lines == 0U);
    CHECK(MustRenderModelView(*res, req) ==
          "<read_meta>status=empty_file total_lines=0</read_meta>");

    const std::string structured = MustRenderStructuredJson(*res, req);
    glz::generic parsed{};
    REQUIRE(!glz::read_json(parsed, structured));
    CHECK(parsed["page_stop"].get_string() == "empty_file");
    CHECK(parsed["range_returned"]["total_lines"].as<std::uint64_t>() == 0U);
  }

  SUBCASE("0-byte file at line_offset=2 fails with OffsetOutOfRange(total=0)") {
    const ReadRequest req{.display_path = "empty.txt", .line_offset = 2};
    const auto res = ReadFromByteSource(empty, "/work/empty.txt", req);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<OffsetOutOfRange>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->requested_line == 2);
    CHECK(err->total_lines == 0U);
  }

  SUBCASE("non-empty file past EOF fails with exact total_lines") {
    MemoryByteSource src{"a\nb\nc\n", FileIdentity{.dev = 7, .ino = 9}};
    const ReadRequest req{.display_path = "abc.txt", .line_offset = 4};
    const auto res = ReadFromByteSource(src, "/work/abc.txt", req);
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<OffsetOutOfRange>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->requested_line == 4);
    CHECK(err->total_lines == 3U);
  }
}

TEST_CASE(
    "ReadKernel: line limit, budget exhaustion, and UTF-8 boundary "
    "truncation") {
  SUBCASE("exact EOF at limit emits EndOfFile with no read_meta") {
    MemoryByteSource src{"a\nb\n", FileIdentity{.dev = 1, .ino = 10}};
    const ReadRequest req{
        .display_path = "two.txt", .line_offset = 1, .limit = 2};
    const auto res = ReadFromByteSource(src, "/work/two.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    CHECK(std::holds_alternative<EndOfFile>(text.stop));
    CHECK(MustRenderModelView(*res, req).find("<read_meta>") ==
          std::string::npos);
  }

  SUBCASE("LineLimitReached emits replayable next_read and exact total_lines") {
    MemoryByteSource src{"a\nb\nc\nd\n", FileIdentity{.dev = 1, .ino = 11}};
    const ReadRequest req{
        .display_path = "four.txt", .line_offset = 2, .limit = 2};
    const auto res = ReadFromByteSource(src, "/work/four.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    const auto* stop = std::get_if<LineLimitReached>(&text.stop);
    REQUIRE(stop != nullptr);
    CHECK(stop->next == ReadCursor{.line_offset = 4, .column_offset = 1});
    CHECK(text.total_lines == 4U);

    const std::string mv = MustRenderModelView(*res, req);
    CHECK(
        mv.starts_with("2\xE2\x86\x92"
                       "b\n3\xE2\x86\x92"
                       "c\n"));
    CHECK(mv.find("<read_meta>") != std::string::npos);
    CHECK(
        mv.find(R"(next_read={"path":"four.txt","line_offset":4,"limit":2})") !=
        std::string::npos);

    const std::string structured = MustRenderStructuredJson(*res, req);
    glz::generic parsed{};
    REQUIRE(!glz::read_json(parsed, structured));
    CHECK(parsed["page_stop"].get_string() == "line_limit_reached");
    CHECK(parsed["next_read"]["path"].get_string() == "four.txt");
    CHECK(parsed["next_read"]["line_offset"].as<std::int64_t>() == 4LL);
    CHECK(parsed["next_read"]["limit"].as<std::uint64_t>() == 2U);
  }

  SUBCASE("BudgetExhausted stops cleanly before overflowing line") {
    MemoryByteSource src{"aaaa\nbbbb\ncccc\n",
                         FileIdentity{.dev = 1, .ino = 12}};
    const ReadRequest req{.display_path = "cap.txt",
                          .line_offset = 1,
                          .limit = 10,
                          .max_chars = 9};
    const auto res = ReadFromByteSource(src, "/work/cap.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    const auto* stop = std::get_if<BudgetExhausted>(&text.stop);
    REQUIRE(stop != nullptr);
    CHECK(stop->next == ReadCursor{.line_offset = 3, .column_offset = 1});
    CHECK(text.page.lines.size() == 2U);
    CHECK(text.total_lines == 3U);
  }

  SUBCASE("LineTruncated splits strictly on UTF-8 codepoint boundaries") {
    // 5 three-byte CJK characters ("中" = E4 B8 AD) = 15 bytes, 5 codepoints.
    const std::string cjk =
        "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\n";
    MemoryByteSource src{cjk, FileIdentity{.dev = 1, .ino = 13}};
    const ReadRequest req{.display_path = "cjk.txt",
                          .line_offset = 1,
                          .limit = 10,
                          .max_chars = 12};
    const auto res = ReadFromByteSource(src, "/work/cjk.txt", req);
    REQUIRE(res.has_value());
    const auto& text = std::get<TextProjection>(res->content);
    const auto* stop = std::get_if<LineTruncated>(&text.stop);
    REQUIRE(stop != nullptr);
    CHECK(stop->next == ReadCursor{.line_offset = 1, .column_offset = 4});
    CHECK(text.page.arena == "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD");
    CHECK(text.total_lines == 1U);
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
  CHECK(mv.find("1\xE2\x86\x92"
                "line1\n2\xE2\x86\x92"
                "line2\n") == 0U);
  CHECK(mv.find("<read_meta>mutated_during_read=true</read_meta>") !=
        std::string::npos);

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
    const ReadRequest req{.display_path = "big.txt", .line_offset = 3000};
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

  SUBCASE("directory fails with UnsupportedFileKind(kDirectory)") {
    const std::string subdir = dir.path + "/subdir";
    REQUIRE(::mkdir(subdir.c_str(), 0755) == 0);
    const auto res = ReadFromPath(subdir, PathPolicy::Unrestricted(),
                                  ReadRequest{.display_path = "subdir"});
    REQUIRE(!res.has_value());
    const auto* err = std::get_if<UnsupportedFileKind>(&res.error());
    REQUIRE(err != nullptr);
    CHECK(err->kind == FileKind::kDirectory);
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
    {
      std::ofstream out(target, std::ios::binary | std::ios::trunc);
      out << "followed\n";
    }
    const std::string link = dir.path + "/link.txt";
    REQUIRE(::symlink(target.c_str(), link.c_str()) == 0);

    const ReadRequest req{.display_path = "link.txt"};
    const auto res = ReadFromPath(link, PathPolicy::Unrestricted(), req);
    REQUIRE(res.has_value());
    CHECK(MustRenderModelView(*res, req) ==
          "1\xE2\x86\x92"
          "followed\n");
    CHECK(res->canonical_path.ends_with("/real.txt"));
    CHECK(res->identity.ino != 0U);
    CHECK(res->identity.size == 9U);
  }
}
