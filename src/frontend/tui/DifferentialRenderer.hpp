#pragma once

#include "InlineImage.hpp"
#include "TerminalCapabilities.hpp"
#include "Theme.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

enum class TuiMode : std::uint8_t {
  kFullscreen = 0,
  kRegular,
};

enum class FullscreenExitOutput : std::uint8_t {
  kTranscript = 0,
  kResumeHint,
};

enum class ScrollbarMode : std::uint8_t {
  kAuto = 0,
  kAlways,
  kNever,
};

struct CursorPosition {
  bool visible{false};
  int row{0};  // 0-based within the active frame / dock
  int col{0};  // 0-based column
};

struct OverlaySpec {
  std::vector<std::string> lines{};
  int width{0};
  int max_height{0};
  int row{-1};  // < 0 centers vertically
  int col{-1};  // < 0 centers horizontally
};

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

struct FrameInput {
  std::vector<std::string> transcript_lines{};
  std::vector<std::string> dock_lines{};
  std::optional<OverlaySpec> overlay{};
  // Cursor relative to `dock_lines` (when visible).
  CursorPosition dock_cursor{};
  // Theme used for fullscreen scrollbar and selection highlights.
  const Theme* theme{nullptr};
};

// Composites a floating overlay rectangle onto `screen_lines` (viewport-sized),
// cleanly hiding any Kitty/iTerm2 image placements intersecting the overlay.
void CompositeOverlay(std::vector<std::string>& screen_lines,
                      const OverlaySpec& overlay, int screen_width,
                      int screen_height, int viewport_start = 0);

// Exception-free line-buffered differential terminal renderer supporting both
// Fullscreen Mode (`--tui-mode fullscreen`) and Main-Screen Mode (`--tui-mode
// regular`) per ADR-0010.
class DifferentialRenderer {
 public:
  using OutputSink = std::function<void(std::string_view)>;
  using TranscriptRenderCallback =
      std::function<std::vector<std::string>(int width)>;

  explicit DifferentialRenderer(int out_fd = 1,
                                TuiMode mode = TuiMode::kFullscreen,
                                OutputSink custom_sink = {});

  void SetMode(TuiMode mode);
  [[nodiscard]] TuiMode mode() const noexcept { return mode_; }

  void SetSize(int columns, int rows);
  [[nodiscard]] int columns() const noexcept { return columns_; }
  [[nodiscard]] int rows() const noexcept { return rows_; }

  void SetCapabilities(const TerminalCapabilities& caps) noexcept {
    caps_ = caps;
  }
  void SetScrollbarMode(ScrollbarMode mode) noexcept { scrollbar_mode_ = mode; }
  void SetExitOutput(FullscreenExitOutput output) noexcept {
    exit_output_ = output;
  }
  void SetWheelScrollLines(int lines) noexcept {
    wheel_scroll_lines_ = lines;  // 0 = auto (3)
  }
  void SetCopyOnSelect(bool enabled) noexcept { copy_on_select_ = enabled; }
  [[nodiscard]] bool copy_on_select() const noexcept { return copy_on_select_; }

  // Enters terminal modes (alt-screen + mouse + bracketed paste for fullscreen,
  // bracketed paste for regular) and sends Kitty keyboard protocol push/query
  // plus DA1 sentinel.
  void Start();

  // Suspends terminal modes temporarily (e.g. before spawning external editor).
  void Suspend();

  // Resumes terminal modes after external editor and triggers a clean redraw.
  void Resume();

  // Handles a Kitty keyboard protocol query reply (`\x1b[?<flags>u`).
  void OnKittyKeyboardProtocolReply(int flags);

  // Handles a primary device attributes (`\x1b[?...c`) sentinel reply.
  void OnDeviceAttributesReply();

  // Configures PIKE_PROGRAM_STATUS override (`kAuto`, `kForceEnable`,
  // `kForceDisable`).
  void SetProgramStatusOverride(ProgramStatusOverride override) noexcept {
    program_status_override_ = override;
  }

  // Handles an OSC 7501 program status feature-detection reply.
  void OnProgramStatusReply();

  // Emits an OSC 7501 program status report when supported (or stores it until
  // `OnProgramStatusReply()` confirms support).
  void SetProgramStatus(const ProgramStatus& status);

  // Emits a sanitized OSC 0 window title sequence.
  void SetWindowTitle(std::string_view title);

  // Emits an OSC 9;4 progress sequence (`true` = indeterminate, `false` =
  // clear) and updates `terminal_progress_active()`.
  void SetTerminalProgress(bool active);

  [[nodiscard]] bool program_status_supported() const noexcept {
    return program_status_supported_;
  }
  [[nodiscard]] bool terminal_progress_active() const noexcept {
    return terminal_progress_active_;
  }

  [[nodiscard]] bool kitty_keyboard_active() const noexcept {
    return kitty_keyboard_active_;
  }
  [[nodiscard]] bool modify_other_keys_active() const noexcept {
    return modify_other_keys_active_;
  }

  // Renders one frame using synchronized output (`\x1b[?2026h`..`\x1b[?2026l`)
  // and minimal line-level diffs.
  void RenderFrame(const FrameInput& frame);

  // Renders one frame using a width-aware transcript callback so
  // DifferentialRenderer owns fullscreen scrollbar width decisions and avoids
  // steady-state double rendering in callers.
  void RenderFrame(FrameInput frame,
                   const TranscriptRenderCallback& render_transcript);

  // Forces a full clear-and-replay (`\x1b[2J\x1b[H\x1b[3J` in regular mode,
  // full screen repaint in fullscreen mode) on the next RenderFrame().
  void RequestFullRedraw();

  // Fullscreen viewport scroll controls.
  void ScrollBy(int delta_lines);
  void ScrollPage(int direction);  // -1 up, +1 down
  void ScrollToTop();
  void ScrollToBottom();
  [[nodiscard]] int scroll_top() const noexcept { return scroll_top_; }
  [[nodiscard]] bool following_end() const noexcept { return follow_end_; }
  [[nodiscard]] int transcript_viewport_height() const noexcept {
    return last_transcript_height_;
  }
  [[nodiscard]] int wheel_step() const noexcept {
    return wheel_scroll_lines_ > 0 ? wheel_scroll_lines_ : 3;
  }

  // Fullscreen text selection controls (screen-relative x, y).
  void BeginSelection(int screen_x, int screen_y);
  void UpdateSelection(int screen_x, int screen_y);
  [[nodiscard]] std::optional<std::string> FinishSelection();
  void ClearSelection();
  [[nodiscard]] std::optional<std::string> SelectedText() const;

  // Writes raw bytes through the renderer's output sink (e.g. OSC 10/11/4
  // queries or OSC 52 clipboard).
  void WriteRaw(std::string_view bytes);

  // Exits terminal modes cleanly, restores cursor/SGR, and emits configured
  // fullscreen exit output (`transcript` or `resume-hint`).
  void Finish(std::string_view resume_hint_session_id = {});

  [[nodiscard]] std::uint64_t full_redraw_count() const noexcept {
    return full_redraw_count_;
  }
  [[nodiscard]] const std::vector<std::string>& last_screen() const noexcept {
    return previous_lines_;
  }

 private:
  void Write(std::string_view text);
  void RenderFullscreen(const FrameInput& frame);
  void RenderRegular(const FrameInput& frame);
  std::string DeleteKittyImagesForIds(const std::set<std::uint32_t>& ids);
  void CollectKittyIds(const std::vector<std::string>& lines,
                       std::set<std::uint32_t>& out) const;
  void AppendKeyboardProtocolTeardown(std::string& out);
  void AppendStatusTeardown(std::string& out);
  void EnableModifyOtherKeysIfNeeded();

  int out_fd_{-1};
  OutputSink custom_sink_{};
  TuiMode mode_{TuiMode::kFullscreen};
  TerminalCapabilities caps_{};
  ScrollbarMode scrollbar_mode_{ScrollbarMode::kAuto};
  FullscreenExitOutput exit_output_{FullscreenExitOutput::kTranscript};
  int wheel_scroll_lines_{0};
  bool copy_on_select_{true};

  int columns_{80};
  int rows_{24};
  int previous_width_{0};
  int previous_height_{0};
  bool started_{false};
  bool force_full_redraw_{false};
  bool kitty_keyboard_pushed_{false};
  bool kitty_keyboard_active_{false};
  bool modify_other_keys_active_{false};
  int pending_keyboard_da_queries_{0};
  ProgramStatusOverride program_status_override_{ProgramStatusOverride::kAuto};
  bool program_status_supported_{false};
  bool program_status_query_pending_{false};
  std::optional<ProgramStatus> last_program_status_{};
  bool terminal_progress_active_{false};
  std::uint64_t full_redraw_count_{0};

  // Differential state.
  std::vector<std::string> previous_lines_{};
  std::set<std::uint32_t> previous_kitty_ids_{};
  int hardware_cursor_row_{0};
  int hardware_cursor_col_{0};

  // Fullscreen viewport & selection state.
  std::vector<std::string> last_transcript_lines_{};
  int last_transcript_height_{0};
  int scroll_top_{0};
  bool follow_end_{true};
  bool last_fullscreen_scrollbar_shown_{false};
  TextSelection selection_{};
};

// Current terminal column count from TIOCGWINSZ, with COLUMNS / 80 fallback.
[[nodiscard]] int TerminalColumns(int fd = 1);

// Current terminal row count from TIOCGWINSZ, with LINES / 24 fallback.
[[nodiscard]] int TerminalRows(int fd = 1);

}  // namespace pike::tui
