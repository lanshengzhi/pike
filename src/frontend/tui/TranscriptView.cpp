#include "TranscriptView.hpp"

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

std::string OneLine(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
  }
  return out;
}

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

void AccumulateTokenUsage(const pike::ai::TokenUsage& u,
                          SessionUsageSummary& summary,
                          const std::optional<pike::ai::ModelInfo>& model_info,
                          bool update_context) {
  summary.input_tokens += u.input;
  summary.output_tokens += u.output;
  summary.cache_read_tokens += u.cache_read;
  summary.cache_write_tokens += u.cache_write;
  const std::int64_t turn_total =
      u.total_tokens > 0 ? u.total_tokens
                         : (u.input + u.output + u.cache_read + u.cache_write);
  summary.total_tokens += turn_total;
  if (update_context) {
    summary.context_tokens = u.input + u.cache_read + u.cache_write;
    if (summary.context_tokens == 0) {
      summary.context_tokens = turn_total;
    }
  }
  if (u.cost.has_value()) {
    summary.total_cost_usd += u.cost->total;
  } else if (model_info.has_value() && model_info->pricing.has_value()) {
    const pike::ai::ModelPricing& p = *model_info->pricing;
    summary.total_cost_usd +=
        (static_cast<double>(u.input) * p.input_per_million +
         static_cast<double>(u.output) * p.output_per_million +
         static_cast<double>(u.cache_read) * p.cache_read_per_million +
         static_cast<double>(u.cache_write) * p.cache_write_per_million) /
        1'000'000.0;
  }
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

SessionUsageSummary ComputeSessionUsage(
    const pike::session::ReadModelBase& base,
    const std::optional<pike::ai::ModelInfo>& active_model) {
  SessionUsageSummary out;
  if (active_model.has_value()) {
    out.context_window = active_model->context_window;
  }
  std::unordered_map<std::string_view, const pike::session::ReadRecord*> by_id;
  by_id.reserve(base.records.size());
  for (const pike::session::ReadRecord& rec : base.records) {
    by_id.emplace(rec.id, &rec);
  }
  for (const std::string& id : base.lineage) {
    const auto it = by_id.find(id);
    if (it == by_id.end()) {
      continue;
    }
    std::visit(
        [&](const auto& value) {
          using T = std::decay_t<decltype(value)>;
          if constexpr (std::is_same_v<T, pike::session::UserPromptRecord>) {
            ++out.user_messages;
          } else if constexpr (std::is_same_v<
                                   T, pike::session::AssistantTurnRecord>) {
            ++out.assistant_messages;
            out.tool_calls += value.tool_calls.size();
            if (value.usage.has_value()) {
              AccumulateTokenUsage(*value.usage, out, active_model,
                                   /*update_context=*/true);
            }
          } else if constexpr (std::is_same_v<
                                   T, pike::session::ToolExecutionRecord>) {
            ++out.tool_results;
          } else if constexpr (std::is_same_v<T,
                                              pike::session::UserBashRecord>) {
            ++out.bash_commands;
          } else if constexpr (std::is_same_v<T, pike::session::UsageRecord>) {
            AccumulateTokenUsage(value.usage, out, active_model,
                                 /*update_context=*/false);
          } else if constexpr (std::is_same_v<
                                   T,
                                   pike::session::CompactionBoundaryRecord>) {
            if (value.usage.has_value()) {
              AccumulateTokenUsage(*value.usage, out, active_model,
                                   /*update_context=*/false);
            }
          } else if constexpr (std::is_same_v<
                                   T, pike::session::BranchSummaryRecord>) {
            if (value.usage.has_value()) {
              AccumulateTokenUsage(*value.usage, out, active_model,
                                   /*update_context=*/false);
            }
          } else if constexpr (
              std::is_same_v<T, pike::session::SystemMessageRecord> ||
              std::is_same_v<T, pike::session::ModelChangeRecord> ||
              std::is_same_v<T, pike::session::ThinkingLevelChangeRecord> ||
              std::is_same_v<T, pike::session::ContextEditRecord> ||
              std::is_same_v<T, pike::session::LabelRecord> ||
              std::is_same_v<T, pike::session::SessionInfoRecord> ||
              std::is_same_v<T, pike::session::CustomEntryRecord> ||
              std::is_same_v<T, pike::session::CustomMessageRecord> ||
              std::is_same_v<T, pike::session::UnknownEntryRecord>) {
            // No usage contribution.
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled conversation record");
          }
        },
        it->second->record);
  }
  return out;
}

const std::vector<std::string>& TranscriptView::Render(int width) {
  rendered_lines_.clear();
  if (bound_base_ == nullptr || bound_theme_ == nullptr ||
      bound_options_ == nullptr) {
    return rendered_lines_;
  }
  rendered_lines_ = Render(*bound_base_, width, *bound_theme_, *bound_options_);
  return rendered_lines_;
}

std::vector<std::string> TranscriptView::Render(
    const pike::session::ReadModelBase& base, int width, const Theme& theme,
    const TranscriptRenderOptions& options) {
  if (width < 1) {
    width = 1;
  }
  std::unordered_map<std::string_view, const pike::session::ReadRecord*> by_id;
  by_id.reserve(base.records.size());
  for (const pike::session::ReadRecord& rec : base.records) {
    by_id.emplace(rec.id, &rec);
  }

  std::vector<std::string> lines;
  for (const std::string& id : base.lineage) {
    const auto it = by_id.find(id);
    if (it == by_id.end()) {
      continue;
    }
    auto cache_it = cache_.find(id);
    const bool hit = cache_it != cache_.end() &&
                     cache_it->second.width == width &&
                     cache_it->second.generation == generation_ &&
                     cache_it->second.expand_tools == options.expand_tools &&
                     cache_it->second.hide_thinking == options.hide_thinking &&
                     cache_it->second.show_images == options.show_images &&
                     cache_it->second.image_protocol == options.caps.images &&
                     cache_it->second.hyperlinks == options.caps.hyperlinks;
    if (!hit) {
      CachedEntry entry;
      entry.width = width;
      entry.generation = generation_;
      entry.expand_tools = options.expand_tools;
      entry.hide_thinking = options.hide_thinking;
      entry.show_images = options.show_images;
      entry.image_protocol = options.caps.images;
      entry.hyperlinks = options.caps.hyperlinks;
      entry.lines = RenderRecord(id, it->second->record, width, theme, options);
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
    std::vector<std::string> nlines = RenderNotice(notice, width, theme);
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

std::vector<std::string> TranscriptView::RenderRecord(
    const std::string& record_id,
    const pike::session::ConversationRecord& record, int width,
    const Theme& theme, const TranscriptRenderOptions& options) {
  return std::visit(
      [&](const auto& value) -> std::vector<std::string> {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, pike::session::UserPromptRecord>) {
          std::vector<std::string> out;
          const std::string prefix =
              theme.Bold(theme.Fg(ThemeToken::kAccent, "you> "));
          const int body_w = std::max(1, width - 5);
          const std::vector<std::string> wrapped = WrapAnsiText(
              theme.Fg(ThemeToken::kUserMessageText, value.text), body_w);
          for (std::size_t i = 0; i < wrapped.size(); ++i) {
            out.push_back((i == 0 ? prefix : std::string{"     "}) +
                          wrapped[i]);
          }
          if (!value.content_blocks.empty()) {
            auto imgs = RenderContentImages(value.content_blocks,
                                            "user:" + record_id, width, options,
                                            image_ids_, next_kitty_image_id_);
            out.insert(out.end(), std::make_move_iterator(imgs.begin()),
                       std::make_move_iterator(imgs.end()));
          }
          return out;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantTurnRecord>) {
          if ((value.stop_reason == "aborted" ||
               value.stop_reason == "error") &&
              value.text.empty() && value.reasoning.empty()) {
            return {};
          }
          std::vector<std::string> out;
          if (!value.reasoning.empty()) {
            if (options.hide_thinking) {
              out.push_back(
                  theme.Dim(theme.Fg(ThemeToken::kThinkingText,
                                     "thinking> [hidden — Ctrl+T to expand]")));
            } else {
              const std::string tprefix =
                  theme.Dim(theme.Fg(ThemeToken::kThinkingText, "thinking> "));
              const int body_w = std::max(1, width - 10);
              const std::vector<std::string> wrapped =
                  WrapAnsiText(theme.Dim(theme.Fg(ThemeToken::kThinkingText,
                                                  value.reasoning)),
                               body_w);
              for (std::size_t i = 0; i < wrapped.size(); ++i) {
                out.push_back((i == 0 ? tprefix : std::string{"          "}) +
                              wrapped[i]);
              }
            }
          }
          if (!value.text.empty() || value.reasoning.empty()) {
            const std::string aprefix =
                theme.Bold(theme.Fg(ThemeToken::kSuccess, "assistant> "));
            const MarkdownRenderOptions md_opts{
                .hyperlinks = options.caps.hyperlinks,
                .code_block_indent = options.code_block_indent,
            };
            const int body_w = std::max(1, width - 2);
            const std::vector<std::string> md_lines =
                RenderMarkdownLines(value.text, body_w, theme, md_opts);
            if (md_lines.empty()) {
              out.push_back(aprefix);
            } else if (md_lines.size() == 1 &&
                       VisibleWidth(md_lines[0]) + 11 <= width) {
              out.push_back(aprefix + md_lines[0]);
            } else {
              out.push_back(aprefix + md_lines[0]);
              for (std::size_t i = 1; i < md_lines.size(); ++i) {
                out.push_back("  " + md_lines[i]);
              }
            }
          }
          return out;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ToolExecutionRecord>) {
          std::vector<std::string> out;
          const ThemeToken border_tok =
              value.success ? ThemeToken::kBorderMuted : ThemeToken::kError;
          const std::string bar = theme.Fg(border_tok, "│ ");
          std::string header =
              theme.Bold(theme.Fg(ThemeToken::kToolTitle,
                                  "tool> " + value.tool_name)) +
              " " +
              theme.Fg(
                  value.success ? ThemeToken::kSuccess : ThemeToken::kError,
                  value.success ? "[ok]" : "[failed]");
          if (!options.expand_tools && !value.content.empty()) {
            header += theme.Dim("  (Ctrl+O expand)");
          }
          out.push_back(bar + TruncateToWidth(header, std::max(1, width - 2)));

          if (!value.arguments_json.empty()) {
            const std::string args =
                "  " + TruncateToWidth(OneLine(value.arguments_json),
                                       std::max(1, width - 4));
            out.push_back(bar + theme.Fg(ThemeToken::kMuted, args));
          }

          if (!value.content.empty()) {
            const std::string content =
                options.expand_tools
                    ? value.content
                    : TailBytes(value.content, kCollapsedToolPreviewBytes);
            const std::vector<std::string> raw_lines = SplitRawLines(content);
            std::vector<std::string> display_lines;
            if (!options.expand_tools && static_cast<int>(raw_lines.size()) >
                                             kCollapsedToolPreviewLines) {
              const std::size_t hidden =
                  raw_lines.size() -
                  static_cast<std::size_t>(kCollapsedToolPreviewLines);
              display_lines.push_back(
                  theme.Dim("... (" + std::to_string(hidden) +
                            " more lines — Ctrl+O to expand)"));
              for (std::size_t i =
                       raw_lines.size() -
                       static_cast<std::size_t>(kCollapsedToolPreviewLines);
                   i < raw_lines.size(); ++i) {
                display_lines.push_back(raw_lines[i]);
              }
            } else {
              display_lines = raw_lines;
            }
            const int body_w = std::max(1, width - 2);
            for (const std::string& raw : display_lines) {
              std::string styled;
              if (value.tool_name == "edit" && raw.starts_with('+')) {
                styled = theme.Fg(ThemeToken::kToolDiffAdded, raw);
              } else if (value.tool_name == "edit" && raw.starts_with('-')) {
                styled = theme.Fg(ThemeToken::kToolDiffRemoved, raw);
              } else {
                styled = theme.Fg(ThemeToken::kToolOutput, raw);
              }
              for (const std::string& wline : WrapAnsiText(styled, body_w)) {
                out.push_back(bar + wline);
              }
            }
          }

          if (!value.content_blocks.empty()) {
            auto imgs = RenderContentImages(
                value.content_blocks, "tool:" + value.tool_call_id, width,
                options, image_ids_, next_kitty_image_id_);
            out.insert(out.end(), std::make_move_iterator(imgs.begin()),
                       std::make_move_iterator(imgs.end()));
          }
          return out;
        } else if constexpr (std::is_same_v<T, pike::session::UserBashRecord>) {
          std::vector<std::string> out;
          std::string hdr =
              theme.Bold(theme.Fg(
                  value.success ? ThemeToken::kBashMode : ThemeToken::kError,
                  "shell> ")) +
              OneLine(value.command) + "  " +
              theme.Dim("[exit " + std::to_string(value.exit_code) + "]");
          if (value.exclude_from_context) {
            hdr +=
                " " + theme.Fg(ThemeToken::kMuted, "[excluded from context]");
          }
          out.push_back(TruncateToWidth(hdr, width));
          if (!value.output.empty()) {
            const std::string body =
                options.expand_tools
                    ? value.output
                    : TailBytes(value.output, kCollapsedToolPreviewBytes);
            for (const std::string& wline :
                 WrapAnsiText(theme.Fg(ThemeToken::kMuted, body),
                              std::max(1, width - 2))) {
              out.push_back("  " + wline);
            }
          }
          return out;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BranchSummaryRecord>) {
          const std::string prefix =
              theme.Bold(theme.Fg(ThemeToken::kAccent, "branch> "));
          std::vector<std::string> out;
          const auto wrapped =
              WrapAnsiText(value.summary, std::max(1, width - 8));
          for (std::size_t i = 0; i < wrapped.size(); ++i) {
            out.push_back((i == 0 ? prefix : std::string{"        "}) +
                          wrapped[i]);
          }
          return out;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CompactionBoundaryRecord>) {
          const std::string prefix =
              theme.Bold(theme.Fg(ThemeToken::kAccent, "compact> "));
          std::vector<std::string> out;
          const auto wrapped =
              WrapAnsiText(value.summary, std::max(1, width - 9));
          for (std::size_t i = 0; i < wrapped.size(); ++i) {
            out.push_back((i == 0 ? prefix : std::string{"         "}) +
                          wrapped[i]);
          }
          return out;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CustomMessageRecord>) {
          if (!value.display) {
            return {};
          }
          const std::string label =
              (value.custom_type.empty() ? "custom" : value.custom_type) + "> ";
          const std::string prefix =
              theme.Bold(theme.Fg(ThemeToken::kCustomMessageLabel, label));
          const int pad = VisibleWidth(label);
          std::vector<std::string> out;
          const auto wrapped = WrapAnsiText(
              theme.Fg(ThemeToken::kCustomMessageText, value.content_text),
              std::max(1, width - pad));
          for (std::size_t i = 0; i < wrapped.size(); ++i) {
            out.push_back(
                (i == 0 ? prefix
                        : std::string(static_cast<std::size_t>(pad), ' ')) +
                wrapped[i]);
          }
          return out;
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
    const TranscriptNotice& notice, int width, const Theme& theme) {
  std::vector<std::string> out;
  switch (notice.kind) {
    case TranscriptNotice::Kind::kAborted: {
      const std::string text =
          notice.body.empty() ? "Operation aborted" : notice.body;
      out.push_back(theme.Dim(
          theme.Bold(theme.Fg(ThemeToken::kWarning, "aborted> ")) + text));
      break;
    }
    case TranscriptNotice::Kind::kError: {
      const std::string line =
          theme.Bold(theme.Fg(ThemeToken::kError, "error> ")) +
          theme.Fg(ThemeToken::kError, notice.title) +
          (notice.body.empty() ? std::string{} : (": " + notice.body));
      const auto wrapped = WrapAnsiText(line, width);
      out.insert(out.end(), wrapped.begin(), wrapped.end());
      break;
    }
    case TranscriptNotice::Kind::kPartialAssistant: {
      const std::string prefix =
          theme.Bold(theme.Fg(ThemeToken::kSuccess, "assistant> [partial] "));
      const auto wrapped = WrapAnsiText(notice.body, std::max(1, width - 21));
      for (std::size_t i = 0; i < wrapped.size(); ++i) {
        out.push_back((i == 0 ? prefix : std::string{"  "}) + wrapped[i]);
      }
      break;
    }
    case TranscriptNotice::Kind::kInfo: {
      if (!notice.title.empty()) {
        out.push_back(theme.Bold(theme.Fg(ThemeToken::kAccent, notice.title)));
      }
      for (const std::string& raw : SplitRawLines(notice.body)) {
        const auto wrapped = WrapAnsiText(raw, width);
        out.insert(out.end(), wrapped.begin(), wrapped.end());
      }
      break;
    }
  }
  return out;
}

}  // namespace pike::tui
