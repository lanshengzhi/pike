#include "TranscriptView.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "ToolRenderers.hpp"
#include "TuiController.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Version.hpp"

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

// ---- Startup Header Helpers -----------------------------------------------

std::string FormatHintKey(std::string_view key) {
  std::string out;
  for (std::size_t pos = 0; pos <= key.size();) {
    const auto plus = key.find('+', pos);
    const auto part = plus == std::string_view::npos
                          ? key.substr(pos)
                          : key.substr(pos, plus - pos);
    if (!out.empty()) out.push_back('+');
    out += part == "escape" ? std::string_view{"esc"} : part;
    if (plus == std::string_view::npos) break;
    pos = plus + 1;
  }
  return out;
}

std::string HintKeyText(const KeybindingsManager& kb, std::string_view action,
                        std::string_view fallback = {}) {
  std::vector<std::string> parts;
  for (const auto& k : kb.KeysFor(action)) {
    if (!k.empty()) parts.push_back(FormatHintKey(k));
  }
  if (!parts.empty()) return JoinStrings(parts, "/");
  return fallback.empty() ? std::string{} : FormatHintKey(fallback);
}

std::string CombineSlash(std::string_view a, std::string_view b) {
  return (!a.empty() && !b.empty()) ? (std::string{a} + "/" + std::string{b})
                                    : std::string{!a.empty() ? a : b};
}

std::string RawHint(const Theme& t, std::string_view k, std::string_view desc) {
  return k.empty() ? std::string{}
                   : (t.Fg(ThemeToken::kDim, k) +
                      t.Fg(ThemeToken::kMuted, " " + std::string{desc}));
}

void AppendWrappedPadded(std::vector<std::string>& out, std::string_view line,
                         const OutputLayout& layout) {
  if (line.empty()) {
    out.emplace_back();
    return;
  }
  for (const auto& w : WrapAnsiText(line, layout.content_w)) {
    out.push_back(w.empty() ? std::string{} : (layout.left_pad + w));
  }
}

void AppendHeaderSection(std::vector<std::string>& out, const Theme& t,
                         const OutputLayout& layout, std::string_view name,
                         ThemeToken color = ThemeToken::kMdHeading) {
  AppendWrappedPadded(out, t.Fg(color, "[" + std::string{name} + "]"), layout);
}

template <typename T>
void AppendNamedPathSection(std::vector<std::string>& out, std::vector<T> items,
                            std::string_view title, std::string_view prefix,
                            const Theme& t, const OutputLayout& layout,
                            bool expanded) {
  if (items.empty()) return;
  AppendHeaderSection(out, t, layout, title);
  if (!expanded) {
    std::vector<std::string> labels;
    labels.reserve(items.size());
    for (const auto& it : items) {
      labels.push_back(std::string{prefix} + SanitizeUntrustedOneLine(it.name));
    }
    std::sort(labels.begin(), labels.end());
    AppendWrappedPadded(
        out, t.Fg(ThemeToken::kDim, "  " + JoinStrings(labels, ", ")), layout);
  } else {
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
      return a.name != b.name ? a.name < b.name : a.file_path < b.file_path;
    });
    for (const auto& it : items) {
      AppendWrappedPadded(
          out,
          "  " +
              t.Fg(ThemeToken::kText,
                   std::string{prefix} + SanitizeUntrustedOneLine(it.name)) +
              "  " +
              t.Fg(ThemeToken::kDim,
                   SanitizeUntrustedOneLine(
                       detail::ShortenHomePath(it.file_path))),
          layout);
    }
  }
  out.emplace_back();
}

// ---- Transcript Rendering Helpers -----------------------------------------

void AppendIndented(std::vector<std::string>& out, std::string_view text,
                    const OutputLayout& layout) {
  for (const auto& w : WrapAnsiText(text, layout.content_w)) {
    out.push_back(layout.left_pad + w);
  }
}

void AppendMoved(std::vector<std::string>& dst, std::vector<std::string> src) {
  dst.insert(dst.end(), std::make_move_iterator(src.begin()),
             std::make_move_iterator(src.end()));
}

void AppendBlock(std::vector<std::string>& lines,
                 std::vector<std::string> block) {
  if (block.empty()) return;
  if (!lines.empty()) lines.emplace_back();
  AppendMoved(lines, std::move(block));
}

std::vector<std::string> RenderContentImages(
    const std::vector<pike::ai::ContentBlock>& blocks,
    const std::string& key_prefix, int width,
    const TranscriptRenderOptions& opts,
    std::unordered_map<std::string, std::uint32_t>& image_ids,
    std::uint32_t& next_kitty_id) {
  std::vector<std::string> out;
  const int max_cols =
      std::clamp(opts.image_width_cells, 8, std::max(8, width - 2));
  const ImageProtocol proto =
      opts.show_images ? opts.caps.images : ImageProtocol::kNone;
  std::size_t idx = 0;
  for (const auto& blk : blocks) {
    const auto* img = std::get_if<pike::ai::ImageBlock>(&blk);
    if (!img) continue;
    int px_w = 0, px_h = 0;
    if (auto dec = pike::Base64Decode(img->data)) {
      if (const auto d = pike::ParseImageDimensions(
              {reinterpret_cast<const std::uint8_t*>(dec->data()), dec->size()},
              img->mime_type)) {
        px_w = static_cast<int>(d->width);
        px_h = static_cast<int>(d->height);
      }
    }
    std::uint32_t& kid = image_ids[key_prefix + "#" + std::to_string(idx++)];
    if (kid == 0 && proto == ImageProtocol::kKitty) {
      kid = next_kitty_id++;
      if (next_kitty_id == 0) next_kitty_id = 1;
    }
    AppendMoved(out, RenderInlineImageLines(img->data, img->mime_type, px_w,
                                            px_h, max_cols, proto, {}, kid));
  }
  return out;
}

std::string FormatGroupedInt(std::int64_t value) {
  const bool neg = value < 0;
  const std::string d = std::to_string(neg ? -value : value);
  std::string out;
  out.reserve(d.size() + d.size() / 3 + (neg ? 1 : 0));
  if (neg) out.push_back('-');
  for (std::size_t i = 0; i < d.size(); ++i) {
    if (i > 0 && (d.size() - i) % 3 == 0) out.push_back(',');
    out.push_back(d[i]);
  }
  return out;
}

void ApplyOsc133Zone(std::vector<std::string>& lines) {
  if (lines.empty()) return;
  lines.front().insert(0, kOsc133ZoneStart);
  const std::string end_seq =
      std::string{kOsc133ZoneEnd} + std::string{kOsc133ZoneFinal};
  if (lines.size() == 1)
    lines.back() += end_seq;
  else
    lines.back().insert(0, end_seq);
}

MarkdownRenderOptions MakeMdOpts(const TranscriptRenderOptions& o) {
  return {.hyperlinks = o.caps.hyperlinks,
          .code_block_indent = o.code_block_indent};
}

void AppendAssistantThinkingAndText(std::string_view reasoning,
                                    std::string_view text, int width,
                                    const Theme& theme,
                                    const TranscriptRenderOptions& opts,
                                    bool collapse_hidden,
                                    std::vector<std::string>& out,
                                    int* thinking_lines_out = nullptr) {
  if (thinking_lines_out) *thinking_lines_out = 0;
  const auto layout = ComputeOutputLayout(opts.output_pad, width);
  const auto md_opts = MakeMdOpts(opts);
  if (const auto tr = TrimAscii(reasoning); !tr.empty()) {
    const std::string fg = theme.FgSgr(ThemeToken::kThinkingText);
    if (opts.hide_thinking) {
      if (collapse_hidden) {
        for (const auto& w : WrapAnsiText("Thinking...", layout.content_w)) {
          out.push_back(layout.left_pad + ApplyBaseStyle(w, fg, "", true));
        }
      }
    } else {
      for (const auto& l :
           RenderMarkdownLines(tr, layout.content_w, theme, md_opts)) {
        out.push_back(
            l.empty() ? std::string{}
                      : (layout.left_pad + ApplyBaseStyle(l, fg, "", true)));
      }
    }
    if (thinking_lines_out) *thinking_lines_out = static_cast<int>(out.size());
  }
  if (const auto tt = TrimAscii(text); !tt.empty()) {
    if (!out.empty()) out.emplace_back();
    for (const auto& l :
         RenderMarkdownLines(tt, layout.content_w, theme, md_opts)) {
      out.push_back(l.empty() ? std::string{} : (layout.left_pad + l));
    }
  }
}

std::vector<std::string> RenderUserBashCard(
    std::string_view command, std::string_view raw_output, bool excluded,
    int width, const Theme& theme, const TranscriptRenderOptions& opts,
    bool expand_output, const std::vector<std::string>& status_lines) {
  const ThemeToken tok = excluded ? ThemeToken::kDim : ThemeToken::kBashMode;
  const auto layout = ComputeOutputLayout(opts.output_pad, width);
  const std::string border = theme.Fg(tok, RepeatRule(std::max(1, width)));
  std::vector<std::string> out{border};
  AppendIndented(
      out, theme.Fg(tok, theme.Bold("$ " + SanitizeUntrustedOneLine(command))),
      layout);
  std::string safe = SanitizeUntrustedOutput(raw_output);
  if (safe.ends_with("\r\n"))
    safe.resize(safe.size() - 2);
  else if (safe.ends_with('\n'))
    safe.pop_back();
  ExecutionOutputSummary preview{};
  if (!safe.empty()) {
    preview =
        AppendExecutionOutput(out, SplitLines(safe), layout.content_w, theme,
                              {.preview_lines = kTranscriptBashPreviewLines,
                               .expanded = expand_output,
                               .tail_window = true,
                               .emit_expand_hint = false,
                               .line_token = ThemeToken::kMuted,
                               .line_prefix = layout.left_pad});
  }
  std::vector<std::string> footer;
  if (!status_lines.empty() && status_lines.front() == "__record__") {
    if (!expand_output && preview.hidden_lines > 0) {
      footer.push_back(theme.Fg(ThemeToken::kMuted,
                                "... " + std::to_string(preview.hidden_lines) +
                                    " more lines (") +
                       theme.Fg(ThemeToken::kDim, "Ctrl+O") +
                       theme.Fg(ThemeToken::kMuted, " to expand)"));
    } else if (expand_output && preview.exceeded_preview) {
      footer.push_back(theme.Fg(ThemeToken::kMuted, "(") +
                       theme.Fg(ThemeToken::kDim, "Ctrl+O") +
                       theme.Fg(ThemeToken::kMuted, " to collapse)"));
    }
    footer.insert(footer.end(), status_lines.begin() + 1, status_lines.end());
  } else {
    footer = status_lines;
  }
  if (!footer.empty()) {
    out.emplace_back();
    for (const auto& s : footer) AppendIndented(out, s, layout);
  }
  out.push_back(border);
  return out;
}

std::vector<std::string> RenderSummaryCard(
    std::string_view label, std::string_view collapsed_text,
    std::string_view expanded_md, int width, const Theme& theme,
    const TranscriptRenderOptions& opts) {
  const auto layout = ComputeOutputLayout(opts.output_pad, width);
  auto content =
      WrapAnsiText(theme.Fg(ThemeToken::kCustomMessageLabel, theme.Bold(label)),
                   layout.content_w);
  content.emplace_back();
  if (opts.expand_tools) {
    AppendMoved(content, RenderMarkdownLines(expanded_md, layout.content_w,
                                             theme, MakeMdOpts(opts)));
  } else {
    const std::string hint =
        theme.Fg(ThemeToken::kCustomMessageText,
                 std::string{collapsed_text} + " (") +
        theme.Fg(ThemeToken::kDim, "Ctrl+O") +
        theme.Fg(ThemeToken::kCustomMessageText, " to expand)");
    AppendMoved(content, WrapAnsiText(hint, layout.content_w));
  }
  return RenderBoxedLines(content, width, layout.pad,
                          ThemeToken::kCustomMessageBg,
                          theme.FgSgr(ThemeToken::kCustomMessageText), theme);
}

}  // namespace

// ---- Startup Header Public API --------------------------------------------

bool ShouldShowStartupHeader(const pike::config::Settings& s,
                             bool verbose) noexcept {
  return verbose || s.tui.quiet_startup != "true";
}

bool ShouldShowStartupDetails(const pike::config::Settings& s,
                              bool verbose) noexcept {
  return verbose ||
         (s.tui.quiet_startup != "true" && s.tui.quiet_startup != "header");
}

bool IsStartupHeaderExpanded(bool verbose, bool expand_tools) noexcept {
  return verbose || expand_tools;
}

void AppendStartupHints(std::vector<std::string>& out,
                        const KeybindingsManager& kb, const Theme& theme,
                        const OutputLayout& layout, bool expanded,
                        bool show_details) {
  if (expanded) {
    struct Row {
      std::string_view a1, a2, desc;
      bool raw;
    };
    constexpr std::array<Row, 18> kHints = {{
        {"app.interrupt", "", "to interrupt", false},
        {"app.clear", "", "to clear", false},
        {"app.clear", "__twice__", "to exit", false},
        {"app.exit", "", "to exit (empty)", false},
        {"app.suspend", "", "to suspend", false},
        {"tui.editor.delete_to_line_end", "", "to delete to end", false},
        {"app.thinking.cycle", "", "to cycle thinking level", false},
        {"app.model.cycle_forward", "app.model.cycle_backward",
         "to cycle models", false},
        {"app.model.select", "", "to select model", false},
        {"app.tools.expand", "", "to expand tools", false},
        {"app.thinking.toggle", "", "to expand thinking", false},
        {"app.editor.external", "", "for external editor", false},
        {"app.message.copy", "", "to copy last response", false},
        {"/", "", "for commands", true},
        {"!", "", "to run bash", true},
        {"!!", "", "to run bash (no context)", true},
        {"app.message.follow_up", "", "to queue follow-up", false},
        {"app.message.dequeue", "", "to edit all queued messages", false},
    }};
    for (const auto& h : kHints) {
      std::string key;
      if (h.raw) {
        key = std::string{h.a1};
      } else if (h.a2 == "__twice__") {
        key = HintKeyText(kb, h.a1);
        if (!key.empty()) key += " twice";
      } else if (!h.a2.empty()) {
        key = CombineSlash(HintKeyText(kb, h.a1), HintKeyText(kb, h.a2));
      } else {
        key = HintKeyText(kb, h.a1);
      }
      if (const std::string line = RawHint(theme, key, h.desc); !line.empty()) {
        AppendWrappedPadded(out, line, layout);
      }
    }
    return;
  }
  std::vector<std::string> parts;
  auto push = [&](std::string s) {
    if (!s.empty()) parts.push_back(std::move(s));
  };
  push(RawHint(theme, HintKeyText(kb, "app.interrupt"), "interrupt"));
  push(RawHint(
      theme,
      CombineSlash(HintKeyText(kb, "app.clear"), HintKeyText(kb, "app.exit")),
      "clear/exit"));
  push(RawHint(theme, "/", "commands"));
  push(RawHint(theme, "!", "bash"));
  push(RawHint(theme, HintKeyText(kb, "app.tools.expand"), "more"));
  AppendWrappedPadded(
      out, JoinStrings(parts, theme.Fg(ThemeToken::kMuted, " · ")), layout);
  AppendWrappedPadded(
      out,
      theme.Fg(ThemeToken::kDim,
               "Press " + HintKeyText(kb, "app.tools.expand", "ctrl+o") +
                   " to show full startup help" +
                   (show_details ? " and loaded resources." : ".")),
      layout);
}

void AppendStartupMcpAndDiagnostics(std::vector<std::string>& out,
                                    const pike::session::ReadModelBase& base,
                                    const Theme& theme,
                                    const OutputLayout& layout,
                                    const StartupHeaderOptions& opts,
                                    bool expanded) {
  if (!base.mcp_servers.empty()) {
    auto srvs = base.mcp_servers;
    std::sort(srvs.begin(), srvs.end(), [](const auto& a, const auto& b) {
      return a.name != b.name ? a.name < b.name : a.scope < b.scope;
    });
    AppendHeaderSection(out, theme, layout, "MCP");
    if (!expanded) {
      std::vector<std::string> lbls;
      for (const auto& s : srvs) {
        lbls.push_back(SanitizeUntrustedOneLine(s.name) + " (" +
                       SanitizeUntrustedOneLine(
                           pike::tools::McpServerStateToString(s.state)) +
                       ")");
      }
      AppendWrappedPadded(
          out, theme.Fg(ThemeToken::kDim, "  " + JoinStrings(lbls, ", ")),
          layout);
    } else {
      for (const auto& s : srvs) {
        const ThemeToken st =
            s.state == pike::tools::McpServerState::kFailed ? ThemeToken::kError
            : s.state == pike::tools::McpServerState::kNeedsAuth
                ? ThemeToken::kWarning
            : s.state == pike::tools::McpServerState::kConnected
                ? ThemeToken::kSuccess
                : ThemeToken::kDim;
        AppendWrappedPadded(
            out,
            "  " +
                theme.Fg(ThemeToken::kText, SanitizeUntrustedOneLine(s.name)) +
                " " +
                theme.Fg(st,
                         "(" +
                             SanitizeUntrustedOneLine(
                                 pike::tools::McpServerStateToString(s.state)) +
                             ")") +
                theme.Fg(
                    ThemeToken::kDim,
                    " " +
                        SanitizeUntrustedOneLine(
                            pike::tools::ToolExposureToString(s.exposure)) +
                        ", " + std::to_string(s.tool_count) + " tools"),
            layout);
        if (!s.error_message.empty()) {
          AppendWrappedPadded(
              out,
              theme.Fg(s.state == pike::tools::McpServerState::kNeedsAuth
                           ? ThemeToken::kWarning
                           : ThemeToken::kError,
                       "    " + SanitizeUntrustedOneLine(s.error_message)),
              layout);
        }
      }
    }
    out.emplace_back();
  }
  const bool has_sd =
      opts.startup_diagnostics && !opts.startup_diagnostics->empty();
  if (!base.resources.diagnostics.empty() || has_sd) {
    AppendHeaderSection(out, theme, layout, "Diagnostics",
                        ThemeToken::kWarning);
    for (const auto& d : base.resources.diagnostics) {
      std::string line = "  ";
      if (!d.scope.empty())
        line += "[" + SanitizeUntrustedOneLine(d.scope) + "] ";
      if (!d.path.empty()) {
        line +=
            SanitizeUntrustedOneLine(detail::ShortenHomePath(d.path)) + ": ";
      }
      line += SanitizeUntrustedOneLine(d.message);
      AppendWrappedPadded(
          out,
          theme.Fg(d.severity == pike::config::DiagnosticSeverity::kError
                       ? ThemeToken::kError
                       : ThemeToken::kWarning,
                   line),
          layout);
    }
    if (has_sd) {
      for (const auto& msg : *opts.startup_diagnostics) {
        AppendWrappedPadded(out,
                            theme.Fg(ThemeToken::kWarning,
                                     "  " + SanitizeUntrustedOneLine(msg)),
                            layout);
      }
    }
    out.emplace_back();
  }
}

void AppendStartupResources(std::vector<std::string>& out,
                            const pike::session::ReadModelBase& base,
                            const KeybindingsManager& kb, const Theme& theme,
                            const OutputLayout& layout,
                            const StartupHeaderOptions& opts, bool expanded) {
  if (opts.scoped_models && !opts.scoped_models->empty()) {
    std::vector<std::string> entries;
    for (const auto& sm : *opts.scoped_models) {
      std::string lbl = SanitizeUntrustedOneLine(sm.model.id);
      if (sm.thinking_level) {
        lbl +=
            ":" + std::string{pike::ai::ThinkingLevelName(*sm.thinking_level)};
      }
      entries.push_back(std::move(lbl));
    }
    std::string line = theme.Fg(ThemeToken::kDim,
                                "Model scope: " + JoinStrings(entries, ", "));
    if (const std::string ck = HintKeyText(kb, "app.model.cycle_forward");
        !ck.empty()) {
      line += theme.Fg(ThemeToken::kMuted, " (" + ck + " to cycle)");
    }
    AppendWrappedPadded(out, line, layout);
    out.emplace_back();
  }
  if (!base.resources.context_files.empty()) {
    AppendHeaderSection(out, theme, layout, "Context");
    if (!expanded) {
      std::vector<std::string> lbls;
      for (const auto& cf : base.resources.context_files) {
        const auto sp = detail::ShortenHomePath(cf.path);
        const auto b = detail::PathBasename(sp);
        lbls.push_back(
            SanitizeUntrustedOneLine(b.empty() ? std::string_view{sp} : b));
      }
      AppendWrappedPadded(
          out, theme.Fg(ThemeToken::kDim, "  " + JoinStrings(lbls, ", ")),
          layout);
    } else {
      for (const auto& cf : base.resources.context_files) {
        AppendWrappedPadded(
            out,
            theme.Fg(ThemeToken::kDim,
                     "  " + SanitizeUntrustedOneLine(
                                detail::ShortenHomePath(cf.path))),
            layout);
      }
    }
    out.emplace_back();
  }
  AppendNamedPathSection(out, base.resources.skills, "Skills", "", theme,
                         layout, expanded);
  AppendNamedPathSection(out, base.resources.prompt_templates, "Prompts", "/",
                         theme, layout, expanded);
  AppendNamedPathSection(out, base.resources.themes, "Themes", "", theme,
                         layout, expanded);
  AppendStartupMcpAndDiagnostics(out, base, theme, layout, opts, expanded);
}

std::vector<std::string> RenderStartupHeaderLines(
    const pike::session::ReadModelBase& base, const KeybindingsManager& kb,
    const Theme& theme, int width, const StartupHeaderOptions& opts) {
  if (!ShouldShowStartupHeader(base.resources.settings, opts.verbose)) {
    return {};
  }
  const auto layout = ComputeOutputLayout(opts.output_pad, std::max(1, width));
  const bool show_details =
      ShouldShowStartupDetails(base.resources.settings, opts.verbose);
  const bool expanded = IsStartupHeaderExpanded(opts.verbose, opts.expanded);
  const std::string_view ver =
      opts.version.empty() ? pike::kVersion : opts.version;

  std::vector<std::string> out{{}};
  AppendWrappedPadded(out,
                      theme.Bold(theme.Fg(ThemeToken::kAccent, "pike")) + " " +
                          theme.Fg(ThemeToken::kDim, "v" + std::string{ver}),
                      layout);
  AppendStartupHints(out, kb, theme, layout, expanded, show_details);
  out.emplace_back();
  if (opts.no_ready_providers) {
    AppendWrappedPadded(
        out,
        theme.Bold(
            theme.Fg(ThemeToken::kWarning, "No LLM providers configured yet.")),
        layout);
    AppendWrappedPadded(
        out,
        theme.Fg(ThemeToken::kText,
                 "Run /provider to connect a preset or custom gateway (or "
                 "'pike provider add' in your shell)."),
        layout);
  } else {
    AppendWrappedPadded(
        out,
        theme.Fg(ThemeToken::kDim,
                 "Pike can explain its own features and docs — type a prompt "
                 "to begin."),
        layout);
  }
  out.emplace_back();
  if (show_details) {
    AppendStartupResources(out, base, kb, theme, layout, opts, expanded);
  }
  while (!out.empty() && out.back().empty()) out.pop_back();
  return out;
}

// ---- TranscriptView Public API --------------------------------------------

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
  for (const auto& s : last_layout_meta_.card_spans) {
    if (s.record_id == record_id) {
      kind = s.is_tool       ? OverrideKind::kTool
             : s.is_thinking ? OverrideKind::kThinking
                             : OverrideKind::kUnknown;
      break;
    }
  }
  record_overrides_.emplace(record_id, kind);
}

void TranscriptView::ClearToolOverrides() {
  std::erase_if(record_overrides_,
                [](const auto& i) { return i.second == OverrideKind::kTool; });
}

void TranscriptView::ClearThinkingOverrides() {
  std::erase_if(record_overrides_, [](const auto& i) {
    return i.second == OverrideKind::kThinking;
  });
}

std::vector<std::string> TranscriptView::Render(
    const pike::session::ReadModelBase& base, int width, const Theme& theme,
    const TranscriptRenderOptions& opts) {
  width = std::max(1, width);
  const CacheKey base_key{width,
                          generation_,
                          opts.expand_tools,
                          opts.hide_thinking,
                          opts.show_images,
                          opts.image_width_cells,
                          opts.output_pad,
                          opts.code_block_indent,
                          base.cwd,
                          opts.caps.images,
                          opts.caps.hyperlinks};
  last_layout_meta_ = {};
  std::vector<std::string> lines = startup_header_lines_;
  for (const auto* rec : pike::session::ActiveLineageRecords(base)) {
    auto rec_opts = opts;
    auto rec_key = base_key;
    const auto ov = record_overrides_.find(rec->id);
    const bool toggled = ov != record_overrides_.end();
    if (std::holds_alternative<pike::session::ToolExecutionRecord>(
            rec->record)) {
      if (toggled && ov->second == OverrideKind::kUnknown) {
        ov->second = OverrideKind::kTool;
      }
      rec_key.expand_tools = rec_opts.expand_tools =
          opts.expand_tools != toggled;
    } else if (std::holds_alternative<pike::session::AssistantTurnRecord>(
                   rec->record)) {
      if (toggled && ov->second == OverrideKind::kUnknown) {
        ov->second = OverrideKind::kThinking;
      }
      rec_key.hide_thinking = rec_opts.hide_thinking =
          opts.hide_thinking != toggled;
    }
    auto it = cache_.find(rec->id);
    if (it == cache_.end() || !(it->second.key == rec_key)) {
      ++cache_misses_;
      CachedEntry e{.key = rec_key};
      e.lines = RenderRecord(rec->id, rec->record, width, theme, rec_opts,
                             base.cwd, &e.thinking_line_count);
      it = cache_.insert_or_assign(rec->id, std::move(e)).first;
    }
    if (!it->second.lines.empty()) {
      if (!lines.empty()) lines.emplace_back();
      const int sr = static_cast<int>(lines.size());
      lines.insert(lines.end(), it->second.lines.begin(),
                   it->second.lines.end());
      const int er = static_cast<int>(lines.size());
      if (std::holds_alternative<pike::session::UserPromptRecord>(
              rec->record)) {
        last_layout_meta_.prompt_rows.push_back(sr);
      } else if (std::holds_alternative<pike::session::ToolExecutionRecord>(
                     rec->record)) {
        last_layout_meta_.card_spans.push_back({rec->id, sr, er, true, false});
      } else if (std::holds_alternative<pike::session::AssistantTurnRecord>(
                     rec->record) &&
                 it->second.thinking_line_count > 0) {
        last_layout_meta_.card_spans.push_back(
            {rec->id, sr, std::min(er, sr + it->second.thinking_line_count),
             false, true});
      }
    }
  }
  for (const auto& n : notices_)
    AppendBlock(lines, RenderNotice(n, width, theme, opts));
  AppendLiveTail(base, width, theme, opts, lines);
  return lines;
}

std::vector<std::string> RenderAssistantRecord(
    const pike::session::AssistantTurnRecord& v, int width, const Theme& theme,
    const TranscriptRenderOptions& opts, int* thinking_lines_out) {
  std::vector<std::string> out;
  const auto layout = ComputeOutputLayout(opts.output_pad, width);
  AppendAssistantThinkingAndText(v.reasoning, v.text, width, theme, opts, true,
                                 out, thinking_lines_out);
  const bool has_tc = !v.tool_calls.empty();
  std::string msg;
  if (v.stop_reason == "length") {
    msg = "Response was truncated before completion.";
  } else if (!has_tc && v.stop_reason == "aborted") {
    msg = (!v.error_message.empty() && v.error_message != "Request was aborted")
              ? SanitizeUntrustedOutput(v.error_message)
              : "Operation aborted";
  } else if (!has_tc && v.stop_reason == "error") {
    msg = "Error: " + (v.error_message.empty()
                           ? std::string{"Unknown error"}
                           : SanitizeUntrustedOutput(v.error_message));
  }
  if (!msg.empty()) {
    if (!out.empty()) out.emplace_back();
    AppendIndented(out, theme.Fg(ThemeToken::kError, msg), layout);
  }
  if (!has_tc && !out.empty()) ApplyOsc133Zone(out);
  return out;
}

std::vector<std::string> TranscriptView::RenderRecord(
    const std::string& record_id,
    const pike::session::ConversationRecord& record, int width,
    const Theme& theme, const TranscriptRenderOptions& opts,
    std::string_view workspace_root, int* thinking_lines_out) {
  if (thinking_lines_out) *thinking_lines_out = 0;
  return std::visit(
      [&](const auto& v) -> std::vector<std::string> {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, pike::session::UserPromptRecord>) {
          std::vector<std::string> out;
          const auto layout = ComputeOutputLayout(opts.output_pad, width);
          if (!TrimAscii(v.text).empty()) {
            if (auto md = RenderMarkdownLines(v.text, layout.content_w, theme,
                                              MakeMdOpts(opts));
                !md.empty()) {
              out = RenderBoxedLines(
                  md, width, layout.pad, ThemeToken::kUserMessageBg,
                  theme.FgSgr(ThemeToken::kUserMessageText), theme);
              ApplyOsc133Zone(out);
            }
          }
          if (!v.content_blocks.empty()) {
            AppendMoved(out, RenderContentImages(
                                 v.content_blocks, "user:" + record_id, width,
                                 opts, image_ids_, next_kitty_image_id_));
          }
          return out;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantTurnRecord>) {
          return RenderAssistantRecord(v, width, theme, opts,
                                       thinking_lines_out);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ToolExecutionRecord>) {
          auto out = RenderToolExecutionCard(
              {.tool_name = v.tool_name,
               .arguments_json = v.arguments_json,
               .content = v.content,
               .error_code = v.error_code,
               .error_message = v.error_message,
               .details_json = v.details_json,
               .state =
                   v.success ? ToolCardState::kSuccess : ToolCardState::kError},
              width, theme,
              {.expanded = opts.expand_tools,
               .output_pad = opts.output_pad,
               .workspace_root = workspace_root});
          if (!v.content_blocks.empty()) {
            AppendMoved(
                out, RenderContentImages(v.content_blocks,
                                         "tool:" + v.tool_call_id, width, opts,
                                         image_ids_, next_kitty_image_id_));
          }
          return out;
        } else if constexpr (std::is_same_v<T, pike::session::UserBashRecord>) {
          std::vector<std::string> st{"__record__"};
          if (v.cancelled) {
            st.push_back(theme.Fg(ThemeToken::kWarning, "(cancelled)"));
          } else if (!v.success || v.exit_code != 0) {
            st.push_back(
                theme.Fg(ThemeToken::kError,
                         "(exit " + std::to_string(v.exit_code) + ")"));
          }
          if (v.truncated && !v.full_output_path.empty()) {
            st.push_back(
                theme.Fg(ThemeToken::kWarning,
                         "Output truncated. Full output: " +
                             SanitizeUntrustedOneLine(v.full_output_path)));
          }
          return RenderUserBashCard(v.command, v.output, v.exclude_from_context,
                                    width, theme, opts, opts.expand_tools, st);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BranchSummaryRecord>) {
          return RenderSummaryCard("[branch]", "Branch summary",
                                   "**Branch Summary**\n\n" + v.summary, width,
                                   theme, opts);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CompactionBoundaryRecord>) {
          const std::string col =
              "Compacted from " + FormatGroupedInt(v.tokens_before) + " tokens";
          return RenderSummaryCard("[compaction]", col,
                                   "**" + col + "**\n\n" + v.summary, width,
                                   theme, opts);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::RuntimeContextDeltaRecord>) {
          if (v.kind != "background_job_completed" &&
              v.kind != "background_job_cleanup") {
            return {};
          }
          const std::string safe = SanitizeUntrustedOutput(v.content);
          const auto tr = TrimAscii(safe);
          if (tr.empty()) return {};
          return RenderSummaryCard(
              "[background]", SanitizeUntrustedOneLine(FirstLineTrimmed(tr)),
              safe, width, theme, opts);
        } else {
          return {};
        }
      },
      record);
}

std::vector<std::string> TranscriptView::RenderNotice(
    const TranscriptNotice& n, int width, const Theme& theme,
    const TranscriptRenderOptions& opts) {
  const auto layout = ComputeOutputLayout(opts.output_pad, width);
  std::vector<std::string> out;
  switch (n.kind) {
    case TranscriptNotice::Kind::kAborted:
      AppendIndented(out,
                     theme.Fg(ThemeToken::kError,
                              n.body.empty() ? std::string{"Operation aborted"}
                                             : SanitizeUntrustedOutput(n.body)),
                     layout);
      break;
    case TranscriptNotice::Kind::kError: {
      std::string d = SanitizeUntrustedOutput(n.title);
      if (!n.body.empty()) {
        if (!d.empty()) d += ": ";
        d += SanitizeUntrustedOutput(n.body);
      }
      AppendIndented(
          out,
          theme.Fg(ThemeToken::kError,
                   "Error: " + (d.empty() ? std::string{"Unknown error"} : d)),
          layout);
      break;
    }
    case TranscriptNotice::Kind::kPartialAssistant:
      if (!TrimAscii(n.body).empty()) {
        for (const auto& l : RenderMarkdownLines(n.body, layout.content_w,
                                                 theme, MakeMdOpts(opts))) {
          out.push_back(l.empty() ? std::string{} : (layout.left_pad + l));
        }
      }
      break;
    case TranscriptNotice::Kind::kInfo:
      if (!n.title.empty()) {
        AppendIndented(out, theme.Fg(ThemeToken::kAccent, theme.Bold(n.title)),
                       layout);
      }
      if (!n.body.empty()) {
        for (const auto& r : SplitLines(n.body)) {
          if (r.empty())
            out.emplace_back();
          else
            AppendIndented(out, r, layout);
        }
      }
      break;
  }
  return out;
}

void TranscriptView::AppendLiveTail(const pike::session::ReadModelBase& base,
                                    int width, const Theme& theme,
                                    const TranscriptRenderOptions& opts,
                                    std::vector<std::string>& lines) const {
  std::vector<std::string> tail;
  AppendAssistantThinkingAndText(base.streaming_reasoning, base.streaming_text,
                                 width, theme, opts, false, tail);
  if (!tail.empty()) tail.front().insert(0, kOsc133ZoneStart);
  AppendBlock(lines, std::move(tail));
  for (const auto& tool : base.active_tools) {
    std::string combined = tool.stdout_tail;
    if (!tool.stderr_tail.empty()) {
      if (!combined.empty() && combined.back() != '\n')
        combined.push_back('\n');
      combined += tool.stderr_tail;
    }
    AppendBlock(lines,
                RenderToolExecutionCard({.tool_name = tool.tool_name,
                                         .arguments_json = tool.arguments_json,
                                         .content = combined,
                                         .progress_json = tool.progress_json,
                                         .state = ToolCardState::kPending},
                                        width, theme,
                                        {.expanded = opts.expand_tools,
                                         .output_pad = opts.output_pad,
                                         .workspace_root = base.cwd}));
  }
  if (opts.live_user_bash && opts.live_user_bash->active) {
    const auto& b = *opts.live_user_bash;
    const ThemeToken tok =
        b.exclude_from_context ? ThemeToken::kDim : ThemeToken::kBashMode;
    AppendBlock(lines,
                RenderUserBashCard(
                    b.command, b.output, b.exclude_from_context, width, theme,
                    opts, false,
                    {theme.Fg(tok, b.spinner_frame.empty() ? std::string{"⠋"}
                                                           : b.spinner_frame) +
                     " " +
                     theme.Fg(ThemeToken::kMuted,
                              "Running... (" +
                                  (b.cancel_key.empty() ? std::string{"esc"}
                                                        : b.cancel_key) +
                                  " to cancel)")}));
  }
}

}  // namespace pike::tui
