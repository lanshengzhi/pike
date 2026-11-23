#include "DifferentialRenderer.hpp"

#include "InlineImage.hpp"
#include "TextLayout.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <set>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

constexpr int kMinimumWidth = 20;
constexpr int kMaximumWidth = 400;
constexpr std::string_view kBeginSync = "\x1b[?2026h";
constexpr std::string_view kEndSync = "\x1b[?2026l";
constexpr std::string_view kSegmentReset = "\x1b[0m\x1b]8;;\x07";
constexpr std::string_view kEnterAltScreen = "\x1b[?1049h";
constexpr std::string_view kExitAltScreen = "\x1b[?1049l";
constexpr std::string_view kDisableAutowrap = "\x1b[?7l";
constexpr std::string_view kEnableAutowrap = "\x1b[?7h";
constexpr std::string_view kEnableMouse = "\x1b[?1000h\x1b[?1002h\x1b[?1006h";
constexpr std::string_view kDisableMouse = "\x1b[?1006l\x1b[?1002l\x1b[?1000l";
constexpr std::string_view kEnablePaste = "\x1b[?2004h";
constexpr std::string_view kDisablePaste = "\x1b[?2004l";
constexpr std::string_view kPushKittyKeyboard = "\x1b[>7u\x1b[?u";
constexpr std::string_view kPopKittyKeyboard = "\x1b[<u";
constexpr std::string_view kDeviceAttributesQuery = "\x1b[c";
constexpr std::string_view kEnableModifyOtherKeys = "\x1b[>4;2m";
constexpr std::string_view kDisableModifyOtherKeys = "\x1b[>4;0m";

int ParsePositiveEnvInt(const char* value) {
  if (value == nullptr || value[0] == '\0') {
    return 0;
  }
  char* end = nullptr;
  const long parsed = std::strtol(value, &end, 10);
  if (end == value || *end != '\0' || parsed <= 0 || parsed > 10000) {
    return 0;
  }
  return static_cast<int>(parsed);
}

std::string MoveCursorVertical(int delta) {
  if (delta < 0) {
    return "\x1b[" + std::to_string(-delta) + "A";
  }
  if (delta > 0) {
    return "\x1b[" + std::to_string(delta) + "B";
  }
  return {};
}

std::string CompositeLine(std::string_view base_line,
                          std::string_view overlay_line, int start_col,
                          int overlay_width, int total_width) {
  if (IsImageLine(base_line)) {
    // Non-overlapping image shares this row with the overlay: keep the image
    // sequence intact and position the overlay slice explicitly by column so
    // the overlay row is never dropped.
    const SlicedSegment overlay = SliceByColumn(overlay_line, 0, overlay_width);
    const int overlay_pad = std::max(0, overlay_width - overlay.width);
    std::string out{base_line};
    out += "\x1b[" + std::to_string(start_col + 1) + "G";
    out += kSegmentReset;
    out += overlay.text;
    out.append(static_cast<std::size_t>(overlay_pad), ' ');
    out += kSegmentReset;
    return out;
  }
  const int after_start = start_col + overlay_width;
  const SlicedSegment before = SliceByColumn(base_line, 0, start_col);
  const SlicedSegment overlay = SliceByColumn(overlay_line, 0, overlay_width);
  const SlicedSegment after =
      SliceByColumn(base_line, after_start, total_width);

  const int before_pad = std::max(0, start_col - before.width);
  const int overlay_pad = std::max(0, overlay_width - overlay.width);
  const int actual_before = std::max(start_col, before.width);
  const int actual_overlay = std::max(overlay_width, overlay.width);
  const int after_target =
      std::max(0, total_width - actual_before - actual_overlay);
  const int after_pad = std::max(0, after_target - after.width);

  std::string out;
  out.reserve(base_line.size() + overlay_line.size() + 64);
  out += before.text;
  out.append(static_cast<std::size_t>(before_pad), ' ');
  out += kSegmentReset;
  out += overlay.text;
  out.append(static_cast<std::size_t>(overlay_pad), ' ');
  out += kSegmentReset;
  out += after.text;
  out.append(static_cast<std::size_t>(after_pad), ' ');

  if (VisibleWidth(out) > total_width) {
    return SliceByColumn(out, 0, total_width).text;
  }
  return out;
}

std::string ApplySelectionHighlight(std::string_view line, int doc_row,
                                    const TextSelection& sel, int max_width,
                                    const Theme* theme) {
  if (!sel.HasRange()) {
    return std::string{line};
  }
  int r0 = sel.anchor_row;
  int c0 = sel.anchor_col;
  int r1 = sel.focus_row;
  int c1 = sel.focus_col;
  if (r0 > r1 || (r0 == r1 && c0 > c1)) {
    std::swap(r0, r1);
    std::swap(c0, c1);
  }
  if (doc_row < r0 || doc_row > r1) {
    return std::string{line};
  }
  const int start_col = (doc_row == r0) ? std::max(0, c0) : 0;
  const int end_col =
      (doc_row == r1) ? std::clamp(c1, start_col, max_width) : max_width;
  if (end_col <= start_col) {
    return std::string{line};
  }
  const SlicedSegment left = SliceByColumn(line, 0, start_col);
  const SlicedSegment mid = SliceByColumn(line, start_col, end_col);
  const SlicedSegment right = SliceByColumn(line, end_col, max_width);
  const std::string plain_mid = StripAnsi(mid.text);
  const std::string highlighted =
      theme != nullptr
          ? theme->Bg(ThemeToken::kSelectedBg, theme->Inverse(plain_mid))
          : ("\x1b[7m" + plain_mid + "\x1b[27m");
  return left.text + highlighted + right.text;
}

}  // namespace

void CompositeOverlay(std::vector<std::string>& screen_lines,
                      const OverlaySpec& overlay, int screen_width,
                      int screen_height, int viewport_start) {
  if (overlay.lines.empty() || screen_width <= 0 || screen_height <= 0) {
    return;
  }
  int ov_width = overlay.width;
  if (ov_width <= 0) {
    for (const std::string& l : overlay.lines) {
      ov_width = std::max(ov_width, VisibleWidth(l));
    }
  }
  ov_width = std::clamp(ov_width, 1, screen_width);
  const int max_h = overlay.max_height > 0
                        ? std::min(overlay.max_height, screen_height)
                        : screen_height;
  const int ov_height =
      std::min(static_cast<int>(overlay.lines.size()), std::max(1, max_h));

  const int start_row =
      overlay.row >= 0
          ? std::clamp(overlay.row, 0, std::max(0, screen_height - ov_height))
          : std::max(0, (screen_height - ov_height) / 2);
  const int start_col =
      overlay.col >= 0
          ? std::clamp(overlay.col, 0, std::max(0, screen_width - ov_width))
          : std::max(0, (screen_width - ov_width) / 2);

  // Clip / hide any inline Kitty or iTerm2 image placements intersecting the
  // overlay rectangle before compositing overlay text lines.
  HideImagesUnderOverlay(screen_lines, start_row, start_col, ov_width,
                         ov_height, viewport_start);

  while (static_cast<int>(screen_lines.size()) <
         viewport_start + start_row + ov_height) {
    screen_lines.emplace_back();
  }

  for (int i = 0; i < ov_height; ++i) {
    const std::size_t idx = static_cast<std::size_t>(viewport_start) +
                            static_cast<std::size_t>(start_row) +
                            static_cast<std::size_t>(i);
    screen_lines[idx] = CompositeLine(
        screen_lines[idx], overlay.lines[static_cast<std::size_t>(i)],
        start_col, ov_width, screen_width);
  }
}

int TerminalColumns(int fd) {
  winsize size{};
  if (::ioctl(fd, TIOCGWINSZ, &size) == 0 && size.ws_col > 0) {
    return std::clamp(static_cast<int>(size.ws_col), kMinimumWidth,
                      kMaximumWidth);
  }
  if (const int parsed = ParsePositiveEnvInt(std::getenv("COLUMNS"));
      parsed > 0) {
    return std::clamp(parsed, kMinimumWidth, kMaximumWidth);
  }
  return 80;
}

int TerminalRows(int fd) {
  winsize size{};
  if (::ioctl(fd, TIOCGWINSZ, &size) == 0 && size.ws_row > 0) {
    return std::clamp(static_cast<int>(size.ws_row), 6, 200);
  }
  if (const int parsed = ParsePositiveEnvInt(std::getenv("LINES"));
      parsed > 0) {
    return std::clamp(parsed, 6, 200);
  }
  return 24;
}

DifferentialRenderer::DifferentialRenderer(int out_fd, TuiMode mode,
                                           OutputSink custom_sink)
    : out_fd_(out_fd), custom_sink_(std::move(custom_sink)), mode_(mode) {}

void DifferentialRenderer::SetMode(TuiMode mode) {
  if (mode_ == mode) {
    return;
  }
  const bool was_started = started_;
  if (was_started) {
    Suspend();
  }
  mode_ = mode;
  previous_lines_.clear();
  previous_kitty_ids_.clear();
  hardware_cursor_row_ = 0;
  hardware_cursor_col_ = 0;
  force_full_redraw_ = true;
  if (was_started) {
    Start();
  }
}

void DifferentialRenderer::SetSize(int columns, int rows) {
  columns = std::clamp(columns, kMinimumWidth, kMaximumWidth);
  rows = std::clamp(rows, 6, 200);
  if (columns == columns_ && rows == rows_) {
    return;
  }
  if (columns != columns_) {
    force_full_redraw_ = true;
  }
  columns_ = columns;
  rows_ = rows;
}

void DifferentialRenderer::Write(std::string_view text) {
  if (text.empty()) {
    return;
  }
  if (custom_sink_) {
    custom_sink_(text);
    return;
  }
  if (out_fd_ < 0) {
    return;
  }
  std::size_t written = 0;
  while (written < text.size()) {
    const ssize_t chunk =
        ::write(out_fd_, text.data() + written, text.size() - written);
    if (chunk < 0) {
      if (errno == EINTR) continue;
      return;
    }
    written += static_cast<std::size_t>(chunk);
  }
}

void DifferentialRenderer::WriteRaw(std::string_view bytes) { Write(bytes); }

void DifferentialRenderer::Start() {
  if (started_) {
    return;
  }
  started_ = true;
  kitty_keyboard_pushed_ = true;
  ++pending_keyboard_da_queries_;
  program_status_supported_ =
      (program_status_override_ == ProgramStatusOverride::kForceEnable);
  program_status_query_pending_ =
      (program_status_override_ == ProgramStatusOverride::kAuto);
  std::string seq;
  if (mode_ == TuiMode::kFullscreen) {
    seq += kEnterAltScreen;
    seq += kDisableAutowrap;
    seq += kEnableMouse;
    seq += kEnablePaste;
    seq += kPushKittyKeyboard;
    if (program_status_query_pending_) {
      seq += kProgramStatusQuery;
    }
    seq += kDeviceAttributesQuery;
    seq += "\x1b[2J\x1b[H";
  } else {
    seq += kEnablePaste;
    seq += kPushKittyKeyboard;
    if (program_status_query_pending_) {
      seq += kProgramStatusQuery;
    }
    seq += kDeviceAttributesQuery;
  }
  if (program_status_supported_ && last_program_status_.has_value()) {
    seq += FormatProgramStatus(*last_program_status_);
  }
  Write(seq);
}

void DifferentialRenderer::Suspend() {
  if (!started_) {
    return;
  }
  started_ = false;
  std::string seq;
  if (!previous_kitty_ids_.empty()) {
    seq += DeleteKittyImagesForIds(previous_kitty_ids_);
  }
  AppendStatusTeardown(seq);
  seq += kDisablePaste;
  AppendKeyboardProtocolTeardown(seq);
  if (mode_ == TuiMode::kFullscreen) {
    seq += kDisableMouse;
    seq += kEnableAutowrap;
    seq += "\x1b[?25h\x1b[0m";
    seq += kExitAltScreen;
  } else {
    seq += "\x1b[?25h\x1b[0m\r\n";
  }
  Write(seq);
}

void DifferentialRenderer::Resume() {
  previous_lines_.clear();
  previous_kitty_ids_.clear();
  hardware_cursor_row_ = 0;
  hardware_cursor_col_ = 0;
  force_full_redraw_ = true;
  Start();
}

void DifferentialRenderer::AppendKeyboardProtocolTeardown(std::string& out) {
  if (kitty_keyboard_pushed_ || kitty_keyboard_active_) {
    out += kPopKittyKeyboard;
  }
  if (modify_other_keys_active_) {
    out += kDisableModifyOtherKeys;
  }
  kitty_keyboard_pushed_ = false;
  kitty_keyboard_active_ = false;
  modify_other_keys_active_ = false;
  pending_keyboard_da_queries_ = 0;
}

void DifferentialRenderer::AppendStatusTeardown(std::string& out) {
  if (terminal_progress_active_) {
    out += FormatTerminalProgress(false);
    terminal_progress_active_ = false;
  }
  if (program_status_supported_ && last_program_status_.has_value()) {
    out +=
        FormatProgramStatus(ProgramStatus{.state = ProgramStatusState::kClear});
  }
  program_status_supported_ = false;
  program_status_query_pending_ = false;
}

void DifferentialRenderer::EnableModifyOtherKeysIfNeeded() {
  if (!kitty_keyboard_active_ && !modify_other_keys_active_) {
    Write(kEnableModifyOtherKeys);
    modify_other_keys_active_ = true;
  }
}

void DifferentialRenderer::OnKittyKeyboardProtocolReply(int flags) {
  if (flags != 0) {
    if (modify_other_keys_active_) {
      Write(kDisableModifyOtherKeys);
      modify_other_keys_active_ = false;
    }
    kitty_keyboard_active_ = true;
    return;
  }
  EnableModifyOtherKeysIfNeeded();
}

void DifferentialRenderer::OnDeviceAttributesReply() {
  if (pending_keyboard_da_queries_ == 0) {
    return;
  }
  --pending_keyboard_da_queries_;
  if (pending_keyboard_da_queries_ == 0) {
    program_status_query_pending_ = false;
  }
  EnableModifyOtherKeysIfNeeded();
}

void DifferentialRenderer::OnProgramStatusReply() {
  if (!program_status_query_pending_) {
    return;
  }
  program_status_query_pending_ = false;
  program_status_supported_ = true;
  if (last_program_status_.has_value()) {
    Write(FormatProgramStatus(*last_program_status_));
  }
}

void DifferentialRenderer::SetProgramStatus(const ProgramStatus& status) {
  if (status.state == ProgramStatusState::kClear) {
    last_program_status_.reset();
  } else {
    last_program_status_ = status;
  }
  if (program_status_supported_) {
    Write(FormatProgramStatus(status));
  }
}

void DifferentialRenderer::SetWindowTitle(std::string_view title) {
  Write(FormatWindowTitle(title));
}

void DifferentialRenderer::SetTerminalProgress(bool active) {
  terminal_progress_active_ = active;
  Write(FormatTerminalProgress(active));
}

void DifferentialRenderer::RequestFullRedraw() { force_full_redraw_ = true; }

void DifferentialRenderer::ScrollBy(int delta_lines) {
  if (mode_ != TuiMode::kFullscreen) {
    return;
  }
  const int total = static_cast<int>(last_transcript_lines_.size());
  const int max_top = std::max(0, total - std::max(1, last_transcript_height_));
  scroll_top_ = std::clamp(scroll_top_ + delta_lines, 0, max_top);
  follow_end_ = (scroll_top_ >= max_top);
}

void DifferentialRenderer::ScrollPage(int direction) {
  const int step = std::max(1, last_transcript_height_ - 2);
  ScrollBy(direction * step);
}

void DifferentialRenderer::ScrollToTop() {
  if (mode_ != TuiMode::kFullscreen) return;
  scroll_top_ = 0;
  follow_end_ = (static_cast<int>(last_transcript_lines_.size()) <=
                 std::max(1, last_transcript_height_));
}

void DifferentialRenderer::ScrollToBottom() {
  if (mode_ != TuiMode::kFullscreen) return;
  const int total = static_cast<int>(last_transcript_lines_.size());
  scroll_top_ = std::max(0, total - std::max(1, last_transcript_height_));
  follow_end_ = true;
}

void DifferentialRenderer::BeginSelection(int screen_x, int screen_y) {
  if (mode_ != TuiMode::kFullscreen || screen_y < 0 ||
      screen_y >= last_transcript_height_) {
    selection_.active = false;
    return;
  }
  const int doc_row = scroll_top_ + screen_y;
  selection_ = TextSelection{
      .active = true,
      .anchor_row = doc_row,
      .anchor_col = std::max(0, screen_x),
      .focus_row = doc_row,
      .focus_col = std::max(0, screen_x),
  };
}

void DifferentialRenderer::UpdateSelection(int screen_x, int screen_y) {
  if (!selection_.active) {
    return;
  }
  const int clamped_y =
      std::clamp(screen_y, 0, std::max(0, last_transcript_height_ - 1));
  selection_.focus_row = scroll_top_ + clamped_y;
  selection_.focus_col = std::max(0, screen_x);
}

std::optional<std::string> DifferentialRenderer::FinishSelection() {
  if (!selection_.HasRange()) {
    selection_.active = false;
    return std::nullopt;
  }
  std::optional<std::string> text = SelectedText();
  return text;
}

void DifferentialRenderer::ClearSelection() { selection_.active = false; }

std::optional<std::string> DifferentialRenderer::SelectedText() const {
  if (!selection_.HasRange() || last_transcript_lines_.empty()) {
    return std::nullopt;
  }
  int r0 = selection_.anchor_row;
  int c0 = selection_.anchor_col;
  int r1 = selection_.focus_row;
  int c1 = selection_.focus_col;
  if (r0 > r1 || (r0 == r1 && c0 > c1)) {
    std::swap(r0, r1);
    std::swap(c0, c1);
  }
  const int total = static_cast<int>(last_transcript_lines_.size());
  r0 = std::clamp(r0, 0, total - 1);
  r1 = std::clamp(r1, 0, total - 1);

  std::string out;
  for (int r = r0; r <= r1; ++r) {
    if (r > r0) out.push_back('\n');
    const std::string& raw =
        last_transcript_lines_[static_cast<std::size_t>(r)];
    const int start_col = (r == r0) ? std::max(0, c0) : 0;
    const int end_col = (r == r1) ? std::max(start_col, c1)
                                  : std::max(columns_, VisibleWidth(raw));
    std::string piece = StripAnsi(SliceByColumn(raw, start_col, end_col).text);
    while (!piece.empty() && piece.back() == ' ') {
      piece.pop_back();
    }
    out += piece;
  }
  if (out.empty()) {
    return std::nullopt;
  }
  return out;
}

std::string DifferentialRenderer::DeleteKittyImagesForIds(
    const std::set<std::uint32_t>& ids) {
  std::string out;
  for (const std::uint32_t id : ids) {
    out += DeleteKittyImage(id);
  }
  return out;
}

void DifferentialRenderer::CollectKittyIds(
    const std::vector<std::string>& lines, std::set<std::uint32_t>& out) const {
  out.clear();
  for (const std::string& l : lines) {
    for (const std::uint32_t id : ExtractKittyImageIds(l)) {
      out.insert(id);
    }
  }
}

void DifferentialRenderer::RenderFrame(const FrameInput& frame) {
  if (!started_) {
    Start();
  }
  if (mode_ == TuiMode::kFullscreen) {
    RenderFullscreen(frame);
  } else {
    RenderRegular(frame);
  }
}

void DifferentialRenderer::RenderFrame(
    FrameInput frame, const TranscriptRenderCallback& render_transcript) {
  if (!started_) {
    Start();
  }
  if (!render_transcript) {
    RenderFrame(frame);
    return;
  }
  if (mode_ == TuiMode::kRegular) {
    const int regular_w = std::max(1, columns_ - 1);
    frame.transcript_lines = render_transcript(regular_w);
    RenderRegular(frame);
    return;
  }

  const int width = columns_;
  const int height = rows_;
  const int dock_h = std::min(static_cast<int>(frame.dock_lines.size()),
                              std::max(1, height - 1));
  const int transcript_h = std::max(0, height - dock_h);

  if (scrollbar_mode_ == ScrollbarMode::kAlways) {
    frame.transcript_lines = render_transcript(std::max(1, width - 1));
  } else if (scrollbar_mode_ == ScrollbarMode::kNever || width <= 1) {
    frame.transcript_lines = render_transcript(width);
  } else {
    // Predict scrollbar presence from the previous frame so steady-state
    // rendering calls `render_transcript` once and hits its width cache.
    const bool predicted_sb = last_fullscreen_scrollbar_shown_;
    const int guessed_w = predicted_sb ? (width - 1) : width;
    frame.transcript_lines = render_transcript(guessed_w);
    const bool need_sb =
        transcript_h > 0 &&
        static_cast<int>(frame.transcript_lines.size()) > transcript_h;
    if (need_sb != predicted_sb) {
      frame.transcript_lines = render_transcript(need_sb ? (width - 1) : width);
    }
  }
  RenderFullscreen(frame);
}

namespace {

struct ScrollbarThumb {
  int top{0};
  int height{0};
};

ScrollbarThumb ComputeScrollbarThumb(int transcript_h, int total_transcript,
                                     int scroll_top, int max_top) {
  ScrollbarThumb thumb{.top = 0, .height = transcript_h};
  if (total_transcript <= transcript_h || transcript_h <= 0 || max_top <= 0) {
    return thumb;
  }
  thumb.height = std::max(
      1, static_cast<int>(
             std::lround((static_cast<double>(transcript_h) * transcript_h) /
                         static_cast<double>(total_transcript))));
  const int track_range = std::max(1, transcript_h - thumb.height);
  thumb.top = static_cast<int>(std::lround(
      (static_cast<double>(scroll_top) / static_cast<double>(max_top)) *
      static_cast<double>(track_range)));
  return thumb;
}

std::string FormatScrollbarCell(const Theme* theme, bool on_thumb) {
  const char* glyph = on_thumb ? "┃" : "│";
  if (theme == nullptr) {
    return glyph;
  }
  return theme->Fg(
      on_thumb ? ThemeToken::kScrollbarThumb : ThemeToken::kScrollbarTrack,
      glyph);
}

void AppendClippedRegularLines(const std::vector<std::string>& src, int width,
                               std::vector<std::string>& dst) {
  for (const std::string& l : src) {
    if (!IsImageLine(l) && VisibleWidth(l) > width) {
      dst.push_back(SliceByColumn(l, 0, width).text + "\x1b[0m");
    } else if (!IsImageLine(l) && !l.empty()) {
      dst.push_back(l + "\x1b[0m");
    } else {
      dst.push_back(l);
    }
  }
}

std::string DeleteRemovedKittyIds(const std::set<std::uint32_t>& prev_ids,
                                  const std::set<std::uint32_t>& next_ids) {
  std::set<std::uint32_t> removed;
  for (const std::uint32_t id : prev_ids) {
    if (!next_ids.contains(id)) {
      removed.insert(id);
    }
  }
  std::string out;
  for (const std::uint32_t id : removed) {
    out += DeleteKittyImage(id);
  }
  return out;
}

int FindFirstChangedLine(const std::vector<std::string>& prev,
                         const std::vector<std::string>& next) {
  const int prev_count = static_cast<int>(prev.size());
  const int next_count = static_cast<int>(next.size());
  const int common = std::min(prev_count, next_count);
  for (int i = 0; i < common; ++i) {
    if (prev[static_cast<std::size_t>(i)] !=
        next[static_cast<std::size_t>(i)]) {
      return i;
    }
  }
  return prev_count != next_count ? common : -1;
}

void EmitRegularPartialDiff(const std::vector<std::string>& new_lines,
                            int prev_count, int first_changed,
                            int& hardware_cursor_row, std::string& out) {
  const int next_count = static_cast<int>(new_lines.size());
  out += '\r';
  out += MoveCursorVertical(first_changed - hardware_cursor_row);
  const int max_rows = std::max(prev_count, next_count);
  for (int i = first_changed; i < max_rows; ++i) {
    if (i > first_changed) {
      out += "\r\n";
    }
    out += "\r\x1b[2K";
    if (i < next_count) {
      out += new_lines[static_cast<std::size_t>(i)];
    }
  }
  hardware_cursor_row = max_rows - 1;
}

}  // namespace

void DifferentialRenderer::RenderFullscreen(const FrameInput& frame) {
  const int width = columns_;
  const int height = rows_;
  const bool size_changed =
      (previous_width_ != width || previous_height_ != height);
  const bool full =
      force_full_redraw_ || size_changed || previous_lines_.empty();
  force_full_redraw_ = false;

  last_transcript_lines_ = frame.transcript_lines;
  const int dock_h = std::min(static_cast<int>(frame.dock_lines.size()),
                              std::max(1, height - 1));
  const int transcript_h = std::max(0, height - dock_h);
  last_transcript_height_ = transcript_h;

  const int total_transcript = static_cast<int>(last_transcript_lines_.size());
  const int max_top = std::max(0, total_transcript - transcript_h);
  if (follow_end_) {
    scroll_top_ = max_top;
  } else {
    scroll_top_ = std::clamp(scroll_top_, 0, max_top);
    follow_end_ = (scroll_top_ >= max_top);
  }

  const bool show_scrollbar =
      transcript_h > 0 && (scrollbar_mode_ == ScrollbarMode::kAlways ||
                           (scrollbar_mode_ == ScrollbarMode::kAuto &&
                            total_transcript > transcript_h));
  last_fullscreen_scrollbar_shown_ = show_scrollbar;
  const int content_width = show_scrollbar ? std::max(1, width - 1) : width;
  const ScrollbarThumb thumb =
      show_scrollbar ? ComputeScrollbarThumb(transcript_h, total_transcript,
                                             scroll_top_, max_top)
                     : ScrollbarThumb{};

  std::vector<std::string> screen;
  screen.reserve(static_cast<std::size_t>(height));
  for (int y = 0; y < transcript_h; ++y) {
    const int doc_row = scroll_top_ + y;
    std::string line;
    if (doc_row < total_transcript) {
      line = last_transcript_lines_[static_cast<std::size_t>(doc_row)];
      if (!IsImageLine(line)) {
        line = ApplySelectionHighlight(line, doc_row, selection_, content_width,
                                       frame.theme);
        if (VisibleWidth(line) > content_width) {
          line = SliceByColumn(line, 0, content_width).text;
        }
      }
    }
    if (show_scrollbar && !IsImageLine(line)) {
      const bool on_thumb = (y >= thumb.top && y < thumb.top + thumb.height);
      line = PadToWidth(line, content_width) +
             FormatScrollbarCell(frame.theme, on_thumb);
    }
    screen.push_back(std::move(line));
  }

  const int dock_start =
      std::max(0, static_cast<int>(frame.dock_lines.size()) - dock_h);
  for (int y = 0; y < dock_h; ++y) {
    const std::size_t dock_idx =
        static_cast<std::size_t>(dock_start) + static_cast<std::size_t>(y);
    std::string line = frame.dock_lines[dock_idx];
    if (!IsImageLine(line) && VisibleWidth(line) > width) {
      line = SliceByColumn(line, 0, width).text;
    }
    screen.push_back(std::move(line));
  }

  if (frame.overlay.has_value()) {
    CompositeOverlay(screen, *frame.overlay, width, height, 0);
  }
  screen.resize(static_cast<std::size_t>(height));
  for (std::string& line : screen) {
    if (!IsImageLine(line) && !line.empty()) {
      line += "\x1b[0m";
    }
  }

  std::set<std::uint32_t> next_kitty_ids;
  CollectKittyIds(screen, next_kitty_ids);

  std::string out;
  out.reserve(static_cast<std::size_t>(width) *
                  static_cast<std::size_t>(height) * 2 +
              256);
  out += kBeginSync;
  out += DeleteRemovedKittyIds(previous_kitty_ids_, next_kitty_ids);

  if (full) {
    ++full_redraw_count_;
    out += "\x1b[2J\x1b[H";
  }

  for (int y = 0; y < height; ++y) {
    const std::size_t idx = static_cast<std::size_t>(y);
    if (!full && idx < previous_lines_.size() &&
        screen[idx] == previous_lines_[idx]) {
      continue;
    }
    out += "\x1b[" + std::to_string(y + 1) + ";1H\x1b[2K";
    out += screen[idx];
  }

  const bool show_hw_cursor = caps_.hardware_cursor &&
                              frame.dock_cursor.visible &&
                              !frame.overlay.has_value();
  if (show_hw_cursor) {
    const int cy = std::clamp(transcript_h + frame.dock_cursor.row - dock_start,
                              0, height - 1);
    const int cx = std::clamp(frame.dock_cursor.col, 0, width - 1);
    out +=
        "\x1b[" + std::to_string(cy + 1) + ";" + std::to_string(cx + 1) + "H";
    out += "\x1b[?25h";
    hardware_cursor_row_ = cy;
    hardware_cursor_col_ = cx;
  } else {
    out += "\x1b[?25l";
  }

  out += kEndSync;
  Write(out);

  previous_lines_ = std::move(screen);
  previous_kitty_ids_ = std::move(next_kitty_ids);
  previous_width_ = width;
  previous_height_ = height;
}

void DifferentialRenderer::RenderRegular(const FrameInput& frame) {
  const int width = std::max(1, columns_ - 1);
  const int height = rows_;
  const bool width_changed = previous_width_ != 0 && previous_width_ != width;

  std::vector<std::string> new_lines;
  new_lines.reserve(frame.transcript_lines.size() + frame.dock_lines.size() +
                    1);
  AppendClippedRegularLines(frame.transcript_lines, width, new_lines);
  const int dock_offset = static_cast<int>(new_lines.size());
  AppendClippedRegularLines(frame.dock_lines, width, new_lines);
  if (new_lines.empty()) {
    new_lines.emplace_back();
  }

  if (frame.overlay.has_value()) {
    const int viewport_start =
        std::max(0, static_cast<int>(new_lines.size()) - height);
    CompositeOverlay(new_lines, *frame.overlay, width, height, viewport_start);
  }

  std::set<std::uint32_t> next_kitty_ids;
  CollectKittyIds(new_lines, next_kitty_ids);

  const int prev_count = static_cast<int>(previous_lines_.size());
  const int next_count = static_cast<int>(new_lines.size());
  const int first_changed = FindFirstChangedLine(previous_lines_, new_lines);

  const int prev_viewport_top = std::max(0, prev_count - height);
  const bool change_above_viewport =
      (first_changed >= 0 && first_changed < prev_viewport_top);
  const bool shrink_clear = caps_.clear_on_shrink && next_count < prev_count;
  const bool need_clear_replay = force_full_redraw_ || width_changed ||
                                 change_above_viewport || shrink_clear;
  const bool first_render = previous_lines_.empty();
  force_full_redraw_ = false;

  const bool dock_focused =
      frame.dock_cursor.visible && !frame.overlay.has_value();
  const bool show_hw_cursor = caps_.hardware_cursor && dock_focused;
  const int target_cursor_row =
      dock_focused
          ? std::clamp(dock_offset + frame.dock_cursor.row, 0, next_count - 1)
          : (next_count - 1);
  const int target_cursor_col =
      dock_focused ? std::clamp(frame.dock_cursor.col, 0, width - 1) : 0;

  std::string out;
  out.reserve(static_cast<std::size_t>(width) * 16 + 256);
  out += kBeginSync;

  if (first_render || need_clear_replay) {
    ++full_redraw_count_;
    if (need_clear_replay) {
      out += DeleteKittyImagesForIds(previous_kitty_ids_);
      out += "\x1b[2J\x1b[H\x1b[3J";
    }
    for (int i = 0; i < next_count; ++i) {
      if (i > 0) out += "\r\n";
      out += new_lines[static_cast<std::size_t>(i)];
    }
    hardware_cursor_row_ = next_count - 1;
  } else if (first_changed >= 0) {
    out += DeleteRemovedKittyIds(previous_kitty_ids_, next_kitty_ids);
    EmitRegularPartialDiff(new_lines, prev_count, first_changed,
                           hardware_cursor_row_, out);
  }

  out += '\r';
  out += MoveCursorVertical(target_cursor_row - hardware_cursor_row_);
  if (target_cursor_col > 0) {
    out += "\x1b[" + std::to_string(target_cursor_col) + "C";
  }
  out += show_hw_cursor ? "\x1b[?25h" : "\x1b[?25l";
  out += kEndSync;
  Write(out);

  hardware_cursor_row_ = target_cursor_row;
  hardware_cursor_col_ = target_cursor_col;
  previous_lines_ = std::move(new_lines);
  previous_kitty_ids_ = std::move(next_kitty_ids);
  previous_width_ = width;
  previous_height_ = height;
}

void DifferentialRenderer::Finish(std::string_view resume_hint_session_id) {
  std::string out;
  if (!previous_kitty_ids_.empty()) {
    out += DeleteKittyImagesForIds(previous_kitty_ids_);
  }
  AppendStatusTeardown(out);
  out += kDisablePaste;
  AppendKeyboardProtocolTeardown(out);
  if (mode_ == TuiMode::kFullscreen) {
    out += kDisableMouse;
    out += kEnableAutowrap;
    out += "\x1b[?25h\x1b[0m";
    out += kExitAltScreen;
    if (exit_output_ == FullscreenExitOutput::kTranscript) {
      for (const std::string& line : last_transcript_lines_) {
        out += line;
        out += "\x1b[0m\r\n";
      }
    } else if (!resume_hint_session_id.empty()) {
      out += "Resume this session with: pike --session ";
      out.append(resume_hint_session_id);
      out += "\r\n";
    }
  } else {
    if (!previous_lines_.empty()) {
      const int bottom = static_cast<int>(previous_lines_.size()) - 1;
      out += MoveCursorVertical(bottom - hardware_cursor_row_);
    }
    out += "\x1b[?25h\x1b[0m\r\n";
  }
  started_ = false;
  previous_lines_.clear();
  previous_kitty_ids_.clear();
  Write(out);
}

}  // namespace pike::tui
