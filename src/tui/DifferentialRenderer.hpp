#pragma once

#include "TerminalCapabilities.hpp"
#include "Theme.hpp"
#include "pike/tui/internal/FullscreenViewport.hpp"
#include "pike/tui/internal/TranscriptLayout.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pike::tui {

enum class TuiMode : std::uint8_t { kFullscreen = 0, kRegular };
enum class FullscreenExitOutput : std::uint8_t { kTranscript = 0, kResumeHint };
enum class ExitTranscriptReplay : std::uint8_t { kAllow = 0, kSuppress };

struct CursorPosition {
  bool visible{false};
  int row{0};
  int col{0};
};

struct OverlaySpec {
  std::vector<std::string> lines{};
  int width{0};
  int max_height{0};
  int row{-1};
  int col{-1};
};

struct FrameInput {
  TranscriptLayout transcript{};
  std::vector<std::string> dock_lines{};
  std::optional<OverlaySpec> overlay{};
  CursorPosition dock_cursor{};
  const Theme* theme{nullptr};

  [[nodiscard]] bool FitsQuestion(int width, int rows,
                                  bool in_dock) const noexcept {
    if (in_dock) return static_cast<int>(dock_lines.size()) < rows;
    if (!overlay || overlay->lines.empty() || overlay->width > width)
      return false;
    const auto height = static_cast<int>(overlay->lines.size());
    return height <= rows &&
           (overlay->max_height <= 0 || height <= overlay->max_height);
  }
};

void CompositeOverlay(std::vector<std::string>& screen_lines,
                      const OverlaySpec& overlay, int screen_width,
                      int screen_height, int viewport_start = 0);

// Line-buffered differential terminal renderer supporting Fullscreen and
// Regular modes.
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
  [[nodiscard]] FullscreenViewport& viewport() noexcept { return viewport_; }
  [[nodiscard]] const FullscreenViewport& viewport() const noexcept {
    return viewport_;
  }

  void Start();
  void Suspend();
  void Resume();
  void OnKittyKeyboardProtocolReply(int flags);
  void OnDeviceAttributesReply();
  void SetProgramStatusOverride(ProgramStatusOverride override) noexcept {
    program_status_override_ = override;
  }
  void OnProgramStatusReply();
  void SetProgramStatus(const ProgramStatus& status);
  void SetWindowTitle(std::string_view title);
  void SetTerminalProgress(bool active);
  [[nodiscard]] bool terminal_progress_active() const noexcept {
    return terminal_progress_active_;
  }
  [[nodiscard]] bool kitty_keyboard_active() const noexcept {
    return kitty_keyboard_active_;
  }
  void RenderFrame(FrameInput frame,
                   const TranscriptRenderCallback& render_transcript = {});
  void RequestFullRedraw() { force_full_redraw_ = true; }
  void WriteRaw(std::string_view bytes) { Write(bytes); }
  void Finish(
      std::string_view resume_hint_session_id = {},
      ExitTranscriptReplay transcript_replay = ExitTranscriptReplay::kAllow);

 private:
  void Write(std::string_view text);
  void RenderFullscreen(FrameInput frame);
  void RenderRegular(const FrameInput& frame);
  void AppendTeardownPrelude(std::string& out);
  void EnableModifyOtherKeysIfNeeded();
  void ResetFrameState() noexcept;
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
  bool prev_had_overlay_or_ui_{false};
  bool kitty_keyboard_pushed_{false};
  bool kitty_keyboard_active_{false};
  bool modify_other_keys_active_{false};
  int pending_keyboard_da_queries_{0};
  ProgramStatusOverride program_status_override_{ProgramStatusOverride::kAuto};
  bool program_status_supported_{false};
  bool program_status_query_pending_{false};
  std::optional<ProgramStatus> last_program_status_{};
  bool terminal_progress_active_{false};
  std::vector<std::string> previous_lines_{};
  std::set<std::uint32_t> previous_kitty_ids_{};
  std::unordered_map<std::uint32_t, std::uint64_t> uploaded_kitty_ids_{};
  int hardware_cursor_row_{0};
  int hardware_cursor_col_{0};
  int regular_cache_width_{0};
  std::vector<std::string> regular_raw_transcript_{};
  std::vector<std::string> regular_clipped_transcript_{};
  FullscreenViewport viewport_{};
};

}  // namespace pike::tui
