#include "TuiController.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui::detail {
namespace {

constexpr auto kSpinnerInterval = pike::EventLoop::Milliseconds{80};
constexpr std::size_t kMaxLiveUserBashOutputBytes = 64u * 1024u;
constexpr std::array<std::string_view, 10> kSpinnerFrames = {
    "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

int EditorVisibleLineCap(int terminal_rows) {
  const int thirty_pct = std::max(5, (terminal_rows * 3) / 10);
  return std::clamp(thirty_pct, 1, std::max(1, terminal_rows - 6));
}

std::string RepeatRule(int count) {
  if (count <= 0) {
    return {};
  }
  std::string rule;
  rule.reserve(static_cast<std::size_t>(count) * 3);
  for (int i = 0; i < count; ++i) {
    rule += "─";
  }
  return rule;
}

std::string CreateScrollBorderText(std::string_view direction,
                                   int hidden_line_count, int width) {
  const int available_w = std::max(0, width);
  if (available_w == 0) {
    return {};
  }
  const std::string label = " " + std::string{direction} + " " +
                            std::to_string(hidden_line_count) + " more ";
  const int label_w = VisibleWidth(label);
  if (label_w + 2 <= available_w) {
    const int left_w = (available_w - label_w) / 2;
    const int right_w = available_w - left_w - label_w;
    return RepeatRule(left_w) + label + RepeatRule(right_w);
  }
  const std::string indicator = "─── " + std::string{direction} + " " +
                                std::to_string(hidden_line_count) + " more ";
  const int remaining = available_w - VisibleWidth(indicator);
  if (remaining >= 0) {
    return indicator + RepeatRule(remaining);
  }
  return TruncateToWidth(indicator, available_w, "...");
}

std::string FormatKeyPart(std::string_view part, bool capitalize) {
  std::string lower;
  lower.reserve(part.size());
  for (const char c : part) {
    lower.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (lower == "escape") {
    return capitalize ? "Esc" : "esc";
  }
  if (capitalize && !lower.empty()) {
    lower[0] =
        static_cast<char>(std::toupper(static_cast<unsigned char>(lower[0])));
  }
  return lower;
}

std::string FormatActionKeyLabel(const KeybindingsManager& keybindings,
                                 std::string_view action_id,
                                 std::string_view fallback, bool capitalize) {
  const std::vector<std::string> keys = keybindings.KeysFor(action_id);
  const std::string_view raw = (!keys.empty() && !keys.front().empty())
                                   ? std::string_view{keys.front()}
                                   : fallback;
  std::string out;
  std::size_t pos = 0;
  while (pos <= raw.size()) {
    const std::size_t plus = raw.find('+', pos);
    const std::string_view part = plus == std::string_view::npos
                                      ? raw.substr(pos)
                                      : raw.substr(pos, plus - pos);
    if (!out.empty()) {
      out.push_back('+');
    }
    out += FormatKeyPart(part, capitalize);
    if (plus == std::string_view::npos) {
      break;
    }
    pos = plus + 1;
  }
  return out;
}

std::string FormatFooterTokens(std::int64_t count) {
  if (count < 1000) {
    return std::to_string(count);
  }
  char buf[32];
  if (count < 10000) {
    std::snprintf(buf, sizeof(buf), "%.1fk",
                  static_cast<double>(count) / 1000.0);
    return buf;
  }
  if (count < 1000000) {
    std::snprintf(buf, sizeof(buf), "%lldk",
                  static_cast<long long>(
                      std::llround(static_cast<double>(count) / 1000.0)));
    return buf;
  }
  if (count < 10000000) {
    std::snprintf(buf, sizeof(buf), "%.1fM",
                  static_cast<double>(count) / 1000000.0);
    return buf;
  }
  std::snprintf(buf, sizeof(buf), "%lldM",
                static_cast<long long>(
                    std::llround(static_cast<double>(count) / 1000000.0)));
  return buf;
}

std::optional<double> ComputeLatestCacheHitRate(
    const pike::session::ReadModelBase& base) {
  std::optional<double> latest;
  for (const pike::session::ReadRecord& rec : base.records) {
    const auto* asst =
        std::get_if<pike::session::AssistantTurnRecord>(&rec.record);
    if (asst == nullptr || !asst->usage.has_value()) {
      continue;
    }
    const pike::ai::TokenUsage& u = *asst->usage;
    const std::int64_t prompt_tokens = u.input + u.cache_read + u.cache_write;
    if (prompt_tokens > 0) {
      latest = (static_cast<double>(u.cache_read) /
                static_cast<double>(prompt_tokens)) *
               100.0;
    } else {
      latest.reset();
    }
  }
  return latest;
}

void AppendBoundedUserBashTail(std::string& output, std::string_view chunk) {
  if (chunk.empty()) {
    return;
  }
  output.append(chunk);
  if (output.size() <= kMaxLiveUserBashOutputBytes) {
    return;
  }
  std::size_t drop = output.size() - kMaxLiveUserBashOutputBytes;
  const std::size_t nl = output.find('\n', drop);
  if (nl != std::string::npos && nl + 1 < output.size()) {
    drop = nl + 1;
  } else {
    while (drop < output.size() &&
           (static_cast<unsigned char>(output[drop]) & 0xC0u) == 0x80u) {
      ++drop;
    }
  }
  output.erase(0, drop);
}

struct EmbeddedStatusSpec {
  bool active{false};
  ThemeToken spinner_token{ThemeToken::kAccent};
  std::string text{};
};

EmbeddedStatusSpec BuildEmbeddedStatusSpec(
    const pike::session::ReadModelBase& base, bool live_user_bash_active,
    std::string_view compaction_reason, std::string_view interrupt_key) {
  if (base.recovery.phase == pike::session::RecoveryPhase::kRetryScheduled) {
    const std::uint64_t rem_ms = base.recovery.retry_remaining_ms > 0
                                     ? base.recovery.retry_remaining_ms
                                     : base.recovery.retry_delay_ms;
    const std::uint64_t ceil_sec = (rem_ms + 999) / 1000;
    return EmbeddedStatusSpec{
        .active = true,
        .spinner_token = ThemeToken::kWarning,
        .text = "Retrying (" + std::to_string(base.recovery.retry_attempt) +
                "/" + std::to_string(base.recovery.retry_budget) + ") in " +
                std::to_string(ceil_sec) + "s... (" +
                std::string{interrupt_key} + " to cancel)",
    };
  }
  if (base.recovery.phase == pike::session::RecoveryPhase::kCompacting) {
    std::string label;
    if (compaction_reason == "overflow") {
      label = "Context overflow detected, Auto-compacting... (";
    } else if (compaction_reason == "threshold") {
      label = "Auto-compacting... (";
    } else {
      label = "Compacting context... (";
    }
    label += std::string{interrupt_key} + " to cancel)";
    return EmbeddedStatusSpec{
        .active = true,
        .spinner_token = ThemeToken::kAccent,
        .text = std::move(label),
    };
  }
  if (base.status == pike::session::SessionStatus::kRunning ||
      live_user_bash_active) {
    return EmbeddedStatusSpec{
        .active = true,
        .spinner_token = ThemeToken::kAccent,
        .text = base.interrupt_requested ? "Stopping..." : "Working...",
    };
  }
  return {};
}

std::string BuildTopBorder(const Theme& theme, ThemeToken border_token,
                           int width, int hidden_above,
                           const EmbeddedStatusSpec& status_spec,
                           std::string_view spinner_frame) {
  if (width <= 0) {
    return {};
  }
  if (!status_spec.active) {
    const std::string border =
        hidden_above > 0 ? CreateScrollBorderText("↑", hidden_above, width)
                         : RepeatRule(width);
    return theme.Fg(border_token, border);
  }

  const std::string spinner_only = TruncateToWidth(
      theme.Fg(status_spec.spinner_token, spinner_frame), width, "");
  const std::string full_msg =
      TruncateToWidth(status_spec.text, std::max(1, width - 7), "");
  std::string status = theme.Fg(status_spec.spinner_token, spinner_frame) +
                       " " + theme.Fg(ThemeToken::kMuted, full_msg);
  status = TruncateToWidth(status, std::max(1, width - 5), "");
  int status_w = VisibleWidth(status);
  if (status_w == 0) {
    const std::string border =
        hidden_above > 0 ? CreateScrollBorderText("↑", hidden_above, width)
                         : RepeatRule(width);
    return theme.Fg(border_token, border);
  }

  const std::optional<std::string> overflow_label =
      hidden_above > 0
          ? std::optional<std::string>{" ↑ " + std::to_string(hidden_above) +
                                       " more "}
          : std::nullopt;
  const int overflow_w =
      overflow_label.has_value() ? VisibleWidth(*overflow_label) : 0;
  const int overflow_start = (width - overflow_w) / 2;
  const auto can_fit_overflow = [&](int cur_status_w) {
    return overflow_label.has_value() && overflow_w + 2 <= width &&
           overflow_start - (3 + cur_status_w + 1) >= 1;
  };

  if (overflow_label.has_value() && !can_fit_overflow(status_w)) {
    status = spinner_only;
    status_w = VisibleWidth(status);
  }

  if (can_fit_overflow(status_w)) {
    const int left_block_w = 3 + status_w + 1;
    return theme.Fg(border_token, "── ") + status +
           theme.Fg(border_token,
                    " " + RepeatRule(overflow_start - left_block_w) +
                        *overflow_label +
                        RepeatRule(width - overflow_start - overflow_w));
  }

  if (width >= status_w + 5) {
    return theme.Fg(border_token, "── ") + status +
           theme.Fg(border_token, " " + RepeatRule(width - status_w - 4));
  }

  status = spinner_only;
  status_w = VisibleWidth(status);
  const int prefix_w = std::min(3, std::max(0, width - status_w));
  const int suffix_w = std::max(0, width - prefix_w - status_w);
  return theme.Fg(border_token, RepeatRule(prefix_w)) + status +
         theme.Fg(border_token, RepeatRule(suffix_w));
}

}  // namespace

void TuiController::OnLiveStateStart() {
  git_watcher_.emplace(runtime_.Loop());
  git_watcher_->Start(base_.cwd, [this, alive = alive_]() {
    if (*alive && !exit_requested_) {
      Render();
    }
  });
  SyncSpinnerTimer();
}

void TuiController::OnLiveStateStop() noexcept {
  if (spinner_timer_.has_value()) {
    (void)runtime_.Loop().CancelTimer(*spinner_timer_);
    spinner_timer_.reset();
  }
  spinner_frame_index_ = 0;
  live_user_bash_ = {};
  compaction_reason_.clear();
  git_watcher_.reset();
}

void TuiController::OnLiveStateSessionChanged() {
  live_user_bash_ = {};
  compaction_reason_.clear();
  if (git_watcher_.has_value()) {
    git_watcher_->SetCwd(base_.cwd);
  }
  SyncSpinnerTimer();
}

void TuiController::OnUserBashStarted(std::string command,
                                      bool exclude_from_context) {
  live_user_bash_ = LiveUserBashState{
      .active = true,
      .command = std::move(command),
      .exclude_from_context = exclude_from_context,
      .output = {},
  };
  SyncSpinnerTimer();
}

void TuiController::OnLiveStateEvent(
    const pike::session::ReadModelPatch& patch) {
  if (const auto* delta =
          std::get_if<pike::session::UserBashOutputDelta>(&patch.payload)) {
    live_user_bash_.active = true;
    AppendBoundedUserBashTail(live_user_bash_.output, delta->text);
  } else if (const auto* appended =
                 std::get_if<pike::session::RecordAppended>(&patch.payload)) {
    if (std::holds_alternative<pike::session::UserBashRecord>(
            appended->record)) {
      live_user_bash_ = {};
    } else if (std::holds_alternative<pike::session::CompactionBoundaryRecord>(
                   appended->record)) {
      compaction_reason_.clear();
    }
  } else if (const auto* started =
                 std::get_if<pike::session::CompactionStarted>(
                     &patch.payload)) {
    compaction_reason_ = started->reason;
  } else if (std::holds_alternative<pike::session::CompactionFinished>(
                 patch.payload) ||
             std::holds_alternative<pike::session::RunFinished>(
                 patch.payload)) {
    compaction_reason_.clear();
  } else if (std::holds_alternative<pike::session::SessionClosed>(
                 patch.payload)) {
    live_user_bash_ = {};
    compaction_reason_.clear();
  }
  SyncSpinnerTimer();
}

bool TuiController::HasActiveSpinnerWork() const noexcept {
  return base_.status == pike::session::SessionStatus::kRunning ||
         base_.recovery.phase != pike::session::RecoveryPhase::kIdle ||
         live_user_bash_.active;
}

void TuiController::SyncSpinnerTimer() {
  if (!HasActiveSpinnerWork() || exit_requested_ || !*alive_) {
    if (spinner_timer_.has_value()) {
      (void)runtime_.Loop().CancelTimer(*spinner_timer_);
      spinner_timer_.reset();
    }
    spinner_frame_index_ = 0;
    return;
  }
  if (!spinner_timer_.has_value()) {
    ScheduleNextSpinnerTick();
  }
}

void TuiController::ScheduleNextSpinnerTick() {
  spinner_timer_ = runtime_.Loop().ScheduleTimerAfter(
      kSpinnerInterval, [this, alive = alive_]() {
        if (!*alive) {
          return;
        }
        spinner_timer_.reset();
        if (!HasActiveSpinnerWork() || exit_requested_) {
          spinner_frame_index_ = 0;
          return;
        }
        spinner_frame_index_ =
            (spinner_frame_index_ + 1) % kSpinnerFrames.size();
        Render();
        if (HasActiveSpinnerWork() && !exit_requested_ &&
            !spinner_timer_.has_value()) {
          ScheduleNextSpinnerTick();
        }
      });
}

void TuiController::Render() {
  const int width = renderer_.columns();
  const int rows = renderer_.rows();
  const int content_w =
      renderer_.mode() == TuiMode::kRegular ? std::max(1, width - 1) : width;

  if (live_user_bash_.active) {
    live_user_bash_.spinner_frame =
        std::string{kSpinnerFrames[spinner_frame_index_]};
    live_user_bash_.cancel_key = FormatActionKeyLabel(
        keybindings_, "app.interrupt", "esc", /*capitalize=*/false);
  }

  const pike::config::Settings& s = base_.resources.settings;
  const TranscriptRenderOptions t_opts{
      .expand_tools = expand_tools_,
      .hide_thinking = hide_thinking_,
      .show_images = s.terminal.show_images,
      .image_width_cells = static_cast<int>(s.terminal.image_width_cells),
      .output_pad = static_cast<int>(s.output_pad),
      .code_block_indent = s.markdown.code_block_indent,
      .caps = caps_,
      .live_user_bash = live_user_bash_.active ? &live_user_bash_ : nullptr,
  };

  FrameInput frame;
  frame.theme = &theme_;
  BuildDock(frame.dock_lines, frame.dock_cursor, content_w, rows);
  frame.overlay = overlays_.BuildModalOverlay(base_, theme_, content_w, rows);

  renderer_.RenderFrame(
      std::move(frame),
      [this, &t_opts](int transcript_w) -> std::vector<std::string> {
        return transcript_.Render(base_, transcript_w, theme_, t_opts);
      });
}

void TuiController::AppendQueuedDock(std::vector<std::string>& dock,
                                     int width) {
  if (base_.queued_prompts.empty()) {
    return;
  }
  for (const pike::session::QueuedPrompt& qp : base_.queued_prompts) {
    if (qp.delivery == pike::session::PromptDelivery::kSteer) {
      const std::string line =
          " Steering: " + OneLine(StripTerminalControls(qp.text));
      dock.push_back(theme_.Fg(ThemeToken::kDim, TruncateToWidth(line, width)));
    }
  }
  for (const pike::session::QueuedPrompt& qp : base_.queued_prompts) {
    if (qp.delivery == pike::session::PromptDelivery::kFollowUp) {
      const std::string line =
          " Follow-up: " + OneLine(StripTerminalControls(qp.text));
      dock.push_back(theme_.Fg(ThemeToken::kDim, TruncateToWidth(line, width)));
    }
  }
  const std::string dequeue_key = FormatActionKeyLabel(
      keybindings_, "app.message.dequeue", "Alt+Up", /*capitalize=*/true);
  dock.push_back(theme_.Fg(
      ThemeToken::kDim,
      TruncateToWidth(" ↳ " + dequeue_key + " to edit all queued messages",
                      width)));
}

int TuiController::AppendEditorDock(std::vector<std::string>& dock,
                                    CursorPosition& cursor_out, int width,
                                    int rows, bool bash_mode, int padding_x,
                                    int layout_width) {
  const EditorLayout layout =
      LayoutEditor(editor_.text(), editor_.cursor(), layout_width);
  const int total_lines = std::max(1, static_cast<int>(layout.lines.size()));
  const int visible_lines = std::min(total_lines, EditorVisibleLineCap(rows));
  editor_scroll_ =
      AdjustEditorScroll(editor_scroll_, static_cast<int>(layout.cursor_line),
                         visible_lines, total_lines);

  const ThemeToken border_token =
      bash_mode ? ThemeToken::kBashMode
                : theme_.ThinkingBorderToken(base_.thinking_level);
  const int hidden_above = editor_scroll_;
  const std::string interrupt_key = FormatActionKeyLabel(
      keybindings_, "app.interrupt", "esc", /*capitalize=*/false);
  const EmbeddedStatusSpec status_spec = BuildEmbeddedStatusSpec(
      base_, live_user_bash_.active, compaction_reason_, interrupt_key);
  dock.push_back(BuildTopBorder(theme_, border_token, width, hidden_above,
                                status_spec,
                                kSpinnerFrames[spinner_frame_index_]));

  const std::string& text = editor_.text();
  const std::size_t caret = editor_.cursor();
  const std::string left_pad(static_cast<std::size_t>(padding_x), ' ');

  int rendered_count = 0;
  for (int i = 0; i < visible_lines; ++i) {
    const int idx = editor_scroll_ + i;
    if (idx >= static_cast<int>(layout.lines.size())) {
      break;
    }
    ++rendered_count;
    const EditorLine& line = layout.lines[static_cast<std::size_t>(idx)];
    const bool caret_here = static_cast<std::size_t>(idx) == layout.cursor_line;
    std::string row_str = left_pad;
    if (caret_here) {
      const std::string before = text.substr(line.begin, caret - line.begin);
      row_str += before;
      cursor_out.visible = true;
      cursor_out.row = static_cast<int>(dock.size());
      cursor_out.col = padding_x + VisibleWidth(before);

      std::size_t next = caret;
      std::string at = " ";
      if (caret < text.size() && text[caret] != '\n') {
        next = NextCodepoint(text, caret);
        at = text.substr(caret, next - caret);
      }
      row_str += caps_.hardware_cursor ? at : theme_.Inverse(at);
      if (next < line.end) {
        row_str += text.substr(next, line.end - next);
      }
    } else {
      row_str += text.substr(line.begin, line.end - line.begin);
    }
    dock.push_back(std::move(row_str));
  }

  const int hidden_below =
      std::max(0, total_lines - (editor_scroll_ + rendered_count));
  const std::string bottom_border =
      hidden_below > 0 ? CreateScrollBorderText("↓", hidden_below, width)
                       : RepeatRule(width);
  dock.push_back(theme_.Fg(border_token, bottom_border));
  return visible_lines;
}

void TuiController::BuildDock(std::vector<std::string>& dock,
                              CursorPosition& cursor_out, int width, int rows) {
  const int requested_pad =
      static_cast<int>(base_.resources.settings.editor_padding_x);
  const int padding_x =
      std::clamp(requested_pad, 0, std::max(0, (width - 1) / 2));
  const int content_width = std::max(1, width - padding_x * 2);
  const int layout_width = std::max(1, content_width - (padding_x > 0 ? 0 : 1));
  editor_wrap_width_ = layout_width;

  AppendQueuedDock(dock, width);

  const bool bash_mode =
      !editor_.text().empty() && editor_.text().front() == '!';
  const int visible_lines = AppendEditorDock(
      dock, cursor_out, width, rows, bash_mode, padding_x, layout_width);

  std::vector<std::string> completion_lines;
  overlays_.AppendCompletionDock(completion_lines, theme_, content_width, rows,
                                 visible_lines);
  if (!completion_lines.empty()) {
    const std::string left_pad(static_cast<std::size_t>(padding_x), ' ');
    for (std::string& cline : completion_lines) {
      dock.push_back(left_pad + std::move(cline));
    }
  }

  if (!status_message_.empty()) {
    dock.push_back(theme_.Fg(ThemeToken::kDim,
                             TruncateToWidth(OneLine(status_message_), width)));
  }
  for (std::string& fline : BuildFooterLines(width)) {
    dock.push_back(std::move(fline));
  }
}

std::vector<std::string> TuiController::BuildFooterLines(int width) const {
  if (width < 1) {
    width = 1;
  }

  // Line 1: <cwd> (<git branch>) • <sessionName>
  std::string pwd =
      base_.cwd.empty() ? std::string{} : ShortenHomePath(base_.cwd);
  if (git_watcher_.has_value() && git_watcher_->Branch().has_value() &&
      !git_watcher_->Branch()->empty()) {
    const std::string safe_branch =
        SanitizeUntrustedOneLine(*git_watcher_->Branch());
    if (!pwd.empty()) {
      pwd += " (" + safe_branch + ")";
    } else {
      pwd = "(" + safe_branch + ")";
    }
  }
  if (!base_.session_name.empty()) {
    const std::string safe_name = SanitizeUntrustedOneLine(base_.session_name);
    if (!pwd.empty()) {
      pwd += " • ";
    }
    pwd += safe_name;
  }
  const std::string line1 =
      theme_.Fg(ThemeToken::kDim, TruncateToWidth(OneLine(pwd), width, "..."));

  // Line 2: stats left, (<provider>) <model> • <thinking> right
  const auto model_info = runtime_.CurrentModelInfo();
  const pike::session::SessionStats usage =
      pike::session::ComputeSessionStats(base_, model_info);
  const std::optional<double> latest_cache_hit =
      ComputeLatestCacheHitRate(base_);

  std::vector<std::string> pre_ctx_parts;
  if (usage.input_tokens > 0) {
    pre_ctx_parts.push_back("↑" + FormatFooterTokens(usage.input_tokens));
  }
  if (usage.output_tokens > 0) {
    pre_ctx_parts.push_back("↓" + FormatFooterTokens(usage.output_tokens));
  }
  if (usage.cache_read_tokens > 0) {
    pre_ctx_parts.push_back("R" + FormatFooterTokens(usage.cache_read_tokens));
  }
  if (usage.cache_write_tokens > 0) {
    pre_ctx_parts.push_back("W" + FormatFooterTokens(usage.cache_write_tokens));
  }
  if ((usage.cache_read_tokens > 0 || usage.cache_write_tokens > 0) &&
      latest_cache_hit.has_value()) {
    char ch_buf[32];
    std::snprintf(ch_buf, sizeof(ch_buf), "CH%.1f%%", *latest_cache_hit);
    pre_ctx_parts.emplace_back(ch_buf);
  }
  if (usage.total_cost_usd > 0.0) {
    char cost_buf[32];
    std::snprintf(cost_buf, sizeof(cost_buf), "$%.3f", usage.total_cost_usd);
    pre_ctx_parts.emplace_back(cost_buf);
  }

  std::string pre_ctx;
  for (std::size_t i = 0; i < pre_ctx_parts.size(); ++i) {
    if (i > 0) {
      pre_ctx.push_back(' ');
    }
    pre_ctx += pre_ctx_parts[i];
  }

  std::string ctx_display;
  ThemeToken ctx_token = ThemeToken::kDim;
  if (usage.context_window > 0) {
    const std::string auto_suffix =
        base_.auto_compaction_enabled ? " (auto)" : "";
    if (usage.context_tokens.has_value()) {
      const double pct = (static_cast<double>(*usage.context_tokens) * 100.0) /
                         static_cast<double>(usage.context_window);
      char pct_buf[32];
      std::snprintf(pct_buf, sizeof(pct_buf), "%.1f%%", pct);
      ctx_display = std::string{pct_buf} + "/" +
                    FormatFooterTokens(usage.context_window) + auto_suffix;
      if (pct > 90.0) {
        ctx_token = ThemeToken::kError;
      } else if (pct > 70.0) {
        ctx_token = ThemeToken::kWarning;
      }
    } else {
      ctx_display =
          "?/" + FormatFooterTokens(usage.context_window) + auto_suffix;
    }
  }

  std::string styled_left;
  if (!pre_ctx.empty() && !ctx_display.empty()) {
    if (ctx_token == ThemeToken::kDim) {
      styled_left = theme_.Fg(ThemeToken::kDim, pre_ctx + " " + ctx_display);
    } else {
      styled_left = theme_.Fg(ThemeToken::kDim, pre_ctx + " ") +
                    theme_.Fg(ctx_token, ctx_display);
    }
  } else if (!pre_ctx.empty()) {
    styled_left = theme_.Fg(ThemeToken::kDim, pre_ctx);
  } else if (!ctx_display.empty()) {
    styled_left = theme_.Fg(ctx_token, ctx_display);
  }

  int left_w = VisibleWidth(styled_left);
  if (left_w > width) {
    styled_left =
        TruncateToWidth(styled_left, width, theme_.Fg(ThemeToken::kDim, "..."));
    left_w = VisibleWidth(styled_left);
  }

  std::string model_name;
  if (model_info.has_value() && !model_info->id.empty()) {
    model_name = model_info->id;
  } else if (!runtime_.ActiveModel().empty()) {
    model_name = std::string{runtime_.ActiveModel()};
  } else if (!base_.model.empty()) {
    model_name = base_.model;
  } else if (runtime_.ProviderName() == "mock") {
    model_name = "mock";
  } else {
    model_name = "no-model";
  }

  std::string right_no_provider = model_name;
  const bool show_thinking =
      (model_info.has_value() && model_info->SupportsReasoning()) ||
      (!base_.thinking_level.empty() && base_.thinking_level != "off");
  if (show_thinking) {
    const std::string level = base_.thinking_level.empty()
                                  ? std::string{"off"}
                                  : base_.thinking_level;
    right_no_provider += level == "off" ? " • thinking off" : (" • " + level);
  }

  std::set<std::string_view> distinct_providers;
  for (const pike::ai::ModelInfo& m : runtime_.AvailableModels()) {
    if (!m.provider.empty()) {
      distinct_providers.insert(m.provider);
    }
  }
  const std::string_view current_provider =
      (model_info.has_value() && !model_info->provider.empty())
          ? std::string_view{model_info->provider}
          : (!base_.provider.empty() ? std::string_view{base_.provider}
                                     : runtime_.ProviderName());

  const int min_padding = left_w > 0 ? 2 : 0;
  std::string right_side = right_no_provider;
  if (distinct_providers.size() > 1 && !current_provider.empty()) {
    const std::string with_provider =
        "(" + std::string{current_provider} + ") " + right_no_provider;
    if (left_w + min_padding + VisibleWidth(with_provider) <= width) {
      right_side = with_provider;
    }
  }

  const int right_w = VisibleWidth(right_side);
  std::string line2;
  if (left_w + min_padding + right_w <= width) {
    const int pad = std::max(0, width - left_w - right_w);
    line2 = styled_left + std::string(static_cast<std::size_t>(pad), ' ') +
            theme_.Fg(ThemeToken::kDim, right_side);
  } else {
    const int available_for_right = width - left_w - min_padding;
    if (available_for_right > 0) {
      const std::string trunc_right =
          TruncateToWidth(right_side, available_for_right, "");
      const int trunc_w = VisibleWidth(trunc_right);
      const int pad = std::max(0, width - left_w - trunc_w);
      line2 = styled_left + std::string(static_cast<std::size_t>(pad), ' ') +
              theme_.Fg(ThemeToken::kDim, trunc_right);
    } else {
      line2 = styled_left;
    }
  }

  return {line1, line2};
}

}  // namespace pike::tui::detail
