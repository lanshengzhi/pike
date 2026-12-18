#include "TranscriptView.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "ToolRenderers.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/MediaBlobStore.hpp"
#include "pike/support/Version.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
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
                   SanitizeUntrustedOneLine(ShortenHomePath(it.file_path))),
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

template <typename CacheMap>
std::vector<std::string> RenderInlineImageWithKittyCache(
    const std::string& cache_key, std::string_view raw_b64,
    std::optional<std::span<const std::uint8_t>> decoded_bytes,
    std::string_view mime_type, int px_w, int px_h, int max_cols,
    ImageProtocol proto, CellDimensions cell_dims,
    std::unordered_map<std::string, std::uint32_t>& image_ids,
    CacheMap& kitty_png_cache, std::uint32_t& next_kitty_id) {
  auto alloc_kitty_id = [&]() -> std::uint32_t {
    std::uint32_t& kid = image_ids[cache_key];
    if (kid == 0U) {
      kid = next_kitty_id++;
      if (next_kitty_id == 0U) next_kitty_id = 1U;
    }
    return kid;
  };
  if (proto == ImageProtocol::kKitty && mime_type != "image/png") {
    auto it = kitty_png_cache.find(cache_key);
    if (it == kitty_png_cache.end()) {
      typename CacheMap::mapped_type entry;
      std::optional<std::string> owned_decoded;
      std::optional<std::span<const std::uint8_t>> raw_span = decoded_bytes;
      if (!raw_span.has_value() && !raw_b64.empty()) {
        if (auto dec = pike::Base64Decode(raw_b64); dec.has_value()) {
          owned_decoded = std::move(*dec);
          raw_span = std::span<const std::uint8_t>{
              reinterpret_cast<const std::uint8_t*>(owned_decoded->data()),
              owned_decoded->size()};
        }
      }
      if (raw_span.has_value()) {
        if (auto png = pike::TranscodeImageToPng(*raw_span, mime_type);
            png.has_value()) {
          entry.ok = true;
          entry.png_base64 = pike::Base64Encode(std::span<const std::uint8_t>{
              reinterpret_cast<const std::uint8_t*>(png->data()), png->size()});
        }
      }
      it = kitty_png_cache.emplace(cache_key, std::move(entry)).first;
    }
    if (!it->second.ok) {
      return RenderInlineImageLines({}, mime_type, px_w, px_h, max_cols,
                                    ImageProtocol::kNone, cell_dims, 0U);
    }
    return RenderInlineImageLines(it->second.png_base64, "image/png", px_w,
                                  px_h, max_cols, proto, cell_dims,
                                  alloc_kitty_id());
  }
  const std::uint32_t kid =
      proto == ImageProtocol::kKitty ? alloc_kitty_id() : 0U;
  return RenderInlineImageLines(raw_b64, mime_type, px_w, px_h, max_cols, proto,
                                cell_dims, kid);
}

template <typename CacheMap>
std::vector<std::string> RenderContentImages(
    const std::vector<pike::ai::ContentBlock>& blocks,
    const std::string& key_prefix, int width,
    const TranscriptRenderOptions& opts,
    std::unordered_map<std::string, std::uint32_t>& image_ids,
    CacheMap& kitty_png_cache, std::uint32_t& next_kitty_id) {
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
    std::optional<std::string> decoded;
    std::optional<std::span<const std::uint8_t>> decoded_span;
    if (auto dec = pike::Base64Decode(img->data); dec.has_value()) {
      decoded = std::move(*dec);
      decoded_span = std::span<const std::uint8_t>{
          reinterpret_cast<const std::uint8_t*>(decoded->data()),
          decoded->size()};
      if (const auto d =
              pike::ParseImageDimensions(*decoded_span, img->mime_type)) {
        px_w = static_cast<int>(d->width);
        px_h = static_cast<int>(d->height);
      }
    }
    const std::string key = key_prefix + "#" + std::to_string(idx++);
    AppendMoved(out, RenderInlineImageWithKittyCache(
                         key, img->data, decoded_span, img->mime_type, px_w,
                         px_h, max_cols, proto, opts.cell_dims, image_ids,
                         kitty_png_cache, next_kitty_id));
  }
  return out;
}

template <typename CacheMap>
std::vector<std::string> RenderUserAttachmentRefs(
    const std::vector<pike::MediaRef>& attachments,
    const std::string& record_id, int width, const Theme& theme,
    const TranscriptRenderOptions& opts,
    std::unordered_map<std::string, std::uint32_t>& image_ids,
    CacheMap& kitty_png_cache, std::uint32_t& next_kitty_id) {
  std::vector<std::string> out;
  const ImageProtocol proto =
      opts.show_images ? opts.caps.images : ImageProtocol::kNone;
  const int max_cols =
      std::clamp(opts.image_width_cells, 8, std::max(8, width - 2));
  for (std::size_t att_idx = 0; att_idx < attachments.size(); ++att_idx) {
    const pike::MediaRef& att = attachments[att_idx];
    const std::string label = !att.filename.empty() ? att.filename : att.sha256;
    if (att.mime_type == "application/pdf") {
      std::string badge =
          "[PDF: " + label +
          (att.page_count ? (" (" + std::to_string(*att.page_count) + "p)")
                          : std::string{}) +
          "]";
      out.push_back(theme.Fg(ThemeToken::kAccent, std::move(badge)));
      continue;
    }
    std::optional<std::string> raw_bytes;
    if (proto != ImageProtocol::kNone) {
      if (opts.inline_media_blobs != nullptr) {
        if (const auto it = opts.inline_media_blobs->find(att.sha256);
            it != opts.inline_media_blobs->end()) {
          raw_bytes = it->second;
        }
      }
      if (!raw_bytes.has_value()) {
        if (auto data_dir = pike::config::DefaultDataDir();
            data_dir.has_value() && !data_dir->empty()) {
          pike::MediaBlobStore store{*data_dir};
          if (auto read_res = store.ReadBytes(att.sha256);
              read_res.has_value()) {
            raw_bytes = std::move(*read_res);
          }
        }
      }
    }
    if (raw_bytes.has_value()) {
      const std::span<const std::uint8_t> bytes{
          reinterpret_cast<const std::uint8_t*>(raw_bytes->data()),
          raw_bytes->size()};
      int px_w = 0, px_h = 0;
      if (const auto d = pike::ParseImageDimensions(bytes, att.mime_type)) {
        px_w = static_cast<int>(d->width);
        px_h = static_cast<int>(d->height);
      }
      const std::string key =
          "user_att:" + record_id + "#" + std::to_string(att_idx);
      const bool need_raw_b64 =
          !(proto == ImageProtocol::kKitty && att.mime_type != "image/png");
      const std::string raw_b64 =
          need_raw_b64 ? pike::Base64Encode(bytes) : std::string{};
      AppendMoved(out, RenderInlineImageWithKittyCache(
                           key, raw_b64, bytes, att.mime_type, px_w, px_h,
                           max_cols, proto, opts.cell_dims, image_ids,
                           kitty_png_cache, next_kitty_id));
    } else {
      out.push_back(theme.Fg(ThemeToken::kAccent, "[Image: " + label + "]"));
    }
  }
  return out;
}

std::string FormatUserPromptDisplay(const pike::session::UserPromptRecord& v) {
  if (v.invoked_skills.empty()) return v.text;
  std::string badge = "[skills: ";
  for (std::size_t i = 0; i < v.invoked_skills.size(); ++i) {
    if (i > 0) badge += ", ";
    badge += v.invoked_skills[i];
  }
  badge += "]";
  return v.text.empty() ? badge : (badge + "\n" + v.text);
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

bool IsListOrQuoteStart(std::string_view trimmed) noexcept {
  if (trimmed.empty()) return false;
  if (trimmed[0] == '>' || trimmed[0] == '-' || trimmed[0] == '*' ||
      trimmed[0] == '+') {
    return trimmed.size() == 1 || trimmed[1] == ' ' || trimmed[1] == '\t' ||
           trimmed[0] == '>';
  }
  std::size_t i = 0;
  while (i < trimmed.size() && i < 9 && trimmed[i] >= '0' &&
         trimmed[i] <= '9') {
    ++i;
  }
  return i > 0 && i < trimmed.size() &&
         (trimmed[i] == '.' || trimmed[i] == ')') &&
         (i + 1 == trimmed.size() || trimmed[i + 1] == ' ' ||
          trimmed[i + 1] == '\t');
}

bool IsFenceLine(std::string_view line, char& ch_out,
                 std::size_t& len_out) noexcept {
  std::size_t i = 0;
  while (i < line.size() && i < 3 && line[i] == ' ') ++i;
  if (i >= line.size() || (line[i] != '`' && line[i] != '~')) return false;
  const char fc = line[i];
  std::size_t count = 0;
  while (i + count < line.size() && line[i + count] == fc) ++count;
  if (count < 3) return false;
  ch_out = fc;
  len_out = count;
  return true;
}

bool IsThematicBreakOrHeading(std::string_view line) noexcept {
  if (line.empty()) return false;
  if (line[0] == '#') return true;
  if (line.size() >= 3 &&
      (line[0] == '-' || line[0] == '*' || line[0] == '_')) {
    const char c = line[0];
    std::size_t count = 0;
    for (char ch : line) {
      if (ch == c)
        ++count;
      else if (ch != ' ' && ch != '\t' && ch != '\r')
        return false;
    }
    return count >= 3;
  }
  return false;
}

// Finds the byte offset of the last safe top-level CommonMark block boundary
// where everything before the offset is immutably closed and independent of
// future streaming tokens. Returns std::nullopt if a link reference definition
// (`[id]: url`) is encountered, signalling callers to render the full block.
std::optional<std::size_t> FindSafeMarkdownCommitPoint(
    std::string_view text) noexcept {
  bool in_fence = false;
  char fence_char = '\0';
  std::size_t fence_len = 0;
  bool prev_blank = false;
  bool in_list_or_quote = false;
  std::size_t blank_end = 0;
  std::size_t best_commit = 0;

  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) break;  // incomplete trailing line
    std::string_view line = text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    const std::size_t next_pos = nl + 1;

    // Conservative bailout on link reference definitions `[id]: url`.
    if (!in_fence && !line.empty() && line[0] == '[' &&
        line.find("]:") != std::string_view::npos) {
      return std::nullopt;
    }

    char fc = '\0';
    std::size_t flen = 0;
    if (in_fence) {
      if (IsFenceLine(line, fc, flen) && fc == fence_char &&
          flen >= fence_len) {
        // Closing fence must have only optional trailing spaces.
        const std::size_t first_fc = line.find(fc);
        bool only_ws = true;
        for (std::size_t k = first_fc + flen; k < line.size(); ++k) {
          if (line[k] != ' ' && line[k] != '\t') {
            only_ws = false;
            break;
          }
        }
        if (only_ws) in_fence = false;
      }
      prev_blank = false;
      pos = next_pos;
      continue;
    }

    const std::string_view trimmed = TrimAscii(line);
    if (trimmed.empty()) {
      prev_blank = true;
      blank_end = next_pos;
      pos = next_pos;
      continue;
    }

    const bool starts_fence = IsFenceLine(line, fc, flen);
    const bool indented = (line[0] == ' ' || line[0] == '\t');
    if (prev_blank) {
      const bool clean_new_block =
          starts_fence || IsThematicBreakOrHeading(line) ||
          (!in_list_or_quote && !indented && line[0] != '|' &&
           !IsListOrQuoteStart(line));
      if (clean_new_block) {
        best_commit = blank_end;
        in_list_or_quote = false;
      }
      prev_blank = false;
    }

    if (starts_fence) {
      in_fence = true;
      fence_char = fc;
      fence_len = flen;
      in_list_or_quote = false;
    } else if (IsListOrQuoteStart(trimmed)) {
      in_list_or_quote = true;
    } else if (!indented && IsThematicBreakOrHeading(line)) {
      in_list_or_quote = false;
    }

    pos = next_pos;
  }
  return best_commit;
}

std::vector<std::string> RenderMarkdownStyledBlock(
    std::string_view text, const OutputLayout& layout, const Theme& theme,
    const MarkdownRenderOptions& md_opts, bool is_thinking) {
  std::vector<std::string> out;
  const std::string fg =
      is_thinking ? theme.FgSgr(ThemeToken::kThinkingText) : std::string{};
  for (const auto& l :
       RenderMarkdownLines(text, layout.content_w, theme, md_opts)) {
    if (l.empty()) {
      out.emplace_back();
    } else if (is_thinking) {
      out.push_back(layout.left_pad + ApplyBaseStyle(l, fg, "", true));
    } else {
      out.push_back(layout.left_pad + l);
    }
  }
  return out;
}

bool IsClosingFenceFor(std::string_view line, char fence_char,
                       std::size_t fence_len) noexcept {
  char fc = '\0';
  std::size_t flen = 0;
  if (!IsFenceLine(line, fc, flen) || fc != fence_char || flen < fence_len) {
    return false;
  }
  const std::size_t first_fc = line.find(fc);
  for (std::size_t k = first_fc + flen; k < line.size(); ++k) {
    if (line[k] != ' ' && line[k] != '\t' && line[k] != '\r') return false;
  }
  return true;
}

bool HasClosingFenceAfter(std::string_view tail, std::size_t start_pos,
                          char fence_char, std::size_t fence_len) noexcept {
  for (std::size_t p = start_pos; p < tail.size();) {
    const std::size_t nl = tail.find('\n', p);
    const std::string_view ln =
        nl == std::string_view::npos ? tail.substr(p) : tail.substr(p, nl - p);
    if (IsClosingFenceFor(ln, fence_char, fence_len)) return true;
    if (nl == std::string_view::npos) break;
    p = nl + 1U;
  }
  return false;
}

std::optional<std::pair<std::size_t, std::string_view>> ParseOpenFenceHeader(
    std::string_view tail) noexcept {
  if (tail.empty() || (tail[0] != '`' && tail[0] != '~')) return std::nullopt;
  const std::size_t header_nl = tail.find('\n');
  if (header_nl == std::string_view::npos) return std::nullopt;
  std::string_view header = tail.substr(0U, header_nl);
  if (!header.empty() && header.back() == '\r') header.remove_suffix(1U);
  char fc = '\0';
  std::size_t flen = 0U;
  if (!IsFenceLine(header, fc, flen)) return std::nullopt;
  const std::string_view info = TrimAscii(header.substr(flen));
  if (fc == '`' && info.find('`') != std::string_view::npos) {
    return std::nullopt;
  }
  if (HasClosingFenceAfter(tail, header_nl + 1U, fc, flen)) {
    return std::nullopt;
  }
  return std::pair{header_nl, info};
}

std::string FormatFenceBorderLine(std::string_view label,
                                  const OutputLayout& layout,
                                  const Theme& theme, bool is_thinking,
                                  std::string_view thinking_fg) {
  std::string border =
      theme.Fg(ThemeToken::kMdCodeBlockBorder,
               TruncateToWidth(label, std::max(1, layout.content_w), ""));
  if (is_thinking) {
    return layout.left_pad + ApplyBaseStyle(border, thinking_fg, "", true);
  }
  return layout.left_pad + std::move(border);
}

void AppendFormattedCodeLine(std::string_view raw, SyntaxLanguage lang,
                             SyntaxLineState& hl_state,
                             const OutputLayout& layout,
                             std::string_view code_indent, int avail,
                             const Theme& theme, bool is_thinking,
                             std::string_view thinking_fg,
                             std::vector<std::string>& out) {
  const std::string exp = ExpandTabs(raw);
  const std::string st = lang == SyntaxLanguage::kPlain
                             ? theme.Fg(ThemeToken::kMdCodeBlock, exp)
                             : HighlightSyntaxLine(exp, lang, hl_state, theme,
                                                   ThemeToken::kMdCodeBlock);
  for (const auto& wl : WrapAnsiText(st, avail)) {
    std::string line = std::string{code_indent} + wl;
    if (VisibleWidth(line) > layout.content_w) {
      line = TruncateToWidth(line, layout.content_w, "");
    }
    if (line.empty()) {
      out.emplace_back();
    } else if (is_thinking) {
      out.push_back(layout.left_pad +
                    ApplyBaseStyle(line, thinking_fg, "", true));
    } else {
      out.push_back(layout.left_pad + std::move(line));
    }
  }
}

void AppendAssistantTextOnly(std::string_view text, int width,
                             const Theme& theme,
                             const TranscriptRenderOptions& opts,
                             std::vector<std::string>& out) {
  const auto layout = ComputeOutputLayout(opts.output_pad, width);
  const auto md_opts = MakeMdOpts(opts);
  if (const auto tt = TrimAscii(text); !tt.empty()) {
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
        line += SanitizeUntrustedOneLine(ShortenHomePath(d.path)) + ": ";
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
        const auto sp = ShortenHomePath(cf.path);
        const auto b = PathBasename(sp);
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
                     "  " + SanitizeUntrustedOneLine(ShortenHomePath(cf.path))),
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
                 "Run /login to connect a preset or custom gateway (or "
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
  card_scroll_offsets_.erase(record_id);
  if (const auto it = record_overrides_.find(record_id);
      it != record_overrides_.end()) {
    record_overrides_.erase(it);
    ++prefix_state_generation_;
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
  ++prefix_state_generation_;
}

bool TranscriptView::ScrollCardBy(const std::string& record_id,
                                  int delta_lines) {
  if (record_id.empty() || delta_lines == 0) return false;
  for (const auto& s : last_layout_meta_.card_spans) {
    if (s.record_id != record_id) continue;
    const int max_s = s.max_scroll();
    if (!s.expanded || max_s <= 0) return false;
    const int cur = std::clamp(s.scroll_offset, 0, max_s);
    const int next = std::clamp(cur + delta_lines, 0, max_s);
    if (next == cur) return false;
    card_scroll_offsets_[record_id] = next;
    ++prefix_state_generation_;
    return true;
  }
  return false;
}

bool TranscriptView::SetCardScrollOffset(const std::string& record_id,
                                         int offset) {
  if (record_id.empty()) return false;
  for (const auto& s : last_layout_meta_.card_spans) {
    if (s.record_id != record_id) continue;
    const int max_s = s.max_scroll();
    if (!s.expanded || max_s <= 0) return false;
    const int next = std::clamp(offset, 0, max_s);
    const int cur = std::clamp(s.scroll_offset, 0, max_s);
    if (next == cur) return false;
    card_scroll_offsets_[record_id] = next;
    ++prefix_state_generation_;
    return true;
  }
  return false;
}

void TranscriptView::ClearToolOverrides() {
  bool changed = false;
  for (auto it = record_overrides_.begin(); it != record_overrides_.end();) {
    if (it->second == OverrideKind::kTool) {
      card_scroll_offsets_.erase(it->first);
      it = record_overrides_.erase(it);
      changed = true;
    } else {
      ++it;
    }
  }
  if (changed) ++prefix_state_generation_;
}

void TranscriptView::ClearThinkingOverrides() {
  bool changed = false;
  for (auto it = record_overrides_.begin(); it != record_overrides_.end();) {
    if (it->second == OverrideKind::kThinking) {
      card_scroll_offsets_.erase(it->first);
      it = record_overrides_.erase(it);
      changed = true;
    } else {
      ++it;
    }
  }
  if (changed) ++prefix_state_generation_;
}

const TranscriptView::CachedEntry& TranscriptView::EnsureRecordCached(
    const pike::session::ReadRecord* rec, const CacheKey& base_key, int width,
    const Theme& theme, const TranscriptRenderOptions& opts,
    std::string_view workspace_root) {
  auto rec_opts = opts;
  auto rec_key = base_key;
  const auto ov = record_overrides_.find(rec->id);
  const bool toggled = ov != record_overrides_.end();
  if (rec->record && std::holds_alternative<pike::session::ToolExecutionRecord>(
                         *rec->record)) {
    if (toggled && ov->second == OverrideKind::kUnknown) {
      ov->second = OverrideKind::kTool;
    }
    rec_key.expand_tools = rec_opts.expand_tools = opts.expand_tools != toggled;
  } else if (rec->record &&
             std::holds_alternative<pike::session::AssistantTurnRecord>(
                 *rec->record)) {
    if (toggled && ov->second == OverrideKind::kUnknown) {
      ov->second = OverrideKind::kThinking;
    }
    rec_key.hide_thinking = rec_opts.hide_thinking =
        opts.hide_thinking != toggled;
  }
  auto it = cache_.find(rec->id);
  if (it == cache_.end() || !(it->second.key == rec_key)) {
    ++cache_misses_;
    CachedEntry e;
    if (rec->record) {
      e = BuildRecordEntry(rec->id, *rec->record, width, theme, rec_opts,
                           workspace_root);
    }
    e.key = rec_key;
    it = cache_.insert_or_assign(rec->id, std::move(e)).first;
  }
  return it->second;
}

void TranscriptView::AppendRecordEntry(const pike::session::ReadRecord* rec,
                                       const CachedEntry& entry, int width,
                                       const Theme& theme,
                                       std::vector<std::string>& out,
                                       bool& last_was_compact_tool) {
  if (entry.card.has_value()) {
    int scroll_off = 0;
    if (const auto sit = card_scroll_offsets_.find(rec->id);
        sit != card_scroll_offsets_.end()) {
      scroll_off = sit->second;
    }
    MaterializedCard mat =
        MaterializeCard(*entry.card, scroll_off, width, theme);
    std::vector<std::string> rec_lines = mat.lines;
    if (!entry.suffix_lines.empty()) {
      if (!rec_lines.empty()) rec_lines.emplace_back();
      rec_lines.insert(rec_lines.end(), entry.suffix_lines.begin(),
                       entry.suffix_lines.end());
    }
    if (rec_lines.empty()) return;
    if (entry.apply_osc133) ApplyOsc133Zone(rec_lines);
    if (!out.empty() && !(last_was_compact_tool && entry.is_compact_tool)) {
      out.emplace_back();
    }
    const int sr = static_cast<int>(out.size());
    out.insert(out.end(), std::make_move_iterator(rec_lines.begin()),
               std::make_move_iterator(rec_lines.end()));
    last_layout_meta_.card_spans.push_back({
        .record_id = rec->id,
        .start_row = sr,
        .header_end_row = sr + mat.header_line_count,
        .end_row = sr + static_cast<int>(mat.lines.size()),
        .body_start_row = sr + mat.body_start_offset,
        .body_end_row = sr + mat.body_start_offset + mat.body_line_count,
        .scrollbar_col = mat.scrollbar_col,
        .total_body_lines = mat.total_body_lines,
        .visible_body_lines = mat.body_line_count,
        .scroll_offset = mat.scroll_offset,
        .expanded = entry.card->expanded,
        .is_tool = entry.is_tool,
        .is_thinking = entry.is_thinking,
    });
    last_was_compact_tool = entry.is_compact_tool;
    return;
  }

  if (entry.lines.empty()) return;
  if (!out.empty()) out.emplace_back();
  const int sr = static_cast<int>(out.size());
  out.insert(out.end(), entry.lines.begin(), entry.lines.end());
  if (rec->record &&
      std::holds_alternative<pike::session::UserPromptRecord>(*rec->record)) {
    last_layout_meta_.prompt_rows.push_back(sr);
  }
  last_was_compact_tool = false;
}

std::vector<std::string> TranscriptView::Render(
    const pike::session::ReadModelBase& base, int width, const Theme& theme,
    const TranscriptRenderOptions& opts) {
  width = std::max(1, width);
  const CacheKey base_key{width,
                          generation_,
                          opts.expand_tools,
                          opts.hide_thinking,
                          opts.scrollable_expanded_cards,
                          opts.expanded_card_max_lines,
                          opts.show_images,
                          opts.image_width_cells,
                          opts.output_pad,
                          opts.code_block_indent,
                          base.cwd,
                          opts.caps.images,
                          opts.caps.hyperlinks,
                          opts.cell_dims};
  const HistoryFingerprint fp = MakeHistoryFingerprint(base);
  if (prefix_cache_.valid && prefix_cache_.base_key == base_key &&
      prefix_cache_.history == fp &&
      prefix_cache_.prefix_state_generation == prefix_state_generation_ &&
      prefix_cache_.tail_only_min_rows == opts.tail_only_min_rows) {
    last_layout_meta_ = prefix_cache_.layout_meta;
    std::vector<std::string> lines = prefix_cache_.lines;
    AppendLiveTail(base, width, theme, opts, lines,
                   prefix_cache_.last_was_compact_tool);
    return lines;
  }

  last_layout_meta_ = {};
  const auto active_records = pike::session::ActiveLineageRecords(base);
  auto estimate_rows = [](const CachedEntry& entry) -> std::size_t {
    if (!entry.card.has_value()) return entry.lines.size();
    const auto& card = *entry.card;
    std::size_t n = 1U;
    if (!card.expanded) {
      n += card.collapsed_sublines.size();
    } else {
      const std::size_t body_n = card.body_lines.size();
      const auto cap =
          static_cast<std::size_t>(std::max(1, card.max_visible_lines));
      n += (card.scrollable && body_n > cap) ? cap : body_n;
    }
    if (!entry.suffix_lines.empty()) n += 1U + entry.suffix_lines.size();
    return n;
  };

  bool last_was_compact_tool = false;
  std::vector<std::string> lines;
  if (opts.tail_only_min_rows > 0 && active_records.size() > 24U) {
    std::vector<std::string> notice_lines;
    for (const auto& n : notices_) {
      AppendBlock(notice_lines, RenderNotice(n, width, theme, opts));
    }
    std::size_t accum_rows = notice_lines.size();
    std::size_t first_idx = active_records.size();
    const auto target_rows = static_cast<std::size_t>(opts.tail_only_min_rows);
    while (first_idx > 0U && accum_rows < target_rows) {
      --first_idx;
      const CachedEntry& entry = EnsureRecordCached(
          active_records[first_idx], base_key, width, theme, opts, base.cwd);
      if (const std::size_t n = estimate_rows(entry); n > 0U) {
        accum_rows += n + 1U;
      }
    }
    if (first_idx > 0U) {
      const std::size_t placeholder_rows = first_idx * 4U;
      lines.reserve(placeholder_rows + accum_rows + 8U);
      lines.resize(placeholder_rows);
    } else {
      lines = startup_header_lines_;
    }
    for (std::size_t i = first_idx; i < active_records.size(); ++i) {
      const auto* rec = active_records[i];
      AppendRecordEntry(
          rec, EnsureRecordCached(rec, base_key, width, theme, opts, base.cwd),
          width, theme, lines, last_was_compact_tool);
    }
    if (!notice_lines.empty()) {
      AppendBlock(lines, std::move(notice_lines));
      last_was_compact_tool = false;
    }
  } else {
    lines = startup_header_lines_;
    for (const auto* rec : active_records) {
      AppendRecordEntry(
          rec, EnsureRecordCached(rec, base_key, width, theme, opts, base.cwd),
          width, theme, lines, last_was_compact_tool);
    }
    for (const auto& n : notices_) {
      if (auto nl = RenderNotice(n, width, theme, opts); !nl.empty()) {
        AppendBlock(lines, std::move(nl));
        last_was_compact_tool = false;
      }
    }
  }
  prefix_cache_.base_key = base_key;
  prefix_cache_.history = fp;
  prefix_cache_.prefix_state_generation = prefix_state_generation_;
  prefix_cache_.tail_only_min_rows = opts.tail_only_min_rows;
  prefix_cache_.lines = lines;
  prefix_cache_.layout_meta = last_layout_meta_;
  prefix_cache_.last_was_compact_tool = last_was_compact_tool;
  prefix_cache_.valid = true;
  AppendLiveTail(base, width, theme, opts, lines, last_was_compact_tool);
  return lines;
}

std::vector<std::string> RenderAssistantSuffix(
    const pike::session::AssistantTurnRecord& v, int width, const Theme& theme,
    const TranscriptRenderOptions& opts) {
  std::vector<std::string> out;
  const auto layout = ComputeOutputLayout(opts.output_pad, width);
  AppendAssistantTextOnly(v.text, width, theme, opts, out);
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
  return out;
}

std::vector<std::string> RenderUserPromptBox(
    std::string_view display, int width, const Theme& theme,
    const TranscriptRenderOptions& opts) {
  std::vector<std::string> out;
  if (TrimAscii(display).empty()) return out;
  const auto layout = ComputeOutputLayout(opts.output_pad, width);
  if (auto md = RenderMarkdownLines(display, layout.content_w, theme,
                                    MakeMdOpts(opts));
      !md.empty()) {
    out = RenderBoxedLines(md, width, layout.pad, ThemeToken::kUserMessageBg,
                           theme.FgSgr(ThemeToken::kUserMessageText), theme);
    ApplyOsc133Zone(out);
  }
  return out;
}

TranscriptView::CachedEntry TranscriptView::BuildRecordEntry(
    const std::string& record_id,
    const pike::session::ConversationRecord& record, int width,
    const Theme& theme, const TranscriptRenderOptions& opts,
    std::string_view workspace_root) {
  CachedEntry entry;
  std::visit(
      [&](const auto& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, pike::session::UserPromptRecord>) {
          entry.lines = RenderUserPromptBox(FormatUserPromptDisplay(v), width,
                                            theme, opts);
          if (!v.attachments.empty()) {
            AppendMoved(entry.lines, RenderUserAttachmentRefs(
                                         v.attachments, record_id, width, theme,
                                         opts, image_ids_, kitty_png_cache_,
                                         next_kitty_image_id_));
          }
          if (!v.content_blocks.empty()) {
            AppendMoved(
                entry.lines,
                RenderContentImages(v.content_blocks, "user:" + record_id,
                                    width, opts, image_ids_, kitty_png_cache_,
                                    next_kitty_image_id_));
          }
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantTurnRecord>) {
          auto suffix = RenderAssistantSuffix(v, width, theme, opts);
          const bool has_tc = !v.tool_calls.empty();
          if (!TrimAscii(v.reasoning).empty()) {
            entry.card = PrepareThinkingCard(
                v.reasoning, width, theme,
                {.expanded = !opts.hide_thinking,
                 .streaming = false,
                 .scrollable = opts.scrollable_expanded_cards,
                 .max_visible_lines = opts.expanded_card_max_lines,
                 .output_pad = opts.output_pad,
                 .code_block_indent = opts.code_block_indent,
                 .hyperlinks = opts.caps.hyperlinks});
            entry.is_thinking = true;
            entry.suffix_lines = std::move(suffix);
            entry.apply_osc133 = !has_tc;
          } else {
            if (!has_tc && !suffix.empty()) ApplyOsc133Zone(suffix);
            entry.lines = std::move(suffix);
          }
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ToolExecutionRecord>) {
          entry.card = PrepareToolExecutionCard(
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
               .scrollable = opts.scrollable_expanded_cards,
               .max_visible_lines = opts.expanded_card_max_lines,
               .output_pad = opts.output_pad,
               .workspace_root = workspace_root});
          if (!v.content_blocks.empty()) {
            entry.suffix_lines = RenderContentImages(
                v.content_blocks, "tool:" + v.tool_call_id, width, opts,
                image_ids_, kitty_png_cache_, next_kitty_image_id_);
          }
          entry.is_tool = true;
          entry.is_compact_tool = !opts.expand_tools &&
                                  entry.card->collapsed_sublines.empty() &&
                                  entry.suffix_lines.empty();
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
          entry.lines =
              RenderUserBashCard(v.command, v.output, v.exclude_from_context,
                                 width, theme, opts, opts.expand_tools, st);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BranchSummaryRecord>) {
          entry.lines = RenderSummaryCard("[branch]", "Branch summary",
                                          "**Branch Summary**\n\n" + v.summary,
                                          width, theme, opts);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CompactionBoundaryRecord>) {
          const std::string col =
              "Compacted from " + FormatGroupedInt(v.tokens_before) + " tokens";
          entry.lines = RenderSummaryCard("[compaction]", col,
                                          "**" + col + "**\n\n" + v.summary,
                                          width, theme, opts);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ContextHandoffRecord>) {
          const std::string header =
              "Context handoff (" + std::to_string(v.messages.size()) +
              (v.messages.size() == 1U ? " message)" : " messages)");
          std::string body = "**" + header + "**";
          if (!TrimAscii(v.context).empty()) {
            body += "\n\n" + SanitizeUntrustedOutput(v.context);
          }
          entry.lines =
              RenderSummaryCard("[handoff]", header, body, width, theme, opts);
        }
      },
      record);
  return entry;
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

bool TranscriptView::TryRenderOpenFenceTail(StreamingMarkdownCache& cache,
                                            std::string_view tail, int width,
                                            const Theme& theme,
                                            const TranscriptRenderOptions& opts,
                                            bool is_thinking) const {
  const auto parsed = ParseOpenFenceHeader(tail);
  if (!parsed.has_value()) return false;
  const auto [header_nl, info] = *parsed;

  const auto layout = ComputeOutputLayout(opts.output_pad, width);
  const auto md_opts = MakeMdOpts(opts);
  const std::string thinking_fg =
      is_thinking ? theme.FgSgr(ThemeToken::kThinkingText) : std::string{};
  std::string ind = md_opts.code_block_indent;
  if (VisibleWidth(ind) >= layout.content_w) ind.clear();
  const int avail = std::max(1, layout.content_w - VisibleWidth(ind));

  auto& of = cache.open_fence;
  if (!of.active || !tail.starts_with(of.committed_source) ||
      of.committed_source.size() < header_nl + 1U) {
    of.Reset();
    of.active = true;
    of.lang = DetectSyntaxLanguageFromFence(info);
    of.committed_source = std::string{tail.substr(0U, header_nl + 1U)};
    of.committed_lines.push_back(FormatFenceBorderLine(
        "```" + std::string{info}, layout, theme, is_thinking, thinking_fg));
  }

  std::size_t cur = of.committed_source.size();
  while (cur < tail.size()) {
    const std::size_t nl = tail.find('\n', cur);
    if (nl == std::string_view::npos) break;
    std::string_view raw = tail.substr(cur, nl - cur);
    if (!raw.empty() && raw.back() == '\r') raw.remove_suffix(1U);
    AppendFormattedCodeLine(raw, of.lang, of.hl_state, layout, ind, avail,
                            theme, is_thinking, thinking_fg,
                            of.committed_lines);
    cur = nl + 1U;
  }
  if (cur > of.committed_source.size()) {
    of.committed_source = std::string{tail.substr(0U, cur)};
  }

  cache.tail_lines = of.committed_lines;
  if (cur < tail.size()) {
    std::string_view partial = tail.substr(cur);
    if (!partial.empty() && partial.back() == '\r') partial.remove_suffix(1U);
    SyntaxLineState partial_state = of.hl_state;
    AppendFormattedCodeLine(partial, of.lang, partial_state, layout, ind, avail,
                            theme, is_thinking, thinking_fg, cache.tail_lines);
  }
  cache.tail_lines.push_back(
      FormatFenceBorderLine("```", layout, theme, is_thinking, thinking_fg));
  return true;
}

void TranscriptView::UpdateStreamingMarkdownCache(
    StreamingMarkdownCache& cache, std::string_view raw_text, int width,
    const Theme& theme, const TranscriptRenderOptions& opts,
    bool is_thinking) const {
  const std::string_view trimmed = TrimAscii(raw_text);
  if (trimmed.empty()) {
    cache.Reset();
    return;
  }
  const bool key_match =
      cache.width == width && cache.output_pad == opts.output_pad &&
      cache.hyperlinks == opts.caps.hyperlinks &&
      cache.code_block_indent == opts.code_block_indent &&
      cache.theme == &theme && cache.generation == generation_ &&
      cache.is_thinking == is_thinking;
  if (!key_match || !trimmed.starts_with(cache.committed_source)) {
    cache.Reset();
    cache.width = width;
    cache.output_pad = opts.output_pad;
    cache.hyperlinks = opts.caps.hyperlinks;
    cache.code_block_indent = opts.code_block_indent;
    cache.theme = &theme;
    cache.generation = generation_;
    cache.is_thinking = is_thinking;
  }

  std::string_view uncommitted = trimmed.substr(cache.committed_source.size());
  if (!cache.has_link_ref_bailout && uncommitted == cache.last_tail_source) {
    return;
  }

  const auto layout = ComputeOutputLayout(opts.output_pad, width);
  const auto md_opts = MakeMdOpts(opts);
  if (!cache.has_link_ref_bailout) {
    const auto safe_rel = FindSafeMarkdownCommitPoint(uncommitted);
    if (!safe_rel.has_value()) {
      cache.committed_source.clear();
      cache.committed_lines.clear();
      cache.has_link_ref_bailout = true;
      uncommitted = trimmed;
    } else if (*safe_rel > 0U) {
      const std::string_view newly_closed =
          TrimAscii(uncommitted.substr(0U, *safe_rel));
      if (!newly_closed.empty()) {
        auto new_lines = RenderMarkdownStyledBlock(newly_closed, layout, theme,
                                                   md_opts, is_thinking);
        if (!new_lines.empty()) {
          if (!cache.committed_lines.empty()) {
            cache.committed_lines.emplace_back();
          }
          AppendMoved(cache.committed_lines, std::move(new_lines));
        }
      }
      cache.committed_source.append(uncommitted.substr(0U, *safe_rel));
      uncommitted.remove_prefix(*safe_rel);
    }
  } else if (trimmed == cache.last_tail_source) {
    return;
  }

  const std::string_view tail = TrimAscii(uncommitted);
  if (tail != cache.last_tail_source) {
    cache.last_tail_source.assign(tail.data(), tail.size());
    if (!TryRenderOpenFenceTail(cache, tail, width, theme, opts, is_thinking)) {
      cache.open_fence.Reset();
      cache.tail_lines = tail.empty()
                             ? std::vector<std::string>{}
                             : RenderMarkdownStyledBlock(tail, layout, theme,
                                                         md_opts, is_thinking);
    }
  }
}

bool TranscriptView::AppendLiveReasoningAndText(
    const pike::session::ReadModelBase& base, int width, const Theme& theme,
    const TranscriptRenderOptions& opts,
    std::vector<std::string>& lines) const {
  const bool has_raw_reasoning = !TrimAscii(base.streaming_reasoning).empty();
  const auto layout = ComputeOutputLayout(opts.output_pad, width);
  const int rail_w =
      layout.content_w >= 6 ? 4 : (layout.content_w >= 3 ? 2 : 0);
  const bool can_sb =
      opts.scrollable_expanded_cards && (layout.content_w >= rail_w + 3);
  const int think_body_w =
      std::max(1, layout.content_w - rail_w - (can_sb ? 2 : 0));

  if (!opts.hide_thinking && has_raw_reasoning) {
    TranscriptRenderOptions think_opts = opts;
    think_opts.output_pad = 0;
    UpdateStreamingMarkdownCache(live_reasoning_cache_,
                                 base.streaming_reasoning, think_body_w, theme,
                                 think_opts, /*is_thinking=*/true);
  } else {
    live_reasoning_cache_.Reset();
  }
  UpdateStreamingMarkdownCache(live_text_cache_, base.streaming_text, width,
                               theme, opts, /*is_thinking=*/false);

  const bool has_text = !live_text_cache_.committed_lines.empty() ||
                        !live_text_cache_.tail_lines.empty();
  if (!has_raw_reasoning && !has_text) return false;

  if (!lines.empty()) lines.emplace_back();
  const std::size_t live_start = lines.size();
  if (has_raw_reasoning) {
    if (opts.hide_thinking) {
      const auto card = PrepareThinkingCard(
          {}, width, theme,
          {.expanded = false,
           .streaming = true,
           .scrollable = opts.scrollable_expanded_cards,
           .max_visible_lines = opts.expanded_card_max_lines,
           .output_pad = opts.output_pad});
      AppendMoved(lines, MaterializeCard(card, 0, width, theme).lines);
    } else {
      PreparedCard live_card;
      const std::string fg = theme.FgSgr(ThemeToken::kThinkingText);
      live_card.header = theme.Fg(ThemeToken::kAccent, "●") + " " +
                         theme.Fg(ThemeToken::kDim, "▾") + " " +
                         ApplyBaseStyle("Thinking...", fg, "", true);
      live_card.max_visible_lines = std::max(1, opts.expanded_card_max_lines);
      live_card.layout_pad = layout.pad;
      live_card.content_w = layout.content_w;
      live_card.body_content_w = think_body_w;
      live_card.expanded = true;
      live_card.scrollable = opts.scrollable_expanded_cards;
      live_card.rail_token = ThemeToken::kBorderMuted;
      live_card.body_lines.reserve(
          live_reasoning_cache_.committed_lines.size() +
          live_reasoning_cache_.tail_lines.size() + 1U);
      live_card.body_lines.insert(live_card.body_lines.end(),
                                  live_reasoning_cache_.committed_lines.begin(),
                                  live_reasoning_cache_.committed_lines.end());
      if (!live_reasoning_cache_.tail_lines.empty()) {
        if (!live_card.body_lines.empty()) live_card.body_lines.emplace_back();
        live_card.body_lines.insert(live_card.body_lines.end(),
                                    live_reasoning_cache_.tail_lines.begin(),
                                    live_reasoning_cache_.tail_lines.end());
      }
      live_card.has_scrollbar =
          can_sb && static_cast<int>(live_card.body_lines.size()) >
                        live_card.max_visible_lines;
      AppendMoved(lines,
                  MaterializeCard(live_card, std::numeric_limits<int>::max(),
                                  width, theme)
                      .lines);
    }
  }
  if (has_text) {
    if (has_raw_reasoning) lines.emplace_back();
    if (!live_text_cache_.committed_lines.empty()) {
      lines.insert(lines.end(), live_text_cache_.committed_lines.begin(),
                   live_text_cache_.committed_lines.end());
    }
    if (!live_text_cache_.tail_lines.empty()) {
      if (!live_text_cache_.committed_lines.empty()) lines.emplace_back();
      lines.insert(lines.end(), live_text_cache_.tail_lines.begin(),
                   live_text_cache_.tail_lines.end());
    }
  }
  if (live_start < lines.size()) {
    lines[live_start].insert(0, kOsc133ZoneStart);
  }
  return true;
}

void TranscriptView::AppendLiveToolCards(
    const pike::session::ReadModelBase& base, int width, const Theme& theme,
    const TranscriptRenderOptions& opts, std::vector<std::string>& lines,
    bool& prev_was_compact_tool) const {
  auto append_live_tool = [&](const ToolCardInput& input, bool scroll_to_tail) {
    const auto card = PrepareToolExecutionCard(
        input, width, theme,
        {.expanded = opts.expand_tools,
         .scrollable = opts.scrollable_expanded_cards,
         .max_visible_lines = opts.expanded_card_max_lines,
         .output_pad = opts.output_pad,
         .workspace_root = base.cwd});
    const bool is_compact =
        !opts.expand_tools && card.collapsed_sublines.empty();
    auto mat = MaterializeCard(
        card, scroll_to_tail ? std::numeric_limits<int>::max() : 0, width,
        theme);
    if (mat.lines.empty()) return;
    if (!lines.empty() && !(prev_was_compact_tool && is_compact)) {
      lines.emplace_back();
    }
    AppendMoved(lines, std::move(mat.lines));
    prev_was_compact_tool = is_compact;
  };
  for (const auto& tc : base.streaming_tool_calls) {
    if (tc.name.empty()) continue;
    const bool already_active =
        !tc.id.empty() &&
        std::any_of(base.active_tools.begin(), base.active_tools.end(),
                    [&](const pike::session::ActiveToolExecution& a) {
                      return a.tool_call_id == tc.id;
                    });
    if (already_active) continue;
    append_live_tool({.tool_name = tc.name,
                      .arguments_json = tc.arguments_json,
                      .state = ToolCardState::kPending},
                     false);
  }
  for (const auto& tool : base.active_tools) {
    std::string combined = tool.stdout_tail;
    if (!tool.stderr_tail.empty()) {
      if (!combined.empty() && combined.back() != '\n')
        combined.push_back('\n');
      combined += tool.stderr_tail;
    }
    std::optional<std::uint64_t> elapsed_ms;
    if (opts.active_tool_elapsed_ms != nullptr) {
      if (const auto it = opts.active_tool_elapsed_ms->find(tool.tool_call_id);
          it != opts.active_tool_elapsed_ms->end()) {
        elapsed_ms = it->second;
      }
    }
    append_live_tool({.tool_name = tool.tool_name,
                      .arguments_json = tool.arguments_json,
                      .content = combined,
                      .progress_json = tool.progress_json,
                      .state = ToolCardState::kPending,
                      .elapsed_ms = elapsed_ms},
                     true);
  }
}

void TranscriptView::AppendLiveTail(const pike::session::ReadModelBase& base,
                                    int width, const Theme& theme,
                                    const TranscriptRenderOptions& opts,
                                    std::vector<std::string>& lines,
                                    bool prev_was_compact_tool) const {
  if (!opts.pending_prompt.empty()) {
    AppendBlock(lines,
                RenderUserPromptBox(opts.pending_prompt, width, theme, opts));
    prev_was_compact_tool = false;
  }
  if (AppendLiveReasoningAndText(base, width, theme, opts, lines)) {
    prev_was_compact_tool = false;
  }
  AppendLiveToolCards(base, width, theme, opts, lines, prev_was_compact_tool);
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
