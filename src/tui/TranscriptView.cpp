#include "TranscriptView.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "ToolRenderers.hpp"
#include "pike/support/ImageUtils.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui {
namespace {

constexpr std::size_t kTranscriptBashPreviewLines = 20;
constexpr std::string_view kOsc133ZoneStart = "\x1b]133;A\x07";
constexpr std::string_view kOsc133ZoneEnd = "\x1b]133;B\x07";
constexpr std::string_view kOsc133ZoneFinal = "\x1b]133;C\x07";

std::vector<std::string> RenderContentImages(
    const std::vector<pike::ai::ContentBlock>& blocks,
    const std::string& key_prefix, int width,
    const TranscriptRenderOptions& options,
    std::unordered_map<std::string, std::uint32_t>& image_ids,
    std::uint32_t& next_kitty_image_id) {
  std::vector<std::string> out;
  const int max_cols =
      std::clamp(options.image_width_cells, 8, std::max(8, width - 2));
  const ImageProtocol proto =
      options.show_images ? options.caps.images : ImageProtocol::kNone;

  std::size_t idx = 0;
  for (const pike::ai::ContentBlock& blk : blocks) {
    const auto* img = std::get_if<pike::ai::ImageBlock>(&blk);
    if (img == nullptr) continue;
    int px_w = 0;
    int px_h = 0;
    if (auto decoded = pike::Base64Decode(img->data); decoded.has_value()) {
      const auto bytes = std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(decoded->data()),
          decoded->size());
      if (const auto dims = pike::ParseImageDimensions(bytes, img->mime_type);
          dims.has_value()) {
        px_w = static_cast<int>(dims->width);
        px_h = static_cast<int>(dims->height);
      }
    }
    const std::string id_key = key_prefix + "#" + std::to_string(idx++);
    std::uint32_t& kitty_id = image_ids[id_key];
    if (kitty_id == 0 && proto == ImageProtocol::kKitty) {
      kitty_id = next_kitty_image_id++;
      if (next_kitty_image_id == 0) next_kitty_image_id = 1;
    }
    std::vector<std::string> img_lines =
        RenderInlineImageLines(img->data, img->mime_type, px_w, px_h, max_cols,
                               proto, CellDimensions{}, kitty_id);
    out.insert(out.end(), std::make_move_iterator(img_lines.begin()),
               std::make_move_iterator(img_lines.end()));
  }
  return out;
}

void AppendIndentedWrapped(std::vector<std::string>& out, std::string_view text,
                           const OutputLayout& layout) {
  for (const std::string& wline : WrapAnsiText(text, layout.content_w)) {
    out.push_back(layout.left_pad + wline);
  }
}

std::string FormatGroupedInteger(std::int64_t value) {
  const bool neg = value < 0;
  const std::string digits = std::to_string(neg ? -value : value);
  std::string out;
  out.reserve(digits.size() + digits.size() / 3 + (neg ? 1 : 0));
  if (neg) out.push_back('-');
  for (std::size_t i = 0; i < digits.size(); ++i) {
    if (i > 0 && (digits.size() - i) % 3 == 0) out.push_back(',');
    out.push_back(digits[i]);
  }
  return out;
}

std::string HorizontalRule(int width) {
  const int n = std::max(1, width);
  std::string rule;
  rule.reserve(static_cast<std::size_t>(n) * 3);
  for (int i = 0; i < n; ++i) rule += "─";
  return rule;
}

void ApplyOsc133Zone(std::vector<std::string>& lines) {
  if (lines.empty()) return;
  lines.front().insert(0, kOsc133ZoneStart);
  if (lines.size() == 1) {
    lines.back().append(kOsc133ZoneEnd);
    lines.back().append(kOsc133ZoneFinal);
  } else {
    lines.back().insert(
        0, std::string{kOsc133ZoneEnd} + std::string{kOsc133ZoneFinal});
  }
}

MarkdownRenderOptions MakeMarkdownOptions(
    const TranscriptRenderOptions& options) {
  return {.hyperlinks = options.caps.hyperlinks,
          .code_block_indent = options.code_block_indent};
}

std::vector<std::string> RenderUserRecord(
    const std::string& record_id, const pike::session::UserPromptRecord& value,
    int width, const Theme& theme, const TranscriptRenderOptions& options,
    std::unordered_map<std::string, std::uint32_t>& image_ids,
    std::uint32_t& next_kitty_image_id) {
  std::vector<std::string> out;
  const OutputLayout layout = ComputeOutputLayout(options.output_pad, width);
  if (!TrimAscii(value.text).empty()) {
    const std::vector<std::string> md_lines = RenderMarkdownLines(
        value.text, layout.content_w, theme, MakeMarkdownOptions(options));
    if (!md_lines.empty()) {
      out = RenderBoxedLines(md_lines, width, layout.pad,
                             ThemeToken::kUserMessageBg,
                             theme.FgSgr(ThemeToken::kUserMessageText), theme);
      ApplyOsc133Zone(out);
    }
  }
  if (!value.content_blocks.empty()) {
    auto imgs =
        RenderContentImages(value.content_blocks, "user:" + record_id, width,
                            options, image_ids, next_kitty_image_id);
    out.insert(out.end(), std::make_move_iterator(imgs.begin()),
               std::make_move_iterator(imgs.end()));
  }
  return out;
}

void AppendAssistantThinkingAndText(std::string_view reasoning,
                                    std::string_view text, int width,
                                    const Theme& theme,
                                    const TranscriptRenderOptions& options,
                                    bool collapse_hidden_thinking,
                                    std::vector<std::string>& out,
                                    int* thinking_lines_out = nullptr) {
  if (thinking_lines_out != nullptr) *thinking_lines_out = 0;
  const OutputLayout layout = ComputeOutputLayout(options.output_pad, width);
  const MarkdownRenderOptions md_opts = MakeMarkdownOptions(options);

  if (const std::string_view trimmed = TrimAscii(reasoning); !trimmed.empty()) {
    const std::string thinking_fg = theme.FgSgr(ThemeToken::kThinkingText);
    if (options.hide_thinking) {
      if (collapse_hidden_thinking) {
        for (const std::string& wline :
             WrapAnsiText("Thinking...", layout.content_w)) {
          out.push_back(layout.left_pad + ApplyBaseStyle(wline, thinking_fg, "",
                                                         /*italic=*/true));
        }
      }
    } else {
      for (const std::string& line :
           RenderMarkdownLines(trimmed, layout.content_w, theme, md_opts)) {
        out.push_back(line.empty()
                          ? std::string{}
                          : (layout.left_pad +
                             ApplyBaseStyle(line, thinking_fg, "", true)));
      }
    }
    if (thinking_lines_out != nullptr) {
      *thinking_lines_out = static_cast<int>(out.size());
    }
  }

  if (const std::string_view trimmed = TrimAscii(text); !trimmed.empty()) {
    if (!out.empty()) out.emplace_back();
    for (const std::string& line :
         RenderMarkdownLines(trimmed, layout.content_w, theme, md_opts)) {
      out.push_back(line.empty() ? std::string{} : (layout.left_pad + line));
    }
  }
}

std::vector<std::string> RenderAssistantRecord(
    const pike::session::AssistantTurnRecord& value, int width,
    const Theme& theme, const TranscriptRenderOptions& options,
    int* thinking_lines_out) {
  std::vector<std::string> out;
  const OutputLayout layout = ComputeOutputLayout(options.output_pad, width);
  AppendAssistantThinkingAndText(value.reasoning, value.text, width, theme,
                                 options, /*collapse_hidden_thinking=*/true,
                                 out, thinking_lines_out);

  const bool has_tool_calls = !value.tool_calls.empty();
  std::string footer_msg;
  if (value.stop_reason == "length") {
    footer_msg = "Response was truncated before completion.";
  } else if (!has_tool_calls && value.stop_reason == "aborted") {
    footer_msg = (!value.error_message.empty() &&
                  value.error_message != "Request was aborted")
                     ? SanitizeUntrustedOutput(value.error_message)
                     : "Operation aborted";
  } else if (!has_tool_calls && value.stop_reason == "error") {
    footer_msg =
        "Error: " + (value.error_message.empty()
                         ? std::string{"Unknown error"}
                         : SanitizeUntrustedOutput(value.error_message));
  }

  if (!footer_msg.empty()) {
    if (!out.empty()) out.emplace_back();
    AppendIndentedWrapped(out, theme.Fg(ThemeToken::kError, footer_msg),
                          layout);
  }
  if (!has_tool_calls && !out.empty()) ApplyOsc133Zone(out);
  return out;
}

std::vector<std::string> RenderToolRecord(
    const pike::session::ToolExecutionRecord& value, int width,
    const Theme& theme, const TranscriptRenderOptions& options,
    std::string_view workspace_root,
    std::unordered_map<std::string, std::uint32_t>& image_ids,
    std::uint32_t& next_kitty_image_id) {
  std::vector<std::string> out = RenderToolExecutionCard(
      ToolCardInput{
          .tool_name = value.tool_name,
          .arguments_json = value.arguments_json,
          .content = value.content,
          .error_code = value.error_code,
          .error_message = value.error_message,
          .details_json = value.details_json,
          .state =
              value.success ? ToolCardState::kSuccess : ToolCardState::kError,
      },
      width, theme,
      ToolCardOptions{.expanded = options.expand_tools,
                      .output_pad = options.output_pad,
                      .workspace_root = workspace_root});
  if (!value.content_blocks.empty()) {
    auto imgs =
        RenderContentImages(value.content_blocks, "tool:" + value.tool_call_id,
                            width, options, image_ids, next_kitty_image_id);
    out.insert(out.end(), std::make_move_iterator(imgs.begin()),
               std::make_move_iterator(imgs.end()));
  }
  return out;
}

ExecutionOutputSummary AppendUserBashOutput(std::vector<std::string>& out,
                                            std::string_view raw_output,
                                            const OutputLayout& layout,
                                            const Theme& theme,
                                            bool expand_tools) {
  std::string safe = SanitizeUntrustedOutput(raw_output);
  if (safe.ends_with("\r\n")) {
    safe.resize(safe.size() - 2);
  } else if (!safe.empty() && safe.back() == '\n') {
    safe.pop_back();
  }
  if (safe.empty()) return {};
  return AppendExecutionOutput(out, SplitLines(safe), layout.content_w, theme,
                               ExecutionOutputOptions{
                                   .preview_lines = kTranscriptBashPreviewLines,
                                   .expanded = expand_tools,
                                   .tail_window = true,
                                   .emit_expand_hint = false,
                                   .line_token = ThemeToken::kMuted,
                                   .line_prefix = layout.left_pad,
                               });
}

void BeginUserBashCard(std::vector<std::string>& out, std::string_view command,
                       ThemeToken color_tok, const OutputLayout& layout,
                       const std::string& border, const Theme& theme) {
  out.push_back(border);
  AppendIndentedWrapped(
      out,
      theme.Fg(color_tok, theme.Bold("$ " + SanitizeUntrustedOneLine(command))),
      layout);
}

std::vector<std::string> RenderUserBashRecord(
    const pike::session::UserBashRecord& value, int width, const Theme& theme,
    const TranscriptRenderOptions& options) {
  const ThemeToken color_tok =
      value.exclude_from_context ? ThemeToken::kDim : ThemeToken::kBashMode;
  const OutputLayout layout = ComputeOutputLayout(options.output_pad, width);
  const std::string border = theme.Fg(color_tok, HorizontalRule(width));

  std::vector<std::string> out;
  BeginUserBashCard(out, value.command, color_tok, layout, border, theme);
  const ExecutionOutputSummary preview = AppendUserBashOutput(
      out, value.output, layout, theme, options.expand_tools);

  std::vector<std::string> status_lines;
  if (!options.expand_tools && preview.hidden_lines > 0) {
    status_lines.push_back(
        theme.Fg(
            ThemeToken::kMuted,
            "... " + std::to_string(preview.hidden_lines) + " more lines (") +
        theme.Fg(ThemeToken::kDim, "Ctrl+O") +
        theme.Fg(ThemeToken::kMuted, " to expand)"));
  } else if (options.expand_tools && preview.exceeded_preview) {
    status_lines.push_back(theme.Fg(ThemeToken::kMuted, "(") +
                           theme.Fg(ThemeToken::kDim, "Ctrl+O") +
                           theme.Fg(ThemeToken::kMuted, " to collapse)"));
  }
  if (value.cancelled) {
    status_lines.push_back(theme.Fg(ThemeToken::kWarning, "(cancelled)"));
  } else if (!value.success || value.exit_code != 0) {
    status_lines.push_back(theme.Fg(
        ThemeToken::kError, "(exit " + std::to_string(value.exit_code) + ")"));
  }
  if (value.truncated && !value.full_output_path.empty()) {
    status_lines.push_back(
        theme.Fg(ThemeToken::kWarning,
                 "Output truncated. Full output: " +
                     SanitizeUntrustedOneLine(value.full_output_path)));
  }

  if (!status_lines.empty()) {
    out.emplace_back();
    for (const std::string& status : status_lines) {
      AppendIndentedWrapped(out, status, layout);
    }
  }
  out.push_back(border);
  return out;
}

std::string CombineLiveToolOutput(std::string_view stdout_tail,
                                  std::string_view stderr_tail) {
  if (stdout_tail.empty()) return std::string{stderr_tail};
  if (stderr_tail.empty()) return std::string{stdout_tail};
  std::string combined{stdout_tail};
  if (combined.back() != '\n') combined.push_back('\n');
  combined.append(stderr_tail);
  return combined;
}

std::vector<std::string> RenderLiveActiveTool(
    const pike::session::ActiveToolExecution& tool, int width,
    const Theme& theme, const TranscriptRenderOptions& options,
    std::string_view workspace_root) {
  const std::string combined =
      CombineLiveToolOutput(tool.stdout_tail, tool.stderr_tail);
  return RenderToolExecutionCard(
      ToolCardInput{
          .tool_name = tool.tool_name,
          .arguments_json = tool.arguments_json,
          .content = combined,
          .progress_json = tool.progress_json,
          .state = ToolCardState::kPending,
      },
      width, theme,
      ToolCardOptions{.expanded = options.expand_tools,
                      .output_pad = options.output_pad,
                      .workspace_root = workspace_root});
}

std::vector<std::string> RenderLiveUserBash(
    const LiveUserBashState& bash, int width, const Theme& theme,
    const TranscriptRenderOptions& options) {
  const ThemeToken color_tok =
      bash.exclude_from_context ? ThemeToken::kDim : ThemeToken::kBashMode;
  const OutputLayout layout = ComputeOutputLayout(options.output_pad, width);
  const std::string border = theme.Fg(color_tok, HorizontalRule(width));

  std::vector<std::string> out;
  BeginUserBashCard(out, bash.command, color_tok, layout, border, theme);
  (void)AppendUserBashOutput(out, bash.output, layout, theme, false);

  out.emplace_back();
  const std::string frame =
      bash.spinner_frame.empty() ? std::string{"⠋"} : bash.spinner_frame;
  const std::string cancel_key =
      bash.cancel_key.empty() ? std::string{"esc"} : bash.cancel_key;
  AppendIndentedWrapped(
      out,
      theme.Fg(color_tok, frame) + " " +
          theme.Fg(ThemeToken::kMuted,
                   "Running... (" + cancel_key + " to cancel)"),
      layout);
  out.push_back(border);
  return out;
}

void AppendLiveBlock(std::vector<std::string>& lines,
                     std::vector<std::string> block) {
  if (block.empty()) return;
  if (!lines.empty()) lines.emplace_back();
  lines.insert(lines.end(), std::make_move_iterator(block.begin()),
               std::make_move_iterator(block.end()));
}

std::vector<std::string> RenderSummaryCard(
    std::string_view label, std::string_view collapsed_text,
    std::string_view expanded_markdown, int width, const Theme& theme,
    const TranscriptRenderOptions& options) {
  const OutputLayout layout = ComputeOutputLayout(options.output_pad, width);
  std::vector<std::string> content =
      WrapAnsiText(theme.Fg(ThemeToken::kCustomMessageLabel, theme.Bold(label)),
                   layout.content_w);
  content.emplace_back();

  if (options.expand_tools) {
    auto md_lines = RenderMarkdownLines(expanded_markdown, layout.content_w,
                                        theme, MakeMarkdownOptions(options));
    content.insert(content.end(), std::make_move_iterator(md_lines.begin()),
                   std::make_move_iterator(md_lines.end()));
  } else {
    const std::string hint =
        theme.Fg(ThemeToken::kCustomMessageText,
                 std::string{collapsed_text} + " (") +
        theme.Fg(ThemeToken::kDim, "Ctrl+O") +
        theme.Fg(ThemeToken::kCustomMessageText, " to expand)");
    auto wrapped = WrapAnsiText(hint, layout.content_w);
    content.insert(content.end(), std::make_move_iterator(wrapped.begin()),
                   std::make_move_iterator(wrapped.end()));
  }
  return RenderBoxedLines(content, width, layout.pad,
                          ThemeToken::kCustomMessageBg,
                          theme.FgSgr(ThemeToken::kCustomMessageText), theme);
}

std::vector<std::string> RenderBackgroundDeltaRecord(
    const pike::session::RuntimeContextDeltaRecord& value, int width,
    const Theme& theme, const TranscriptRenderOptions& options) {
  if (value.kind != "background_job_completed" &&
      value.kind != "background_job_cleanup") {
    return {};
  }
  const std::string safe = SanitizeUntrustedOutput(value.content);
  const std::string_view trimmed = TrimAscii(safe);
  if (trimmed.empty()) return {};
  const std::size_t nl = trimmed.find('\n');
  const std::string first_line = SanitizeUntrustedOneLine(
      nl == std::string_view::npos ? trimmed : trimmed.substr(0, nl));
  return RenderSummaryCard("[background]", first_line, safe, width, theme,
                           options);
}

}  // namespace

std::string FormatCompactCount(std::int64_t value) {
  std::array<char, 32> buf{};
  if (value >= 1'000'000) {
    std::snprintf(buf.data(), buf.size(), "%.1fM",
                  static_cast<double>(value) / 1'000'000.0);
    return buf.data();
  }
  if (value >= 1'000) {
    std::snprintf(buf.data(), buf.size(), "%.1fk",
                  static_cast<double>(value) / 1'000.0);
    return buf.data();
  }
  return std::to_string(value);
}

void TranscriptView::ToggleRecordExpanded(const std::string& record_id) {
  if (record_id.empty()) return;
  if (const auto it = record_overrides_.find(record_id);
      it != record_overrides_.end()) {
    record_overrides_.erase(it);
    return;
  }
  OverrideKind kind = OverrideKind::kUnknown;
  for (const CardSpan& span : last_layout_meta_.card_spans) {
    if (span.record_id == record_id) {
      kind = span.is_tool ? OverrideKind::kTool
                          : (span.is_thinking ? OverrideKind::kThinking
                                              : OverrideKind::kUnknown);
      break;
    }
  }
  record_overrides_.emplace(record_id, kind);
}

void TranscriptView::ClearRecordOverrides() { record_overrides_.clear(); }

void TranscriptView::ClearToolOverrides() {
  std::erase_if(record_overrides_, [](const auto& item) {
    return item.second == OverrideKind::kTool;
  });
}

void TranscriptView::ClearThinkingOverrides() {
  std::erase_if(record_overrides_, [](const auto& item) {
    return item.second == OverrideKind::kThinking;
  });
}

std::vector<std::string> TranscriptView::Render(
    const pike::session::ReadModelBase& base, int width, const Theme& theme,
    const TranscriptRenderOptions& options) {
  width = std::max(1, width);
  const CacheKey base_key{
      .width = width,
      .generation = generation_,
      .expand_tools = options.expand_tools,
      .hide_thinking = options.hide_thinking,
      .show_images = options.show_images,
      .image_width_cells = options.image_width_cells,
      .output_pad = options.output_pad,
      .code_block_indent = options.code_block_indent,
      .workspace_root = base.cwd,
      .image_protocol = options.caps.images,
      .hyperlinks = options.caps.hyperlinks,
  };
  last_layout_meta_ = {};
  std::vector<std::string> lines = startup_header_lines_;

  for (const pike::session::ReadRecord* rec :
       pike::session::ActiveLineageRecords(base)) {
    const std::string& id = rec->id;
    TranscriptRenderOptions rec_options = options;
    CacheKey rec_key = base_key;
    const auto ov_it = record_overrides_.find(id);
    const bool toggled = (ov_it != record_overrides_.end());
    if (std::holds_alternative<pike::session::ToolExecutionRecord>(
            rec->record)) {
      if (toggled && ov_it->second == OverrideKind::kUnknown) {
        ov_it->second = OverrideKind::kTool;
      }
      rec_options.expand_tools = (options.expand_tools != toggled);
      rec_key.expand_tools = rec_options.expand_tools;
    } else if (std::holds_alternative<pike::session::AssistantTurnRecord>(
                   rec->record)) {
      if (toggled && ov_it->second == OverrideKind::kUnknown) {
        ov_it->second = OverrideKind::kThinking;
      }
      rec_options.hide_thinking = (options.hide_thinking != toggled);
      rec_key.hide_thinking = rec_options.hide_thinking;
    }

    auto cache_it = cache_.find(id);
    if (cache_it == cache_.end() || !(cache_it->second.key == rec_key)) {
      ++cache_misses_;
      CachedEntry entry{.key = rec_key};
      entry.lines = RenderRecord(id, rec->record, width, theme, rec_options,
                                 base.cwd, &entry.thinking_line_count);
      cache_it = cache_.insert_or_assign(id, std::move(entry)).first;
    }
    if (!cache_it->second.lines.empty()) {
      if (!lines.empty()) lines.emplace_back();
      const int start_row = static_cast<int>(lines.size());
      lines.insert(lines.end(), cache_it->second.lines.begin(),
                   cache_it->second.lines.end());
      const int end_row = static_cast<int>(lines.size());
      if (std::holds_alternative<pike::session::UserPromptRecord>(
              rec->record)) {
        last_layout_meta_.prompt_rows.push_back(start_row);
      } else if (std::holds_alternative<pike::session::ToolExecutionRecord>(
                     rec->record)) {
        last_layout_meta_.card_spans.push_back(
            {id, start_row, end_row, true, false});
      } else if (std::holds_alternative<pike::session::AssistantTurnRecord>(
                     rec->record) &&
                 cache_it->second.thinking_line_count > 0) {
        last_layout_meta_.card_spans.push_back(
            {id, start_row,
             std::min(end_row,
                      start_row + cache_it->second.thinking_line_count),
             false, true});
      }
    }
  }

  for (const TranscriptNotice& notice : notices_) {
    AppendLiveBlock(lines, RenderNotice(notice, width, theme, options));
  }
  AppendLiveTail(base, width, theme, options, lines);
  return lines;
}

std::vector<std::string> TranscriptView::RenderRecord(
    const std::string& record_id,
    const pike::session::ConversationRecord& record, int width,
    const Theme& theme, const TranscriptRenderOptions& options,
    std::string_view workspace_root, int* thinking_lines_out) {
  if (thinking_lines_out != nullptr) *thinking_lines_out = 0;
  return std::visit(
      [&](const auto& value) -> std::vector<std::string> {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, pike::session::UserPromptRecord>) {
          return RenderUserRecord(record_id, value, width, theme, options,
                                  image_ids_, next_kitty_image_id_);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantTurnRecord>) {
          return RenderAssistantRecord(value, width, theme, options,
                                       thinking_lines_out);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ToolExecutionRecord>) {
          return RenderToolRecord(value, width, theme, options, workspace_root,
                                  image_ids_, next_kitty_image_id_);
        } else if constexpr (std::is_same_v<T, pike::session::UserBashRecord>) {
          return RenderUserBashRecord(value, width, theme, options);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BranchSummaryRecord>) {
          return RenderSummaryCard("[branch]", "Branch summary",
                                   "**Branch Summary**\n\n" + value.summary,
                                   width, theme, options);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CompactionBoundaryRecord>) {
          const std::string collapsed =
              "Compacted from " + FormatGroupedInteger(value.tokens_before) +
              " tokens";
          return RenderSummaryCard("[compaction]", collapsed,
                                   "**" + collapsed + "**\n\n" + value.summary,
                                   width, theme, options);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::RuntimeContextDeltaRecord>) {
          return RenderBackgroundDeltaRecord(value, width, theme, options);
        } else if constexpr (
            std::is_same_v<T, pike::session::SessionGenesisRecord> ||
            std::is_same_v<T, pike::session::ModelChangeRecord> ||
            std::is_same_v<T, pike::session::ThinkingLevelChangeRecord> ||
            std::is_same_v<T, pike::session::UsageRecord> ||
            std::is_same_v<T, pike::session::LabelRecord> ||
            std::is_same_v<T, pike::session::SessionInfoRecord>) {
          return {};
        } else {
          static_assert(false, "unhandled conversation record");
        }
      },
      record);
}

std::vector<std::string> TranscriptView::RenderNotice(
    const TranscriptNotice& notice, int width, const Theme& theme,
    const TranscriptRenderOptions& options) {
  const OutputLayout layout = ComputeOutputLayout(options.output_pad, width);
  std::vector<std::string> out;

  switch (notice.kind) {
    case TranscriptNotice::Kind::kAborted: {
      const std::string text = notice.body.empty()
                                   ? std::string{"Operation aborted"}
                                   : SanitizeUntrustedOutput(notice.body);
      AppendIndentedWrapped(out, theme.Fg(ThemeToken::kError, text), layout);
      break;
    }
    case TranscriptNotice::Kind::kError: {
      std::string detail = SanitizeUntrustedOutput(notice.title);
      if (!notice.body.empty()) {
        if (!detail.empty()) detail += ": ";
        detail += SanitizeUntrustedOutput(notice.body);
      }
      if (detail.empty()) detail = "Unknown error";
      AppendIndentedWrapped(
          out, theme.Fg(ThemeToken::kError, "Error: " + detail), layout);
      break;
    }
    case TranscriptNotice::Kind::kPartialAssistant: {
      if (!TrimAscii(notice.body).empty()) {
        for (const std::string& line :
             RenderMarkdownLines(notice.body, layout.content_w, theme,
                                 MakeMarkdownOptions(options))) {
          out.push_back(line.empty() ? std::string{}
                                     : (layout.left_pad + line));
        }
      }
      break;
    }
    case TranscriptNotice::Kind::kInfo: {
      if (!notice.title.empty()) {
        AppendIndentedWrapped(
            out, theme.Fg(ThemeToken::kAccent, theme.Bold(notice.title)),
            layout);
      }
      if (!notice.body.empty()) {
        for (const std::string& raw : SplitLines(notice.body)) {
          if (raw.empty()) {
            out.emplace_back();
          } else {
            AppendIndentedWrapped(out, raw, layout);
          }
        }
      }
      break;
    }
  }
  return out;
}

void TranscriptView::AppendLiveTail(const pike::session::ReadModelBase& base,
                                    int width, const Theme& theme,
                                    const TranscriptRenderOptions& options,
                                    std::vector<std::string>& lines) const {
  std::vector<std::string> assistant_tail;
  AppendAssistantThinkingAndText(
      base.streaming_reasoning, base.streaming_text, width, theme, options,
      /*collapse_hidden_thinking=*/false, assistant_tail);
  if (!assistant_tail.empty()) {
    assistant_tail.front().insert(0, kOsc133ZoneStart);
  }
  AppendLiveBlock(lines, std::move(assistant_tail));

  for (const pike::session::ActiveToolExecution& tool : base.active_tools) {
    AppendLiveBlock(
        lines, RenderLiveActiveTool(tool, width, theme, options, base.cwd));
  }
  if (options.live_user_bash != nullptr && options.live_user_bash->active) {
    AppendLiveBlock(lines, RenderLiveUserBash(*options.live_user_bash, width,
                                              theme, options));
  }
}

}  // namespace pike::tui
