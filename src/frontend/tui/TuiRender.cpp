#include "TuiAppInternal.hpp"

#include "TextLayout.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui::detail {
namespace {

std::string StatusName(pike::session::SessionStatus status) {
  switch (status) {
    case pike::session::SessionStatus::kIdle:
      return "idle";
    case pike::session::SessionStatus::kRunning:
      return "running";
    case pike::session::SessionStatus::kClosed:
      return "closed";
  }
  return "unknown";
}

int EditorVisibleLineCap(int terminal_rows) {
  return std::clamp(terminal_rows - 6, 1, 8);
}

int CompletionVisibleRows(int terminal_rows, int editor_lines) {
  return std::clamp(terminal_rows - 4 - editor_lines, 1, 6);
}

}  // namespace

void TuiApp::Render() {
  const int width = renderer_.columns();
  const int rows = renderer_.rows();
  const int content_w =
      renderer_.mode() == TuiMode::kRegular ? std::max(1, width - 1) : width;

  const pike::config::Settings& s = base_.resources.settings;
  const TranscriptRenderOptions t_opts{
      .expand_tools = expand_tools_,
      .hide_thinking = hide_thinking_,
      .show_images = s.terminal.show_images,
      .image_width_cells = static_cast<int>(s.terminal.image_width_cells),
      .code_block_indent = s.markdown.code_block_indent,
      .caps = caps_,
  };

  FrameInput frame;
  frame.theme = &theme_;

  // Build bottom dock first so fullscreen scrollbar calculation knows the
  // exact transcript viewport height and wraps cleanly without right-edge
  // truncation.
  BuildDock(frame.dock_lines, frame.dock_cursor, content_w, rows);

  transcript_.BindFrame(&base_, &theme_, &t_opts);
  Component& transcript_comp = transcript_;
  int transcript_w = content_w;
  if (renderer_.mode() == TuiMode::kFullscreen) {
    const ScrollbarMode sb_mode = ParseScrollbarMode(s.fullscreen_scrollbar);
    if (sb_mode == ScrollbarMode::kAlways) {
      transcript_w = std::max(1, content_w - 1);
    }
    frame.transcript_lines = transcript_comp.Render(transcript_w);
    if (sb_mode == ScrollbarMode::kAuto) {
      const int dock_h =
          std::min(static_cast<int>(frame.dock_lines.size()), rows);
      const int transcript_h = std::max(0, rows - dock_h);
      if (static_cast<int>(frame.transcript_lines.size()) > transcript_h &&
          content_w > 1) {
        frame.transcript_lines = transcript_comp.Render(content_w - 1);
      }
    }
  } else {
    frame.transcript_lines = transcript_comp.Render(transcript_w);
  }

  // Build floating overlay if active (except inline completion which sits in
  // the dock right below the editor).
  if (overlay_ != Overlay::kNone && overlay_ != Overlay::kComplete) {
    frame.overlay = BuildModalOverlay(content_w, rows);
  }

  renderer_.RenderFrame(frame);
}

void TuiApp::AppendStreamingDock(std::vector<std::string>& dock, int width) {
  if (base_.status != pike::session::SessionStatus::kRunning &&
      base_.active_tools.empty()) {
    return;
  }
  if (!base_.prompt.empty()) {
    dock.push_back(
        theme_.Dim("run> " + TruncateToWidth(OneLine(base_.prompt),
                                             std::max(1, width - 6))));
  }
  if (!base_.streaming_reasoning.empty() && !hide_thinking_) {
    const auto wrapped =
        WrapAnsiText(theme_.Dim(theme_.Fg(ThemeToken::kThinkingText,
                                          base_.streaming_reasoning)),
                     std::max(1, width - 10));
    const std::size_t keep = std::min<std::size_t>(2, wrapped.size());
    for (std::size_t i = wrapped.size() - keep; i < wrapped.size(); ++i) {
      dock.push_back((i == wrapped.size() - keep ? theme_.Dim("thinking> ")
                                                 : std::string{"          "}) +
                     wrapped[i]);
    }
  }
  if (!base_.streaming_text.empty()) {
    const auto wrapped =
        WrapAnsiText(base_.streaming_text, std::max(1, width - 11));
    const std::size_t keep = std::min<std::size_t>(6, wrapped.size());
    for (std::size_t i = wrapped.size() - keep; i < wrapped.size(); ++i) {
      dock.push_back((i == wrapped.size() - keep ? theme_.Dim("streaming> ")
                                                 : std::string{"           "}) +
                     wrapped[i]);
    }
  }
  const std::size_t max_cards =
      std::min<std::size_t>(2, base_.active_tools.size());
  for (std::size_t i = 0; i < max_cards; ++i) {
    const pike::session::ActiveToolExecution& tool =
        base_.active_tools[base_.active_tools.size() - 1 - i];
    dock.push_back(
        theme_.Fg(ThemeToken::kBorderAccent, "│ ") +
        theme_.Bold(theme_.Fg(ThemeToken::kWarning, "tool " + tool.tool_name)) +
        theme_.Dim(tool.running ? " [running]" : " [done]"));
    if (!tool.arguments_json.empty()) {
      dock.push_back(
          theme_.Fg(ThemeToken::kBorderAccent, "│ ") +
          theme_.Dim("  " + TruncateToWidth(OneLine(tool.arguments_json),
                                            std::max(1, width - 5))));
    }
    const std::string& stream =
        !tool.stdout_tail.empty() ? tool.stdout_tail : tool.stderr_tail;
    if (!stream.empty()) {
      const auto wrapped =
          WrapAnsiText(theme_.Dim(stream), std::max(1, width - 4));
      const std::size_t keep = std::min<std::size_t>(2, wrapped.size());
      for (std::size_t k = wrapped.size() - keep; k < wrapped.size(); ++k) {
        dock.push_back(theme_.Fg(ThemeToken::kBorderAccent, "│ ") + wrapped[k]);
      }
    }
  }
}

void TuiApp::AppendQueuedDock(std::vector<std::string>& dock, int width) {
  for (std::size_t i = 0;
       i < std::min<std::size_t>(3, base_.queued_prompts.size()); ++i) {
    const pike::session::QueuedPrompt& qp = base_.queued_prompts[i];
    const std::string tag =
        qp.delivery == pike::session::PromptDelivery::kFollowUp ? "[follow-up] "
                                                                : "[steer] ";
    dock.push_back(
        theme_.Dim(theme_.Fg(ThemeToken::kAccent, tag) +
                   TruncateToWidth(OneLine(qp.text), std::max(1, width - 28)) +
                   "  (Alt+Up restore)"));
  }
}

int TuiApp::AppendEditorDock(std::vector<std::string>& dock,
                             CursorPosition& cursor_out, int wrap_width,
                             int rows, bool bash_mode) {
  const EditorLayout layout =
      LayoutEditor(editor_.text(), editor_.cursor(), wrap_width);
  const int total_lines = std::max(1, static_cast<int>(layout.lines.size()));
  const int visible_lines = std::min(total_lines, EditorVisibleLineCap(rows));
  editor_scroll_ =
      AdjustEditorScroll(editor_scroll_, static_cast<int>(layout.cursor_line),
                         visible_lines, total_lines);

  const std::string& text = editor_.text();
  const std::size_t caret = editor_.cursor();
  const ThemeToken gutter_tok =
      bash_mode ? ThemeToken::kBashMode : ThemeToken::kAccent;

  for (int i = 0; i < visible_lines; ++i) {
    const int idx = editor_scroll_ + i;
    if (idx >= static_cast<int>(layout.lines.size())) {
      break;
    }
    const EditorLine& line = layout.lines[static_cast<std::size_t>(idx)];
    const bool caret_here = static_cast<std::size_t>(idx) == layout.cursor_line;
    const std::string gutter =
        line.begin == 0
            ? theme_.Bold(theme_.Fg(gutter_tok, bash_mode ? "! " : "> "))
            : theme_.Dim("  ");

    std::string row_str = gutter;
    if (caret_here) {
      const std::string before = text.substr(line.begin, caret - line.begin);
      row_str += before;
      cursor_out.visible = true;
      cursor_out.row = static_cast<int>(dock.size());
      cursor_out.col = 2 + VisibleWidth(before);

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
  return visible_lines;
}

void TuiApp::AppendCompletionDock(std::vector<std::string>& dock, int width,
                                  int rows, int visible_lines) {
  if (overlay_ != Overlay::kComplete || completion_items_.empty()) {
    return;
  }
  const int comp_rows = CompletionVisibleRows(rows, visible_lines);
  const std::string hdr =
      theme_.Bold(completion_request_.kind ==
                          CompletionRequest::Kind::kSlashCommand
                      ? "commands"
                      : "paths") +
      theme_.Dim("  (up/down, Enter, Esc)");
  dock.push_back(TruncateToWidth(hdr, width));
  const int list_rows = std::max(1, comp_rows - 1);
  const int count = static_cast<int>(completion_items_.size());
  const int start =
      count > list_rows
          ? std::clamp(static_cast<int>(completion_index_) - list_rows / 2, 0,
                       count - list_rows)
          : 0;
  for (int i = start; i < std::min(count, start + list_rows); ++i) {
    const bool sel = static_cast<std::size_t>(i) == completion_index_;
    const std::string text_line = TruncateToWidth(
        std::string{sel ? "> " : "  "} +
            completion_items_[static_cast<std::size_t>(i)].label,
        width);
    dock.push_back(
        sel ? theme_.Bg(ThemeToken::kSelectedBg, theme_.Inverse(text_line))
            : text_line);
  }
}

void TuiApp::BuildDock(std::vector<std::string>& dock,
                       CursorPosition& cursor_out, int width, int rows) {
  const int wrap_width = std::max(1, width - 2);
  editor_wrap_width_ = wrap_width;

  AppendStreamingDock(dock, width);
  AppendQueuedDock(dock, width);

  const bool bash_mode =
      !editor_.text().empty() && editor_.text().front() == '!';
  const ThemeToken rule_token =
      bash_mode ? ThemeToken::kBashMode
                : theme_.ThinkingBorderToken(base_.thinking_level);
  std::string rule;
  rule.reserve(static_cast<std::size_t>(width) * 3);
  for (int i = 0; i < width; ++i) {
    rule += "─";
  }
  dock.push_back(theme_.Fg(rule_token, rule));

  const int visible_lines =
      AppendEditorDock(dock, cursor_out, wrap_width, rows, bash_mode);
  AppendCompletionDock(dock, width, rows, visible_lines);

  if (!status_message_.empty()) {
    dock.push_back(theme_.Fg(ThemeToken::kDim,
                             TruncateToWidth(OneLine(status_message_), width)));
  }
  dock.push_back(BuildFooterLine(width));
}

std::string TuiApp::BuildFooterLine(int width) {
  const std::string_view active_model = runtime_.ActiveModel();
  const std::string model =
      active_model.empty()
          ? (runtime_.ProviderName() == "mock" ? "mock" : "(default)")
          : std::string{active_model};

  const auto model_info = runtime_.CurrentModelInfo();
  const pike::session::SessionStats usage =
      pike::session::ComputeSessionStats(base_, model_info);

  std::string status = "pike";
  status += "  model=" + model;
  if (!base_.thinking_level.empty() && base_.thinking_level != "off") {
    status += " [" + base_.thinking_level + "]";
  }
  status += "  session=" + ShortSessionId(base_.session_id);
  if (!base_.session_name.empty()) {
    status += "(" + base_.session_name + ")";
  }
  status += "  " + StatusName(base_.status);

  if (usage.total_tokens > 0 || usage.total_cost_usd > 0.0) {
    status += "  ↑" + FormatCompactCount(usage.input_tokens) + " ↓" +
              FormatCompactCount(usage.output_tokens);
    if (usage.cache_read_tokens > 0) {
      status += " R" + FormatCompactCount(usage.cache_read_tokens);
    }
    if (usage.total_cost_usd > 0.0) {
      char cost_buf[32];
      std::snprintf(cost_buf, sizeof(cost_buf), " $%.3f", usage.total_cost_usd);
      status += cost_buf;
    }
    if (usage.context_window > 0) {
      if (usage.context_tokens.has_value() && *usage.context_tokens > 0) {
        const int pct = static_cast<int>(std::min<std::int64_t>(
            100, (*usage.context_tokens * 100) / usage.context_window));
        status += " ctx " + FormatCompactCount(*usage.context_tokens) + "/" +
                  FormatCompactCount(usage.context_window) + "(" +
                  std::to_string(pct) + "%)";
      } else {
        status += " ctx ?/" + FormatCompactCount(usage.context_window);
      }
    }
  }

  if (base_.status == pike::session::SessionStatus::kRunning) {
    status += "  Esc/Ctrl+C interrupt";
  }
  if (base_.recovery.phase == pike::session::RecoveryPhase::kRetryScheduled) {
    status += "  retry " + std::to_string(base_.recovery.retry_attempt) + "/" +
              std::to_string(base_.recovery.retry_budget) + " in " +
              std::to_string(base_.recovery.retry_remaining_ms) + "ms";
  } else if (base_.recovery.phase ==
             pike::session::RecoveryPhase::kCompacting) {
    status += "  compacting";
  }
  if (!base_.cwd.empty()) {
    status += "  " + ShortenHomePath(base_.cwd);
  }

  return theme_.Fg(ThemeToken::kMuted, TruncateToWidth(OneLine(status), width));
}

}  // namespace pike::tui::detail
