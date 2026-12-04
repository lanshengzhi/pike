#pragma once

#include "BashKernelTypes.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstdint>
#include <memory>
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
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools::bash_kernel
