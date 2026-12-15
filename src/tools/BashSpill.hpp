#pragma once

#include "BashKernelTypes.hpp"
#include "ReadKernel.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>

namespace pike::tools::bash_kernel {

struct RollingSpillConfig {
  std::string spill_dir{};
  std::string file_stem{};
  std::uint64_t compact_watermark_bytes{kSpillCompactWatermarkBytes};
  std::uint64_t head_bytes{kSpillHeadBytes};
  std::uint64_t tail_bytes{kSpillTailBytes};
  bool force_copy_fallback{false};
};

[[nodiscard]] std::string SanitizeSpillSegment(std::string_view raw,
                                               std::string_view fallback);

[[nodiscard]] std::string ResolveSessionSpillDir(
    std::string_view artifacts_dir, std::string_view workspace_root,
    std::string_view session_id, std::string_view fallback_prefix,
    std::string& fallback_spill_dir);

void MaybeSpillToolOutput(ToolOutcome& outcome, std::string_view raw_output,
                          const ToolPipeline::Config& config,
                          std::string_view session_id);

// Streaming budget-bounded output shaper composing sanitization, 1/8 Head +
// 7/8 Tail line shaping (plus mega-line fallback), and rolling spill in
// O(inline_budget) RAM.
class OutputShaper {
 public:
  explicit OutputShaper(BashBudget budget = {},
                        RollingSpillConfig spill_config = {});
  ~OutputShaper() noexcept;

  OutputShaper(const OutputShaper&) = delete;
  OutputShaper& operator=(const OutputShaper&) = delete;
  OutputShaper(OutputShaper&&) = delete;
  OutputShaper& operator=(OutputShaper&&) = delete;

  [[nodiscard]] std::string FeedRaw(std::string_view raw_chunk,
                                    bool capture_live = false);
  [[nodiscard]] std::string FlushLive(bool capture_live = false);
  void MaterializeSpill();
  [[nodiscard]] BashOutputSummary Snapshot() const;
  [[nodiscard]] BashOutputSummary Finish();

  [[nodiscard]] bool IsBinary() const noexcept;
  [[nodiscard]] const std::optional<std::string>& CurrentSpillPath()
      const noexcept;

 private:
  struct Sanitizer {
    enum class EscapeState : std::uint8_t {
      kGround = 0,
      kEsc,
      kEscIntermediate,
      kCsi,
      kOsc,
      kOscEsc,
    };

    void Feed(std::string_view raw_chunk, std::string& emitted,
              std::string* live_delta = nullptr);
    void Flush(std::string& emitted, std::string* live_delta = nullptr);
    void FlushPendingLine(std::string& emitted, std::string* live_delta);
    void ProcessDecodedUtf8(std::string_view utf8, std::string& emitted,
                            std::string* live_delta);
    void ProcessGroundByte(unsigned char byte, std::string& emitted,
                           std::string* live_delta);
    void ProcessEscByte(unsigned char byte, std::string& emitted,
                        std::string* live_delta);

    read_kernel::DecodeState decode_state{
        .encoding = read_kernel::TextEncoding::kUtf8,
        .strip_leading_bom = false,
    };
    EscapeState esc_state{EscapeState::kGround};
    std::size_t esc_len{0};
    std::string current_line{};
    std::size_t live_emitted_len{0};
    bool pending_cr{false};
    bool binary{false};
    std::uint64_t total_bytes{0};
  };

  struct RollingSpillSink {
    explicit RollingSpillSink(RollingSpillConfig cfg);

    bool FailErrno(std::string_view prefix, int err_no);
    bool WriteAllToFd(int raw_fd, std::string_view data);
    bool FlushBuffer();
    bool Materialize(std::string_view initial_content);
    void Append(std::string_view data);
    void MarkBinary() noexcept;
    void Finish() noexcept;
    bool Compact();

    RollingSpillConfig config{};
    pike::UniqueFd fd{};
    std::string write_buf{};
    std::optional<std::string> spill_path{};
    std::optional<std::string> spill_error{};
    bool materialized{false};
    bool binary{false};
    std::uint64_t file_size{0};
    std::uint64_t spill_elided_bytes{0};
    std::uint64_t preserved_head_end{0};
    std::uint64_t prev_marker_bytes{0};
  };

  struct ShapedLine {
    std::uint64_t line_number{0};
    std::string text{};
    std::uint64_t chars{0};
    std::uint64_t token_quarters{0};
    bool had_newline{false};
  };

  struct LineWindow {
    std::deque<ShapedLine> lines{};
    std::uint64_t chars{0};
    std::uint64_t quarters{0};

    void Push(ShapedLine line);
    ShapedLine PopFront();
    void Clear() noexcept;
  };

  void ResetMegaLine() const noexcept;
  void EnsureSpillMaterialized() const;
  [[nodiscard]] BashOutputSummary MakeBinarySummary() const;
  void ConsumeSanitized(std::string_view sanitized);
  void ConsumeSanitizedLines(std::string_view sanitized) const;
  void AppendDeferredTail(std::string_view data);
  void CompactDeferredTail() const;
  void FlushDeferredTail() const;
  void AppendToCurrentLine(std::string_view seg) const;
  void CommitCurrentLine(bool had_newline) const;
  void TriggerOverflow() const;
  void PushOverflowLine(ShapedLine line) const;
  [[nodiscard]] BashOutputSummary BuildSummary(bool include_live_pending) const;

  BashBudget budget_{};
  std::uint64_t max_token_quarters_{0};
  std::uint64_t head_max_lines_{0};
  std::uint64_t tail_max_lines_{0};
  std::uint64_t head_max_chars_{0};
  std::uint64_t tail_max_chars_{0};
  std::uint64_t head_max_quarters_{0};
  std::uint64_t tail_max_quarters_{0};
  Sanitizer sanitizer_{};
  std::string sanitize_buf_{};
  mutable RollingSpillSink spill_;
  mutable std::string in_memory_raw_{};
  mutable LineWindow head_{};
  mutable LineWindow tail_{};
  mutable std::string deferred_tail_{};
  mutable bool deferred_tail_in_mega_{false};
  mutable bool overflowed_{false};
  mutable bool head_full_{false};
  bool flushed_{false};
  bool finished_{false};
  mutable std::uint64_t total_lines_{0};
  mutable std::optional<std::uint64_t> first_error_line_{};
  mutable bool cur_line_active_{false};
  mutable std::string cur_line_head_{};
  mutable std::string recycled_line_buf_{};
  mutable std::uint64_t cur_line_head_chars_{0};
  mutable std::uint64_t cur_line_head_quarters_{0};
  mutable std::uint64_t cur_line_total_chars_{0};
  mutable std::uint64_t cur_line_total_quarters_{0};
  mutable bool first_line_was_mega_{false};
  mutable bool first_line_had_newline_{false};
  mutable std::string first_line_mega_head_{};
  mutable std::uint64_t first_line_total_chars_{0};
  mutable std::string mega_line_tail_{};
  mutable std::uint64_t mega_line_tail_chars_{0};
  mutable std::uint64_t mega_line_tail_quarters_{0};
};

}  // namespace pike::tools::bash_kernel
