#pragma once

#include "Theme.hpp"
#include "pike/tui/internal/WheelScroll.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui {

enum class ScrollbarMode : std::uint8_t { kAuto = 0, kAlways, kNever };

// Owns fullscreen alternate-screen viewport state and composition:
// scroll offset & follow-end, scrollbar layout & dragging, mouse text
// selection, UTF-8 transcript search, and transient flash overlays.
class FullscreenViewport {
 public:
  using TranscriptRenderCallback =
      std::function<std::vector<std::string>(int width)>;

  struct TextSelection {
    bool active{false};
    int anchor_row{0};
    int anchor_col{0};
    int focus_row{0};
    int focus_col{0};
    [[nodiscard]] bool HasRange() const noexcept {
      return active && (anchor_row != focus_row || anchor_col != focus_col);
    }
  };

  struct SearchSegment {
    int row{0};
    int start_col{0};
    int end_col{0};
  };
  struct SearchMatch {
    std::vector<SearchSegment> segments{};
  };
  struct SearchSourceSpan {
    std::size_t text_start{0};
    std::size_t text_end{0};
    int row{0};
    int start_col{0};
    int end_col{0};
    bool linear_columns{true};
  };
  struct SearchCorpus {
    std::string text{};
    std::vector<SearchSourceSpan> spans{};
  };

  void SetEnabled(bool enabled);
  void SetWidth(int width) noexcept { width_ = width; }
  void SetScrollbarMode(ScrollbarMode mode) noexcept { scrollbar_mode_ = mode; }
  void SetWheelScrollLines(int lines) noexcept {
    wheel_scroll_.SetLines(lines);
  }
  void SetCopyOnSelect(bool enabled) noexcept { copy_on_select_ = enabled; }
  [[nodiscard]] bool copy_on_select() const noexcept { return copy_on_select_; }
  [[nodiscard]] int NextWheelStep(int direction, std::int64_t now_ms) noexcept {
    return wheel_scroll_.Next(direction, now_ms);
  }

  void ResetInteraction();
  void ScrollBy(int delta_lines);
  void ScrollPage(int direction);
  void ScrollHalfPage(int direction);
  void ScrollTo(int target_row, bool disable_follow = false);
  void ScrollToTop();
  void ScrollToBottom();
  void SetScrollToEndIndicator(std::string label) {
    scroll_to_end_indicator_ = std::move(label);
  }
  [[nodiscard]] bool IsPointOnScrollToEndIndicator(int screen_x,
                                                   int screen_y) const noexcept;
  [[nodiscard]] int scroll_top() const noexcept { return scroll_top_; }
  [[nodiscard]] bool follow_end() const noexcept { return follow_end_; }
  [[nodiscard]] bool has_selection() const noexcept {
    return selection_.active;
  }
  [[nodiscard]] int max_scroll_top() const noexcept;
  [[nodiscard]] std::optional<int> DocumentRowAt(int screen_y) const noexcept;

  void SetFlashMessage(std::string message) {
    flash_message_ = std::move(message);
  }
  void ClearFlashMessage() { flash_message_.clear(); }
  [[nodiscard]] bool has_flash_message() const noexcept {
    return !flash_message_.empty();
  }

  void OpenSearch(std::string prev_key_label = "Shift+Enter",
                  std::string next_key_label = "Enter");
  void CloseSearch() { search_ = {}; }
  void SetSearchQuery(std::string query);
  void NextSearchMatch() { StepSearch(SearchSelectionMode::kNext); }
  void PreviousSearchMatch() { StepSearch(SearchSelectionMode::kPrevious); }
  [[nodiscard]] bool search_active() const noexcept { return search_.active; }
  [[nodiscard]] const std::string& search_query() const noexcept {
    return search_.query;
  }
  [[nodiscard]] bool IsPointInSearchBox(int screen_x,
                                        int screen_y) const noexcept;
  [[nodiscard]] int SearchNavDirectionAt(int screen_x,
                                         int screen_y) const noexcept;

  [[nodiscard]] bool IsOnScrollbar(int screen_x, int screen_y) const noexcept;
  bool BeginScrollbarDrag(int screen_x, int screen_y);
  void UpdateScrollbarDrag(int screen_y);
  void EndScrollbarDrag();
  [[nodiscard]] bool scrollbar_dragging() const noexcept {
    return scrollbar_dragging_;
  }

  void BeginSelection(int screen_x, int screen_y);
  void UpdateSelection(int screen_x, int screen_y);
  bool SelectWordAt(int screen_x, int screen_y);
  bool SelectLineAt(int screen_y);
  [[nodiscard]] std::optional<std::string> FinishSelection();
  void ClearSelection() { selection_.active = false; }
  [[nodiscard]] std::optional<std::string> SelectedText() const;

  [[nodiscard]] std::vector<std::string> RenderTranscriptLines(
      int width, int transcript_h,
      const TranscriptRenderCallback& render_transcript) const;
  [[nodiscard]] int ComposeTranscript(std::vector<std::string> transcript_lines,
                                      int width, int transcript_h,
                                      const Theme* theme,
                                      std::vector<std::string>& screen_out,
                                      int* dirty_start_y_out = nullptr);
  void CompositeOverlays(std::vector<std::string>& screen, int width,
                         int height, int transcript_h, int content_width,
                         bool overlay_active);

  [[nodiscard]] const std::vector<std::string>& transcript_lines()
      const noexcept {
    return last_transcript_lines_;
  }

 private:
  enum class SearchSelectionMode : std::uint8_t {
    kRetain = 0,
    kQuery,
    kNext,
    kPrevious,
  };
  struct SearchBoxRect {
    bool visible{false};
    int row{0}, col{0}, width{0}, height{0};
    int prev_btn_start{-1}, prev_btn_end{-1};
    int next_btn_start{-1}, next_btn_end{-1};
  };
  struct SearchState {
    bool active{false};
    std::string query{};
    std::string normalized_query{};
    std::string prev_key_label{"Shift+Enter"};
    std::string next_key_label{"Enter"};
    std::vector<std::string> cached_lines{};
    bool has_corpus{false};
    SearchCorpus corpus{};
    std::vector<SearchMatch> matches{};
    int selected_index{-1};
    std::string selected_key{};
    int anchor_row{0};
    SearchSelectionMode selection_mode{SearchSelectionMode::kRetain};
    SearchBoxRect box_rect{};
  };

  void StepSearch(SearchSelectionMode mode);
  [[nodiscard]] bool RebuildSearchCorpusIfNeeded();
  void RefreshSearch();
  void RevealActiveSearchMatch();
  void ScrollScrollbarToPointer(int screen_y);
  void CompositeScrollToEndIndicator(std::vector<std::string>& screen,
                                     int width, int height, int transcript_h,
                                     int content_width, bool overlay_active);
  void CompositeFlashOverlay(std::vector<std::string>& screen, int width,
                             int height, int transcript_h, int content_width);

  struct ComposedCache {
    int width{0};
    int transcript_h{0};
    int scroll_top{0};
    bool show_sb{false};
    int thumb_top{0};
    int thumb_height{0};
    std::string sb_track{};
    std::string sb_thumb{};
    bool search_active{false};
    bool selection_active{false};
    std::vector<std::string> lines{};
    bool valid{false};
  };

  bool enabled_{true};
  int width_{80};
  ScrollbarMode scrollbar_mode_{ScrollbarMode::kAuto};
  WheelScrollAccelerator wheel_scroll_{};
  bool copy_on_select_{true};
  std::vector<std::string> last_transcript_lines_{};
  ComposedCache composed_cache_{};
  int last_transcript_height_{0};
  int scroll_top_{0};
  bool follow_end_{true};
  bool last_scrollbar_shown_{false};
  bool scrollbar_dragging_{false};
  int scrollbar_grab_offset_{0};
  TextSelection selection_{};
  std::string flash_message_{};
  std::string scroll_to_end_indicator_{};
  struct ScrollToEndIndicatorRect {
    int row{0}, col{0}, width{0};
    bool visible{false};
  } scroll_to_end_indicator_rect_{};
  SearchState search_{};
};

}  // namespace pike::tui
