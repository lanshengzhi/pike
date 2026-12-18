#pragma once

#include "InlineImage.hpp"
#include "Keybindings.hpp"
#include "MarkdownRenderer.hpp"
#include "TerminalCapabilities.hpp"
#include "Theme.hpp"
#include "ToolRenderers.hpp"
#include "pike/tui/SyntaxHighlight.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/config/Settings.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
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
  int header_end_row{0};
  int end_row{0};
  int body_start_row{0};
  int body_end_row{0};
  int scrollbar_col{-1};
  int total_body_lines{0};
  int visible_body_lines{0};
  int scroll_offset{0};
  bool expanded{false};
  bool is_tool{false};
  bool is_thinking{false};

  [[nodiscard]] int max_scroll() const noexcept {
    return std::max(0, total_body_lines - visible_body_lines);
  }
  [[nodiscard]] bool is_scrollable() const noexcept {
    return expanded && scrollbar_col >= 0 && max_scroll() > 0;
  }
};

struct TranscriptLayoutMeta {
  std::vector<int> prompt_rows{};
  std::vector<CardSpan> card_spans{};
};

struct TranscriptRenderOptions {
  bool expand_tools{false};
  bool hide_thinking{true};
  bool scrollable_expanded_cards{true};
  int expanded_card_max_lines{kExpandedCardVisibleLines};
  bool show_images{true};
  int image_width_cells{60};
  int output_pad{1};
  std::string code_block_indent{"  "};
  TerminalCapabilities caps{};
  CellDimensions cell_dims{};
  const LiveUserBashState* live_user_bash{nullptr};
  const std::unordered_map<std::string, std::uint64_t>* active_tool_elapsed_ms{
      nullptr};
  const std::unordered_map<std::string, std::string>* inline_media_blobs{
      nullptr};
  std::string_view pending_prompt{};
  int tail_only_min_rows{0};
};

struct HistoryFingerprint {
  std::string session_id{};
  std::size_t record_count{0};
  std::string last_record_id{};
  std::string active_cursor{};
  std::size_t lineage_size{0};
  bool operator==(const HistoryFingerprint&) const = default;
};

[[nodiscard]] inline HistoryFingerprint MakeHistoryFingerprint(
    const pike::session::ReadModelBase& base) {
  return {
      .session_id = base.session_id,
      .record_count = base.records.size(),
      .last_record_id =
          base.records.empty() ? std::string{} : base.records.back().id,
      .active_cursor = base.active_cursor,
      .lineage_size = base.lineage.size(),
  };
}

class TranscriptView {
 public:
  void ClearNotices() {
    notices_.clear();
    ++prefix_state_generation_;
  }
  void AddNotice(TranscriptNotice notice) {
    notices_.push_back(std::move(notice));
    ++prefix_state_generation_;
  }
  void SetStartupHeaderLines(std::vector<std::string> lines) {
    startup_header_lines_ = std::move(lines);
    ++prefix_state_generation_;
  }
  void InvalidateAll() {
    cache_.clear();
    live_reasoning_cache_.Reset();
    live_text_cache_.Reset();
    prefix_cache_.valid = false;
    ++generation_;
  }
  void ToggleRecordExpanded(const std::string& record_id);
  bool ScrollCardBy(const std::string& record_id, int delta_lines);
  bool SetCardScrollOffset(const std::string& record_id, int offset);
  void ClearRecordOverrides() {
    record_overrides_.clear();
    card_scroll_offsets_.clear();
    ++prefix_state_generation_;
  }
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
    bool hide_thinking{true};
    bool scrollable_expanded_cards{true};
    int expanded_card_max_lines{kExpandedCardVisibleLines};
    bool show_images{true};
    int image_width_cells{60};
    int output_pad{1};
    std::string code_block_indent{"  "};
    std::string workspace_root{};
    ImageProtocol image_protocol{ImageProtocol::kNone};
    bool hyperlinks{false};
    CellDimensions cell_dims{};
    bool operator==(const CacheKey&) const = default;
  };
  struct CachedEntry {
    CacheKey key{};
    std::vector<std::string> lines{};
    std::optional<PreparedCard> card{};
    std::vector<std::string> suffix_lines{};
    bool is_tool{false};
    bool is_thinking{false};
    bool is_compact_tool{false};
    bool apply_osc133{false};
  };
  struct StreamingMarkdownCache {
    int width{0};
    int output_pad{1};
    bool hyperlinks{false};
    std::string code_block_indent{"  "};
    const Theme* theme{nullptr};
    std::uint64_t generation{0};
    bool is_thinking{false};
    bool has_link_ref_bailout{false};
    struct OpenFenceCache {
      bool active{false};
      std::string committed_source{};
      SyntaxLanguage lang{SyntaxLanguage::kPlain};
      SyntaxLineState hl_state{};
      std::vector<std::string> committed_lines{};

      void Reset() {
        active = false;
        committed_source.clear();
        lang = SyntaxLanguage::kPlain;
        hl_state = {};
        committed_lines.clear();
      }
    };

    std::string committed_source{};
    std::vector<std::string> committed_lines{};
    std::string last_tail_source{};
    std::vector<std::string> tail_lines{};
    OpenFenceCache open_fence{};

    void Reset() {
      has_link_ref_bailout = false;
      committed_source.clear();
      committed_lines.clear();
      last_tail_source.clear();
      tail_lines.clear();
      open_fence.Reset();
    }
  };

  bool TryRenderOpenFenceTail(StreamingMarkdownCache& cache,
                              std::string_view tail, int width,
                              const Theme& theme,
                              const TranscriptRenderOptions& opts,
                              bool is_thinking) const;
  void UpdateStreamingMarkdownCache(StreamingMarkdownCache& cache,
                                    std::string_view raw_text, int width,
                                    const Theme& theme,
                                    const TranscriptRenderOptions& opts,
                                    bool is_thinking) const;

  const CachedEntry& EnsureRecordCached(const pike::session::ReadRecord* rec,
                                        const CacheKey& base_key, int width,
                                        const Theme& theme,
                                        const TranscriptRenderOptions& options,
                                        std::string_view workspace_root);
  void AppendRecordEntry(const pike::session::ReadRecord* rec,
                         const CachedEntry& entry, int width,
                         const Theme& theme, std::vector<std::string>& out,
                         bool& last_was_compact_tool);
  CachedEntry BuildRecordEntry(const std::string& record_id,
                               const pike::session::ConversationRecord& record,
                               int width, const Theme& theme,
                               const TranscriptRenderOptions& options,
                               std::string_view workspace_root);
  std::vector<std::string> RenderNotice(const TranscriptNotice& notice,
                                        int width, const Theme& theme,
                                        const TranscriptRenderOptions& options);
  bool AppendLiveReasoningAndText(const pike::session::ReadModelBase& base,
                                  int width, const Theme& theme,
                                  const TranscriptRenderOptions& options,
                                  std::vector<std::string>& lines) const;
  void AppendLiveToolCards(const pike::session::ReadModelBase& base, int width,
                           const Theme& theme,
                           const TranscriptRenderOptions& options,
                           std::vector<std::string>& lines,
                           bool& prev_was_compact_tool) const;
  void AppendLiveTail(const pike::session::ReadModelBase& base, int width,
                      const Theme& theme,
                      const TranscriptRenderOptions& options,
                      std::vector<std::string>& lines,
                      bool prev_was_compact_tool) const;

  struct PrefixCache {
    CacheKey base_key{};
    HistoryFingerprint history{};
    std::uint64_t prefix_state_generation{0};
    int tail_only_min_rows{0};
    std::vector<std::string> lines{};
    TranscriptLayoutMeta layout_meta{};
    bool last_was_compact_tool{false};
    bool valid{false};
  };

  struct KittyPngCacheEntry {
    bool ok{false};
    std::string png_base64{};
  };

  std::unordered_map<std::string, CachedEntry> cache_{};
  mutable StreamingMarkdownCache live_reasoning_cache_{};
  mutable StreamingMarkdownCache live_text_cache_{};
  PrefixCache prefix_cache_{};
  std::unordered_map<std::string, OverrideKind> record_overrides_{};
  std::unordered_map<std::string, int> card_scroll_offsets_{};
  std::unordered_map<std::string, std::uint32_t> image_ids_{};
  std::unordered_map<std::string, KittyPngCacheEntry> kitty_png_cache_{};
  std::uint32_t next_kitty_image_id_{1};
  std::vector<TranscriptNotice> notices_{};
  std::vector<std::string> startup_header_lines_{};
  TranscriptLayoutMeta last_layout_meta_{};
  std::uint64_t generation_{1};
  std::uint64_t prefix_state_generation_{1};
  std::uint64_t cache_misses_{0};
};

}  // namespace pike::tui
