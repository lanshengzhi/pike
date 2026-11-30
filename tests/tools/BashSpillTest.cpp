#include "BashSpill.hpp"

#include "ReadKernel.hpp"
#include "ReadRender.hpp"
#include "pike/support/UniqueFd.hpp"

#include <doctest/doctest.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

namespace {

using pike::tools::bash_kernel::RollingSpillConfig;
using pike::tools::bash_kernel::RollingSpillSink;

struct SpillTempDir {
  std::string path{};

  SpillTempDir() {
    std::array<char, 40> tmpl = {"/tmp/pike-bash-spill-test-XXXXXX"};
    if (char* made = ::mkdtemp(tmpl.data()); made != nullptr) {
      path = made;
    }
  }

  ~SpillTempDir() noexcept {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  }

  SpillTempDir(const SpillTempDir&) = delete;
  SpillTempDir& operator=(const SpillTempDir&) = delete;
  SpillTempDir(SpillTempDir&&) = delete;
  SpillTempDir& operator=(SpillTempDir&&) = delete;
};

}  // namespace

TEST_CASE(
    "RollingSpillSink: direct-to-disk streaming, mode 0600, binary unlink, "
    "and spill_error") {
  SpillTempDir tmp;
  REQUIRE(!tmp.path.empty());

  SUBCASE("streams live tail to disk with mode 0600 and survives Finish") {
    RollingSpillSink sink{RollingSpillConfig{
        .spill_dir = tmp.path + "/sess-1",
        .file_stem = "call_1",
    }};
    CHECK_FALSE(sink.IsMaterialized());
    REQUIRE(sink.Materialize("line 1\n"));
    CHECK(sink.IsMaterialized());
    REQUIRE(sink.SpillPath().has_value());
    CHECK(*sink.SpillPath() == tmp.path + "/sess-1/call_1.log");

    struct stat st{};
    REQUIRE(::stat(sink.SpillPath()->c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);

    // Mid-run append is immediately visible to concurrent readers on disk.
    sink.Append("line 2\n");
    const auto mid_read = pike::ReadFileToString(*sink.SpillPath());
    REQUIRE(mid_read.has_value());
    CHECK(*mid_read == "line 1\nline 2\n");

    sink.Finish();
    const auto final_read = pike::ReadFileToString(*sink.SpillPath());
    REQUIRE(final_read.has_value());
    CHECK(*final_read == "line 1\nline 2\n");
    CHECK_FALSE(sink.SpillError().has_value());
  }

  SUBCASE("MarkBinary unlinks partial spill file and clears spill_path") {
    RollingSpillSink sink{RollingSpillConfig{
        .spill_dir = tmp.path + "/sess-bin",
        .file_stem = "call_bin",
    }};
    REQUIRE(sink.Materialize("before nul\n"));
    const std::string path = *sink.SpillPath();
    std::error_code ec;
    REQUIRE(std::filesystem::exists(path, ec));

    sink.MarkBinary();
    CHECK_FALSE(sink.IsMaterialized());
    CHECK_FALSE(sink.SpillPath().has_value());
    CHECK_FALSE(std::filesystem::exists(path, ec));
  }

  SUBCASE(
      "degrades gracefully to spill_error when spill_dir cannot be opened") {
    // Create a regular file where a directory is expected.
    const std::string blocker = tmp.path + "/not_a_dir";
    const int fd =
        ::open(blocker.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    REQUIRE(fd >= 0);
    pike::UniqueFd guard{fd};
    (void)guard.Close();

    RollingSpillSink sink{RollingSpillConfig{
        .spill_dir = blocker + "/nested",
        .file_stem = "call_err",
    }};
    CHECK_FALSE(sink.Materialize("data\n"));
    CHECK_FALSE(sink.IsMaterialized());
    CHECK_FALSE(sink.SpillPath().has_value());
    REQUIRE(sink.SpillError().has_value());
    CHECK(!sink.SpillError()->empty());
  }
}

TEST_CASE(
    "RollingSpillSink: atomic sibling compaction at watermark via "
    "copy_file_range and pread/write fallback") {
  SpillTempDir tmp;
  REQUIRE(!tmp.path.empty());

  auto run_scaled_compaction = [&](bool force_fallback) {
    RollingSpillSink sink{RollingSpillConfig{
        .spill_dir = tmp.path + (force_fallback ? "/fb" : "/cfr"),
        .file_stem = "compact_call",
        .compact_watermark_bytes = 4096U,
        .head_bytes = 512U,
        .tail_bytes = 1024U,
        .force_copy_fallback = force_fallback,
    }};
    REQUIRE(sink.Materialize());
    const std::string path = *sink.SpillPath();

    // Write enough lines to approach watermark without compacting yet.
    for (int i = 1; i <= 100; ++i) {
      sink.Append("LINE-" + std::to_string(i) + "-0123456789abcdef\n");
    }
    CHECK(sink.SpillElidedBytes() == 0U);

    // Open a concurrent reader fd BEFORE compaction triggers.
    const int pre_fd_raw = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    REQUIRE(pre_fd_raw >= 0);
    pike::UniqueFd pre_fd{pre_fd_raw};
    struct stat pre_st{};
    REQUIRE(::fstat(pre_fd.Get(), &pre_st) == 0);

    // Push well past multiple compactions (never kills producer).
    for (int i = 101; i <= 600; ++i) {
      sink.Append("LINE-" + std::to_string(i) + "-0123456789abcdef\n");
    }
    sink.Finish();

    CHECK_FALSE(sink.SpillError().has_value());
    CHECK(sink.SpillElidedBytes() > 0U);

    // Post-compaction path points to a new inode (atomic rename), while the
    // pre-compaction fd still reads its intact un-torn pre-rename snapshot!
    struct stat post_st{};
    REQUIRE(::stat(path.c_str(), &post_st) == 0);
    CHECK(post_st.st_ino != pre_st.st_ino);
    CHECK((post_st.st_mode & 0777) == 0600);
    CHECK(static_cast<std::uint64_t>(post_st.st_size) < 4096U);

    std::string pre_buf(static_cast<std::size_t>(pre_st.st_size), '\0');
    REQUIRE(::pread(pre_fd.Get(), pre_buf.data(), pre_buf.size(), 0) ==
            pre_st.st_size);
    CHECK(pre_buf.find("LINE-1-0123456789abcdef\n") == 0U);
    CHECK(pre_buf.find("LINE-100-0123456789abcdef\n") != std::string::npos);

    const auto compacted = pike::ReadFileToString(path);
    REQUIRE(compacted.has_value());
    // Preserves initial head and latest tail.
    CHECK(compacted->find("LINE-1-0123456789abcdef\n") == 0U);
    CHECK(compacted->find("LINE-600-0123456789abcdef\n") != std::string::npos);
    // Contains exactly ONE middle truncation marker reporting
    // spill_elided_bytes.
    const std::string expected_marker =
        "[Output file truncated: " + std::to_string(sink.SpillElidedBytes()) +
        " bytes elided from middle]\n";
    const std::size_t first_marker = compacted->find(expected_marker);
    REQUIRE(first_marker != std::string::npos);
    CHECK(compacted->find("[Output file truncated:", first_marker + 1U) ==
          std::string::npos);

    // No orphan .compact.* temp files remain in the spill directory.
    std::error_code ec;
    int file_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(
             std::filesystem::path{path}.parent_path(), ec)) {
      (void)entry;
      ++file_count;
    }
    CHECK(file_count == 1);
  };

  SUBCASE("compacts via non-overlapping copy_file_range") {
    run_scaled_compaction(/*force_fallback=*/false);
  }

  SUBCASE("compacts via portable pread/write fallback") {
    run_scaled_compaction(/*force_fallback=*/true);
  }

  SUBCASE("real >32 MiB stream compacts cleanly to ~16 MiB bounded disk") {
    const std::string spill_dir = tmp.path + "/real32m";
    RollingSpillSink sink{RollingSpillConfig{
        .spill_dir = spill_dir,
        .file_stem = "big_build",
    }};
    REQUIRE(sink.Materialize());
    REQUIRE(sink.SpillPath().has_value());
    const std::string spill_path = *sink.SpillPath();
    const pike::tools::read_kernel::PathPolicy confined =
        pike::tools::read_kernel::PathPolicy::ConfinedToRoot(tmp.path,
                                                             {spill_dir});

    auto read_live_tail = [&]() -> std::string {
      const pike::tools::read_kernel::ReadRequest req{
          .display_path = spill_path,
          .offset = -100,
      };
      const auto res =
          pike::tools::read_kernel::ReadFromPath(spill_path, confined, req);
      REQUIRE(res.has_value());
      const auto rendered =
          pike::tools::read_kernel::RenderModelView(*res, req);
      REQUIRE(rendered.has_value());
      return *rendered;
    };

    // Build a 64 KiB block of 64-byte lines and stream ~36 MiB (~576 blocks),
    // verifying concurrent `read(path, offset=-100)` before compaction,
    // immediately after compaction while still streaming, and after Finish().
    std::string block;
    block.reserve(64U * 1024U);
    for (int i = 0; i < 1024; ++i) {
      block +=
          "build-log-line-0123456789abcdef0123456789abcdef0123456789abcde\n";
    }
    sink.Append("FIRST-HEAD-MARKER-LINE\n");
    for (int b = 0; b < 576; ++b) {
      sink.Append(block);
      if (b == 160) {
        // ~10 MiB (pre-compaction): live tail read succeeds.
        sink.Append("PRE-COMPACT-LIVE-MARKER\n");
        CHECK(sink.SpillElidedBytes() == 0U);
        const std::string pre_tail = read_live_tail();
        CHECK(pre_tail.find("PRE-COMPACT-LIVE-MARKER\n") != std::string::npos);
      } else if (b == 540) {
        // ~34 MiB (post-compaction, while sink is STILL open & appending):
        // concurrent `read(path, offset=-100)` sees live tail without tearing.
        sink.Append("POST-COMPACT-LIVE-MARKER\n");
        CHECK(sink.SpillElidedBytes() >= 15ULL * 1024U * 1024U);
        const std::string mid_tail = read_live_tail();
        CHECK(mid_tail.find("POST-COMPACT-LIVE-MARKER\n") != std::string::npos);
      }
    }
    sink.Append("FINAL-TAIL-MARKER-LINE\n");
    sink.Finish();

    CHECK_FALSE(sink.SpillError().has_value());
    CHECK(sink.SpillElidedBytes() >= 15ULL * 1024U * 1024U);

    struct stat st{};
    REQUIRE(::stat(spill_path.c_str(), &st) == 0);
    // Bounded well below 32 MiB watermark (~16 MiB + ~4 MiB post-compaction).
    CHECK(static_cast<std::uint64_t>(st.st_size) < 24ULL * 1024U * 1024U);
    CHECK(static_cast<std::uint64_t>(st.st_size) > 15ULL * 1024U * 1024U);

    // Final `read(path, offset=-100)` observes the final tail cleanly.
    const std::string final_tail = read_live_tail();
    CHECK(final_tail.find("FINAL-TAIL-MARKER-LINE\n") != std::string::npos);

    // Verify head and tail markers are readable from the compacted file.
    const int rfd_raw = ::open(spill_path.c_str(), O_RDONLY | O_CLOEXEC);
    REQUIRE(rfd_raw >= 0);
    pike::UniqueFd rfd{rfd_raw};
    std::array<char, 64> head_buf{};
    REQUIRE(::pread(rfd.Get(), head_buf.data(), head_buf.size(), 0) > 0);
    CHECK(std::string_view{head_buf.data(), head_buf.size()}.starts_with(
        "FIRST-HEAD-MARKER-LINE\n"));
    std::array<char, 64> tail_buf{};
    const off_t tail_off = st.st_size - static_cast<off_t>(tail_buf.size());
    REQUIRE(::pread(rfd.Get(), tail_buf.data(), tail_buf.size(), tail_off) ==
            static_cast<ssize_t>(tail_buf.size()));
    CHECK(std::string_view{tail_buf.data(), tail_buf.size()}.ends_with(
        "FINAL-TAIL-MARKER-LINE\n"));
  }

  SUBCASE(
      "compaction failure on read-only spill directory records spill_error "
      "gracefully") {
    const std::string ro_dir = tmp.path + "/ro_compact";
    RollingSpillSink sink{RollingSpillConfig{
        .spill_dir = ro_dir,
        .file_stem = "ro_call",
        .compact_watermark_bytes = 2048U,
        .head_bytes = 256U,
        .tail_bytes = 512U,
    }};
    REQUIRE(sink.Materialize("first-line\n"));

    struct ModeRestoreGuard {
      std::string dir;
      ~ModeRestoreGuard() noexcept {
        if (!dir.empty()) {
          std::error_code ec;
          std::filesystem::permissions(dir, std::filesystem::perms::owner_all,
                                       ec);
        }
      }
    } restore{ro_dir};

    // Only enforce EACCES if not running as root (root bypasses DAC mode bits).
    if (::geteuid() != 0) {
      REQUIRE(::chmod(ro_dir.c_str(), 0500) == 0);
      for (int i = 0; i < 200; ++i) {
        sink.Append("overflow-row-0123456789abcdef\n");
      }
      sink.Finish();
      REQUIRE(sink.SpillError().has_value());
      CHECK(!sink.SpillError()->empty());
      CHECK_FALSE(sink.IsMaterialized());
    }
  }
}

TEST_CASE(
    "OutputShaper: Read-Budget (1/8 Head + 7/8 Tail), CJK-fair tokens, "
    "mega-line fallback, eager spill, and binary gate") {
  using pike::tools::bash_kernel::BashBudget;
  using pike::tools::bash_kernel::BashOutputSummary;
  using pike::tools::bash_kernel::OutputShaper;

  SpillTempDir tmp;
  REQUIRE(!tmp.path.empty());

  SUBCASE("small output stays in memory with no spill file") {
    OutputShaper shaper{BashBudget{},
                        RollingSpillConfig{.spill_dir = tmp.path + "/small",
                                           .file_stem = "c1"}};
    const std::string live = shaper.FeedRaw("\x1B[32mhello\x1B[0m\r\nworld\n");
    CHECK(live == "hello\nworld\n");
    CHECK(shaper.FlushLive().empty());

    const BashOutputSummary out = shaper.Finish();
    CHECK(out.body == "hello\nworld\n");
    CHECK_FALSE(out.truncated);
    CHECK_FALSE(out.binary);
    CHECK_FALSE(out.lossy);
    CHECK_FALSE(out.spill_path.has_value());
    CHECK(out.total_lines == 2U);
    CHECK(out.budget_used.lines == 2U);
    CHECK(out.budget_used.chars == 10U);
    CHECK(out.truncation_note.empty());
  }

  SUBCASE(
      "line overflow uses 1/8 Head + 7/8 Tail and emits 3-field read hint") {
    OutputShaper shaper{BashBudget{.max_lines = 16U,
                                   .max_chars = 50'000U,
                                   .max_est_tokens = 12'500U,
                                   .per_line_cap = 2000U},
                        RollingSpillConfig{.spill_dir = tmp.path + "/lines",
                                           .file_stem = "c2"}};
    for (int i = 1; i <= 40; ++i) {
      (void)shaper.FeedRaw("L" + std::to_string(i) + "\n");
    }
    const BashOutputSummary out = shaper.Finish();
    CHECK(out.truncated);
    CHECK(out.total_lines == 40U);
    CHECK(out.budget_used.lines == 16U);
    // 1/8 of 16 = 2 head lines (L1, L2); 7/8 of 16 = 14 tail lines (L27..L40).
    CHECK(out.body.find("L1\nL2\n") == 0U);
    CHECK(out.body.find("L3\n") == std::string::npos);
    CHECK(out.body.find("L26\n") == std::string::npos);
    CHECK(out.body.find("L27\n") != std::string::npos);
    CHECK(out.body.find("L40\n") != std::string::npos);
    CHECK(out.body.find("24 lines omitted (lines 3-26 of 40)") !=
          std::string::npos);

    REQUIRE(out.spill_path.has_value());
    CHECK(out.truncation_note.find("read(path=\"" + *out.spill_path +
                                   "\", offset=3, limit=24)") !=
          std::string::npos);

    const auto disk = pike::ReadFileToString(*out.spill_path);
    REQUIRE(disk.has_value());
    CHECK(disk->find("L15\n") != std::string::npos);
  }

  SUBCASE("CJK-fair est_tokens enforces 12,500-token ratio before char cap") {
    // 200 CJK chars = 200 est_tokens (800 quarter-tokens) even though
    // max_chars is 1,000. With max_est_tokens = 80, 10 lines of 20 CJK chars
    // must truncate on token budget!
    OutputShaper shaper{
        BashBudget{.max_lines = 100U,
                   .max_chars = 1000U,
                   .max_est_tokens = 80U,
                   .per_line_cap = 2000U},
        RollingSpillConfig{.spill_dir = tmp.path + "/cjk", .file_stem = "c3"}};
    std::string cjk_line;
    for (int k = 0; k < 20; ++k) {
      cjk_line += "\xE6\x97\xA5";  // '日' (1.0 est token each)
    }
    for (int i = 1; i <= 10; ++i) {
      (void)shaper.FeedRaw(std::to_string(i) + ":" + cjk_line + "\n");
    }
    const BashOutputSummary out = shaper.Finish();
    CHECK(out.truncated);
    CHECK(out.budget_used.est_tokens <= 80U);
    CHECK(out.body.find("10:" + cjk_line) != std::string::npos);
    REQUIRE(out.spill_path.has_value());
    CHECK(out.truncation_note.find("read(path=") != std::string::npos);
  }

  SUBCASE("per_line_cap truncates long lines in multi-line output safely") {
    OutputShaper shaper{
        BashBudget{.max_lines = 2000U,
                   .max_chars = 50'000U,
                   .max_est_tokens = 12'500U,
                   .per_line_cap = 20U},
        RollingSpillConfig{.spill_dir = tmp.path + "/cap", .file_stem = "c4"}};
    std::string long_line;
    for (int i = 0; i < 35; ++i) {
      long_line += "\xE3\x81\x82";  // 35 x 'あ'
    }
    (void)shaper.FeedRaw(long_line + "\nshort\n");
    const BashOutputSummary out = shaper.Finish();
    CHECK(out.truncated);
    CHECK(out.body.find("... [line truncated]\nshort\n") != std::string::npos);
    REQUIRE(out.spill_path.has_value());
    const auto disk = pike::ReadFileToString(*out.spill_path);
    REQUIRE(disk.has_value());
    CHECK(*disk == long_line + "\nshort\n");
  }

  SUBCASE("single mega-line falls back to codepoint-safe 1/8 Head + 7/8 Tail") {
    OutputShaper shaper{
        BashBudget{.max_lines = 2000U,
                   .max_chars = 50'000U,
                   .max_est_tokens = 12'500U,
                   .per_line_cap = 80U},
        RollingSpillConfig{.spill_dir = tmp.path + "/mega", .file_stem = "c5"}};
    // 5000 ASCII + CJK characters with no newline.
    std::string mega = "HEADSTART-";
    for (int i = 0; i < 2000; ++i) {
      mega += "x";
    }
    mega += "-TAILEND";
    (void)shaper.FeedRaw(mega);
    const BashOutputSummary out = shaper.Finish();
    CHECK(out.truncated);
    CHECK(out.total_lines == 1U);
    CHECK(out.body.starts_with("HEADSTART-"));
    CHECK(out.body.ends_with("-TAILEND"));
    CHECK(out.body.find("chars omitted") != std::string::npos);
    CHECK(out.budget_used.chars <= 80U);
    REQUIRE(out.spill_path.has_value());
    CHECK(out.truncation_note.find("read(path=\"" + *out.spill_path +
                                   "\", offset=1, limit=1)") !=
          std::string::npos);
    const auto disk = pike::ReadFileToString(*out.spill_path);
    REQUIRE(disk.has_value());
    CHECK(*disk == mega);
  }

  SUBCASE(
      "MaterializeSpill eagerly writes buffered and future output to disk") {
    OutputShaper shaper{BashBudget{},
                        RollingSpillConfig{.spill_dir = tmp.path + "/eager",
                                           .file_stem = "bg"}};
    (void)shaper.FeedRaw("step 1\n");
    CHECK_FALSE(shaper.CurrentSpillPath().has_value());

    shaper.MaterializeSpill();
    REQUIRE(shaper.CurrentSpillPath().has_value());
    const std::string path = *shaper.CurrentSpillPath();
    CHECK(*pike::ReadFileToString(path) == "step 1\n");

    (void)shaper.FeedRaw("step 2\n");
    CHECK(*pike::ReadFileToString(path) == "step 1\nstep 2\n");

    const BashOutputSummary out = shaper.Finish();
    CHECK_FALSE(out.truncated);
    CHECK(out.body == "step 1\nstep 2\n");
    CHECK(out.spill_path == path);
  }

  SUBCASE(
      "NUL mid-stream after spill unlinks spill file and emits binary notice") {
    OutputShaper shaper{
        BashBudget{.max_lines = 2U,
                   .max_chars = 100U,
                   .max_est_tokens = 25U,
                   .per_line_cap = 100U},
        RollingSpillConfig{.spill_dir = tmp.path + "/bin", .file_stem = "cb"}};
    (void)shaper.FeedRaw("l1\nl2\nl3\n");
    REQUIRE(shaper.CurrentSpillPath().has_value());
    const std::string path = *shaper.CurrentSpillPath();
    std::error_code ec;
    REQUIRE(std::filesystem::exists(path, ec));

    const std::string_view nul_chunk{"raw\0bin", 7U};
    CHECK(shaper.FeedRaw(nul_chunk).empty());
    CHECK(shaper.IsBinary());
    CHECK_FALSE(shaper.CurrentSpillPath().has_value());
    CHECK_FALSE(std::filesystem::exists(path, ec));

    const BashOutputSummary out = shaper.Finish();
    CHECK(out.binary);
    CHECK_FALSE(out.spill_path.has_value());
    CHECK(out.total_bytes == 16U);
    CHECK(out.body == "[binary output suppressed: 16B]");
  }

  SUBCASE("single mega-line with trailing newline and UTF-8 slices safely") {
    OutputShaper shaper{BashBudget{.max_lines = 2000U,
                                   .max_chars = 50'000U,
                                   .max_est_tokens = 12'500U,
                                   .per_line_cap = 40U},
                        RollingSpillConfig{.spill_dir = tmp.path + "/mega_nl",
                                           .file_stem = "c6"}};
    std::string mega;
    for (int i = 0; i < 200; ++i) {
      mega += "\xE6\x97\xA5";  // 200 x '日'
    }
    mega.push_back('\n');
    (void)shaper.FeedRaw(mega);
    const BashOutputSummary out = shaper.Finish();
    CHECK(out.truncated);
    CHECK(out.total_lines == 1U);
    CHECK(out.body.ends_with("\n"));
    CHECK(out.budget_used.chars <= 40U);
    // Resulting body must be strictly valid UTF-8.
    pike::tools::bash_kernel::BashSanitizer check_utf8;
    std::string verified = check_utf8.Feed(out.body);
    verified += check_utf8.Flush();
    CHECK(verified == out.body);
    CHECK_FALSE(check_utf8.IsLossy());
  }

  SUBCASE("single 100 KB line with no newlines slices codepoint-safely") {
    OutputShaper shaper{BashBudget{},
                        RollingSpillConfig{.spill_dir = tmp.path + "/mega100k",
                                           .file_stem = "mega100k"}};
    std::string mega = "START-100KB-";
    // Mix ASCII and 3-byte UTF-8 ('日') across >100 KB with zero newlines.
    while (mega.size() < 102'400U) {
      mega += "abcdef\xE6\x97\xA5";
    }
    mega += "-END-100KB";

    // Feed in realistic 4 KiB pipe-sized chunks.
    for (std::size_t off = 0U; off < mega.size(); off += 4096U) {
      const std::size_t len = std::min<std::size_t>(4096U, mega.size() - off);
      (void)shaper.FeedRaw(std::string_view{mega.data() + off, len});
    }
    const BashOutputSummary out = shaper.Finish();
    CHECK(out.truncated);
    CHECK_FALSE(out.binary);
    CHECK_FALSE(out.lossy);
    CHECK(out.total_lines == 1U);
    CHECK(out.total_bytes == mega.size());
    CHECK(out.budget_used.chars <=
          pike::tools::bash_kernel::kDefaultPerLineCap);
    CHECK(out.body.starts_with("START-100KB-"));
    CHECK(out.body.ends_with("-END-100KB"));
    CHECK(out.body.find("chars omitted from line 1") != std::string::npos);

    // Inline preview must be strictly valid UTF-8 with zero U+FFFD
    // replacements.
    pike::tools::bash_kernel::BashSanitizer utf8_check;
    std::string verified = utf8_check.Feed(out.body);
    verified += utf8_check.Flush();
    CHECK(verified == out.body);
    CHECK_FALSE(utf8_check.IsLossy());

    REQUIRE(out.spill_path.has_value());
    const auto disk = pike::ReadFileToString(*out.spill_path);
    REQUIRE(disk.has_value());
    CHECK(*disk == mega);
  }

  SUBCASE("gracefully records spill_error when spill directory is unwritable") {
    const std::string blocker = tmp.path + "/file_blocker";
    const int fd =
        ::open(blocker.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    REQUIRE(fd >= 0);
    pike::UniqueFd guard{fd};
    (void)guard.Close();

    OutputShaper shaper{
        BashBudget{.max_lines = 4U,
                   .max_chars = 1000U,
                   .max_est_tokens = 250U,
                   .per_line_cap = 200U},
        RollingSpillConfig{.spill_dir = blocker + "/sub", .file_stem = "err"}};
    for (int i = 1; i <= 10; ++i) {
      (void)shaper.FeedRaw("row-" + std::to_string(i) + "\n");
    }
    const BashOutputSummary out = shaper.Finish();
    CHECK(out.truncated);
    CHECK_FALSE(out.spill_path.has_value());
    REQUIRE(out.spill_error.has_value());
    CHECK(out.body.find("row-1\n") != std::string::npos);
    CHECK(out.body.find("row-10\n") != std::string::npos);
  }
}
