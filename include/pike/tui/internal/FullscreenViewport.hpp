#pragma once

#include "pike/tui/internal/TranscriptLayout.hpp"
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

class Theme;

enum class ScrollbarMode : std::uint8_t { kAuto = 0, kAlways, kNever };

// The operator's place in the fullscreen transcript, and how it is drawn: the
// rows on screen and whether they follow the end, the mouse selection, the
// search, the prompt jumped to and the scrollbar being dragged. Every place
// stays on its text when the transcript is laid out again, so callers name
// screen positions and records, never rows of the transcript.
class FullscreenViewport {
 public:
  using TranscriptRenderCallback = std::function<TranscriptLayout(int width)>;

  struct TextSelection {
    bool active{false};
    bool finished{false};  // The button that makes it is up again.
    TranscriptPoint anchor{};
    TranscriptPoint focus{};
    [[nodiscard]] bool HasRange() const noexcept {
      return active && anchor != focus;
    }
  };

  struct SearchSegment {
    int row{0};
    int start_col{0};
    int end_col{0};
  };
  struct SearchMatch {
    std::vector<SearchSegment> segments{};  // Never empty.
    [[nodiscard]] TranscriptPoint start() const noexcept {
      return {segments.front().row, segments.front().start_col};
    }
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

  struct PromptPosition {
    int number{0};  // From 1.
    int count{0};
  };
  // How far a card's body is to be scrolled.
  struct CardScroll {
    std::string record_id{};
    int offset{0};
  };

  void SetEnabled(bool enabled);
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
  // For another transcript: shows its end.
  void Reset();
  void ScrollBy(int delta_lines) { MoveTo(scroll_top_ + delta_lines); }
  void ScrollPage(int direction);
  void ScrollHalfPage(int direction);
  void ScrollToTop() { MoveTo(0); }
  void ScrollToBottom() { MoveTo(max_scroll_top()); }
  // Shows the prompt before (`direction` < 0) or after the one last jumped to,
  // or else the top row. Empty, and nothing moves, when there is none.
  [[nodiscard]] std::optional<PromptPosition> JumpToPrompt(int direction);
  void SetScrollToEndIndicator(std::string label) {
    scroll_to_end_indicator_ = std::move(label);
  }
  [[nodiscard]] bool IsPointOnScrollToEndIndicator(int screen_x,
                                                   int screen_y) const noexcept;

  void SetFlashMessage(std::string message) {
    flash_message_ = std::move(message);
  }
  void ClearFlashMessage() { flash_message_.clear(); }
  [[nodiscard]] bool has_flash_message() const noexcept {
    return !flash_message_.empty();
  }

  void OpenSearch(std::string prev_key_label = "Shift+Enter",
                  std::string next_key_label = "Enter");
  // The end is followed again when it is on screen.
  void CloseSearch();
  void SetSearchQuery(std::string query);
  void NextSearchMatch() { RefreshSearch(SearchStep::kNext); }
  void PreviousSearchMatch() { RefreshSearch(SearchStep::kPrevious); }
  [[nodiscard]] bool search_active() const noexcept { return search_.active; }
  [[nodiscard]] const std::string& search_query() const noexcept {
    return search_.query;
  }
  [[nodiscard]] bool IsPointInSearchBox(int screen_x,
                                        int screen_y) const noexcept;
  [[nodiscard]] int SearchNavDirectionAt(int screen_x,
                                         int screen_y) const noexcept;

  // The record whose card a click here folds or unfolds.
  [[nodiscard]] std::optional<std::string> FoldableCardAt(int screen_x,
                                                          int screen_y) const;

  // Whether the transcript's own scrollbar is here.
  [[nodiscard]] bool IsOnScrollbar(int screen_x, int screen_y) const noexcept;
  // Takes hold of the scrollbar here, the transcript's or a card's. A press
  // beside its thumb moves the thumb there at the first update.
  bool BeginScrollbarDrag(int screen_x, int screen_y);
  // Scrolls the transcript, or returns how the caller has to scroll the card.
  std::optional<CardScroll> UpdateScrollbarDrag(int screen_y);
  void EndScrollbarDrag() { drag_.reset(); }
  [[nodiscard]] bool scrollbar_dragging() const noexcept {
    return drag_.has_value();
  }

  void BeginSelection(int screen_x, int screen_y);
  void UpdateSelection(int screen_x, int screen_y);
  bool SelectWordAt(int screen_x, int screen_y);
  bool SelectLineAt(int screen_y);
  [[nodiscard]] std::optional<std::string> FinishSelection();
  void ClearSelection() { selection_ = {}; }
  [[nodiscard]] std::optional<std::string> SelectedText() const;

  [[nodiscard]] TranscriptLayout LayOutTranscript(
      int width, int transcript_h,
      const TranscriptRenderCallback& render_transcript) const;
  [[nodiscard]] int ComposeTranscript(TranscriptLayout layout, int width,
                                      int transcript_h, const Theme* theme,
                                      std::vector<std::string>& screen_out,
                                      int* dirty_start_y_out = nullptr);
  void CompositeOverlays(std::vector<std::string>& screen, int width,
                         int height, int transcript_h, int content_width,
                         bool overlay_active);

  [[nodiscard]] const std::vector<std::string>& transcript_lines()
      const noexcept {
    return layout_.lines;
  }

 private:
  enum class SearchStep : std::uint8_t { kStay = 0, kQuery, kNext, kPrevious };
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
    std::optional<SearchCorpus> corpus{};  // Of the current layout.
    std::vector<SearchMatch> matches{};
    int selected_index{-1};
    // The selected match, or where to look for one.
    TranscriptPoint at{};
    SearchBoxRect box_rect{};
  };
  struct ScrollbarTrack {
    int top{0};  // On screen.
    int visible{0};
    int total{0};
    int scroll_top{0};
    [[nodiscard]] bool SameSize(const ScrollbarTrack& other) const noexcept {
      return top == other.top && visible == other.visible &&
             total == other.total;
    }
  };
  struct ScrollbarDrag {
    std::string card{};  // Its record. Empty for the transcript.
    int pointer_y{-1};
    // From the thumb's top to the pointer. Empty until the thumb moves to a
    // press beside it.
    std::optional<int> grab{};
  };
  struct PromptJump {
    std::string to{};  // Empty for none.
    std::string newest{};
  };

  [[nodiscard]] int max_scroll_top() const noexcept;
  void MoveTo(int row, bool may_follow = true);
  // Replaces the layout, moves every place to where the new one shows it, and
  // returns the old one.
  TranscriptLayout TakeLayout(TranscriptLayout next, int width,
                              int transcript_h);
  void CarrySelection(const TranscriptLayout& prev,
                      const std::optional<std::string>& text);
  [[nodiscard]] std::optional<int> RowAt(int screen_y) const noexcept;
  [[nodiscard]] const TranscriptBlock* BlockAt(int screen_x,
                                               int screen_y) const noexcept;
  [[nodiscard]] std::optional<ScrollbarTrack> DraggedTrack() const noexcept;
  void RefreshSearch(SearchStep step);
  void RevealSearchMatch();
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
  int height_{0};
  ScrollbarMode scrollbar_mode_{ScrollbarMode::kAuto};
  WheelScrollAccelerator wheel_scroll_{};
  bool copy_on_select_{true};
  TranscriptLayout layout_{};
  ComposedCache composed_cache_{};
  int scroll_top_{0};
  bool follow_end_{true};
  // The end came on screen without the operator scrolling there, by a resize or
  // for a match of the open search: it is not followed, unless the transcript
  // outgrows a screen that showed all of it.
  bool hold_end_{false};
  // The top row at the first of several resizes. Anchoring anew at each width
  // would move up to the start of the row that holds the text every time.
  std::optional<TextPlace> resize_anchor_{};
  // The last prompt jump. Near the end its prompt does not reach the top row,
  // so the scroll position does not tell it.
  PromptJump jump_{};
  bool scrollbar_shown_{false};
  std::optional<ScrollbarDrag> drag_{};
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
