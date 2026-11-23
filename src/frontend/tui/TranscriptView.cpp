#include "TranscriptView.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "pike/support/AlwaysFalse.hpp"
#include "pike/support/ImageUtils.hpp"

#include <algorithm>
#include <cstdio>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui {
namespace {

constexpr int kCollapsedToolPreviewLines = 6;
constexpr std::size_t kCollapsedToolPreviewBytes = 1200;

std::string TailBytes(std::string_view text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return std::string{text};
  }
  std::size_t start = text.size() - max_bytes;
  while (start < text.size() &&
         (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) {
    ++start;
  }
  return "...\n" + std::string{text.substr(start)};
}

std::vector<std::string> SplitRawLines(std::string_view text) {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (start <= text.size()) {
    const std::size_t nl = text.find('\n', start);
    if (nl == std::string_view::npos) {
      out.emplace_back(text.substr(start));
      break;
    }
    std::string_view seg = text.substr(start, nl - start);
    if (!seg.empty() && seg.back() == '\r') {
      seg.remove_suffix(1);
    }
    out.emplace_back(seg);
    start = nl + 1;
  }
  return out;
}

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
    if (img == nullptr) {
      continue;
    }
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
      if (next_kitty_image_id == 0) {
        next_kitty_image_id = 1;
      }
    }
    std::vector<std::string> img_lines =
        RenderInlineImageLines(img->data, img->mime_type, px_w, px_h, max_cols,
                               proto, CellDimensions{}, kitty_id);
    out.insert(out.end(), std::make_move_iterator(img_lines.begin()),
               std::make_move_iterator(img_lines.end()));
  }
  return out;
}

}  // namespace

std::string FormatCompactCount(std::int64_t value) {
  char buf[32];
  if (value >= 1'000'000) {
    std::snprintf(buf, sizeof(buf), "%.1fM",
                  static_cast<double>(value) / 1'000'000.0);
    return buf;
  }
  if (value >= 1'000) {
    std::snprintf(buf, sizeof(buf), "%.1fk",
                  static_cast<double>(value) / 1'000.0);
    return buf;
  }
  return std::to_string(value);
}

std::vector<std::string> TranscriptView::Render(
    const pike::session::ReadModelBase& base, int width, const Theme& theme,
    const TranscriptRenderOptions& options) {
  if (width < 1) {
    width = 1;
  }
  std::vector<std::string> lines;
  for (const pike::session::ReadRecord* rec :
       pike::session::ActiveLineageRecords(base)) {
    const std::string& id = rec->id;
    auto cache_it = cache_.find(id);
    const bool hit =
        cache_it != cache_.end() && cache_it->second.width == width &&
        cache_it->second.generation == generation_ &&
        cache_it->second.expand_tools == options.expand_tools &&
        cache_it->second.hide_thinking == options.hide_thinking &&
        cache_it->second.show_images == options.show_images &&
        cache_it->second.image_width_cells == options.image_width_cells &&
        cache_it->second.output_pad == options.output_pad &&
        cache_it->second.code_block_indent == options.code_block_indent &&
        cache_it->second.image_protocol == options.caps.images &&
        cache_it->second.hyperlinks == options.caps.hyperlinks;
    if (!hit) {
      ++cache_misses_;
      CachedEntry entry;
      entry.width = width;
      entry.generation = generation_;
      entry.expand_tools = options.expand_tools;
      entry.hide_thinking = options.hide_thinking;
      entry.show_images = options.show_images;
      entry.image_width_cells = options.image_width_cells;
      entry.output_pad = options.output_pad;
      entry.code_block_indent = options.code_block_indent;
      entry.image_protocol = options.caps.images;
      entry.hyperlinks = options.caps.hyperlinks;
      entry.lines = RenderRecord(id, rec->record, width, theme, options);
      cache_it = cache_.insert_or_assign(id, std::move(entry)).first;
    }
    if (!cache_it->second.lines.empty()) {
      if (!lines.empty()) {
        lines.emplace_back();
      }
      lines.insert(lines.end(), cache_it->second.lines.begin(),
                   cache_it->second.lines.end());
    }
  }

  for (const TranscriptNotice& notice : notices_) {
    std::vector<std::string> nlines =
        RenderNotice(notice, width, theme, options);
    if (!nlines.empty()) {
      if (!lines.empty()) {
        lines.emplace_back();
      }
      lines.insert(lines.end(), std::make_move_iterator(nlines.begin()),
                   std::make_move_iterator(nlines.end()));
    }
  }

  return lines;
}

namespace {

constexpr int kBashPreviewLines = 20;
constexpr std::string_view kOsc133ZoneStart = "\x1b]133;A\x07";
constexpr std::string_view kOsc133ZoneEnd = "\x1b]133;B\x07";
constexpr std::string_view kOsc133ZoneFinal = "\x1b]133;C\x07";

int EffectiveOutputPad(int requested_pad, int width) {
  return std::clamp(requested_pad, 0, std::max(0, (width - 1) / 2));
}

std::string_view TrimWhitespace(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' ||
                           text.front() == '\r' || text.front() == '\n')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' ||
                           text.back() == '\r' || text.back() == '\n')) {
    text.remove_suffix(1);
  }
  return text;
}

std::string FormatGroupedInteger(std::int64_t value) {
  const bool neg = value < 0;
  std::string digits = std::to_string(neg ? -value : value);
  std::string out;
  out.reserve(digits.size() + digits.size() / 3 + (neg ? 1 : 0));
  if (neg) {
    out.push_back('-');
  }
  for (std::size_t i = 0; i < digits.size(); ++i) {
    if (i > 0 && (digits.size() - i) % 3 == 0) {
      out.push_back(',');
    }
    out.push_back(digits[i]);
  }
  return out;
}

std::string HorizontalRule(int width) {
  std::string rule;
  rule.reserve(static_cast<std::size_t>(std::max(1, width)) * 3);
  for (int i = 0; i < std::max(1, width); ++i) {
    rule += "─";
  }
  return rule;
}

void ApplyOsc133Zone(std::vector<std::string>& lines) {
  if (lines.empty()) {
    return;
  }
  lines.front().insert(0, kOsc133ZoneStart);
  if (lines.size() == 1) {
    lines.back().append(kOsc133ZoneEnd);
    lines.back().append(kOsc133ZoneFinal);
  } else {
    lines.back().insert(
        0, std::string{kOsc133ZoneEnd} + std::string{kOsc133ZoneFinal});
  }
}

std::string ApplyBaseStyle(std::string_view text, std::string_view fg_sgr,
                           std::string_view bg_sgr, bool italic) {
  const std::string base_sgr =
      std::string{bg_sgr} + std::string{fg_sgr} + (italic ? "\x1b[3m" : "");
  if (base_sgr.empty()) {
    return std::string{text};
  }

  std::string out;
  out.reserve(text.size() + base_sgr.size() * 2 + 8);
  out += base_sgr;

  std::size_t i = 0;
  while (i < text.size()) {
    if (text[i] == '\x1b' && i + 1 < text.size()) {
      const char next = text[i + 1];
      if (next == '[') {
        std::size_t j = i + 2;
        while (j < text.size() &&
               !(static_cast<unsigned char>(text[j]) >= 0x40 &&
                 static_cast<unsigned char>(text[j]) <= 0x7E)) {
          ++j;
        }
        if (j >= text.size()) {
          out.append(text.substr(i));
          break;
        }
        if (text[j] == 'm') {
          const std::string_view params = text.substr(i + 2, j - (i + 2));
          if (params.empty() || params == "0") {
            out.append(text.substr(i, j + 1 - i));
            if (j + 1 < text.size()) {
              out += base_sgr;
            }
          } else if (params == "23" && italic) {
            // Keep outer italic active across nested emphasis spans.
          } else if (params == "39" && !fg_sgr.empty()) {
            out += fg_sgr;
          } else if (params == "49" && !bg_sgr.empty()) {
            out += bg_sgr;
          } else {
            out.append(text.substr(i, j + 1 - i));
          }
        } else {
          out.append(text.substr(i, j + 1 - i));
        }
        i = j + 1;
        continue;
      }
      if (next == ']' || next == '_' || next == 'P') {
        std::size_t j = i + 2;
        while (j < text.size()) {
          if (text[j] == '\x07') {
            ++j;
            break;
          }
          if (text[j] == '\x1b' && j + 1 < text.size() && text[j + 1] == '\\') {
            j += 2;
            break;
          }
          ++j;
        }
        out.append(text.substr(i, j - i));
        i = j;
        continue;
      }
    }
    out.push_back(text[i]);
    ++i;
  }

  if (!out.ends_with("\x1b[0m")) {
    out += "\x1b[0m";
  }
  return out;
}

std::vector<std::string> RenderBoxedLines(
    const std::vector<std::string>& content_lines, int width, int pad,
    ThemeToken bg_token, std::string_view default_fg_sgr, const Theme& theme) {
  if (content_lines.empty()) {
    return {};
  }
  const std::string bg_sgr = theme.BgSgr(bg_token);
  const std::string left_pad(static_cast<std::size_t>(pad), ' ');
  const std::string blank_pad_line = ApplyBaseStyle(
      std::string(static_cast<std::size_t>(width), ' '), "", bg_sgr, false);

  std::vector<std::string> out;
  out.reserve(content_lines.size() + 2);
  out.push_back(blank_pad_line);
  for (const std::string& line : content_lines) {
    std::string padded = left_pad + line;
    int vis = VisibleWidth(padded);
    if (vis > width) {
      padded = SliceByColumn(padded, 0, width).text;
      vis = VisibleWidth(padded);
    }
    if (vis < width) {
      padded.append(static_cast<std::size_t>(width - vis), ' ');
    }
    out.push_back(ApplyBaseStyle(padded, default_fg_sgr, bg_sgr, false));
  }
  out.push_back(blank_pad_line);
  return out;
}

MarkdownRenderOptions MakeMarkdownOptions(
    const TranscriptRenderOptions& options) {
  return MarkdownRenderOptions{
      .hyperlinks = options.caps.hyperlinks,
      .code_block_indent = options.code_block_indent,
  };
}

std::vector<std::string> RenderUserRecord(
    const std::string& record_id, const pike::session::UserPromptRecord& value,
    int width, const Theme& theme, const TranscriptRenderOptions& options,
    std::unordered_map<std::string, std::uint32_t>& image_ids,
    std::uint32_t& next_kitty_image_id) {
  std::vector<std::string> out;
  const int pad = EffectiveOutputPad(options.output_pad, width);
  const int content_w = std::max(1, width - pad * 2);

  if (!TrimWhitespace(value.text).empty()) {
    const std::vector<std::string> md_lines = RenderMarkdownLines(
        value.text, content_w, theme, MakeMarkdownOptions(options));
    if (!md_lines.empty()) {
      out = RenderBoxedLines(md_lines, width, pad, ThemeToken::kUserMessageBg,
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

std::vector<std::string> RenderAssistantRecord(
    const pike::session::AssistantTurnRecord& value, int width,
    const Theme& theme, const TranscriptRenderOptions& options) {
  std::vector<std::string> out;
  const int pad = EffectiveOutputPad(options.output_pad, width);
  const int content_w = std::max(1, width - pad * 2);
  const std::string left_pad(static_cast<std::size_t>(pad), ' ');
  const MarkdownRenderOptions md_opts = MakeMarkdownOptions(options);

  const std::string_view trimmed_reasoning = TrimWhitespace(value.reasoning);
  if (!trimmed_reasoning.empty()) {
    const std::string thinking_fg = theme.FgSgr(ThemeToken::kThinkingText);
    if (options.hide_thinking) {
      for (const std::string& wline : WrapAnsiText("Thinking...", content_w)) {
        out.push_back(left_pad +
                      ApplyBaseStyle(wline, thinking_fg, "", /*italic=*/true));
      }
    } else {
      const std::vector<std::string> t_lines =
          RenderMarkdownLines(trimmed_reasoning, content_w, theme, md_opts);
      for (const std::string& line : t_lines) {
        if (line.empty()) {
          out.emplace_back();
        } else {
          out.push_back(left_pad +
                        ApplyBaseStyle(line, thinking_fg, "", /*italic=*/true));
        }
      }
    }
  }

  const std::string_view trimmed_text = TrimWhitespace(value.text);
  if (!trimmed_text.empty()) {
    if (!out.empty()) {
      out.emplace_back();
    }
    const std::vector<std::string> md_lines =
        RenderMarkdownLines(trimmed_text, content_w, theme, md_opts);
    for (const std::string& line : md_lines) {
      out.push_back(line.empty() ? std::string{} : (left_pad + line));
    }
  }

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
    if (!out.empty()) {
      out.emplace_back();
    }
    for (const std::string& wline :
         WrapAnsiText(theme.Fg(ThemeToken::kError, footer_msg), content_w)) {
      out.push_back(left_pad + wline);
    }
  }

  if (!has_tool_calls && !out.empty()) {
    ApplyOsc133Zone(out);
  }
  return out;
}

std::vector<std::string> SelectToolDisplayLines(const std::string& content,
                                                bool expand_tools,
                                                const Theme& theme) {
  const std::string clipped =
      expand_tools ? content : TailBytes(content, kCollapsedToolPreviewBytes);
  const std::vector<std::string> raw_lines = SplitRawLines(clipped);
  if (expand_tools ||
      static_cast<int>(raw_lines.size()) <= kCollapsedToolPreviewLines) {
    return raw_lines;
  }
  const std::size_t keep = static_cast<std::size_t>(kCollapsedToolPreviewLines);
  const std::size_t hidden = raw_lines.size() - keep;
  std::vector<std::string> display;
  display.reserve(keep + 1);
  display.push_back(theme.Dim("... (" + std::to_string(hidden) +
                              " more lines — Ctrl+O to expand)"));
  for (std::size_t i = raw_lines.size() - keep; i < raw_lines.size(); ++i) {
    display.push_back(raw_lines[i]);
  }
  return display;
}

std::vector<std::string> RenderToolRecord(
    const pike::session::ToolExecutionRecord& value, int width,
    const Theme& theme, const TranscriptRenderOptions& options,
    std::unordered_map<std::string, std::uint32_t>& image_ids,
    std::uint32_t& next_kitty_image_id) {
  std::vector<std::string> out;
  const ThemeToken border_tok =
      value.success ? ThemeToken::kBorderMuted : ThemeToken::kError;
  const std::string bar = theme.Fg(border_tok, "│ ");
  const std::string safe_tool_name = SanitizeUntrustedOneLine(value.tool_name);
  std::string header =
      theme.Bold(theme.Fg(ThemeToken::kToolTitle, "tool> " + safe_tool_name)) +
      " " +
      theme.Fg(value.success ? ThemeToken::kSuccess : ThemeToken::kError,
               value.success ? "[ok]" : "[failed]");
  if (!options.expand_tools && !value.content.empty()) {
    header += theme.Dim("  (Ctrl+O expand)");
  }
  out.push_back(bar + TruncateToWidth(header, std::max(1, width - 2)));

  if (!value.arguments_json.empty()) {
    const std::string safe_args =
        SanitizeUntrustedOneLine(value.arguments_json);
    const std::string args =
        "  " + TruncateToWidth(safe_args, std::max(1, width - 4));
    out.push_back(bar + theme.Fg(ThemeToken::kMuted, args));
  }
  if (!value.content.empty()) {
    const int body_w = std::max(1, width - 2);
    const std::string safe_content = SanitizeUntrustedOutput(value.content);
    for (const std::string& raw :
         SelectToolDisplayLines(safe_content, options.expand_tools, theme)) {
      ThemeToken tok = ThemeToken::kToolOutput;
      if (value.tool_name == "edit" && raw.starts_with('+')) {
        tok = ThemeToken::kToolDiffAdded;
      } else if (value.tool_name == "edit" && raw.starts_with('-')) {
        tok = ThemeToken::kToolDiffRemoved;
      }
      for (const std::string& wline :
           WrapAnsiText(theme.Fg(tok, raw), body_w)) {
        out.push_back(bar + wline);
      }
    }
  }
  if (!value.content_blocks.empty()) {
    auto imgs =
        RenderContentImages(value.content_blocks, "tool:" + value.tool_call_id,
                            width, options, image_ids, next_kitty_image_id);
    out.insert(out.end(), std::make_move_iterator(imgs.begin()),
               std::make_move_iterator(imgs.end()));
  }
  return out;
}

std::vector<std::string> RenderUserBashRecord(
    const pike::session::UserBashRecord& value, int width, const Theme& theme,
    const TranscriptRenderOptions& options) {
  const ThemeToken color_tok =
      value.exclude_from_context ? ThemeToken::kDim : ThemeToken::kBashMode;
  const int pad = EffectiveOutputPad(options.output_pad, width);
  const int content_w = std::max(1, width - pad * 2);
  const std::string left_pad(static_cast<std::size_t>(pad), ' ');
  const std::string border = theme.Fg(color_tok, HorizontalRule(width));

  std::vector<std::string> out;
  out.push_back(border);

  const std::string safe_command = SanitizeUntrustedOneLine(value.command);
  const std::string header =
      theme.Fg(color_tok, theme.Bold("$ " + safe_command));
  for (const std::string& wline : WrapAnsiText(header, content_w)) {
    out.push_back(left_pad + wline);
  }

  std::string safe_output = SanitizeUntrustedOutput(value.output);
  if (safe_output.ends_with("\r\n")) {
    safe_output.resize(safe_output.size() - 2);
  } else if (!safe_output.empty() && safe_output.back() == '\n') {
    safe_output.pop_back();
  }

  std::size_t hidden_lines = 0;
  bool exceeded_preview = false;
  if (!safe_output.empty()) {
    const std::vector<std::string> raw_lines = SplitRawLines(safe_output);
    const std::size_t preview_count = std::min<std::size_t>(
        raw_lines.size(), static_cast<std::size_t>(kBashPreviewLines));
    const std::size_t hidden_logical = raw_lines.size() - preview_count;
    const std::size_t start_idx = options.expand_tools ? 0 : hidden_logical;

    std::vector<std::string> visual_lines;
    for (std::size_t i = start_idx; i < raw_lines.size(); ++i) {
      const std::string styled = theme.Fg(ThemeToken::kMuted, raw_lines[i]);
      const std::vector<std::string> wrapped = WrapAnsiText(styled, content_w);
      visual_lines.insert(visual_lines.end(), wrapped.begin(), wrapped.end());
    }

    exceeded_preview =
        raw_lines.size() > static_cast<std::size_t>(kBashPreviewLines) ||
        visual_lines.size() > static_cast<std::size_t>(kBashPreviewLines);
    std::size_t visual_start = 0;
    if (!options.expand_tools &&
        visual_lines.size() > static_cast<std::size_t>(kBashPreviewLines)) {
      visual_start =
          visual_lines.size() - static_cast<std::size_t>(kBashPreviewLines);
    }
    hidden_lines = hidden_logical + visual_start;

    out.emplace_back();
    for (std::size_t i = visual_start; i < visual_lines.size(); ++i) {
      out.push_back(visual_lines[i].empty() ? std::string{}
                                            : (left_pad + visual_lines[i]));
    }
  }

  std::vector<std::string> status_lines;
  if (!options.expand_tools && hidden_lines > 0) {
    status_lines.push_back(
        theme.Fg(ThemeToken::kMuted,
                 "... " + std::to_string(hidden_lines) + " more lines (") +
        theme.Fg(ThemeToken::kDim, "Ctrl+O") +
        theme.Fg(ThemeToken::kMuted, " to expand)"));
  } else if (options.expand_tools && exceeded_preview) {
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
      for (const std::string& wline : WrapAnsiText(status, content_w)) {
        out.push_back(left_pad + wline);
      }
    }
  }

  out.push_back(border);
  return out;
}

std::vector<std::string> RenderSummaryCard(
    std::string_view label, std::string_view collapsed_text,
    std::string_view expanded_markdown, int width, const Theme& theme,
    const TranscriptRenderOptions& options) {
  const int pad = EffectiveOutputPad(options.output_pad, width);
  const int content_w = std::max(1, width - pad * 2);
  std::vector<std::string> content;

  const std::string label_line =
      theme.Fg(ThemeToken::kCustomMessageLabel, theme.Bold(label));
  for (const std::string& wline : WrapAnsiText(label_line, content_w)) {
    content.push_back(wline);
  }
  content.emplace_back();

  if (options.expand_tools) {
    const std::vector<std::string> md_lines = RenderMarkdownLines(
        expanded_markdown, content_w, theme, MakeMarkdownOptions(options));
    content.insert(content.end(), md_lines.begin(), md_lines.end());
  } else {
    const std::string hint =
        theme.Fg(ThemeToken::kCustomMessageText,
                 std::string{collapsed_text} + " (") +
        theme.Fg(ThemeToken::kDim, "Ctrl+O") +
        theme.Fg(ThemeToken::kCustomMessageText, " to expand)");
    for (const std::string& wline : WrapAnsiText(hint, content_w)) {
      content.push_back(wline);
    }
  }

  return RenderBoxedLines(content, width, pad, ThemeToken::kCustomMessageBg,
                          theme.FgSgr(ThemeToken::kCustomMessageText), theme);
}

std::vector<std::string> RenderBranchSummaryRecord(
    const pike::session::BranchSummaryRecord& value, int width,
    const Theme& theme, const TranscriptRenderOptions& options) {
  const std::string expanded_md = "**Branch Summary**\n\n" + value.summary;
  return RenderSummaryCard("[branch]", "Branch summary", expanded_md, width,
                           theme, options);
}

std::vector<std::string> RenderCompactionRecord(
    const pike::session::CompactionBoundaryRecord& value, int width,
    const Theme& theme, const TranscriptRenderOptions& options) {
  const std::string token_str = FormatGroupedInteger(value.tokens_before);
  const std::string collapsed = "Compacted from " + token_str + " tokens";
  const std::string expanded_md = "**" + collapsed + "**\n\n" + value.summary;
  return RenderSummaryCard("[compaction]", collapsed, expanded_md, width, theme,
                           options);
}

std::vector<std::string> RenderCustomMessageRecord(
    const pike::session::CustomMessageRecord& value, int width,
    const Theme& theme, const TranscriptRenderOptions& options) {
  if (!value.display) {
    return {};
  }
  const int pad = EffectiveOutputPad(options.output_pad, width);
  const int content_w = std::max(1, width - pad * 2);

  const std::string type_name =
      value.custom_type.empty() ? std::string{"custom"}
                                : SanitizeUntrustedOneLine(value.custom_type);
  std::vector<std::string> content;
  const std::string label_line = theme.Fg(ThemeToken::kCustomMessageLabel,
                                          theme.Bold("[" + type_name + "]"));
  for (const std::string& wline : WrapAnsiText(label_line, content_w)) {
    content.push_back(wline);
  }

  std::string body_text = value.content_text;
  if (body_text.empty() && !value.content_blocks.empty()) {
    for (const pike::ai::ContentBlock& blk : value.content_blocks) {
      if (const auto* tb = std::get_if<pike::ai::TextBlock>(&blk)) {
        if (!body_text.empty()) {
          body_text.push_back('\n');
        }
        body_text += tb->text;
      }
    }
  }
  if (!TrimWhitespace(body_text).empty()) {
    content.emplace_back();
    const std::vector<std::string> md_lines = RenderMarkdownLines(
        body_text, content_w, theme, MakeMarkdownOptions(options));
    content.insert(content.end(), md_lines.begin(), md_lines.end());
  }

  return RenderBoxedLines(content, width, pad, ThemeToken::kCustomMessageBg,
                          theme.FgSgr(ThemeToken::kCustomMessageText), theme);
}

}  // namespace

std::vector<std::string> TranscriptView::RenderRecord(
    const std::string& record_id,
    const pike::session::ConversationRecord& record, int width,
    const Theme& theme, const TranscriptRenderOptions& options) {
  return std::visit(
      [&](const auto& value) -> std::vector<std::string> {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, pike::session::UserPromptRecord>) {
          return RenderUserRecord(record_id, value, width, theme, options,
                                  image_ids_, next_kitty_image_id_);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantTurnRecord>) {
          return RenderAssistantRecord(value, width, theme, options);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ToolExecutionRecord>) {
          return RenderToolRecord(value, width, theme, options, image_ids_,
                                  next_kitty_image_id_);
        } else if constexpr (std::is_same_v<T, pike::session::UserBashRecord>) {
          return RenderUserBashRecord(value, width, theme, options);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BranchSummaryRecord>) {
          return RenderBranchSummaryRecord(value, width, theme, options);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CompactionBoundaryRecord>) {
          return RenderCompactionRecord(value, width, theme, options);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CustomMessageRecord>) {
          return RenderCustomMessageRecord(value, width, theme, options);
        } else if constexpr (
            std::is_same_v<T, pike::session::SystemMessageRecord> ||
            std::is_same_v<T, pike::session::ModelChangeRecord> ||
            std::is_same_v<T, pike::session::ThinkingLevelChangeRecord> ||
            std::is_same_v<T, pike::session::UsageRecord> ||
            std::is_same_v<T, pike::session::ContextEditRecord> ||
            std::is_same_v<T, pike::session::LabelRecord> ||
            std::is_same_v<T, pike::session::SessionInfoRecord> ||
            std::is_same_v<T, pike::session::CustomEntryRecord> ||
            std::is_same_v<T, pike::session::UnknownEntryRecord>) {
          return {};
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
}

std::vector<std::string> TranscriptView::RenderNotice(
    const TranscriptNotice& notice, int width, const Theme& theme,
    const TranscriptRenderOptions& options) {
  const int pad = EffectiveOutputPad(options.output_pad, width);
  const int content_w = std::max(1, width - pad * 2);
  const std::string left_pad(static_cast<std::size_t>(pad), ' ');
  std::vector<std::string> out;

  switch (notice.kind) {
    case TranscriptNotice::Kind::kAborted: {
      const std::string text = notice.body.empty()
                                   ? std::string{"Operation aborted"}
                                   : SanitizeUntrustedOutput(notice.body);
      for (const std::string& wline :
           WrapAnsiText(theme.Fg(ThemeToken::kWarning, text), content_w)) {
        out.push_back(left_pad + wline);
      }
      break;
    }
    case TranscriptNotice::Kind::kError: {
      std::string detail = SanitizeUntrustedOutput(notice.title);
      if (!notice.body.empty()) {
        if (!detail.empty()) {
          detail += ": ";
        }
        detail += SanitizeUntrustedOutput(notice.body);
      }
      if (detail.empty()) {
        detail = "Unknown error";
      }
      const std::string styled =
          theme.Fg(ThemeToken::kError, "Error: " + detail);
      for (const std::string& wline : WrapAnsiText(styled, content_w)) {
        out.push_back(left_pad + wline);
      }
      break;
    }
    case TranscriptNotice::Kind::kPartialAssistant: {
      if (!TrimWhitespace(notice.body).empty()) {
        const std::vector<std::string> md_lines = RenderMarkdownLines(
            notice.body, content_w, theme, MakeMarkdownOptions(options));
        for (const std::string& line : md_lines) {
          out.push_back(line.empty() ? std::string{} : (left_pad + line));
        }
      }
      break;
    }
    case TranscriptNotice::Kind::kInfo: {
      if (!notice.title.empty()) {
        const std::string hdr =
            theme.Fg(ThemeToken::kAccent, theme.Bold(notice.title));
        for (const std::string& wline : WrapAnsiText(hdr, content_w)) {
          out.push_back(left_pad + wline);
        }
      }
      if (!notice.body.empty()) {
        for (const std::string& raw : SplitRawLines(notice.body)) {
          if (raw.empty()) {
            out.emplace_back();
            continue;
          }
          for (const std::string& wline : WrapAnsiText(raw, content_w)) {
            out.push_back(left_pad + wline);
          }
        }
      }
      break;
    }
  }
  return out;
}

}  // namespace pike::tui
