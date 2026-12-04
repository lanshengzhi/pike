#pragma once

#include "FullscreenViewport.hpp"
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

struct FrameInput {
  std::vector<std::string> transcript_lines{};
  std::vector<std::string> dock_lines{};
  std::optional<OverlaySpec> overlay{};
  // Cursor relative to `dock_lines` (when visible).
  CursorPosition dock_cursor{};
  // Theme used for fullscreen scrollbar, search, and selection highlights.
  const Theme* theme{nullptr};
};

// Composites a floating overlay rectangle onto `screen_lines` (viewport-sized),
// cleanly hiding any Kitty/iTerm2 image placements intersecting the overlay.
void CompositeOverlay(std::vector<std::string>& screen_lines,
                      const OverlaySpec& overlay, int screen_width,
                      int screen_height, int viewport_start = 0);

// Exception-free line-buffered differential terminal renderer supporting both
// Fullscreen Mode (`--tui-mode fullscreen`) and Main-Screen Mode (`--tui-mode
// regular`) per ADR-0004. Owns terminal mode/protocol lifecycle and
// differential line emission while delegating fullscreen viewport state and
// composition to `FullscreenViewport`.
class DifferentialRenderer {
 public:
  using OutputSink = std::function<void(std::string_view)>;
  using TranscriptRenderCallback = FullscreenViewport::TranscriptRenderCallback;

  explicit DifferentialRenderer(OutputSink output_sink,
                                TuiMode mode = TuiMode::kFullscreen);

  void SetMode(TuiMode mode);
  [[nodiscard]] TuiMode mode() const noexcept { return mode_; }

  void SetSize(int columns, int rows);
  [[nodiscard]] int columns() const noexcept { return columns_; }
  [[nodiscard]] int rows() const noexcept { return rows_; }

  void SetCapabilities(const TerminalCapabilities& caps) noexcept {
    caps_ = caps;
  }
  void SetExitOutput(FullscreenExitOutput output) noexcept {
    exit_output_ = output;
  }

  // Fullscreen viewport seam (scroll, scrollbar, selection, search, flash).
  [[nodiscard]] FullscreenViewport& viewport() noexcept { return viewport_; }
  [[nodiscard]] const FullscreenViewport& viewport() const noexcept {
    return viewport_;
  }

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

  [[nodiscard]] bool terminal_progress_active() const noexcept {
    return terminal_progress_active_;
  }
  [[nodiscard]] bool kitty_keyboard_active() const noexcept {
    return kitty_keyboard_active_;
  }

  // Renders one frame using synchronized output (`\x1b[?2026h`..`\x1b[?2026l`)
  // and minimal line-level diffs. When `render_transcript` is supplied, the
  // fullscreen viewport decides scrollbar width so steady-state rendering
  // invokes the callback once.
  void RenderFrame(FrameInput frame,
                   const TranscriptRenderCallback& render_transcript = {});

  // Forces a full clear-and-replay (`\x1b[2J\x1b[H\x1b[3J` in regular mode,
  // full screen repaint in fullscreen mode) on the next RenderFrame().
  void RequestFullRedraw();

  // Writes raw bytes through the renderer's output sink (e.g. OSC 10/11/4
  // queries or OSC 52 clipboard).
  void WriteRaw(std::string_view bytes);

  // Exits terminal modes cleanly, restores cursor/SGR, and emits configured
  // fullscreen exit output (`transcript` or `resume_hint`).
  void Finish(std::string_view resume_hint_session_id = {});

 private:
  void Write(std::string_view text);
  void RenderFullscreen(FrameInput frame);
  void RenderRegular(const FrameInput& frame);
  static std::string DeleteKittyImagesForIds(
      const std::set<std::uint32_t>& ids);
  static void CollectKittyIds(const std::vector<std::string>& lines,
                              std::set<std::uint32_t>& out);
  void AppendKeyboardProtocolTeardown(std::string& out);
  void AppendStatusTeardown(std::string& out);
  void EnableModifyOtherKeysIfNeeded();
  void ResetRegularCache() noexcept;

  OutputSink output_sink_{};
  TuiMode mode_{TuiMode::kFullscreen};
  TerminalCapabilities caps_{};
  FullscreenExitOutput exit_output_{FullscreenExitOutput::kTranscript};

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

  // Differential frame state.
  std::vector<std::string> previous_lines_{};
  std::set<std::uint32_t> previous_kitty_ids_{};
  int hardware_cursor_row_{0};
  int hardware_cursor_col_{0};

  // Cached width-clipped transcript lines for regular mode so unchanged lines
  // skip per-frame VisibleWidth/SliceByColumn scans.
  int regular_cache_width_{0};
  std::vector<std::string> regular_raw_transcript_{};
  std::vector<std::string> regular_clipped_transcript_{};

  FullscreenViewport viewport_{};
};

}  // namespace pike::tui
