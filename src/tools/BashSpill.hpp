#pragma once

#include "BashKernelTypes.hpp"
#include "BashSanitizer.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools::bash_kernel {

struct BashBudget {
  std::uint64_t max_lines{kDefaultMaxLines};
  std::uint64_t max_chars{kDefaultMaxChars};
  std::uint64_t max_est_tokens{(kDefaultMaxChars + 3U) / 4U};
  std::uint64_t per_line_cap{kDefaultPerLineCap};
};

struct RollingSpillConfig {
  std::string spill_dir{};
  std::string file_stem{"call"};
  std::uint64_t compact_watermark_bytes{kSpillCompactWatermarkBytes};
  std::uint64_t head_bytes{kSpillHeadBytes};
  std::uint64_t tail_bytes{kSpillTailBytes};
  // Test seam: bypass copy_file_range to exercise portable pread/write
  // compaction fallback.
  bool force_copy_fallback{false};
};

// Sanitizes a session ID or tool call ID into a safe single path segment.
[[nodiscard]] std::string SanitizeSpillSegment(std::string_view raw,
                                               std::string_view fallback);

// Normalizes `artifacts_dir` relative to `workspace_root` (or CWD when
// `workspace_root` is empty). Returns empty string if `artifacts_dir` is empty.
[[nodiscard]] std::string ResolveNormalizedArtifactsDir(
    std::string_view artifacts_dir, std::string_view workspace_root);

// Resolves a session-scoped spill directory under `artifacts_dir`, or lazily
// creates a fallback temp directory `<tmp>/<fallback_prefix>-XXXXXX` cached in
// `fallback_spill_dir`.
[[nodiscard]] std::string ResolveSessionSpillDir(
    std::string_view artifacts_dir, std::string_view workspace_root,
    std::string_view session_id, std::string_view fallback_prefix,
    std::string& fallback_spill_dir);

// Formats a byte count into a compact human-readable size (e.g. 512B, 1.5K,
// 12K, 32M).
[[nodiscard]] std::string FormatByteSize(std::uint64_t bytes);

// Applies >16 KiB (or `config.spillover_threshold_bytes`) artifact spillover
// when `config.artifacts_dir` is non-empty. Writes `raw_output` to
// `<artifacts_dir>/<session_id>/<call_id>.log`, populates
// `outcome.spilled_output_path` and `outcome.raw_byte_size`, and replaces
// `outcome.content` with 6 KiB head + omission notice + 6 KiB tail.
void MaybeSpillToolOutput(ToolOutcome& outcome, std::string_view raw_output,
                          const ToolPipeline::Config& config,
                          std::string_view session_id);

// Single-owner, disk-driven rolling spill sink:
// - Writes sanitized UTF-8 incrementally to `<spill_dir>/<file_stem>.log`
//   (mode 0600, O_CLOEXEC) so `read(path, offset=-100)` observes live tail
//   progress mid-execution.
// - Lazily materialized on inline overflow or eagerly via `Materialize()`.
// - Never kills producers: at `compact_watermark_bytes`, compacts into a
//   sibling temp file (`head_bytes` + `[Output file truncated: <N> bytes elided
//   from middle]\n` + `tail_bytes`) via non-overlapping `copy_file_range` with
//   portable `pread`/`write` fallback, then atomically swaps via `rename()`.
// - Degrades gracefully to `spill_error` on disk failure.
class RollingSpillSink {
 public:
  explicit RollingSpillSink(RollingSpillConfig config);
  ~RollingSpillSink() noexcept;

  RollingSpillSink(const RollingSpillSink&) = delete;
  RollingSpillSink& operator=(const RollingSpillSink&) = delete;
  RollingSpillSink(RollingSpillSink&&) = delete;
  RollingSpillSink& operator=(RollingSpillSink&&) = delete;

  // Materializes the spill file on disk and writes `initial_content`.
  // Idempotent when already materialized; returns true when open and writable.
  bool Materialize(std::string_view initial_content = {});

  // Appends sanitized UTF-8 directly to disk when materialized, compacting
  // atomically whenever `file_size >= compact_watermark_bytes`.
  void Append(std::string_view data);

  // Immediately closes and unlinks any partial spill file on binary detection.
  void MarkBinary() noexcept;

  // Closes the writer fd while preserving the finalized spill file on disk.
  void Finish() noexcept;

  [[nodiscard]] bool IsMaterialized() const noexcept { return materialized_; }
  [[nodiscard]] std::uint64_t CurrentFileSize() const noexcept {
    return file_size_;
  }
  [[nodiscard]] std::uint64_t SpillElidedBytes() const noexcept {
    return spill_elided_bytes_;
  }
  [[nodiscard]] std::optional<std::string> SpillPath() const {
    return spill_path_;
  }
  [[nodiscard]] std::optional<std::string> SpillError() const {
    return spill_error_;
  }

 private:
  bool WriteAllToFd(int fd, std::string_view data);
  bool Compact();

  RollingSpillConfig config_{};
  pike::UniqueFd fd_{};
  std::optional<std::string> spill_path_{};
  std::optional<std::string> spill_error_{};
  bool materialized_{false};
  bool binary_{false};
  std::uint64_t file_size_{0};
  std::uint64_t spill_elided_bytes_{0};
  std::uint64_t preserved_head_end_{0};
  std::uint64_t prev_marker_bytes_{0};
};

// Streaming budget-bounded output shaper composing `BashSanitizer`,
// `BashBudget` (1/8 Head + 7/8 Tail line-aligned middle elision + codepoint-
// safe mega-line fallback), and `RollingSpillSink` in O(inline_budget) RAM.
class OutputShaper {
 public:
  explicit OutputShaper(BashBudget budget = {},
                        RollingSpillConfig spill_config = {});

  // Feeds raw process bytes through `BashSanitizer`, updates bounded inline
  // buffers and disk spill, and returns newly sanitized UTF-8 text suitable for
  // live `OutputObserver` forwarding when `capture_live` is true (empty once
  // binary mode triggers).
  [[nodiscard]] std::string FeedRaw(std::string_view raw_chunk,
                                    bool capture_live = true);

  // Flushes trailing partial bytes from `BashSanitizer` at EOF and returns any
  // final sanitized text for live `OutputObserver` forwarding when
  // `capture_live` is true. Idempotent.
  [[nodiscard]] std::string FlushLive(bool capture_live = true);

  // Eagerly materializes the spill file with all sanitized output buffered so
  // far (hook for background detach). No-op when binary.
  void MaterializeSpill();

  [[nodiscard]] std::optional<std::string> CurrentSpillPath() const {
    return spill_.SpillPath();
  }
  [[nodiscard]] bool IsBinary() const noexcept { return sanitizer_.IsBinary(); }
  [[nodiscard]] bool IsLossy() const noexcept { return sanitizer_.IsLossy(); }
  [[nodiscard]] std::uint64_t TotalBytes() const noexcept {
    return sanitizer_.TotalBytes();
  }

  // Non-destructive snapshot of bounded output captured so far (for background
  // detach previews without closing the live spill file).
  [[nodiscard]] BashOutputSummary Snapshot() const;

  // Finalizes shaping and closes the spill fd, returning `BashOutputSummary`.
  [[nodiscard]] BashOutputSummary Finish();

 private:
  [[nodiscard]] BashOutputSummary BuildSummary(bool include_live_pending) const;
  struct ShapedLine {
    std::uint64_t line_number{0};
    std::string text{};
    std::uint64_t chars{0};
    std::uint64_t token_quarters{0};
    bool had_newline{false};
    bool line_capped{false};
  };

  struct LineWindow {
    std::deque<ShapedLine> lines{};
    std::uint64_t chars{0};
    std::uint64_t quarters{0};

    void Push(ShapedLine line) {
      chars += line.chars;
      quarters += line.token_quarters;
      lines.push_back(std::move(line));
    }

    ShapedLine PopFront() {
      ShapedLine front = std::move(lines.front());
      chars -= front.chars;
      quarters -= front.token_quarters;
      lines.pop_front();
      return front;
    }

    void Clear() noexcept {
      lines.clear();
      chars = 0U;
      quarters = 0U;
    }
  };

  void ConsumeSanitized(std::string_view sanitized);
  void AppendToCurrentLine(std::string_view seg);
  void CommitCurrentLine(bool had_newline);
  void TriggerOverflow();
  void PushOverflowLine(ShapedLine line);
  void TrimTailBudget();

  BashBudget budget_{};
  std::uint64_t max_token_quarters_{0};
  std::uint64_t head_max_lines_{0};
  std::uint64_t head_max_chars_{0};
  std::uint64_t head_max_quarters_{0};
  std::uint64_t tail_max_lines_{0};
  std::uint64_t tail_max_chars_{0};
  std::uint64_t tail_max_quarters_{0};

  BashSanitizer sanitizer_{};
  RollingSpillSink spill_;
  bool flushed_{false};
  bool finished_{false};

  std::string in_memory_raw_{};
  bool overflowed_{false};
  bool any_line_capped_{false};
  std::uint64_t total_lines_{0};

  // Unified rolling line windows: `head_` holds all pre-overflow lines and
  // transitions in-place into the 1/8 head + 7/8 `tail_` windows on overflow.
  LineWindow head_{};
  bool head_full_{false};
  LineWindow tail_{};
  std::string recycled_line_buf_{};

  // In-progress current line state (bounded to O(inline_budget) RAM).
  std::string cur_line_head_{};
  std::uint64_t cur_line_head_chars_{0};
  std::uint64_t cur_line_head_quarters_{0};
  std::uint64_t cur_line_total_chars_{0};
  std::uint64_t cur_line_total_quarters_{0};
  bool cur_line_active_{false};

  // Rolling head/tail buffers kept ONLY while total_lines_ == 0 (single
  // mega-line fallback). Cleared immediately once a second line begins.
  std::string first_line_mega_head_{};
  std::string mega_line_tail_{};
  std::uint64_t mega_line_tail_chars_{0};
  std::uint64_t mega_line_tail_quarters_{0};
  bool first_line_was_mega_{false};
  std::uint64_t first_line_total_chars_{0};
  bool first_line_had_newline_{false};
};

}  // namespace pike::tools::bash_kernel
