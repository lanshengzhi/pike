#include "DifferentialRenderer.hpp"

#include "InlineImage.hpp"
#include "TextLayout.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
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
// Flags 5 = 1 (disambiguate escape codes) | 4 (report alternate keys).
// Omit bit 1 (2 = report event types): Pike discards all key-release events,
// and enabling release reporting floods shells with `;1:3u` on every keyup if
// an SSH connection drops before teardown reaches the local terminal.
constexpr std::string_view kPushKittyKeyboard = "\x1b[>5u\x1b[?u";
constexpr std::string_view kPopKittyKeyboard = "\x1b[<u";
constexpr std::string_view kDeviceAttributesQuery = "\x1b[c";
constexpr std::string_view kEnableModifyOtherKeys = "\x1b[>4;2m";
constexpr std::string_view kDisableModifyOtherKeys = "\x1b[>4;0m";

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

std::string ClipRegularLine(std::string_view l, int width) {
  if (!IsImageLine(l) && VisibleWidth(l) > width) {
    return SliceByColumn(l, 0, width).text + "\x1b[0m";
  }
  if (!IsImageLine(l) && !l.empty()) {
    std::string out;
    out.reserve(l.size() + 4);
    out.append(l);
    out += "\x1b[0m";
    return out;
  }
  return std::string{l};
}

void AppendClippedRegularLines(const std::vector<std::string>& src, int width,
                               std::vector<std::string>& dst) {
  for (const std::string& l : src) {
    dst.push_back(ClipRegularLine(l, width));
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

struct ChangedLineRange {
  int first{-1};
  int last{-1};
};

ChangedLineRange FindChangedLineRange(const std::vector<std::string>& prev,
                                      const std::vector<std::string>& next,
                                      int start_row) {
  const int prev_count = static_cast<int>(prev.size());
  const int next_count = static_cast<int>(next.size());
  const int max_rows = std::max(prev_count, next_count);
  const int begin = std::clamp(start_row, 0, max_rows);

  ChangedLineRange range;
  for (int i = begin; i < max_rows; ++i) {
    const bool same =
        i < prev_count && i < next_count &&
        prev[static_cast<std::size_t>(i)] == next[static_cast<std::size_t>(i)];
    if (!same) {
      if (range.first < 0) {
        range.first = i;
      }
      range.last = i;
    }
  }
  return range;
}

void EmitRegularPartialDiff(const std::vector<std::string>& prev_lines,
                            const std::vector<std::string>& new_lines,
                            const ChangedLineRange& range,
                            int& hardware_cursor_row, std::string& out) {
  const int prev_count = static_cast<int>(prev_lines.size());
  const int next_count = static_cast<int>(new_lines.size());
  for (int i = range.first; i <= range.last; ++i) {
    if (i < prev_count && i < next_count &&
        prev_lines[static_cast<std::size_t>(i)] ==
            new_lines[static_cast<std::size_t>(i)]) {
      continue;
    }
    if (i < prev_count) {
      const int delta = i - hardware_cursor_row;
      if (delta == 1) {
        out += "\r\n";
      } else {
        out += '\r';
        out += MoveCursorVertical(delta);
      }
    } else {
      // Rows >= prev_count extend below the previous bottom line and require
      // `\r\n` from the bottom-most existing row to scroll the primary screen.
      if (hardware_cursor_row < prev_count - 1) {
        out += '\r';
        out += MoveCursorVertical((prev_count - 1) - hardware_cursor_row);
        hardware_cursor_row = prev_count - 1;
      }
      while (hardware_cursor_row < i) {
        out += "\r\n";
        ++hardware_cursor_row;
      }
    }
    out += "\r\x1b[2K";
    if (i < next_count) {
      out += new_lines[static_cast<std::size_t>(i)];
    }
    hardware_cursor_row = i;
  }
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

DifferentialRenderer::DifferentialRenderer(OutputSink output_sink, TuiMode mode)
    : output_sink_(std::move(output_sink)), mode_(mode) {
  viewport_.SetEnabled(mode_ == TuiMode::kFullscreen);
  viewport_.SetWidth(columns_);
}

void DifferentialRenderer::SetMode(TuiMode mode) {
  if (mode_ == mode) {
    return;
  }
  const bool was_started = started_;
  if (was_started) {
    Suspend();
  }
  mode_ = mode;
  viewport_.SetEnabled(mode_ == TuiMode::kFullscreen);
  previous_lines_.clear();
  previous_kitty_ids_.clear();
  ResetRegularCache();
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
  viewport_.SetWidth(columns_);
}

void DifferentialRenderer::Write(std::string_view text) {
  if (text.empty() || !output_sink_) {
    return;
  }
  output_sink_(text);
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

void DifferentialRenderer::ResetRegularCache() noexcept {
  regular_cache_width_ = 0;
  regular_raw_transcript_.clear();
  regular_clipped_transcript_.clear();
}

void DifferentialRenderer::Resume() {
  previous_lines_.clear();
  previous_kitty_ids_.clear();
  ResetRegularCache();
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

std::string DifferentialRenderer::DeleteKittyImagesForIds(
    const std::set<std::uint32_t>& ids) {
  std::string out;
  for (const std::uint32_t id : ids) {
    out += DeleteKittyImage(id);
  }
  return out;
}

void DifferentialRenderer::CollectKittyIds(
    const std::vector<std::string>& lines, std::set<std::uint32_t>& out) {
  out.clear();
  for (const std::string& l : lines) {
    if (l.find("\x1b_G") == std::string::npos) {
      continue;
    }
    for (const std::uint32_t id : ExtractKittyImageIds(l)) {
      out.insert(id);
    }
  }
}

void DifferentialRenderer::RenderFrame(
    FrameInput frame, const TranscriptRenderCallback& render_transcript) {
  if (!started_) {
    Start();
  }
  if (mode_ == TuiMode::kRegular) {
    if (render_transcript) {
      const int regular_w = std::max(1, columns_ - 1);
      frame.transcript_lines = render_transcript(regular_w);
    }
    RenderRegular(frame);
    return;
  }

  if (render_transcript) {
    const int dock_h = std::min(static_cast<int>(frame.dock_lines.size()),
                                std::max(1, rows_ - 1));
    const int transcript_h = std::max(0, rows_ - dock_h);
    frame.transcript_lines = viewport_.RenderTranscriptLines(
        columns_, transcript_h, render_transcript);
  }
  RenderFullscreen(std::move(frame));
}

void DifferentialRenderer::RenderFullscreen(FrameInput frame) {
  const int width = columns_;
  const int height = rows_;
  const bool size_changed =
      (previous_width_ != width || previous_height_ != height);
  const bool full =
      force_full_redraw_ || size_changed || previous_lines_.empty();
  force_full_redraw_ = false;

  const int dock_h = std::min(static_cast<int>(frame.dock_lines.size()),
                              std::max(1, height - 1));
  const int transcript_h = std::max(0, height - dock_h);

  std::vector<std::string> screen;
  screen.reserve(static_cast<std::size_t>(height));
  const int content_width =
      viewport_.ComposeTranscript(std::move(frame.transcript_lines), width,
                                  transcript_h, frame.theme, screen);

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
  viewport_.CompositeOverlays(screen, width, height, transcript_h,
                              content_width, frame.overlay.has_value());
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

  const bool show_hw_cursor =
      caps_.hardware_cursor && frame.dock_cursor.visible &&
      !frame.overlay.has_value() && !viewport_.search_active();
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

  if (regular_cache_width_ != width) {
    ResetRegularCache();
    regular_cache_width_ = width;
  }

  const std::size_t transcript_count = frame.transcript_lines.size();
  const std::size_t old_cache_count = regular_raw_transcript_.size();
  regular_raw_transcript_.resize(transcript_count);
  regular_clipped_transcript_.resize(transcript_count);
  for (std::size_t i = 0; i < transcript_count; ++i) {
    const std::string& raw = frame.transcript_lines[i];
    if (i < old_cache_count && regular_raw_transcript_[i] == raw) {
      continue;
    }
    regular_raw_transcript_[i] = raw;
    regular_clipped_transcript_[i] = ClipRegularLine(raw, width);
  }

  std::vector<std::string> new_lines;
  new_lines.reserve(transcript_count + frame.dock_lines.size() + 1);
  new_lines.insert(new_lines.end(), regular_clipped_transcript_.begin(),
                   regular_clipped_transcript_.end());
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
  const int prev_viewport_top = std::max(0, prev_count - height);
  const bool shrink_clear = caps_.clear_on_shrink && next_count < prev_count;
  const bool need_clear_replay =
      force_full_redraw_ || width_changed || shrink_clear;
  const bool first_render = previous_lines_.empty();
  force_full_redraw_ = false;

  // Incremental updates treat lines above `prev_viewport_top` as an immutable
  // scrollback frontier so streaming Markdown reflows never wipe native
  // scrollback; explicit structural transitions still set `force_full_redraw_`.
  const ChangedLineRange changed_range =
      (first_render || need_clear_replay)
          ? ChangedLineRange{}
          : FindChangedLineRange(previous_lines_, new_lines, prev_viewport_top);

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
    if (need_clear_replay) {
      out += DeleteKittyImagesForIds(previous_kitty_ids_);
      out += "\x1b[2J\x1b[H\x1b[3J";
    }
    for (int i = 0; i < next_count; ++i) {
      if (i > 0) {
        out += "\r\n";
      }
      out += new_lines[static_cast<std::size_t>(i)];
    }
    hardware_cursor_row_ = next_count - 1;
  } else if (changed_range.first >= 0) {
    out += DeleteRemovedKittyIds(previous_kitty_ids_, next_kitty_ids);
    EmitRegularPartialDiff(previous_lines_, new_lines, changed_range,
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
      for (const std::string& line : viewport_.transcript_lines()) {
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
  ResetRegularCache();
  Write(out);
}

}  // namespace pike::tui
