#pragma once

#include "InlineImage.hpp"
#include "Keybindings.hpp"
#include "MarkdownRenderer.hpp"
#include "TerminalCapabilities.hpp"
#include "Theme.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/config/Settings.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pike::tui {

[[nodiscard]] std::string FormatCompactCount(std::int64_t value);

struct StartupHeaderOptions {
  bool verbose{false};
  bool expanded{false};
  int output_pad{1};
  std::string_view version{};
  const std::vector<std::string>* startup_diagnostics{nullptr};
  const std::vector<pike::ai::ScopedModel>* scoped_models{nullptr};
  bool no_ready_providers{false};
};

[[nodiscard]] bool ShouldShowStartupHeader(
    const pike::config::Settings& settings, bool verbose) noexcept;
[[nodiscard]] bool ShouldShowStartupDetails(
    const pike::config::Settings& settings, bool verbose) noexcept;
[[nodiscard]] bool IsStartupHeaderExpanded(bool verbose,
                                           bool expand_tools) noexcept;
[[nodiscard]] std::vector<std::string> RenderStartupHeaderLines(
    const pike::session::ReadModelBase& base,
    const KeybindingsManager& keybindings, const Theme& theme, int width,
    const StartupHeaderOptions& options = {});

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

struct LiveUserBashState {
  bool active{false};
  std::string command{};
  bool exclude_from_context{false};
  std::string output{};
  std::string spinner_frame{};
  std::string cancel_key{"esc"};
};

struct CardSpan {
  std::string record_id{};
  int start_row{0};
  int end_row{0};
  bool is_tool{false};
  bool is_thinking{false};
};

struct TranscriptLayoutMeta {
  std::vector<int> prompt_rows{};
  std::vector<CardSpan> card_spans{};
};

struct TranscriptRenderOptions {
  bool expand_tools{false};
  bool hide_thinking{false};
  bool show_images{true};
  int image_width_cells{60};
  int output_pad{1};
  std::string code_block_indent{"  "};
  TerminalCapabilities caps{};
  const LiveUserBashState* live_user_bash{nullptr};
  int tail_only_min_rows{0};
};

class TranscriptView {
 public:
  void ClearNotices() { notices_.clear(); }
  void AddNotice(TranscriptNotice notice) {
    notices_.push_back(std::move(notice));
  }
  void SetStartupHeaderLines(std::vector<std::string> lines) {
    startup_header_lines_ = std::move(lines);
  }
  void InvalidateAll() {
    cache_.clear();
    live_reasoning_cache_.Reset();
    live_text_cache_.Reset();
    ++generation_;
  }
  void ToggleRecordExpanded(const std::string& record_id);
  void ClearRecordOverrides() { record_overrides_.clear(); }
  void ClearToolOverrides();
  void ClearThinkingOverrides();

  [[nodiscard]] std::vector<std::string> Render(
      const pike::session::ReadModelBase& base, int width, const Theme& theme,
      const TranscriptRenderOptions& options);
  [[nodiscard]] const TranscriptLayoutMeta& LastLayoutMeta() const noexcept {
    return last_layout_meta_;
  }
  [[nodiscard]] std::uint64_t cache_misses() const noexcept {
    return cache_misses_;
  }

 private:
  enum class OverrideKind : std::uint8_t { kUnknown = 0, kTool, kThinking };

  struct CacheKey {
    int width{0};
    std::uint64_t generation{0};
    bool expand_tools{false};
    bool hide_thinking{false};
    bool show_images{true};
    int image_width_cells{60};
    int output_pad{1};
    std::string code_block_indent{"  "};
    std::string workspace_root{};
    ImageProtocol image_protocol{ImageProtocol::kNone};
    bool hyperlinks{false};
    bool operator==(const CacheKey&) const = default;
  };
  struct CachedEntry {
    CacheKey key{};
    std::vector<std::string> lines{};
    int thinking_line_count{0};
  };
  struct StreamingMarkdownCache {
    int width{0};
    int output_pad{1};
    bool hyperlinks{false};
    std::string code_block_indent{"  "};
    const Theme* theme{nullptr};
    std::uint64_t generation{0};
    bool is_thinking{false};
    std::string committed_source{};
    std::vector<std::string> committed_lines{};
    std::string last_full_source{};
    std::vector<std::string> last_full_lines{};

    void Reset() {
      committed_source.clear();
      committed_lines.clear();
      last_full_source.clear();
      last_full_lines.clear();
    }
  };

  const std::vector<std::string>& RenderStreamingMarkdownCached(
      StreamingMarkdownCache& cache, std::string_view raw_text, int width,
      const Theme& theme, const TranscriptRenderOptions& opts,
      bool is_thinking) const;

  std::vector<std::string> RenderRecord(
      const std::string& record_id,
      const pike::session::ConversationRecord& record, int width,
      const Theme& theme, const TranscriptRenderOptions& options,
      std::string_view workspace_root, int* thinking_lines_out = nullptr);
  std::vector<std::string> RenderNotice(const TranscriptNotice& notice,
                                        int width, const Theme& theme,
                                        const TranscriptRenderOptions& options);
  void AppendLiveTail(const pike::session::ReadModelBase& base, int width,
                      const Theme& theme,
                      const TranscriptRenderOptions& options,
                      std::vector<std::string>& lines) const;

  std::unordered_map<std::string, CachedEntry> cache_{};
  mutable StreamingMarkdownCache live_reasoning_cache_{};
  mutable StreamingMarkdownCache live_text_cache_{};
  std::unordered_map<std::string, OverrideKind> record_overrides_{};
  std::unordered_map<std::string, std::uint32_t> image_ids_{};
  std::uint32_t next_kitty_image_id_{1};
  std::vector<TranscriptNotice> notices_{};
  std::vector<std::string> startup_header_lines_{};
  TranscriptLayoutMeta last_layout_meta_{};
  std::uint64_t generation_{1};
  std::uint64_t cache_misses_{0};
};

}  // namespace pike::tui
