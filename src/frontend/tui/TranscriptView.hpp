#pragma once

#include "DifferentialRenderer.hpp"
#include "InlineImage.hpp"
#include "MarkdownRenderer.hpp"
#include "TerminalCapabilities.hpp"
#include "Theme.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pike::tui {

struct SessionUsageSummary {
  std::size_t user_messages{0};
  std::size_t assistant_messages{0};
  std::size_t tool_calls{0};
  std::size_t tool_results{0};
  std::size_t bash_commands{0};
  std::int64_t input_tokens{0};
  std::int64_t output_tokens{0};
  std::int64_t cache_read_tokens{0};
  std::int64_t cache_write_tokens{0};
  std::int64_t total_tokens{0};
  double total_cost_usd{0.0};
  // Latest turn's total context tokens (for context-window percentage).
  std::int64_t context_tokens{0};
  std::int64_t context_window{0};
};

[[nodiscard]] SessionUsageSummary ComputeSessionUsage(
    const pike::session::ReadModelBase& base,
    const std::optional<pike::ai::ModelInfo>& active_model);

[[nodiscard]] std::string FormatCompactCount(std::int64_t value);

struct TranscriptNotice {
  enum class Kind : std::uint8_t {
    kAborted = 0,
    kError,
    kPartialAssistant,
    kInfo,
  };
  Kind kind{Kind::kInfo};
  std::string title{};
  std::string body{};
};

struct TranscriptRenderOptions {
  bool expand_tools{false};
  bool hide_thinking{false};
  bool show_images{true};
  int image_width_cells{60};
  std::string code_block_indent{"  "};
  TerminalCapabilities caps{};
};

// Component-cached renderer for the active lineage of ConversationRecords plus
// transient run notices (aborted, error, partial assistant, /session card).
class TranscriptView final : public Component {
 public:
  void ClearNotices() { notices_.clear(); }
  void AddNotice(TranscriptNotice notice) {
    notices_.push_back(std::move(notice));
  }

  void InvalidateAll() {
    cache_.clear();
    ++generation_;
  }

  void Invalidate() override { InvalidateAll(); }

  void BindFrame(const pike::session::ReadModelBase* base, const Theme* theme,
                 const TranscriptRenderOptions* options) {
    bound_base_ = base;
    bound_theme_ = theme;
    bound_options_ = options;
  }

  [[nodiscard]] const std::vector<std::string>& Render(int width) override;

  [[nodiscard]] std::vector<std::string> Render(
      const pike::session::ReadModelBase& base, int width, const Theme& theme,
      const TranscriptRenderOptions& options);

 private:
  struct CachedEntry {
    int width{0};
    std::uint64_t generation{0};
    bool expand_tools{false};
    bool hide_thinking{false};
    bool show_images{true};
    ImageProtocol image_protocol{ImageProtocol::kNone};
    bool hyperlinks{false};
    std::vector<std::string> lines{};
  };

  std::vector<std::string> RenderRecord(
      const std::string& record_id,
      const pike::session::ConversationRecord& record, int width,
      const Theme& theme, const TranscriptRenderOptions& options);

  std::vector<std::string> RenderNotice(const TranscriptNotice& notice,
                                        int width, const Theme& theme);

  std::unordered_map<std::string, CachedEntry> cache_{};
  std::unordered_map<std::string, std::uint32_t> image_ids_{};
  std::uint32_t next_kitty_image_id_{1};
  std::vector<TranscriptNotice> notices_{};
  std::uint64_t generation_{1};
  const pike::session::ReadModelBase* bound_base_{nullptr};
  const Theme* bound_theme_{nullptr};
  const TranscriptRenderOptions* bound_options_{nullptr};
  std::vector<std::string> rendered_lines_{};
};

}  // namespace pike::tui
