#pragma once

#include "Theme.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

enum class ScrollbarMode : std::uint8_t {
  kAuto = 0,
  kAlways,
  kNever,
};

// Owns fullscreen alternate-screen viewport state and composition:
// scroll offset & follow-end, scrollbar layout & dragging, mouse text
// selection, UTF-8 transcript search corpus/matching/highlighting/navigation,
// and transient flash overlays.
class FullscreenViewport {
 public:
  using TranscriptRenderCallback =
      std::function<std::vector<std::string>(int width)>;

  // Lifecycle/geometry sync from DifferentialRenderer and user settings.
  void SetEnabled(bool enabled);
  void SetWidth(int width) noexcept { width_ = width; }
  void SetScrollbarMode(ScrollbarMode mode) noexcept { scrollbar_mode_ = mode; }
  void SetWheelScrollLines(int lines) noexcept {
    wheel_scroll_lines_ = lines;  // 0 = auto (3)
  }
  void SetCopyOnSelect(bool enabled) noexcept { copy_on_select_ = enabled; }
  [[nodiscard]] bool copy_on_select() const noexcept { return copy_on_select_; }
  [[nodiscard]] int wheel_step() const noexcept {
    return wheel_scroll_lines_ > 0 ? wheel_scroll_lines_ : 3;
  }

  // Resets active fullscreen interaction state (search, flash banner,
  // scrollbar drag, text selection) while retaining transcript lines and
  // viewport preferences.
  void ResetInteraction();

  // Viewport scroll controls.
  void ScrollBy(int delta_lines);
  void ScrollPage(int direction);      // -1 up, +1 down
  void ScrollHalfPage(int direction);  // -1 up, +1 down
  void ScrollTo(int target_row, bool disable_follow = false);
  void ScrollToTop();
  void ScrollToBottom();
  [[nodiscard]] int scroll_top() const noexcept { return scroll_top_; }
  [[nodiscard]] int max_scroll_top() const noexcept;
  [[nodiscard]] std::optional<int> DocumentRowAt(int screen_y) const noexcept;

  // Transient flash banner overlay.
  void SetFlashMessage(std::string message);
  void ClearFlashMessage();

  // UTF-8 transcript search controls.
  void OpenSearch(std::string prev_key_label = "Shift+Enter",
                  std::string next_key_label = "Enter");
  void CloseSearch();
  void SetSearchQuery(std::string query);
  void NextSearchMatch();
  void PreviousSearchMatch();
  [[nodiscard]] bool search_active() const noexcept { return search_.active; }
  [[nodiscard]] const std::string& search_query() const noexcept {
    return search_.query;
  }
  [[nodiscard]] bool IsPointInSearchBox(int screen_x,
                                        int screen_y) const noexcept;
  // Returns -1 (prev), +1 (next), or 0 (outside navigation buttons).
  [[nodiscard]] int SearchNavDirectionAt(int screen_x,
                                         int screen_y) const noexcept;

  // Scrollbar & mouse text selection controls (screen-relative x, y).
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
  void ClearSelection();
  [[nodiscard]] std::optional<std::string> SelectedText() const;

  // Frame-level rendering helpers invoked by DifferentialRenderer.
  [[nodiscard]] std::vector<std::string> RenderTranscriptLines(
      int width, int transcript_h,
      const TranscriptRenderCallback& render_transcript) const;

  // Updates cached transcript lines/height, clamps scroll state, refreshes
  // active search, appends `transcript_h` composed rows (with search/selection
  // highlights and optional scrollbar column) into `screen_out`, and returns
  // the transcript content width.
  [[nodiscard]] int ComposeTranscript(std::vector<std::string> transcript_lines,
                                      int width, int transcript_h,
                                      const Theme* theme,
                                      std::vector<std::string>& screen_out);

  // Composites the floating search box (when active and unobstructed by a
  // modal overlay) and transient flash banner onto `screen`.
  void CompositeOverlays(std::vector<std::string>& screen, int width,
                         int height, int transcript_h, int content_width,
                         bool overlay_active);

  [[nodiscard]] const std::vector<std::string>& transcript_lines()
      const noexcept {
    return last_transcript_lines_;
  }

 private:
  struct TextSelection {
    bool active{false};
    int anchor_row{0};  // 0-based document row in fullscreen transcript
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

  enum class SearchSelectionMode : std::uint8_t {
    kRetain = 0,
    kQuery,
    kNext,
    kPrevious,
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

  struct SearchBoxRect {
    bool visible{false};
    int row{0};
    int col{0};
    int width{0};
    int height{0};
    int prev_btn_start{-1};
    int prev_btn_end{-1};
    int next_btn_start{-1};
    int next_btn_end{-1};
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

  [[nodiscard]] bool RebuildSearchCorpusIfNeeded();
  void RefreshSearch();
  void RevealActiveSearchMatch();
  void ScrollScrollbarToPointer(int screen_y);

  static std::string ApplySelectionHighlight(std::string_view line, int doc_row,
                                             const TextSelection& sel,
                                             int max_width, const Theme* theme);
  static std::string ApplySearchHighlightsForRow(
      std::string_view line, int doc_row,
      const std::vector<SearchMatch>& matches, int selected_index,
      int max_width, const Theme* theme);
  static std::string MatchKey(const SearchMatch& match);
  static void AppendSearchSeparator(SearchCorpus& corpus,
                                    bool& pending_separator);
  static void IndexAsciiSearchLine(std::string_view plain, int row,
                                   SearchCorpus& corpus,
                                   bool& pending_separator);
  static void IndexUtf8SearchLine(std::string_view plain, int row,
                                  SearchCorpus& corpus,
                                  bool& pending_separator);
  static std::vector<SearchMatch> FindCorpusMatches(
      const SearchCorpus& corpus, std::string_view norm_query);

  bool enabled_{true};
  int width_{80};
  ScrollbarMode scrollbar_mode_{ScrollbarMode::kAuto};
  int wheel_scroll_lines_{0};
  bool copy_on_select_{true};

  std::vector<std::string> last_transcript_lines_{};
  int last_transcript_height_{0};
  int scroll_top_{0};
  bool follow_end_{true};
  bool last_scrollbar_shown_{false};
  bool scrollbar_dragging_{false};
  int scrollbar_grab_offset_{0};
  TextSelection selection_{};
  std::string flash_message_{};
  SearchState search_{};
};

}  // namespace pike::tui
