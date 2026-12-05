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
// Flags 5 = disambiguate (1) | alternate keys (4); omit event types (2).
constexpr std::string_view kPushKittyKeyboard = "\x1b[>5u\x1b[?u";
constexpr std::string_view kPopKittyKeyboard = "\x1b[<u";
constexpr std::string_view kDeviceAttributesQuery = "\x1b[c";
constexpr std::string_view kEnableModifyOtherKeys = "\x1b[>4;2m";
constexpr std::string_view kDisableModifyOtherKeys = "\x1b[>4;0m";

std::string MoveCursorVertical(int delta) {
  if (delta < 0) return "\x1b[" + std::to_string(-delta) + "A";
  if (delta > 0) return "\x1b[" + std::to_string(delta) + "B";
  return {};
}

std::string CompositeLine(std::string_view base, std::string_view overlay_line,
                          int start_col, int ov_w, int total_w) {
  const SlicedSegment ov = SliceByColumn(overlay_line, 0, ov_w);
  const int ov_pad = std::max(0, ov_w - ov.width);
  if (IsImageLine(base)) {
    std::string out{base};
    out += "\x1b[" + std::to_string(start_col + 1) + "G";
    out += kSegmentReset;
    out += ov.text;
    out.append(static_cast<std::size_t>(ov_pad), ' ');
    out += kSegmentReset;
    return out;
  }
  const SlicedSegment before = SliceByColumn(base, 0, start_col);
  const SlicedSegment after = SliceByColumn(base, start_col + ov_w, total_w);
  const int after_target =
      std::max(0, total_w - std::max(start_col, before.width) -
                      std::max(ov_w, ov.width));
  std::string out;
  out.reserve(base.size() + overlay_line.size() + 64);
  out += before.text;
  out.append(static_cast<std::size_t>(std::max(0, start_col - before.width)),
             ' ');
  out += kSegmentReset;
  out += ov.text;
  out.append(static_cast<std::size_t>(ov_pad), ' ');
  out += kSegmentReset;
  out += after.text;
  out.append(static_cast<std::size_t>(std::max(0, after_target - after.width)),
             ' ');
  return VisibleWidth(out) > total_w ? SliceByColumn(out, 0, total_w).text
                                     : out;
}

std::string ClipRegularLine(std::string_view l, int width) {
  if (IsImageLine(l) || l.empty()) return std::string{l};
  if (VisibleWidth(l) > width)
    return SliceByColumn(l, 0, width).text + "\x1b[0m";
  std::string out;
  out.reserve(l.size() + 4);
  out.append(l);
  out += "\x1b[0m";
  return out;
}

std::string DeleteKittyImages(const std::set<std::uint32_t>& ids,
                              const std::set<std::uint32_t>* keep = nullptr) {
  std::string out;
  for (const std::uint32_t id : ids) {
    if (keep == nullptr || !keep->contains(id)) out += DeleteKittyImage(id);
  }
  return out;
}

std::set<std::uint32_t> CollectKittyIds(const std::vector<std::string>& lines) {
  std::set<std::uint32_t> out;
  for (const std::string& l : lines) {
    if (l.find("\x1b_G") == std::string::npos) continue;
    for (const std::uint32_t id : ExtractKittyImageIds(l)) out.insert(id);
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
  const int pn = static_cast<int>(prev.size());
  const int nn = static_cast<int>(next.size());
  const int max_rows = std::max(pn, nn);
  ChangedLineRange range;
  for (int i = std::clamp(start_row, 0, max_rows); i < max_rows; ++i) {
    if (i < pn && i < nn &&
        prev[static_cast<std::size_t>(i)] ==
            next[static_cast<std::size_t>(i)]) {
      continue;
    }
    if (range.first < 0) range.first = i;
    range.last = i;
  }
  return range;
}

void EmitRegularPartialDiff(const std::vector<std::string>& prev,
                            const std::vector<std::string>& next,
                            const ChangedLineRange& range, int& cur_row,
                            std::string& out) {
  const int pn = static_cast<int>(prev.size());
  const int nn = static_cast<int>(next.size());
  for (int i = range.first; i <= range.last; ++i) {
    if (i < pn && i < nn &&
        prev[static_cast<std::size_t>(i)] ==
            next[static_cast<std::size_t>(i)]) {
      continue;
    }
    if (i < pn) {
      if (const int d = i - cur_row; d == 1) {
        out += "\r\n";
      } else {
        out += '\r';
        out += MoveCursorVertical(d);
      }
    } else {
      if (cur_row < pn - 1) {
        out += '\r';
        out += MoveCursorVertical((pn - 1) - cur_row);
        cur_row = pn - 1;
      }
      while (cur_row < i) {
        out += "\r\n";
        ++cur_row;
      }
    }
    out += "\r\x1b[2K";
    if (i < nn) out += next[static_cast<std::size_t>(i)];
    cur_row = i;
  }
}

}  // namespace

void CompositeOverlay(std::vector<std::string>& screen_lines,
                      const OverlaySpec& overlay, int screen_width,
                      int screen_height, int viewport_start) {
  if (overlay.lines.empty() || screen_width <= 0 || screen_height <= 0) return;
  int ov_w = overlay.width;
  if (ov_w <= 0) {
    for (const auto& l : overlay.lines) ov_w = std::max(ov_w, VisibleWidth(l));
  }
  ov_w = std::clamp(ov_w, 1, screen_width);
  const int max_h = overlay.max_height > 0
                        ? std::min(overlay.max_height, screen_height)
                        : screen_height;
  const int ov_h =
      std::min(static_cast<int>(overlay.lines.size()), std::max(1, max_h));
  const int start_row =
      overlay.row >= 0
          ? std::clamp(overlay.row, 0, std::max(0, screen_height - ov_h))
          : std::max(0, (screen_height - ov_h) / 2);
  const int start_col =
      overlay.col >= 0
          ? std::clamp(overlay.col, 0, std::max(0, screen_width - ov_w))
          : std::max(0, (screen_width - ov_w) / 2);
  HideImagesUnderOverlay(screen_lines, start_row, start_col, ov_w, ov_h,
                         viewport_start);
  const auto base_row = static_cast<std::size_t>(viewport_start) +
                        static_cast<std::size_t>(start_row);
  if (const auto need = base_row + static_cast<std::size_t>(ov_h);
      screen_lines.size() < need) {
    screen_lines.resize(need);
  }
  for (int i = 0; i < ov_h; ++i) {
    const auto idx = base_row + static_cast<std::size_t>(i);
    screen_lines[idx] = CompositeLine(
        screen_lines[idx], overlay.lines[static_cast<std::size_t>(i)],
        start_col, ov_w, screen_width);
  }
}

DifferentialRenderer::DifferentialRenderer(OutputSink output_sink, TuiMode mode)
    : output_sink_(std::move(output_sink)), mode_(mode) {
  viewport_.SetEnabled(mode_ == TuiMode::kFullscreen);
  viewport_.SetWidth(columns_);
}

void DifferentialRenderer::ResetFrameState() noexcept {
  previous_lines_.clear();
  previous_kitty_ids_.clear();
  ResetRegularCache();
  hardware_cursor_row_ = 0;
  hardware_cursor_col_ = 0;
  force_full_redraw_ = true;
}

void DifferentialRenderer::ResetRegularCache() noexcept {
  regular_cache_width_ = 0;
  regular_raw_transcript_.clear();
  regular_clipped_transcript_.clear();
}

void DifferentialRenderer::SetMode(TuiMode mode) {
  if (mode_ == mode) return;
  const bool was_started = started_;
  if (was_started) Suspend();
  mode_ = mode;
  viewport_.SetEnabled(mode_ == TuiMode::kFullscreen);
  ResetFrameState();
  if (was_started) Start();
}

void DifferentialRenderer::SetSize(int columns, int rows) {
  columns = std::clamp(columns, 20, 400);
  rows = std::clamp(rows, 6, 200);
  if (columns == columns_ && rows == rows_) return;
  if (columns != columns_) force_full_redraw_ = true;
  columns_ = columns;
  rows_ = rows;
  viewport_.SetWidth(columns_);
}

void DifferentialRenderer::Write(std::string_view text) {
  if (!text.empty() && output_sink_) output_sink_(text);
}

void DifferentialRenderer::Start() {
  if (started_) return;
  started_ = true;
  kitty_keyboard_pushed_ = true;
  ++pending_keyboard_da_queries_;
  program_status_supported_ =
      program_status_override_ == ProgramStatusOverride::kForceEnable;
  program_status_query_pending_ =
      program_status_override_ == ProgramStatusOverride::kAuto;
  std::string seq;
  if (mode_ == TuiMode::kFullscreen) {
    seq += kEnterAltScreen;
    seq += kDisableAutowrap;
    seq += kEnableMouse;
  }
  seq += kEnablePaste;
  seq += kPushKittyKeyboard;
  if (program_status_query_pending_) seq += kProgramStatusQuery;
  seq += kDeviceAttributesQuery;
  if (program_status_supported_ && last_program_status_) {
    seq += FormatProgramStatus(*last_program_status_);
  }
  Write(seq);
}

void DifferentialRenderer::AppendTeardownPrelude(std::string& out) {
  if (!previous_kitty_ids_.empty())
    out += DeleteKittyImages(previous_kitty_ids_);
  if (std::exchange(terminal_progress_active_, false)) {
    out += FormatTerminalProgress(false);
  }
  if (program_status_supported_ && last_program_status_) {
    out += FormatProgramStatus({.state = ProgramStatusState::kClear});
  }
  program_status_supported_ = false;
  program_status_query_pending_ = false;
  out += kDisablePaste;
  if (kitty_keyboard_pushed_ || kitty_keyboard_active_)
    out += kPopKittyKeyboard;
  if (modify_other_keys_active_) out += kDisableModifyOtherKeys;
  kitty_keyboard_pushed_ = false;
  kitty_keyboard_active_ = false;
  modify_other_keys_active_ = false;
  pending_keyboard_da_queries_ = 0;
  if (mode_ == TuiMode::kFullscreen) {
    out += kDisableMouse;
    out += kEnableAutowrap;
    out += "\x1b[?25h\x1b[0m";
    out += kExitAltScreen;
  }
}

void DifferentialRenderer::Suspend() {
  if (!started_) return;
  started_ = false;
  std::string seq;
  AppendTeardownPrelude(seq);
  if (mode_ != TuiMode::kFullscreen) seq += "\x1b[?25h\x1b[0m\r\n";
  Write(seq);
}

void DifferentialRenderer::Resume() {
  ResetFrameState();
  Start();
}

void DifferentialRenderer::EnableModifyOtherKeysIfNeeded() {
  if (!kitty_keyboard_active_ && !modify_other_keys_active_) {
    Write(kEnableModifyOtherKeys);
    modify_other_keys_active_ = true;
  }
}

void DifferentialRenderer::OnKittyKeyboardProtocolReply(int flags) {
  if (flags != 0) {
    if (std::exchange(modify_other_keys_active_, false)) {
      Write(kDisableModifyOtherKeys);
    }
    kitty_keyboard_active_ = true;
    return;
  }
  EnableModifyOtherKeysIfNeeded();
}

void DifferentialRenderer::OnDeviceAttributesReply() {
  if (pending_keyboard_da_queries_ == 0) return;
  if (--pending_keyboard_da_queries_ == 0) {
    program_status_query_pending_ = false;
  }
  EnableModifyOtherKeysIfNeeded();
}

void DifferentialRenderer::OnProgramStatusReply() {
  if (!std::exchange(program_status_query_pending_, false)) return;
  program_status_supported_ = true;
  if (last_program_status_) Write(FormatProgramStatus(*last_program_status_));
}

void DifferentialRenderer::SetProgramStatus(const ProgramStatus& status) {
  if (status.state == ProgramStatusState::kClear)
    last_program_status_.reset();
  else
    last_program_status_ = status;
  if (program_status_supported_) Write(FormatProgramStatus(status));
}

void DifferentialRenderer::SetWindowTitle(std::string_view title) {
  Write(FormatWindowTitle(title));
}

void DifferentialRenderer::SetTerminalProgress(bool active) {
  terminal_progress_active_ = active;
  Write(FormatTerminalProgress(active));
}

void DifferentialRenderer::RenderFrame(
    FrameInput frame, const TranscriptRenderCallback& render_transcript) {
  if (!started_) Start();
  if (mode_ == TuiMode::kRegular) {
    if (render_transcript) {
      frame.transcript_lines = render_transcript(std::max(1, columns_ - 1));
    }
    return RenderRegular(frame);
  }
  if (render_transcript) {
    const int dock_h = std::min(static_cast<int>(frame.dock_lines.size()),
                                std::max(1, rows_ - 1));
    frame.transcript_lines = viewport_.RenderTranscriptLines(
        columns_, std::max(0, rows_ - dock_h), render_transcript);
  }
  RenderFullscreen(std::move(frame));
}

void DifferentialRenderer::RenderFullscreen(FrameInput frame) {
  const int w = columns_, h = rows_;
  const bool full = std::exchange(force_full_redraw_, false) ||
                    previous_width_ != w || previous_height_ != h ||
                    previous_lines_.empty();
  const int dock_h =
      std::min(static_cast<int>(frame.dock_lines.size()), std::max(1, h - 1));
  const int transcript_h = std::max(0, h - dock_h);

  std::vector<std::string> screen;
  screen.reserve(static_cast<std::size_t>(h));
  const int cw = viewport_.ComposeTranscript(
      std::move(frame.transcript_lines), w, transcript_h, frame.theme, screen);
  const int dock_start =
      std::max(0, static_cast<int>(frame.dock_lines.size()) - dock_h);
  for (int y = 0; y < dock_h; ++y) {
    std::string line = frame.dock_lines[static_cast<std::size_t>(dock_start) +
                                        static_cast<std::size_t>(y)];
    if (!IsImageLine(line) && VisibleWidth(line) > w) {
      line = SliceByColumn(line, 0, w).text;
    }
    screen.push_back(std::move(line));
  }
  if (frame.overlay) CompositeOverlay(screen, *frame.overlay, w, h, 0);
  viewport_.CompositeOverlays(screen, w, h, transcript_h, cw,
                              frame.overlay.has_value());
  screen.resize(static_cast<std::size_t>(h));
  for (auto& l : screen) {
    if (!IsImageLine(l) && !l.empty()) l += "\x1b[0m";
  }

  auto next_kitty = CollectKittyIds(screen);
  std::string out;
  out.reserve(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 2 +
              256);
  out += kBeginSync;
  out += DeleteKittyImages(previous_kitty_ids_, &next_kitty);
  if (full) out += "\x1b[2J\x1b[H";
  for (int y = 0; y < h; ++y) {
    const auto idx = static_cast<std::size_t>(y);
    if (!full && idx < previous_lines_.size() &&
        screen[idx] == previous_lines_[idx]) {
      continue;
    }
    out += "\x1b[" + std::to_string(y + 1) + ";1H\x1b[2K" + screen[idx];
  }
  if (caps_.hardware_cursor && frame.dock_cursor.visible && !frame.overlay &&
      !viewport_.search_active()) {
    hardware_cursor_row_ =
        std::clamp(transcript_h + frame.dock_cursor.row - dock_start, 0, h - 1);
    hardware_cursor_col_ = std::clamp(frame.dock_cursor.col, 0, w - 1);
    out += "\x1b[" + std::to_string(hardware_cursor_row_ + 1) + ";" +
           std::to_string(hardware_cursor_col_ + 1) + "H\x1b[?25h";
  } else {
    out += "\x1b[?25l";
  }
  out += kEndSync;
  Write(out);
  previous_lines_ = std::move(screen);
  previous_kitty_ids_ = std::move(next_kitty);
  previous_width_ = w;
  previous_height_ = h;
}

void DifferentialRenderer::RenderRegular(const FrameInput& frame) {
  const int w = std::max(1, columns_ - 1), h = rows_;
  const bool width_changed = previous_width_ != 0 && previous_width_ != w;
  if (regular_cache_width_ != w) {
    ResetRegularCache();
    regular_cache_width_ = w;
  }
  const std::size_t tc = frame.transcript_lines.size();
  const std::size_t old_c = regular_raw_transcript_.size();
  regular_raw_transcript_.resize(tc);
  regular_clipped_transcript_.resize(tc);
  for (std::size_t i = 0; i < tc; ++i) {
    if (i < old_c && regular_raw_transcript_[i] == frame.transcript_lines[i]) {
      continue;
    }
    regular_raw_transcript_[i] = frame.transcript_lines[i];
    regular_clipped_transcript_[i] =
        ClipRegularLine(frame.transcript_lines[i], w);
  }
  std::vector<std::string> lines;
  lines.reserve(tc + frame.dock_lines.size() + 1);
  lines.insert(lines.end(), regular_clipped_transcript_.begin(),
               regular_clipped_transcript_.end());
  const int dock_offset = static_cast<int>(lines.size());
  for (const auto& l : frame.dock_lines) lines.push_back(ClipRegularLine(l, w));
  if (lines.empty()) lines.emplace_back();
  if (frame.overlay) {
    CompositeOverlay(lines, *frame.overlay, w, h,
                     std::max(0, static_cast<int>(lines.size()) - h));
  }

  auto next_kitty = CollectKittyIds(lines);
  const int pn = static_cast<int>(previous_lines_.size());
  const int nn = static_cast<int>(lines.size());
  const bool need_clear = std::exchange(force_full_redraw_, false) ||
                          width_changed || (caps_.clear_on_shrink && nn < pn);
  const bool first = previous_lines_.empty();
  const auto range =
      (first || need_clear)
          ? ChangedLineRange{}
          : FindChangedLineRange(previous_lines_, lines, std::max(0, pn - h));
  const bool focused = frame.dock_cursor.visible && !frame.overlay;
  const int cur_r =
      focused ? std::clamp(dock_offset + frame.dock_cursor.row, 0, nn - 1)
              : (nn - 1);
  const int cur_c = focused ? std::clamp(frame.dock_cursor.col, 0, w - 1) : 0;

  std::string out;
  out.reserve(static_cast<std::size_t>(w) * 16 + 256);
  out += kBeginSync;
  if (first || need_clear) {
    if (need_clear) {
      out += DeleteKittyImages(previous_kitty_ids_);
      out += "\x1b[2J\x1b[H\x1b[3J";
    }
    for (int i = 0; i < nn; ++i) {
      if (i > 0) out += "\r\n";
      out += lines[static_cast<std::size_t>(i)];
    }
    hardware_cursor_row_ = nn - 1;
  } else if (range.first >= 0) {
    out += DeleteKittyImages(previous_kitty_ids_, &next_kitty);
    EmitRegularPartialDiff(previous_lines_, lines, range, hardware_cursor_row_,
                           out);
  }
  out += '\r';
  out += MoveCursorVertical(cur_r - hardware_cursor_row_);
  if (cur_c > 0) out += "\x1b[" + std::to_string(cur_c) + "C";
  out += (caps_.hardware_cursor && focused) ? "\x1b[?25h" : "\x1b[?25l";
  out += kEndSync;
  Write(out);

  hardware_cursor_row_ = cur_r;
  hardware_cursor_col_ = cur_c;
  previous_lines_ = std::move(lines);
  previous_kitty_ids_ = std::move(next_kitty);
  previous_width_ = w;
  previous_height_ = h;
}

void DifferentialRenderer::Finish(std::string_view resume_hint_session_id) {
  std::string out;
  AppendTeardownPrelude(out);
  if (mode_ == TuiMode::kFullscreen) {
    if (exit_output_ == FullscreenExitOutput::kTranscript) {
      for (const auto& l : viewport_.transcript_lines()) {
        out += l;
        out += "\x1b[0m\r\n";
      }
    } else if (!resume_hint_session_id.empty()) {
      out += "Resume this session with: pike --session ";
      out.append(resume_hint_session_id);
      out += "\r\n";
    }
  } else {
    if (!previous_lines_.empty()) {
      out += MoveCursorVertical(static_cast<int>(previous_lines_.size()) - 1 -
                                hardware_cursor_row_);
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
