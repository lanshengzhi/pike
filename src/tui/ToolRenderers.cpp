#include "ToolRenderers.hpp"

#include "MarkdownRenderer.hpp"
#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/tools/BashDetailsWire.hpp"
#include "pike/tools/CodemodeDetailsWire.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace pike::tui {

// ---- BuiltinToolCall Decoder ----------------------------------------------

namespace {

template <typename IntT>
std::optional<IntT> ReadTolerantInt(pike::json::View root,
                                    std::string_view key) {
  const auto v = root.Find(key);
  if (!v) return std::nullopt;
  if constexpr (std::is_signed_v<IntT>) {
    if (const auto i = v.AsInt64()) return static_cast<IntT>(*i);
  } else {
    if (const auto u = v.AsUint64()) return static_cast<IntT>(*u);
  }
  if (const auto d = v.AsDouble();
      d && std::isfinite(*d) && std::trunc(*d) == *d) {
    if constexpr (std::is_signed_v<IntT>) {
      if (*d >= -0x1p63 && *d < 0x1p63) return static_cast<IntT>(*d);
    } else if (*d >= 0.0 && *d < 0x1p64) {
      return static_cast<IntT>(*d);
    }
  }
  if (const auto s = v.AsString()) {
    return ParseIntExact<IntT>(pike::TrimAscii(*s));
  }
  return std::nullopt;
}

std::optional<std::string> ReadStr(pike::json::View root,
                                   std::string_view key) {
  if (const auto s = root.GetString(key)) return std::string{*s};
  return std::nullopt;
}

// Decodes a JSON string literal starting at the opening `"` at `pos`,
// tolerating a truncated/streaming string without a closing quote. Advances
// `pos` past the closing quote (or to `json.size()`).
std::string DecodeJsonStringPrefix(std::string_view json, std::size_t& pos) {
  std::string out;
  if (pos >= json.size() || json[pos] != '"') return out;
  ++pos;
  while (pos < json.size()) {
    const char c = json[pos++];
    if (c == '"') break;
    if (c == '\\') {
      if (pos >= json.size()) break;
      const char esc = json[pos++];
      switch (esc) {
        case '"':
        case '\\':
        case '/':
          out.push_back(esc);
          break;
        case 'b':
          out.push_back('\b');
          break;
        case 'f':
          out.push_back('\f');
          break;
        case 'n':
          out.push_back('\n');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 't':
          out.push_back('\t');
          break;
        case 'u': {
          if (pos + 4U > json.size()) {
            pos = json.size();
            break;
          }
          std::uint32_t cp = 0;
          bool ok = true;
          for (std::size_t k = 0; k < 4U; ++k) {
            const char h = json[pos + k];
            cp <<= 4U;
            if (h >= '0' && h <= '9')
              cp |= static_cast<std::uint32_t>(h - '0');
            else if (h >= 'a' && h <= 'f')
              cp |= static_cast<std::uint32_t>(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F')
              cp |= static_cast<std::uint32_t>(h - 'A' + 10);
            else
              ok = false;
          }
          pos += 4U;
          if (ok && cp > 0 && cp < 0x80U) {
            out.push_back(static_cast<char>(cp));
          } else if (ok && cp < 0x800U) {
            out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
          } else if (ok && (cp < 0xD800U || cp > 0xDFFFU)) {
            out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
            out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
          }
          break;
        }
        default:
          out.push_back(esc);
          break;
      }
    } else {
      out.push_back(c);
    }
  }
  return out;
}

// Best-effort extractor for a top-level string field from partial/streaming
// JSON (used when full JSON parsing fails mid-stream).
std::optional<std::string> ExtractPartialJsonStringField(std::string_view json,
                                                         std::string_view key,
                                                         int target_depth = 1) {
  int depth = 0;
  for (std::size_t i = 0; i < json.size();) {
    const char c = json[i];
    if (c == '{' || c == '[') {
      ++depth;
      ++i;
    } else if (c == '}' || c == ']') {
      --depth;
      ++i;
    } else if (c == '"') {
      std::size_t p = i;
      const std::string str = DecodeJsonStringPrefix(json, p);
      if (depth == target_depth && str == key) {
        while (p < json.size() && pike::IsAsciiSpace(json[p])) ++p;
        if (p < json.size() && json[p] == ':') {
          ++p;
          while (p < json.size() && pike::IsAsciiSpace(json[p])) ++p;
          if (p < json.size() && json[p] == '"') {
            return DecodeJsonStringPrefix(json, p);
          }
        }
      }
      i = p;
    } else {
      ++i;
    }
  }
  return std::nullopt;
}

std::vector<BuiltinEditPatch> ExtractPartialEditPatches(std::string_view json) {
  std::vector<BuiltinEditPatch> patches;
  // Walk objects looking for edit items inside `"edits": [...]` (depth >= 2)
  // or top-level `old_text`/`new_text` (depth == 1).
  int obj_depth = 0;
  bool in_edits_array = false;
  int edits_array_depth = 0;
  int arr_depth = 0;
  BuiltinEditPatch cur{};
  bool cur_has_field = false;
  auto flush_cur = [&]() {
    if (cur_has_field && (!cur.old_text.empty() || !cur.new_text.empty())) {
      patches.push_back(std::move(cur));
    }
    cur = {};
    cur_has_field = false;
  };
  for (std::size_t i = 0; i < json.size();) {
    const char c = json[i];
    if (c == '{') {
      ++obj_depth;
      if (in_edits_array && obj_depth == 2) {
        cur = {};
        cur_has_field = false;
      }
      ++i;
    } else if (c == '}') {
      if (in_edits_array && obj_depth == 2) flush_cur();
      --obj_depth;
      ++i;
    } else if (c == '[') {
      ++arr_depth;
      ++i;
    } else if (c == ']') {
      if (in_edits_array && arr_depth == edits_array_depth) {
        flush_cur();
        in_edits_array = false;
      }
      --arr_depth;
      ++i;
    } else if (c == '"') {
      std::size_t p = i;
      const std::string key = DecodeJsonStringPrefix(json, p);
      std::size_t q = p;
      while (q < json.size() && pike::IsAsciiSpace(json[q])) ++q;
      if (q < json.size() && json[q] == ':') {
        ++q;
        while (q < json.size() && pike::IsAsciiSpace(json[q])) ++q;
        if (obj_depth == 1 && key == "edits" && q < json.size() &&
            json[q] == '[') {
          ++arr_depth;
          in_edits_array = true;
          edits_array_depth = arr_depth;
          i = q + 1;
          continue;
        }
        const bool is_old = (key == "old_text" || key == "oldText");
        const bool is_new = (key == "new_text" || key == "newText");
        if ((is_old || is_new) && q < json.size() && json[q] == '"' &&
            ((in_edits_array && obj_depth == 2) ||
             (!in_edits_array && obj_depth == 1))) {
          std::string val = DecodeJsonStringPrefix(json, q);
          if (is_old)
            cur.old_text = std::move(val);
          else
            cur.new_text = std::move(val);
          cur_has_field = true;
          i = q;
          continue;
        }
      }
      i = p;
    } else {
      ++i;
    }
  }
  flush_cur();
  return patches;
}

void DecodeEditPatchesFromView(pike::json::View r,
                               std::vector<BuiltinEditPatch>& out) {
  auto read_pair = [](pike::json::View obj) -> std::optional<BuiltinEditPatch> {
    auto o = ReadStr(obj, "old_text");
    if (!o) o = ReadStr(obj, "oldText");
    auto n = ReadStr(obj, "new_text");
    if (!n) n = ReadStr(obj, "newText");
    if (!o && !n) return std::nullopt;
    return BuiltinEditPatch{.old_text = o.value_or(std::string{}),
                            .new_text = n.value_or(std::string{})};
  };
  if (const auto arr = r.Find("edits"); arr && arr.IsArray()) {
    for (auto it = arr.ArrayIter(); it.Next();) {
      if (it.Value().IsObject()) {
        if (auto p = read_pair(it.Value())) out.push_back(std::move(*p));
      }
    }
  }
  if (out.empty()) {
    if (auto p = read_pair(r)) out.push_back(std::move(*p));
  }
}

}  // namespace

BuiltinToolCall DecodeBuiltinToolCall(std::string_view tool_name,
                                      std::string_view args_json) {
  constexpr std::array<std::pair<std::string_view, BuiltinToolCall::Kind>, 9>
      kKinds = {{
          {"read", BuiltinToolCall::Kind::kRead},
          {"write", BuiltinToolCall::Kind::kWrite},
          {"edit", BuiltinToolCall::Kind::kEdit},
          {"bash", BuiltinToolCall::Kind::kBash},
          {"grep", BuiltinToolCall::Kind::kGrep},
          {"find", BuiltinToolCall::Kind::kFind},
          {"ls", BuiltinToolCall::Kind::kLs},
          {"tool_search", BuiltinToolCall::Kind::kToolSearch},
          {"codemode", BuiltinToolCall::Kind::kCodemode},
      }};
  BuiltinToolCall call;
  for (const auto& [name, kind] : kKinds) {
    if (name == tool_name) {
      call.kind = kind;
      break;
    }
  }
  if (call.kind == BuiltinToolCall::Kind::kGeneric ||
      pike::TrimAscii(args_json).empty()) {
    return call;
  }
  auto parsed = pike::json::ParseDoc(args_json);
  if (!parsed || !parsed->Root().IsObject()) {
    auto partial_path = [&]() -> std::optional<std::string> {
      if (auto p = ExtractPartialJsonStringField(args_json, "path")) return p;
      return ExtractPartialJsonStringField(args_json, "file_path");
    };
    switch (call.kind) {
      case BuiltinToolCall::Kind::kRead:
        call.path = partial_path();
        break;
      case BuiltinToolCall::Kind::kWrite:
        call.path = partial_path();
        call.content = ExtractPartialJsonStringField(args_json, "content");
        break;
      case BuiltinToolCall::Kind::kEdit:
        call.path = partial_path();
        call.edits = ExtractPartialEditPatches(args_json);
        break;
      case BuiltinToolCall::Kind::kBash:
        call.command = ExtractPartialJsonStringField(args_json, "command");
        break;
      default:
        break;
    }
    return call;
  }
  const auto r = parsed->Root();
  auto read_path = [&]() {
    if (auto p = ReadStr(r, "path")) return p;
    return ReadStr(r, "file_path");
  };
  switch (call.kind) {
    case BuiltinToolCall::Kind::kRead:
      call.path = read_path();
      call.offset = ReadTolerantInt<std::int64_t>(r, "offset");
      call.limit = ReadTolerantInt<std::int64_t>(r, "limit");
      break;
    case BuiltinToolCall::Kind::kWrite:
      call.path = read_path();
      call.content = ReadStr(r, "content");
      break;
    case BuiltinToolCall::Kind::kEdit:
      call.path = read_path();
      DecodeEditPatchesFromView(r, call.edits);
      break;
    case BuiltinToolCall::Kind::kBash:
      call.command = ReadStr(r, "command");
      if (const auto tv = r.Find("timeout"); tv) call.timeout = tv.AsDouble();
      break;
    case BuiltinToolCall::Kind::kGrep:
      call.pattern = ReadStr(r, "pattern");
      call.path = read_path();
      call.glob = ReadStr(r, "glob");
      call.limit = ReadTolerantInt<std::int64_t>(r, "limit");
      break;
    case BuiltinToolCall::Kind::kFind:
      call.pattern = ReadStr(r, "pattern");
      call.path = read_path();
      call.limit = ReadTolerantInt<std::int64_t>(r, "limit");
      break;
    case BuiltinToolCall::Kind::kLs:
      call.path = read_path();
      call.limit = ReadTolerantInt<std::int64_t>(r, "limit");
      break;
    case BuiltinToolCall::Kind::kToolSearch:
      call.query = ReadStr(r, "query");
      call.limit = ReadTolerantInt<std::int64_t>(r, "limit");
      break;
    case BuiltinToolCall::Kind::kCodemode:
      call.code = ReadStr(r, "code");
      call.timeout_ms = ReadTolerantInt<std::uint64_t>(r, "timeout_ms");
      call.max_output_tokens =
          ReadTolerantInt<std::uint64_t>(r, "max_output_tokens");
      break;
    case BuiltinToolCall::Kind::kGeneric:
      break;
  }
  return call;
}

std::string FormatReadRange(const BuiltinToolCall& call) {
  const bool has_off = call.offset && *call.offset != 0;
  const bool has_lim = call.limit && *call.limit > 0;
  if ((!has_off && !has_lim) || (call.limit && *call.limit < 0)) return {};
  const std::int64_t start = has_off ? *call.offset : 1;
  if (start < 0) {
    if (!has_lim || *call.limit == 1) return ":" + std::to_string(start);
    const std::uint64_t mag =
        std::uint64_t{0} - static_cast<std::uint64_t>(start);
    const auto lim = static_cast<std::uint64_t>(*call.limit);
    const std::int64_t end =
        lim >= mag ? -1 : (start + static_cast<std::int64_t>(lim - 1U));
    return end == start
               ? (":" + std::to_string(start))
               : (":" + std::to_string(start) + ".." + std::to_string(end));
  }
  std::string out = ":" + std::to_string(start);
  if (!has_lim ||
      *call.limit - 1 > std::numeric_limits<std::int64_t>::max() - start) {
    return out;
  }
  return out + "-" + std::to_string(start + (*call.limit - 1));
}

// ---- Shared Card Layout Primitives ----------------------------------------

OutputLayout ComputeOutputLayout(int requested_pad, int width) {
  const int pad = std::clamp(requested_pad, 0, std::max(0, (width - 1) / 2));
  return {pad, std::max(1, width - pad * 2),
          std::string(static_cast<std::size_t>(pad), ' ')};
}

std::string_view TrimAscii(std::string_view text) {
  return pike::TrimAscii(text);
}

std::vector<std::string> SplitLines(std::string_view text) {
  std::vector<std::string> out;
  for (std::size_t start = 0; start <= text.size();) {
    const auto nl = text.find('\n', start);
    if (nl == std::string_view::npos) {
      out.emplace_back(text.substr(start));
      break;
    }
    auto seg = text.substr(start, nl - start);
    if (seg.ends_with('\r')) seg.remove_suffix(1);
    out.emplace_back(seg);
    start = nl + 1;
  }
  return out;
}

std::string ApplyBaseStyle(std::string_view text, std::string_view fg_sgr,
                           std::string_view bg_sgr, bool italic) {
  const std::string base =
      std::string{bg_sgr} + std::string{fg_sgr} + (italic ? "\x1b[3m" : "");
  if (base.empty()) return std::string{text};
  std::string out;
  out.reserve(text.size() + base.size() * 2 + 8);
  out += base;
  for (std::size_t i = 0; i < text.size();) {
    if (text[i] == '\x1b') {
      const std::size_t len = MatchAnsiSequence(text, i);
      const auto seq = text.substr(i, len);
      if (len >= 3 && seq[1] == '[' && seq.back() == 'm') {
        const auto p = seq.substr(2, len - 3);
        if (p.empty() || p == "0") {
          out.append(seq);
          if (i + len < text.size()) out += base;
        } else if (p == "23" && italic) {
        } else if (p == "39" && !fg_sgr.empty()) {
          out += fg_sgr;
        } else if (p == "49" && !bg_sgr.empty()) {
          out += bg_sgr;
        } else {
          out.append(seq);
        }
      } else {
        out.append(seq);
      }
      i += len;
    } else {
      out.push_back(text[i++]);
    }
  }
  if (!out.ends_with("\x1b[0m")) out += "\x1b[0m";
  return out;
}

std::vector<std::string> RenderBoxedLines(
    const std::vector<std::string>& content_lines, int width, int pad,
    ThemeToken bg_token, std::string_view default_fg_sgr, const Theme& theme) {
  if (content_lines.empty()) return {};
  const std::string bg = theme.BgSgr(bg_token);
  const std::string lpad(static_cast<std::size_t>(pad), ' ');
  const std::string blank = ApplyBaseStyle(
      std::string(static_cast<std::size_t>(width), ' '), "", bg, false);
  std::vector<std::string> out;
  out.reserve(content_lines.size() + 2);
  out.push_back(blank);
  for (const auto& line : content_lines) {
    std::string padded = lpad + line;
    int vis = VisibleWidth(padded);
    if (vis > width) {
      auto s = SliceByColumn(padded, 0, width);
      padded = std::move(s.text);
      vis = s.width;
    }
    if (vis < width) padded.append(static_cast<std::size_t>(width - vis), ' ');
    out.push_back(ApplyBaseStyle(padded, default_fg_sgr, bg, false));
  }
  out.push_back(blank);
  return out;
}

namespace {

struct CardCtx {
  int content_w{1};
  int max_visible{kExpandedCardVisibleLines};
  int layout_pad{1};
  const Theme& t;
  bool exp{false};
  bool scrollable{true};
  std::string_view root{};
};

void TrimEmptyTail(std::vector<std::string>& v) {
  while (!v.empty() && v.back().empty()) v.pop_back();
}

template <typename T>
std::optional<T> DecodeWire(std::string_view js,
                            pike::json::InvalidFieldPolicy inv =
                                pike::json::InvalidFieldPolicy::kFail) {
  if (TrimAscii(js).empty()) return std::nullopt;
  auto r = pike::json::FromJsonString<T>(
      js, {pike::json::UnknownKeyPolicy::kIgnore, inv});
  return r ? std::optional<T>{std::move(*r)} : std::nullopt;
}

std::string SafePath(const std::optional<std::string>& p,
                     std::string_view fb = ".") {
  return (p && !p->empty()) ? ShortenHomePath(SanitizeUntrustedOneLine(*p))
                            : std::string{fb};
}

std::string ToolPath(const std::optional<std::string>& p, const Theme& t,
                     std::string_view fb = {}) {
  return ((p && !p->empty()) || !fb.empty())
             ? t.Fg(ThemeToken::kAccent, SafePath(p, fb))
             : t.Fg(ThemeToken::kToolOutput, "...");
}

std::string ExpandHint(std::size_t hidden, std::string_view unit,
                       const Theme& t) {
  return t.Fg(ThemeToken::kMuted, "... (" + std::to_string(hidden) + " " +
                                      std::string{unit} + ", ") +
         t.Fg(ThemeToken::kDim, "Ctrl+O") +
         t.Fg(ThemeToken::kMuted, " to expand)");
}

void AppendWrap(std::vector<std::string>& out, std::string_view line, int w) {
  if (line.empty()) {
    out.emplace_back();
    return;
  }
  auto wr = WrapAnsiText(line, w);
  out.insert(out.end(), std::make_move_iterator(wr.begin()),
             std::make_move_iterator(wr.end()));
}

std::vector<std::string> PrepOutput(std::string_view raw) {
  if (raw.empty()) return {};
  auto lines = SplitLines(ExpandTabs(SanitizeUntrustedOutput(raw)));
  TrimEmptyTail(lines);
  return lines;
}

std::string ToolStatusPrefix(ToolCardState state, bool expanded,
                             const Theme& t) {
  const ThemeToken dot = state == ToolCardState::kPending ? ThemeToken::kWarning
                         : state == ToolCardState::kError
                             ? ThemeToken::kError
                             : ThemeToken::kSuccess;
  return t.Fg(dot, "●") + " " + t.Fg(ThemeToken::kDim, expanded ? "▾" : "▸") +
         " ";
}

std::string ThinkingStatusPrefix(bool expanded, const Theme& t) {
  return t.Fg(ThemeToken::kAccent, "●") + " " +
         t.Fg(ThemeToken::kDim, expanded ? "▾" : "▸") + " ";
}

std::string CompactCountTag(std::size_t n, std::string_view singular,
                            std::string_view plural, const Theme& t) {
  if (n == 0U) return {};
  return " " + t.Fg(ThemeToken::kDim,
                    "(" + std::to_string(n) + " " +
                        std::string{n == 1U ? singular : plural} + ")");
}

std::vector<std::string> StyleLines(const std::vector<std::string>& lines,
                                    ThemeToken tok, const Theme& t) {
  std::vector<std::string> out;
  out.reserve(lines.size());
  for (const auto& l : lines) {
    out.push_back(l.empty() ? std::string{} : t.Fg(tok, l));
  }
  return out;
}

std::vector<std::string> CompactSublinesWithBranch(
    const std::vector<std::string>& items, ThemeToken branch_tok,
    const Theme& t) {
  std::vector<std::string> out;
  out.reserve(items.size());
  for (std::size_t i = 0; i < items.size(); ++i) {
    out.push_back((i == 0U ? t.Fg(branch_tok, "⎿ ") : std::string{"  "}) +
                  items[i]);
  }
  return out;
}

std::vector<std::string> CompactErrorSublines(const ToolCardInput& in,
                                              const Theme& t) {
  const auto lines =
      PrepOutput(!in.content.empty() ? in.content : in.error_message);
  std::vector<std::string> picked;
  for (const auto& l : lines) {
    if (TrimAscii(l).empty()) continue;
    picked.push_back(t.Fg(ThemeToken::kError, l));
    if (picked.size() >= 2U) break;
  }
  if (picked.empty()) {
    const std::string fb =
        !in.error_message.empty()
            ? SanitizeUntrustedOneLine(in.error_message)
            : (!in.error_code.empty()
                   ? ("(" + SanitizeUntrustedOneLine(in.error_code) + ")")
                   : std::string{"(failed)"});
    picked.push_back(t.Fg(ThemeToken::kError, fb));
  }
  return CompactSublinesWithBranch(picked, ThemeToken::kError, t);
}

std::string FormatSpillNote(bool trunc, const std::optional<std::string>& path,
                            std::string_view lbl,
                            const std::optional<std::string>& err,
                            const Theme& t) {
  const bool hp = path && !path->empty(), he = err && !err->empty();
  if (!trunc && !hp && !he) return {};
  std::vector<std::string> parts;
  if (trunc) parts.emplace_back("truncated");
  if (hp) {
    parts.push_back(std::string{lbl} +
                    ShortenHomePath(SanitizeUntrustedOneLine(*path)));
  }
  if (he) parts.push_back("spill error: " + SanitizeUntrustedOneLine(*err));
  return t.Fg(ThemeToken::kMuted, "(" + JoinStrings(parts, "; ") + ")");
}

struct WrappedCardBody {
  std::vector<std::string> lines{};
  int body_content_w{1};
  bool has_scrollbar{false};
};

WrappedCardBody WrapBodyForCard(const std::vector<std::string>& raw_lines,
                                int content_w, int max_visible,
                                bool scrollable) {
  const int rail_w = content_w >= 6 ? 4 : (content_w >= 3 ? 2 : 0);
  const int plain_w = std::max(1, content_w - rail_w);
  const bool can_sb = scrollable && (content_w >= rail_w + 3);
  const int sb_w = can_sb ? std::max(1, content_w - rail_w - 2) : plain_w;
  const int vis_cap = std::max(1, max_visible);

  auto wrap_all = [](const std::vector<std::string>& src, int w) {
    std::vector<std::string> out;
    out.reserve(src.size());
    for (const auto& l : src) {
      if (l.empty()) {
        out.emplace_back();
      } else {
        auto wr = WrapAnsiText(l, w);
        out.insert(out.end(), std::make_move_iterator(wr.begin()),
                   std::make_move_iterator(wr.end()));
      }
    }
    return out;
  };

  if (can_sb && static_cast<int>(raw_lines.size()) > vis_cap) {
    return {.lines = wrap_all(raw_lines, sb_w),
            .body_content_w = sb_w,
            .has_scrollbar = true};
  }
  auto lines = wrap_all(raw_lines, plain_w);
  if (can_sb && static_cast<int>(lines.size()) > vis_cap) {
    return {.lines = wrap_all(raw_lines, sb_w),
            .body_content_w = sb_w,
            .has_scrollbar = true};
  }
  return {.lines = std::move(lines),
          .body_content_w = plain_w,
          .has_scrollbar = false};
}

PreparedCard FinalizeCard(std::string header,
                          std::vector<std::string> collapsed_sublines,
                          const std::vector<std::string>& raw_body_lines,
                          ThemeToken rail_token, const CardCtx& c) {
  PreparedCard card;
  card.header = std::move(header);
  card.max_visible_lines = std::max(1, c.max_visible);
  card.layout_pad = c.layout_pad;
  card.content_w = c.content_w;
  card.expanded = c.exp;
  card.scrollable = c.scrollable;
  card.rail_token = rail_token;
  if (!c.exp) {
    const int sub_w = std::max(1, c.content_w - 2);
    for (const auto& s : collapsed_sublines) {
      AppendWrap(card.collapsed_sublines, s, sub_w);
    }
    return card;
  }
  auto wrapped =
      WrapBodyForCard(raw_body_lines, c.content_w, c.max_visible, c.scrollable);
  card.body_lines = std::move(wrapped.lines);
  card.body_content_w = wrapped.body_content_w;
  card.has_scrollbar = wrapped.has_scrollbar;
  return card;
}

std::string FmtMs(std::uint64_t ms) {
  return ms < 1000U ? (std::to_string(ms) + "ms")
                    : pike::tools::bash_kernel::FormatDurationSeconds(ms);
}

std::string FormatElapsedDuration(std::uint64_t ms) {
  if (ms < 10'000U) {
    std::array<char, 24> buf{};
    std::snprintf(buf.data(), buf.size(), "%.1fs",
                  static_cast<double>(ms) / 1000.0);
    return buf.data();
  }
  const std::uint64_t total_sec = ms / 1000U;
  if (total_sec < 60U) return std::to_string(total_sec) + "s";
  const std::uint64_t mins = total_sec / 60U;
  const std::uint64_t rem_sec = total_sec % 60U;
  if (mins < 60U) {
    return std::to_string(mins) + "m " + std::to_string(rem_sec) + "s";
  }
  return std::to_string(mins / 60U) + "h " + std::to_string(mins % 60U) + "m " +
         std::to_string(rem_sec) + "s";
}

constexpr std::uintmax_t kMaxPreviewFileBytes =
    static_cast<std::uintmax_t>(256U) * 1024U;

std::optional<std::string> ReadSmallPreviewFile(std::string_view raw_path,
                                                std::string_view root) {
  if (raw_path.empty()) return std::nullopt;
  std::filesystem::path p{raw_path};
  if (p.is_relative() && !root.empty()) p = std::filesystem::path{root} / p;
  std::error_code ec;
  if (!std::filesystem::is_regular_file(p, ec) || ec) return std::nullopt;
  const std::uintmax_t sz = std::filesystem::file_size(p, ec);
  if (ec || sz > kMaxPreviewFileBytes) return std::nullopt;
  const std::string pstr = p.string();
  pike::UniqueFd fd(::open(pstr.c_str(), O_RDONLY | O_CLOEXEC));
  if (!fd) return std::nullopt;
  std::string buf;
  buf.reserve(static_cast<std::size_t>(sz));
  std::array<char, 8192> chunk{};
  while (buf.size() <= kMaxPreviewFileBytes) {
    const ssize_t n = ::read(fd.Get(), chunk.data(), chunk.size());
    if (n == 0) break;
    if (n < 0) return std::nullopt;
    buf.append(chunk.data(), static_cast<std::size_t>(n));
  }
  if (buf.size() > kMaxPreviewFileBytes) return std::nullopt;
  return buf;
}

// Splits a `read` tool output line into `(gutter, code)` when prefixed with
// optional spaces + digits + `→` (UTF-8 `\xE2\x86\x92`).
std::optional<std::pair<std::string_view, std::string_view>> SplitReadGutter(
    std::string_view line) noexcept {
  constexpr std::string_view kArrow = "\xe2\x86\x92";
  std::size_t p = 0;
  while (p < line.size() && line[p] == ' ') ++p;
  const std::size_t d_start = p;
  while (p < line.size() &&
         std::isdigit(static_cast<unsigned char>(line[p])) != 0) {
    ++p;
  }
  if (p == d_start || !line.substr(p).starts_with(kArrow)) return std::nullopt;
  const std::size_t split = p + kArrow.size();
  return std::pair{line.substr(0, split), line.substr(split)};
}

std::vector<std::string> HighlightCodeLines(
    const std::vector<std::string>& lines, SyntaxLanguage lang,
    const Theme& theme, ThemeToken plain_token) {
  std::vector<std::string> styled;
  styled.reserve(lines.size());
  SyntaxLineState state{};
  for (const auto& l : lines) {
    styled.push_back(
        l.empty() ? std::string{}
                  : HighlightSyntaxLine(l, lang, state, theme, plain_token));
  }
  return styled;
}

// ---- Intra-line Word Diff & Structured Edit Diff --------------------------

bool IsWordByte(unsigned char c) noexcept {
  return std::isalnum(c) != 0 || c == '_' || c >= 0x80U;
}
bool IsHSpace(char c) noexcept { return c == ' ' || c == '\t'; }

std::vector<std::string_view> TokenizeDiff(std::string_view text) {
  std::vector<std::string_view> toks;
  for (std::size_t i = 0; i < text.size();) {
    const std::size_t s = i;
    if (IsHSpace(text[i])) {
      while (i < text.size() && IsHSpace(text[i])) ++i;
    } else if (IsWordByte(static_cast<unsigned char>(text[i]))) {
      while (i < text.size() &&
             IsWordByte(static_cast<unsigned char>(text[i]))) {
        ++i;
      }
    } else {
      ++i;
    }
    toks.push_back(text.substr(s, i - s));
  }
  return toks;
}

struct DiffOp {
  enum class Kind : std::uint8_t { kEq = 0, kRem, kAdd };
  Kind kind;
  std::string_view tok;
};

std::vector<DiffOp> MiddleDiffOps(const std::vector<std::string_view>& old_t,
                                  const std::vector<std::string_view>& new_t,
                                  std::size_t pre, std::size_t suf) {
  const std::size_t ol = old_t.size() - pre - suf;
  const std::size_t nl = new_t.size() - pre - suf;
  std::vector<DiffOp> ops;
  if (ol == 0 || nl == 0 || ol > 4096U / nl) {
    ops.reserve(ol + nl);
    for (std::size_t i = 0; i < ol; ++i)
      ops.push_back({DiffOp::Kind::kRem, old_t[pre + i]});
    for (std::size_t j = 0; j < nl; ++j)
      ops.push_back({DiffOp::Kind::kAdd, new_t[pre + j]});
    return ops;
  }
  const std::size_t cols = nl + 1;
  std::vector<std::uint16_t> dp((ol + 1) * cols, 0);
  for (std::size_t i = ol; i > 0; --i) {
    for (std::size_t j = nl; j > 0; --j) {
      dp[(i - 1) * cols + (j - 1)] =
          old_t[pre + i - 1] == new_t[pre + j - 1]
              ? static_cast<std::uint16_t>(dp[i * cols + j] + 1)
              : std::max(dp[i * cols + (j - 1)], dp[(i - 1) * cols + j]);
    }
  }
  std::size_t i = 0, j = 0;
  while (i < ol && j < nl) {
    if (old_t[pre + i] == new_t[pre + j]) {
      ops.push_back({DiffOp::Kind::kEq, old_t[pre + i]});
      ++i;
      ++j;
    } else if (dp[(i + 1) * cols + j] >= dp[i * cols + (j + 1)]) {
      ops.push_back({DiffOp::Kind::kRem, old_t[pre + i++]});
    } else {
      ops.push_back({DiffOp::Kind::kAdd, new_t[pre + j++]});
    }
  }
  while (i < ol) ops.push_back({DiffOp::Kind::kRem, old_t[pre + i++]});
  while (j < nl) ops.push_back({DiffOp::Kind::kAdd, new_t[pre + j++]});
  return ops;
}

std::pair<std::string, std::string> RenderIntraLineDiff(std::string_view old_s,
                                                        std::string_view new_s,
                                                        const Theme& t) {
  std::size_t ci = 0;
  while (ci < old_s.size() && ci < new_s.size() && old_s[ci] == new_s[ci] &&
         IsHSpace(old_s[ci])) {
    ++ci;
  }
  const auto ot = TokenizeDiff(old_s.substr(ci));
  const auto nt = TokenizeDiff(new_s.substr(ci));
  std::size_t pre = 0, suf = 0;
  while (pre < ot.size() && pre < nt.size() && ot[pre] == nt[pre]) ++pre;
  while (suf < ot.size() - pre && suf < nt.size() - pre &&
         ot[ot.size() - 1 - suf] == nt[nt.size() - 1 - suf]) {
    ++suf;
  }
  std::string rem{old_s.substr(0, ci)}, add{old_s.substr(0, ci)};
  for (std::size_t i = 0; i < pre; ++i) {
    rem.append(ot[i]);
    add.append(ot[i]);
  }
  bool first_r = true, first_a = true;
  std::string pr, pa;
  auto emit_inv = [&](std::string& dst, std::string& pending, bool& first) {
    if (pending.empty()) return;
    std::string_view sp{pending};
    if (std::exchange(first, false)) {
      std::size_t ws = 0;
      while (ws < sp.size() && IsHSpace(sp[ws])) ++ws;
      dst.append(sp.substr(0, ws));
      sp.remove_prefix(ws);
    }
    if (!sp.empty()) dst += t.Inverse(sp);
    pending.clear();
  };
  for (const auto& op : MiddleDiffOps(ot, nt, pre, suf)) {
    if (op.kind == DiffOp::Kind::kEq) {
      emit_inv(rem, pr, first_r);
      emit_inv(add, pa, first_a);
      rem.append(op.tok);
      add.append(op.tok);
    } else {
      (op.kind == DiffOp::Kind::kRem ? pr : pa).append(op.tok);
    }
  }
  emit_inv(rem, pr, first_r);
  emit_inv(add, pa, first_a);
  for (std::size_t i = ot.size() - suf; i < ot.size(); ++i) {
    rem.append(ot[i]);
    add.append(ot[i]);
  }
  return {std::move(rem), std::move(add)};
}

struct DiffLine {
  enum class Kind : std::uint8_t { kCtx = 0, kRem, kAdd, kMeta };
  Kind kind{Kind::kCtx};
  std::size_t ln{0};
  std::string body{};
};

struct ParsedDiff {
  bool structured{false};
  std::optional<std::size_t> first_changed{};
  std::vector<DiffLine> lines{};
};

struct HunkHdr {
  std::size_t os, oc, ns, nc;
};

std::optional<HunkHdr> ParseHunk(std::string_view line) noexcept {
  if (!line.starts_with("@@ -")) return std::nullopt;
  const auto close = line.find(" @@", 4);
  if (close == std::string_view::npos) return std::nullopt;
  const auto hdr = line.substr(4, close - 4);
  const auto plus = hdr.find(" +");
  if (plus == std::string_view::npos) return std::nullopt;
  auto range = [](std::string_view p)
      -> std::optional<std::pair<std::size_t, std::size_t>> {
    const auto c = p.find(',');
    if (c == std::string_view::npos) {
      const auto s = ParseIntExact<std::size_t>(p);
      return s ? std::optional{std::pair{*s, std::size_t{1}}} : std::nullopt;
    }
    const auto s = ParseIntExact<std::size_t>(p.substr(0, c));
    const auto n = ParseIntExact<std::size_t>(p.substr(c + 1));
    return (s && n) ? std::optional{std::pair{*s, *n}} : std::nullopt;
  };
  const auto o = range(hdr.substr(0, plus)), n = range(hdr.substr(plus + 2));
  return (o && n)
             ? std::optional{HunkHdr{o->first, o->second, n->first, n->second}}
             : std::nullopt;
}

std::optional<DiffLine> ParseNumberedDiff(std::string_view line) {
  if (line.size() < 3 || (line[0] != '+' && line[0] != '-' && line[0] != ' ')) {
    return std::nullopt;
  }
  std::size_t p = 1;
  while (p < line.size() && line[p] == ' ') ++p;
  const std::size_t ns = p;
  while (p < line.size() &&
         std::isdigit(static_cast<unsigned char>(line[p])) != 0) {
    ++p;
  }
  if (p == ns || p >= line.size() || line[p] != ' ') return std::nullopt;
  const auto num = ParseIntExact<std::size_t>(line.substr(ns, p - ns));
  if (!num) return std::nullopt;
  return DiffLine{line[0] == '+'   ? DiffLine::Kind::kAdd
                  : line[0] == '-' ? DiffLine::Kind::kRem
                                   : DiffLine::Kind::kCtx,
                  *num, ExpandTabs(line.substr(p + 1))};
}

ParsedDiff ParseUnifiedDiffLines(const std::vector<std::string>& raw) {
  ParsedDiff d{.structured = true};
  bool in_hunk = false, saw = false;
  std::size_t ol = 0, nl = 0, orem = 0, nrem = 0;
  auto step_old = [&]() {
    ol += ol > 0 ? 1U : 0U;
    orem -= orem > 0 ? 1U : 0U;
  };
  auto step_new = [&]() {
    nl += nl > 0 ? 1U : 0U;
    nrem -= nrem > 0 ? 1U : 0U;
  };
  for (const auto& l : raw) {
    if (const auto h = ParseHunk(l)) {
      if (saw) d.lines.push_back({DiffLine::Kind::kMeta, 0, "..."});
      saw = in_hunk = true;
      ol = h->os;
      nl = h->ns;
      orem = h->oc;
      nrem = h->nc;
      continue;
    }
    if (!in_hunk || l.empty()) continue;
    if (orem == 0 && nrem == 0 &&
        (l.starts_with("--- ") || l.starts_with("+++ "))) {
      in_hunk = false;
      continue;
    }
    if (l.starts_with("\\ No newline") ||
        l.starts_with("... [diff truncated")) {
      d.lines.push_back({DiffLine::Kind::kMeta, 0, l});
      continue;
    }
    const char ch = l[0];
    if (ch != ' ' && ch != '-' && ch != '+') {
      d.lines.push_back({DiffLine::Kind::kMeta, 0, ExpandTabs(l)});
      continue;
    }
    const std::string body = ExpandTabs(std::string_view{l}.substr(1));
    const std::size_t cln = nl != 0 ? nl : ol;
    if (ch == ' ') {
      d.lines.push_back({DiffLine::Kind::kCtx, cln, body});
      step_old();
      step_new();
      continue;
    }
    if (!d.first_changed && cln > 0) d.first_changed = cln;
    const bool rem = ch == '-';
    d.lines.push_back({rem ? DiffLine::Kind::kRem : DiffLine::Kind::kAdd,
                       rem ? (ol != 0 ? ol : nl) : cln, body});
    rem ? step_old() : step_new();
  }
  return d;
}

ParsedDiff ParseDiffContent(std::string_view text) {
  auto raw = SplitLines(SanitizeUntrustedOutput(text));
  TrimEmptyTail(raw);
  if (std::any_of(raw.begin(), raw.end(),
                  [](const auto& l) { return ParseHunk(l).has_value(); })) {
    return ParseUnifiedDiffLines(raw);
  }
  if (std::any_of(raw.begin(), raw.end(), [](const auto& l) {
        return ParseNumberedDiff(l).has_value();
      })) {
    ParsedDiff d{.structured = true};
    for (const auto& l : raw) {
      if (auto nl = ParseNumberedDiff(l)) {
        if (!d.first_changed &&
            (nl->kind == DiffLine::Kind::kRem ||
             nl->kind == DiffLine::Kind::kAdd) &&
            nl->ln > 0) {
          d.first_changed = nl->ln;
        }
        d.lines.push_back(std::move(*nl));
      } else {
        d.lines.push_back(
            {DiffLine::Kind::kMeta, 0,
             TrimAscii(l) == "..." ? std::string{"..."} : ExpandTabs(l)});
      }
    }
    return d;
  }
  ParsedDiff fb;
  for (const auto& l : raw) {
    fb.lines.push_back({l.starts_with('+')   ? DiffLine::Kind::kAdd
                        : l.starts_with('-') ? DiffLine::Kind::kRem
                                             : DiffLine::Kind::kCtx,
                        0, ExpandTabs(l)});
  }
  return fb;
}

std::vector<std::string> RenderParsedDiff(const ParsedDiff& d, const Theme& t) {
  std::vector<std::string> out;
  if (d.lines.empty()) return out;
  if (!d.structured) {
    for (const auto& l : d.lines) {
      out.push_back(
          t.Fg(l.kind == DiffLine::Kind::kAdd   ? ThemeToken::kToolDiffAdded
               : l.kind == DiffLine::Kind::kRem ? ThemeToken::kToolDiffRemoved
                                                : ThemeToken::kToolDiffContext,
               l.body));
    }
    return out;
  }
  std::size_t max_ln = 0, nw = 1;
  for (const auto& l : d.lines) max_ln = std::max(max_ln, l.ln);
  for (std::size_t v = max_ln; v >= 10; v /= 10) ++nw;
  auto fmt = [&](ThemeToken tok, char sign, std::size_t ln,
                 std::string_view b) {
    if (max_ln == 0U) {
      return t.Fg(tok, std::string(1, sign) + " " + std::string{b});
    }
    std::string ns = ln == 0 ? std::string(nw, ' ') : std::to_string(ln);
    if (ns.size() < nw) ns.insert(0, nw - ns.size(), ' ');
    return t.Fg(tok, std::string(1, sign) + ns + " " + std::string{b});
  };
  for (std::size_t i = 0; i < d.lines.size();) {
    if (d.lines[i].kind == DiffLine::Kind::kRem) {
      const std::size_t rs = i;
      while (i < d.lines.size() && d.lines[i].kind == DiffLine::Kind::kRem) ++i;
      const std::size_t re = i, as = i;
      while (i < d.lines.size() && d.lines[i].kind == DiffLine::Kind::kAdd) ++i;
      const std::size_t rc = re - rs, ac = i - as;
      if (rc > 0 && rc == ac && rc <= 16U) {
        std::vector<std::string> adds;
        for (std::size_t k = 0; k < rc; ++k) {
          const auto [r_s, a_s] = RenderIntraLineDiff(d.lines[rs + k].body,
                                                      d.lines[as + k].body, t);
          out.push_back(
              fmt(ThemeToken::kToolDiffRemoved, '-', d.lines[rs + k].ln, r_s));
          adds.push_back(
              fmt(ThemeToken::kToolDiffAdded, '+', d.lines[as + k].ln, a_s));
        }
        out.insert(out.end(), std::make_move_iterator(adds.begin()),
                   std::make_move_iterator(adds.end()));
      } else {
        for (std::size_t k = rs; k < re; ++k) {
          out.push_back(fmt(ThemeToken::kToolDiffRemoved, '-', d.lines[k].ln,
                            d.lines[k].body));
        }
        for (std::size_t k = as; k < i; ++k) {
          out.push_back(fmt(ThemeToken::kToolDiffAdded, '+', d.lines[k].ln,
                            d.lines[k].body));
        }
      }
      continue;
    }
    const auto& cur = d.lines[i++];
    if (cur.kind == DiffLine::Kind::kAdd) {
      out.push_back(fmt(ThemeToken::kToolDiffAdded, '+', cur.ln, cur.body));
    } else if (cur.kind == DiffLine::Kind::kCtx) {
      out.push_back(fmt(ThemeToken::kToolDiffContext, ' ', cur.ln, cur.body));
    } else {
      out.push_back(
          t.Fg(ThemeToken::kToolDiffContext,
               cur.body == "..."
                   ? (max_ln == 0U ? std::string{"  ..."}
                                   : (" " + std::string(nw, ' ') + " ..."))
                   : cur.body));
    }
  }
  return out;
}

// ---- Complex Builtin & Generic Tool Cards ---------------------------------

struct EditDetailsWire {
  std::string diff{};
  std::optional<std::int64_t> first_changed_line{};
  static constexpr auto JsonFields() {
    return std::tuple{pike::json::Field("diff", &EditDetailsWire::diff),
                      pike::json::Field("first_changed_line",
                                        &EditDetailsWire::first_changed_line)};
  }
};

ParsedDiff BuildPendingEditPreviewDiff(const BuiltinToolCall& call,
                                       std::string_view root) {
  ParsedDiff d;
  if (call.edits.empty()) return d;
  d.structured = true;

  const std::optional<std::string> disk =
      call.path ? ReadSmallPreviewFile(*call.path, root) : std::nullopt;
  std::vector<std::string> disk_lines;
  if (disk) disk_lines = SplitLines(ExpandTabs(SanitizeUntrustedOutput(*disk)));

  auto clean_lines = [](std::string_view text) {
    return SplitLines(ExpandTabs(SanitizeUntrustedOutput(text)));
  };

  // Try locating each edit on disk so we can display real line numbers and
  // up to 3 lines of surrounding context.
  bool any_emitted = false;
  for (const auto& patch : call.edits) {
    if (patch.old_text.empty() && patch.new_text.empty()) continue;
    if (any_emitted) d.lines.push_back({DiffLine::Kind::kMeta, 0, "..."});
    any_emitted = true;

    std::optional<std::size_t> match_pos;
    if (disk && !patch.old_text.empty()) {
      if (const std::size_t pos = disk->find(patch.old_text);
          pos != std::string::npos) {
        match_pos = pos;
      }
    }

    const auto old_lines = patch.old_text.empty() ? std::vector<std::string>{}
                                                  : clean_lines(patch.old_text);
    const auto new_lines = patch.new_text.empty() ? std::vector<std::string>{}
                                                  : clean_lines(patch.new_text);

    if (match_pos) {
      const std::size_t start_ln =
          static_cast<std::size_t>(std::count(
              disk->begin(),
              disk->begin() + static_cast<std::ptrdiff_t>(*match_pos), '\n')) +
          1U;
      if (!d.first_changed) d.first_changed = start_ln;
      const std::size_t ctx_before =
          start_ln > 1U ? std::min<std::size_t>(3U, start_ln - 1U) : 0U;
      for (std::size_t k = ctx_before; k > 0U; --k) {
        const std::size_t ln = start_ln - k;
        if (ln >= 1U && ln <= disk_lines.size()) {
          d.lines.push_back({DiffLine::Kind::kCtx, ln, disk_lines[ln - 1U]});
        }
      }
      for (std::size_t i = 0; i < old_lines.size(); ++i) {
        d.lines.push_back({DiffLine::Kind::kRem, start_ln + i, old_lines[i]});
      }
      for (std::size_t i = 0; i < new_lines.size(); ++i) {
        d.lines.push_back({DiffLine::Kind::kAdd, start_ln + i, new_lines[i]});
      }
      const std::size_t after_start = start_ln + old_lines.size();
      for (std::size_t k = 0; k < 3U; ++k) {
        const std::size_t ln = after_start + k;
        if (ln >= 1U && ln <= disk_lines.size()) {
          d.lines.push_back({DiffLine::Kind::kCtx, ln, disk_lines[ln - 1U]});
        }
      }
    } else {
      for (const auto& l : old_lines) {
        d.lines.push_back({DiffLine::Kind::kRem, 0, l});
      }
      for (const auto& l : new_lines) {
        d.lines.push_back({DiffLine::Kind::kAdd, 0, l});
      }
    }
  }
  return d;
}

PreparedCard BuildReadCard(const ToolCardInput& in, const BuiltinToolCall& call,
                           const CardCtx& c) {
  std::string hdr = ToolStatusPrefix(in.state, c.exp, c.t) +
                    c.t.Fg(ThemeToken::kToolTitle, c.t.Bold("read")) + " " +
                    ToolPath(call.path, c.t);
  if (const auto r = FormatReadRange(call); !r.empty()) {
    hdr += c.t.Fg(ThemeToken::kWarning, r);
  }
  if (in.state == ToolCardState::kError) {
    const auto err_lines = StyleLines(
        PrepOutput(!in.content.empty() ? in.content : in.error_message),
        ThemeToken::kError, c.t);
    return FinalizeCard(
        std::move(hdr),
        c.exp ? std::vector<std::string>{} : CompactErrorSublines(in, c.t),
        err_lines, ThemeToken::kError, c);
  }
  const auto lines = PrepOutput(in.content);
  if (!c.exp) {
    if (in.state == ToolCardState::kSuccess && !lines.empty()) {
      hdr += CompactCountTag(lines.size(), "line", "lines", c.t);
    }
    return FinalizeCard(std::move(hdr), {}, {}, ThemeToken::kBorderMuted, c);
  }
  const SyntaxLanguage lang = call.path
                                  ? DetectSyntaxLanguageFromPath(*call.path)
                                  : SyntaxLanguage::kPlain;
  if (lang == SyntaxLanguage::kPlain) {
    return FinalizeCard(std::move(hdr), {},
                        StyleLines(lines, ThemeToken::kToolOutput, c.t),
                        ThemeToken::kBorderMuted, c);
  }
  std::vector<std::string> styled;
  styled.reserve(lines.size());
  SyntaxLineState hl_state{};
  for (std::size_t i = 0; i < lines.size(); ++i) {
    const std::string_view line = lines[i];
    if (line.empty()) {
      styled.emplace_back();
      continue;
    }
    if (i == 0U &&
        (line.starts_with("File: ") || line.starts_with("Directory: "))) {
      styled.push_back(c.t.Fg(ThemeToken::kToolOutput, line));
      continue;
    }
    if (const auto parts = SplitReadGutter(line)) {
      styled.push_back(
          c.t.Fg(ThemeToken::kDim, parts->first) +
          (parts->second.empty()
               ? std::string{}
               : HighlightSyntaxLine(parts->second, lang, hl_state, c.t,
                                     ThemeToken::kToolOutput)));
      continue;
    }
    if (line.starts_with("[") && line.ends_with("]") &&
        i + 2U >= lines.size()) {
      styled.push_back(c.t.Fg(ThemeToken::kMuted, line));
      continue;
    }
    styled.push_back(HighlightSyntaxLine(line, lang, hl_state, c.t,
                                         ThemeToken::kToolOutput));
  }
  return FinalizeCard(std::move(hdr), {}, styled, ThemeToken::kBorderMuted, c);
}

PreparedCard BuildEditCard(const ToolCardInput& in, const BuiltinToolCall& call,
                           const CardCtx& c) {
  ParsedDiff d;
  if (in.state != ToolCardState::kError) {
    const auto det = DecodeWire<EditDetailsWire>(
                         in.details_json,
                         pike::json::InvalidFieldPolicy::kWarnAndKeepDefault)
                         .value_or(EditDetailsWire{});
    const std::string_view src =
        !det.diff.empty() ? std::string_view{det.diff} : in.content;
    if (!src.empty()) {
      d = ParseDiffContent(src);
    } else if (in.state == ToolCardState::kPending && !call.edits.empty()) {
      d = BuildPendingEditPreviewDiff(call, c.root);
    }
    if (!d.first_changed && det.first_changed_line &&
        *det.first_changed_line > 0) {
      d.first_changed = static_cast<std::size_t>(*det.first_changed_line);
    }
  }
  std::size_t added = 0, removed = 0;
  for (const auto& l : d.lines) {
    if (l.kind == DiffLine::Kind::kAdd) ++added;
    if (l.kind == DiffLine::Kind::kRem) ++removed;
  }
  std::string hdr = ToolStatusPrefix(in.state, c.exp, c.t) +
                    c.t.Fg(ThemeToken::kToolTitle, c.t.Bold("edit")) + " " +
                    ToolPath(call.path, c.t);
  if (d.first_changed) {
    hdr += c.t.Fg(ThemeToken::kWarning, ":" + std::to_string(*d.first_changed));
  }
  if (added > 0U || removed > 0U) {
    hdr += " " +
           c.t.Fg(ThemeToken::kToolDiffAdded, "+" + std::to_string(added)) +
           " " +
           c.t.Fg(ThemeToken::kToolDiffRemoved, "-" + std::to_string(removed));
  }
  if (in.state == ToolCardState::kError) {
    const auto err_lines = StyleLines(
        PrepOutput(!in.content.empty() ? in.content : in.error_message),
        ThemeToken::kError, c.t);
    return FinalizeCard(
        std::move(hdr),
        c.exp ? std::vector<std::string>{} : CompactErrorSublines(in, c.t),
        err_lines, ThemeToken::kError, c);
  }
  const auto diff_lines = RenderParsedDiff(d, c.t);
  if (!c.exp) {
    std::vector<std::string> sub;
    if (in.state == ToolCardState::kPending && !diff_lines.empty()) {
      const std::size_t preview_n = std::min<std::size_t>(diff_lines.size(), 6);
      sub.reserve(preview_n);
      for (std::size_t i = 0; i < preview_n; ++i) {
        sub.push_back(c.t.Fg(ThemeToken::kBorderMuted, "│ ") + diff_lines[i]);
      }
    }
    return FinalizeCard(std::move(hdr), std::move(sub), {},
                        ThemeToken::kBorderMuted, c);
  }
  return FinalizeCard(std::move(hdr), {}, diff_lines, ThemeToken::kBorderMuted,
                      c);
}

PreparedCard BuildWriteCard(const ToolCardInput& in,
                            const BuiltinToolCall& call, const CardCtx& c) {
  std::string hdr = ToolStatusPrefix(in.state, c.exp, c.t) +
                    c.t.Fg(ThemeToken::kToolTitle, c.t.Bold("write")) + " " +
                    ToolPath(call.path, c.t);
  std::vector<std::string> preview;
  bool is_code_content = false;
  if (call.content && !call.content->empty()) {
    preview = PrepOutput(*call.content);
    is_code_content = true;
  } else if (in.state != ToolCardState::kError && !in.content.empty()) {
    preview = PrepOutput(in.content);
  }
  if (!c.exp) {
    if (in.state == ToolCardState::kError) {
      return FinalizeCard(std::move(hdr), CompactErrorSublines(in, c.t), {},
                          ThemeToken::kError, c);
    }
    if (in.state == ToolCardState::kSuccess && !preview.empty()) {
      hdr += CompactCountTag(preview.size(), "line", "lines", c.t);
    }
    return FinalizeCard(std::move(hdr), {}, {}, ThemeToken::kBorderMuted, c);
  }
  std::vector<std::string> body;
  const SyntaxLanguage lang = (is_code_content && call.path)
                                  ? DetectSyntaxLanguageFromPath(*call.path)
                                  : SyntaxLanguage::kPlain;
  if (lang != SyntaxLanguage::kPlain && !preview.empty()) {
    body = HighlightCodeLines(preview, lang, c.t, ThemeToken::kToolOutput);
  } else {
    body = StyleLines(preview, ThemeToken::kToolOutput, c.t);
  }
  if (in.state == ToolCardState::kError) {
    const auto err = StyleLines(
        PrepOutput(!in.content.empty() ? in.content : in.error_message),
        ThemeToken::kError, c.t);
    if (!err.empty()) {
      if (!body.empty()) body.emplace_back();
      body.insert(body.end(), err.begin(), err.end());
    }
  }
  return FinalizeCard(std::move(hdr), {}, body,
                      in.state == ToolCardState::kError
                          ? ThemeToken::kError
                          : ThemeToken::kBorderMuted,
                      c);
}

std::string PickCompactErrorExcerpt(const std::vector<std::string>& lines) {
  auto is_boilerplate = [](std::string_view l) {
    const auto t = TrimAscii(l);
    return t.empty() || t.starts_with("Command exited with code ") ||
           t.starts_with("Command terminated by signal ") ||
           t.starts_with("Command timed out") || t == "Command aborted" ||
           t.starts_with("[Note: ") || t.starts_with("[codemode ") ||
           t.starts_with("at ");
  };
  std::string fallback;
  for (const auto& l : lines) {
    if (is_boilerplate(l)) continue;
    const auto t = TrimAscii(l);
    if (t.find("Error") != std::string_view::npos ||
        t.find("error") != std::string_view::npos) {
      return l;
    }
    fallback = l;
  }
  return fallback;
}

std::string FallbackToolError(const ToolCardInput& in) {
  if (!in.error_message.empty())
    return SanitizeUntrustedOutput(in.error_message);
  if (!in.error_code.empty())
    return "(" + SanitizeUntrustedOneLine(in.error_code) + ")";
  return "(failed)";
}

std::string FormatBashErrorTag(
    const ToolCardInput& in,
    const std::optional<pike::tools::bash_kernel::BashDetailsWire>& det,
    std::string_view stop) {
  if (det && (stop == "exited" || stop == "orphaned_pipe") && det->exit_code &&
      *det->exit_code != 0) {
    return "(exit " + std::to_string(*det->exit_code) +
           (stop == "orphaned_pipe" ? ", orphaned processes killed)" : ")");
  }
  if (det && stop == "signaled") {
    const std::string sn =
        (det->signal_name && !det->signal_name->empty())
            ? SanitizeUntrustedOneLine(*det->signal_name)
            : (det->signal ? pike::tools::bash_kernel::SignalName(*det->signal)
                           : std::string{"signal"});
    return det->signal ? ("(signal " + sn + ", " +
                          std::to_string(128 + *det->signal) + ")")
                       : ("(signal " + sn + ")");
  }
  if (det && stop == "timed_out") {
    return (det->timeout_ms && *det->timeout_ms > 0U)
               ? ("(timed out after " +
                  pike::tools::bash_kernel::FormatDurationSeconds(
                      *det->timeout_ms) +
                  ")")
               : "(timed out)";
  }
  if (det && stop == "aborted") return "(aborted)";
  return FallbackToolError(in);
}

std::vector<std::string> BuildBashCollapsedSublines(
    const ToolCardInput& in, bool is_err,
    const std::vector<std::string>& out_lines, std::string_view err_tag,
    const Theme& t) {
  if (is_err) {
    std::vector<std::string> items;
    if (auto excerpt = PickCompactErrorExcerpt(out_lines); !excerpt.empty()) {
      items.push_back(t.Fg(ThemeToken::kToolOutput, std::move(excerpt)));
    }
    if (!err_tag.empty()) {
      items.push_back(t.Fg(ThemeToken::kError, err_tag));
    }
    return CompactSublinesWithBranch(items, ThemeToken::kError, t);
  }
  if (in.state == ToolCardState::kPending && !out_lines.empty()) {
    const std::size_t n = std::min<std::size_t>(out_lines.size(), 3);
    std::vector<std::string> tail;
    for (std::size_t i = out_lines.size() - n; i < out_lines.size(); ++i) {
      tail.push_back(t.Fg(ThemeToken::kToolOutput, out_lines[i]));
    }
    return CompactSublinesWithBranch(tail, ThemeToken::kBorderMuted, t);
  }
  return {};
}

PreparedCard BuildBashCard(const ToolCardInput& in, const BuiltinToolCall& call,
                           const CardCtx& c) {
  const auto det =
      DecodeWire<pike::tools::bash_kernel::BashDetailsWire>(in.details_json);
  const std::string cmd = (call.command && !call.command->empty())
                              ? pike::tools::StripLeadingWorkspaceCdForDisplay(
                                    *call.command, c.root)
                              : std::string{};
  const std::string_view stop =
      det ? std::string_view{det->execution_stop} : "";
  const bool has_subproc_stop = stop == "exited" || stop == "orphaned_pipe" ||
                                stop == "signaled" || stop == "timed_out" ||
                                stop == "aborted";
  const bool failed_det = det.has_value() && !stop.empty() &&
                          (((stop == "exited" || stop == "orphaned_pipe") &&
                            det->exit_code && *det->exit_code != 0) ||
                           stop == "signaled" || stop == "timed_out" ||
                           stop == "aborted" || stop == "spawn_failed");
  const bool is_err = in.state == ToolCardState::kError || failed_det;
  const ToolCardState eff_state = is_err ? ToolCardState::kError : in.state;

  std::string hdr =
      ToolStatusPrefix(eff_state, c.exp, c.t) +
      (!cmd.empty() ? c.t.Fg(ThemeToken::kToolTitle,
                             c.t.Bold("$ " + SanitizeUntrustedOneLine(cmd)))
                    : c.t.Fg(ThemeToken::kToolTitle, c.t.Bold("$ ")) +
                          c.t.Fg(ThemeToken::kToolOutput, "..."));
  if (call.timeout && *call.timeout > 0.0) {
    hdr += c.t.Fg(
        ThemeToken::kMuted,
        pike::StrCat({" (timeout ", pike::FormatGeneral(*call.timeout), "s)"}));
  }
  if (det && det->wall_time_ms > 0U) {
    hdr += c.t.Fg(ThemeToken::kMuted, " (" + FmtMs(det->wall_time_ms) + ")");
  } else if (in.state == ToolCardState::kPending && in.elapsed_ms.has_value()) {
    hdr += c.t.Fg(ThemeToken::kMuted,
                  " (" + FormatElapsedDuration(*in.elapsed_ms) + ")");
  }

  const bool skip_output =
      in.state == ToolCardState::kError && !has_subproc_stop &&
      (!in.error_message.empty() || !in.error_code.empty());
  const auto out_lines =
      skip_output ? std::vector<std::string>{} : PrepOutput(in.content);
  const std::string err_tag =
      is_err ? FormatBashErrorTag(in, det, stop) : std::string{};
  const ThemeToken rail =
      is_err ? ThemeToken::kError : ThemeToken::kBorderMuted;

  if (!c.exp) {
    if (!is_err && in.state == ToolCardState::kSuccess && !out_lines.empty()) {
      hdr += CompactCountTag(out_lines.size(), "line", "lines", c.t);
    }
    return FinalizeCard(
        std::move(hdr),
        BuildBashCollapsedSublines(in, is_err, out_lines, err_tag, c.t), {},
        rail, c);
  }

  std::vector<std::string> body =
      StyleLines(out_lines, ThemeToken::kToolOutput, c.t);
  if (det) {
    if (auto sp =
            FormatSpillNote(det->truncated, det->spill_path, "log: ", {}, c.t);
        !sp.empty()) {
      if (!body.empty()) body.emplace_back();
      body.push_back(std::move(sp));
    }
  }
  if (!err_tag.empty()) {
    if (!body.empty()) body.emplace_back();
    body.push_back(c.t.Fg(ThemeToken::kError, err_tag));
  }
  return FinalizeCard(std::move(hdr), {}, body, rail, c);
}

std::string FmtCodemodeSummary(std::uint64_t total, std::uint64_t run,
                               std::uint64_t ok, std::uint64_t fail,
                               std::uint64_t can) {
  if (total == 0U) return {};
  std::vector<std::string> parts;
  auto add = [&](std::uint64_t n, const char* lbl) {
    if (n > 0U) parts.push_back(std::to_string(n) + " " + lbl);
  };
  add(run, "running");
  add(ok, "ok");
  add(fail, "error");
  add(can, "cancelled");
  return std::to_string(total) + (total == 1U ? " call" : " calls") +
         (parts.empty() ? "" : (" (" + JoinStrings(parts, ", ") + ")"));
}

ThemeToken CodemodeTok(std::string_view st, bool is_stop) noexcept {
  if (st == (is_stop ? "completed" : "ok")) return ThemeToken::kSuccess;
  if (st == (is_stop ? "aborted" : "running") ||
      (!is_stop && st == "cancelled")) {
    return ThemeToken::kWarning;
  }
  return (is_stop || st == "error") ? ThemeToken::kError : ThemeToken::kMuted;
}

template <typename CallsT>
std::vector<std::string> FormatCodemodeCallLines(const CallsT& calls,
                                                 std::uint64_t total,
                                                 bool trunc, bool truncate_args,
                                                 std::size_t max_tail,
                                                 const Theme& t) {
  std::vector<std::string> out;
  if (calls.empty()) return out;
  std::size_t start = 0;
  if (max_tail > 0U && calls.size() > max_tail) {
    start = calls.size() - max_tail;
    const std::size_t h =
        total > max_tail ? static_cast<std::size_t>(total - max_tail) : start;
    out.push_back(t.Fg(ThemeToken::kMuted,
                       "... (" + std::to_string(h) +
                           (h == 1 ? " earlier call)" : " earlier calls)")));
  } else if (trunc && total > calls.size()) {
    const auto om = total - calls.size();
    out.push_back(t.Fg(
        ThemeToken::kMuted,
        "... (" + std::to_string(om) +
            (om == 1 ? " earlier call omitted)" : " earlier calls omitted)")));
  }
  for (std::size_t i = start; i < calls.size(); ++i) {
    const auto& nc = calls[i];
    const std::string st =
        nc.status.empty() ? "unknown" : SanitizeUntrustedOneLine(nc.status);
    std::string line =
        t.Fg(CodemodeTok(st, false), "[" + st + "]") + " " +
        t.Fg(ThemeToken::kAccent,
             nc.name.empty() ? "tool" : SanitizeUntrustedOneLine(nc.name));
    if (!nc.args_preview.empty()) {
      auto a = SanitizeUntrustedOneLine(nc.args_preview);
      if (truncate_args) a = TruncateToWidth(a, 60);
      line += " " + t.Fg(ThemeToken::kMuted, a);
    }
    if (nc.duration_ms) {
      line +=
          " " + t.Fg(ThemeToken::kMuted, "(" + FmtMs(*nc.duration_ms) + ")");
    }
    if (nc.error_preview && !nc.error_preview->empty()) {
      auto e = SanitizeUntrustedOneLine(*nc.error_preview);
      if (truncate_args) e = TruncateToWidth(e, 80);
      line += " " + t.Fg(ThemeToken::kError, "— " + e);
    }
    out.push_back(std::move(line));
  }
  return out;
}

std::string FormatCodemodeHeader(
    const ToolCardInput& in, const BuiltinToolCall& call,
    const std::optional<pike::tools::codemode::CodemodeDetailsWire>& det,
    const std::optional<pike::tools::codemode::CodemodeProgressWire>& prog,
    bool has_stop, ToolCardState eff_state, const CardCtx& c) {
  std::string hdr = ToolStatusPrefix(eff_state, c.exp, c.t) +
                    c.t.Fg(ThemeToken::kToolTitle, c.t.Bold("codemode"));
  if (call.timeout_ms && *call.timeout_ms > 0U) {
    hdr += c.t.Fg(ThemeToken::kMuted,
                  " (timeout " + FmtMs(*call.timeout_ms) + ")");
  }
  if (in.state == ToolCardState::kPending) {
    hdr += " " + c.t.Fg(ThemeToken::kWarning, "[running]");
    if (prog) {
      if (const auto s = FmtCodemodeSummary(
              prog->nested_calls_total, prog->nested_calls_running,
              prog->nested_calls_ok, prog->nested_calls_failed,
              prog->nested_calls_cancelled);
          !s.empty()) {
        hdr += c.t.Fg(ThemeToken::kMuted, " · " + s);
      }
    }
    return hdr;
  }
  if (det && has_stop) {
    const std::string ss = SanitizeUntrustedOneLine(det->script_stop);
    hdr += " " + c.t.Fg(CodemodeTok(ss, true), "[" + ss + "]") +
           c.t.Fg(ThemeToken::kMuted, " (" + FmtMs(det->wall_time_ms) + ")");
    if (det->exited_early) hdr += c.t.Fg(ThemeToken::kMuted, " (early exit)");
    if (const auto s = FmtCodemodeSummary(
            det->nested_calls_total, 0U, det->nested_calls_ok,
            det->nested_calls_failed, det->nested_calls_cancelled);
        !s.empty()) {
      hdr += c.t.Fg(ThemeToken::kMuted, " · " + s);
    }
  }
  return hdr;
}

std::vector<std::string> BuildCodemodeCollapsedSublines(
    const ToolCardInput& in, bool is_err,
    const std::optional<pike::tools::codemode::CodemodeDetailsWire>& det,
    const std::optional<pike::tools::codemode::CodemodeProgressWire>& prog,
    const std::vector<std::string>& out_lines, std::string_view err_tag,
    std::string_view spill_note, const Theme& t) {
  if (in.state == ToolCardState::kPending && prog) {
    return CompactSublinesWithBranch(
        FormatCodemodeCallLines(prog->calls, prog->nested_calls_total,
                                prog->calls_truncated, true, 5, t),
        ThemeToken::kBorderMuted, t);
  }
  if (is_err) {
    std::vector<std::string> items;
    if (det) {
      for (const auto& nc : det->calls) {
        if (nc.status != "cancelled" && nc.status != "error") continue;
        const std::string st = SanitizeUntrustedOneLine(nc.status);
        items.push_back(
            t.Fg(CodemodeTok(st, false), "[" + st + "]") + " " +
            t.Fg(ThemeToken::kAccent,
                 nc.name.empty() ? "tool" : SanitizeUntrustedOneLine(nc.name)));
        if (items.size() >= 2U) break;
      }
    }
    if (auto excerpt = PickCompactErrorExcerpt(out_lines); !excerpt.empty()) {
      items.push_back(t.Fg(ThemeToken::kToolOutput, std::move(excerpt)));
    }
    if (!err_tag.empty()) {
      items.push_back(t.Fg(ThemeToken::kError, err_tag));
    }
    return CompactSublinesWithBranch(items, ThemeToken::kError, t);
  }
  if (!spill_note.empty()) {
    return CompactSublinesWithBranch({std::string{spill_note}},
                                     ThemeToken::kBorderMuted, t);
  }
  return {};
}

std::vector<std::string> BuildCodemodeExpandedBody(
    const ToolCardInput& in, const BuiltinToolCall& call,
    const std::optional<pike::tools::codemode::CodemodeDetailsWire>& det,
    const std::optional<pike::tools::codemode::CodemodeProgressWire>& prog,
    const std::vector<std::string>& out_lines, std::string_view spill_note,
    std::string_view err_tag, const Theme& t) {
  std::vector<std::string> body;
  if (call.code && !TrimAscii(*call.code).empty()) {
    for (const auto& cl : PrepOutput(*call.code)) {
      body.push_back(
          t.Fg(ThemeToken::kBorderMuted, "│ ") +
          (cl.empty() ? std::string{} : t.Fg(ThemeToken::kMuted, cl)));
    }
  }
  const auto call_lines =
      (in.state == ToolCardState::kPending && prog)
          ? FormatCodemodeCallLines(prog->calls, prog->nested_calls_total,
                                    prog->calls_truncated, false, 0, t)
      : det ? FormatCodemodeCallLines(det->calls, det->nested_calls_total,
                                      det->calls_truncated, false, 0, t)
            : std::vector<std::string>{};
  if (!call_lines.empty()) {
    if (!body.empty()) body.emplace_back();
    body.insert(body.end(), call_lines.begin(), call_lines.end());
  }
  if (!out_lines.empty()) {
    if (!body.empty()) body.emplace_back();
    auto styled = StyleLines(out_lines, ThemeToken::kToolOutput, t);
    body.insert(body.end(), std::make_move_iterator(styled.begin()),
                std::make_move_iterator(styled.end()));
  }
  if (!spill_note.empty()) {
    if (!body.empty()) body.emplace_back();
    body.emplace_back(spill_note);
  }
  if (!err_tag.empty()) {
    if (!body.empty()) body.emplace_back();
    body.push_back(t.Fg(ThemeToken::kError, err_tag));
  }
  return body;
}

PreparedCard BuildCodemodeCard(const ToolCardInput& in,
                               const BuiltinToolCall& call, const CardCtx& c) {
  const auto det =
      DecodeWire<pike::tools::codemode::CodemodeDetailsWire>(in.details_json);
  const auto prog =
      in.state == ToolCardState::kPending
          ? DecodeWire<pike::tools::codemode::CodemodeProgressWire>(
                in.progress_json)
          : std::nullopt;
  const bool has_stop =
      det && pike::tools::codemode::IsKnownCodemodeScriptStop(det->script_stop);
  const bool is_err = in.state == ToolCardState::kError ||
                      (has_stop && det->script_stop != "completed");
  const ToolCardState eff_state = in.state == ToolCardState::kPending
                                      ? ToolCardState::kPending
                                  : is_err ? ToolCardState::kError
                                           : ToolCardState::kSuccess;
  std::string hdr =
      FormatCodemodeHeader(in, call, det, prog, has_stop, eff_state, c);

  std::vector<std::string> out_lines;
  if (!(in.state == ToolCardState::kError && !has_stop &&
        (!in.error_message.empty() || !in.error_code.empty()))) {
    out_lines = PrepOutput(in.content);
    if (has_stop && !out_lines.empty() &&
        out_lines.front().starts_with("[codemode ") &&
        out_lines.front().ends_with("ms]")) {
      out_lines.erase(out_lines.begin());
      while (!out_lines.empty() && out_lines.front().empty())
        out_lines.erase(out_lines.begin());
    }
  }

  std::string err_tag;
  if (is_err) {
    if (has_stop && det->script_stop != "completed") {
      const std::string ss = SanitizeUntrustedOneLine(det->script_stop);
      err_tag =
          (ss == "timed_out" && det->effective_timeout_ms > 0U)
              ? ("(timed_out after " + FmtMs(det->effective_timeout_ms) + ")")
              : ("(" + ss + ")");
    } else {
      err_tag = FallbackToolError(in);
    }
  }

  const std::string spill_note =
      det ? FormatSpillNote(det->truncated || det->worker_output_truncated,
                            det->spill_path, "spill: ", det->spill_error, c.t)
          : std::string{};
  const ThemeToken rail =
      is_err ? ThemeToken::kError : ThemeToken::kBorderMuted;

  if (!c.exp) {
    return FinalizeCard(
        std::move(hdr),
        BuildCodemodeCollapsedSublines(in, is_err, det, prog, out_lines,
                                       err_tag, spill_note, c.t),
        {}, rail, c);
  }
  return FinalizeCard(std::move(hdr), {},
                      BuildCodemodeExpandedBody(in, call, det, prog, out_lines,
                                                spill_note, err_tag, c.t),
                      rail, c);
}

PreparedCard BuildSimpleToolCard(const ToolCardInput& in, std::string hdr,
                                 std::string_view unit_singular,
                                 std::string_view unit_plural,
                                 const CardCtx& c) {
  if (in.state == ToolCardState::kError) {
    const auto err_lines = StyleLines(
        PrepOutput(!in.content.empty() ? in.content : in.error_message),
        ThemeToken::kError, c.t);
    return FinalizeCard(
        std::move(hdr),
        c.exp ? std::vector<std::string>{} : CompactErrorSublines(in, c.t),
        err_lines, ThemeToken::kError, c);
  }
  const auto lines = PrepOutput(in.content);
  if (!c.exp) {
    if (in.state == ToolCardState::kSuccess && !lines.empty()) {
      hdr += CompactCountTag(lines.size(), unit_singular, unit_plural, c.t);
    }
    return FinalizeCard(std::move(hdr), {}, {}, ThemeToken::kBorderMuted, c);
  }
  return FinalizeCard(std::move(hdr), {},
                      StyleLines(lines, ThemeToken::kToolOutput, c.t),
                      ThemeToken::kBorderMuted, c);
}

PreparedCard BuildGenericCard(const ToolCardInput& in, const CardCtx& c) {
  std::optional<pike::json::Doc> doc;
  std::vector<std::pair<std::string_view, pike::json::View>> args;
  if (!TrimAscii(in.arguments_json).empty()) {
    if (auto p = pike::json::ParseDoc(in.arguments_json);
        p && p->Root().IsObject()) {
      doc.emplace(std::move(*p));
      for (auto it = doc->Root().ObjectIter(); it.Next();) {
        args.emplace_back(it.Key(), it.Value());
      }
      std::sort(args.begin(), args.end(),
                [](const auto& a, const auto& b) { return a.first < b.first; });
    }
  }
  const std::string nm = SanitizeUntrustedOneLine(in.tool_name);
  std::string hdr =
      ToolStatusPrefix(in.state, c.exp, c.t) +
      c.t.Fg(ThemeToken::kToolTitle, c.t.Bold(nm.empty() ? "tool" : nm));

  std::vector<std::string> body;
  if (!args.empty()) {
    std::vector<std::string> pairs;
    for (const auto& [k, v] : args) {
      pairs.push_back(SanitizeUntrustedOneLine(k) + "=" +
                      SanitizeUntrustedOneLine(v.AsRawJson()));
    }
    if (!c.exp) {
      hdr += " " + c.t.Fg(ThemeToken::kMuted,
                          TruncateToWidth(JoinStrings(pairs, " "), 100));
    } else {
      for (const auto& [k, v] : args) {
        const std::string sk = SanitizeUntrustedOneLine(k);
        const auto s = v.AsString();
        const std::string raw = s ? std::string{} : v.AsRawJson();
        const auto vl = PrepOutput(s ? *s : std::string_view{raw});
        if (vl.empty()) {
          body.push_back(c.t.Fg(ThemeToken::kMuted, sk + ":"));
        } else {
          body.push_back(c.t.Fg(ThemeToken::kMuted, sk + ": " + vl[0]));
          for (std::size_t li = 1; li < vl.size(); ++li) {
            body.push_back(c.t.Fg(ThemeToken::kMuted, "  " + vl[li]));
          }
        }
      }
    }
  } else if (const auto tr = TrimAscii(in.arguments_json);
             !tr.empty() && tr != "{}") {
    if (!c.exp) {
      hdr += " " + c.t.Fg(ThemeToken::kMuted,
                          TruncateToWidth(SanitizeUntrustedOneLine(tr), 100));
    } else {
      auto raw_args = StyleLines(PrepOutput(tr), ThemeToken::kMuted, c.t);
      body.insert(body.end(), raw_args.begin(), raw_args.end());
    }
  }

  if (in.state == ToolCardState::kError) {
    if (!c.exp) {
      return FinalizeCard(std::move(hdr), CompactErrorSublines(in, c.t), {},
                          ThemeToken::kError, c);
    }
    auto err = StyleLines(
        PrepOutput(!in.content.empty() ? in.content : in.error_message),
        ThemeToken::kError, c.t);
    if (!err.empty()) {
      if (!body.empty()) body.emplace_back();
      body.insert(body.end(), err.begin(), err.end());
    }
    return FinalizeCard(std::move(hdr), {}, body, ThemeToken::kError, c);
  }
  const auto out_lines = PrepOutput(in.content);
  if (!c.exp) {
    if (in.state == ToolCardState::kSuccess && !out_lines.empty()) {
      hdr += CompactCountTag(out_lines.size(), "line", "lines", c.t);
    }
    return FinalizeCard(std::move(hdr), {}, {}, ThemeToken::kBorderMuted, c);
  }
  if (!out_lines.empty()) {
    if (!body.empty()) body.emplace_back();
    auto styled = StyleLines(out_lines, ThemeToken::kToolOutput, c.t);
    body.insert(body.end(), std::make_move_iterator(styled.begin()),
                std::make_move_iterator(styled.end()));
  }
  return FinalizeCard(std::move(hdr), {}, body, ThemeToken::kBorderMuted, c);
}

}  // namespace

ExecutionOutputSummary AppendExecutionOutput(
    std::vector<std::string>& out, const std::vector<std::string>& lines,
    int content_w, const Theme& theme, const ExecutionOutputOptions& opts) {
  ExecutionOutputSummary sum;
  if (lines.empty()) return sum;
  auto style = [&](const std::string& raw) -> std::string {
    return (raw.empty() || !opts.line_token) ? raw
                                             : theme.Fg(*opts.line_token, raw);
  };
  if (opts.tail_window) {
    std::vector<std::string> vis;
    vis.reserve(lines.size());
    for (const auto& raw : lines) {
      auto wr = WrapAnsiText(style(raw), content_w);
      vis.insert(vis.end(), std::make_move_iterator(wr.begin()),
                 std::make_move_iterator(wr.end()));
    }
    sum.total_visual_lines = vis.size();
    sum.exceeded_preview = vis.size() > opts.preview_lines;
    const std::size_t start = (!opts.expanded && sum.exceeded_preview)
                                  ? (vis.size() - opts.preview_lines)
                                  : 0;
    sum.hidden_lines = start;
    out.emplace_back();
    if (start > 0 && opts.emit_expand_hint) {
      out.push_back(std::string{opts.line_prefix} +
                    TruncateToWidth(ExpandHint(start, opts.hidden_unit, theme),
                                    content_w));
    }
    for (std::size_t i = start; i < vis.size(); ++i) {
      out.push_back(vis[i].empty() ? std::string{}
                    : opts.line_prefix.empty()
                        ? std::move(vis[i])
                        : (std::string{opts.line_prefix} + vis[i]));
    }
    return sum;
  }
  sum.total_visual_lines = lines.size();
  sum.exceeded_preview = lines.size() > opts.preview_lines;
  const std::size_t shown =
      opts.expanded ? lines.size() : std::min(lines.size(), opts.preview_lines);
  sum.hidden_lines = lines.size() - shown;
  out.emplace_back();
  for (std::size_t i = 0; i < shown; ++i) {
    for (auto& wl : WrapAnsiText(style(lines[i]), content_w)) {
      out.push_back(wl.empty() || opts.line_prefix.empty()
                        ? std::move(wl)
                        : (std::string{opts.line_prefix} + wl));
    }
  }
  if (sum.hidden_lines > 0 && opts.emit_expand_hint) {
    AppendWrap(out, ExpandHint(sum.hidden_lines, opts.hidden_unit, theme),
               content_w);
  }
  return sum;
}

CardScrollbarThumb ComputeCardScrollbarThumb(int visible_rows, int total_rows,
                                             int scroll_offset) noexcept {
  if (total_rows <= visible_rows || visible_rows <= 0) {
    return {0, std::max(0, visible_rows)};
  }
  const int max_top = total_rows - visible_rows;
  const int clamped = std::clamp(scroll_offset, 0, max_top);
  int h = std::max(
      1, static_cast<int>(std::lround(
             (static_cast<double>(visible_rows) * visible_rows) / total_rows)));
  if (visible_rows > 1) h = std::min(h, visible_rows - 1);
  const int range = std::max(1, visible_rows - h);
  const int top = static_cast<int>(
      std::lround((static_cast<double>(clamped) / max_top) * range));
  return {top, h};
}

PreparedCard PrepareToolExecutionCard(const ToolCardInput& in, int width,
                                      const Theme& t,
                                      const ToolCardOptions& opts) {
  width = std::max(1, width);
  const auto layout = ComputeOutputLayout(opts.output_pad, width);
  const CardCtx c{
      .content_w = layout.content_w,
      .max_visible = std::max(1, opts.max_visible_lines),
      .layout_pad = layout.pad,
      .t = t,
      .exp = opts.expanded,
      .scrollable = opts.scrollable,
      .root = opts.workspace_root,
  };
  const auto call = DecodeBuiltinToolCall(in.tool_name, in.arguments_json);
  auto title = [&](std::string_view name) {
    return t.Fg(ThemeToken::kToolTitle, t.Bold(name));
  };
  switch (call.kind) {
    case BuiltinToolCall::Kind::kRead:
      return BuildReadCard(in, call, c);
    case BuiltinToolCall::Kind::kEdit:
      return BuildEditCard(in, call, c);
    case BuiltinToolCall::Kind::kWrite:
      return BuildWriteCard(in, call, c);
    case BuiltinToolCall::Kind::kBash:
      return BuildBashCard(in, call, c);
    case BuiltinToolCall::Kind::kGrep: {
      std::string hdr =
          ToolStatusPrefix(in.state, c.exp, t) + title("grep") + " " +
          t.Fg(ThemeToken::kAccent,
               "/" +
                   (call.pattern ? SanitizeUntrustedOneLine(*call.pattern)
                                 : "") +
                   "/") +
          t.Fg(ThemeToken::kToolOutput, " in " + SafePath(call.path, "."));
      if (call.glob && !call.glob->empty()) {
        hdr += t.Fg(ThemeToken::kToolOutput,
                    " (" + SanitizeUntrustedOneLine(*call.glob) + ")");
      }
      if (call.limit) {
        hdr += t.Fg(ThemeToken::kToolOutput,
                    " limit " + std::to_string(*call.limit));
      }
      return BuildSimpleToolCard(in, std::move(hdr), "line", "lines", c);
    }
    case BuiltinToolCall::Kind::kFind: {
      std::string hdr =
          ToolStatusPrefix(in.state, c.exp, t) + title("find") + " " +
          t.Fg(ThemeToken::kAccent,
               call.pattern ? SanitizeUntrustedOneLine(*call.pattern) : "") +
          t.Fg(ThemeToken::kToolOutput, " in " + SafePath(call.path, "."));
      if (call.limit) {
        hdr += t.Fg(ThemeToken::kToolOutput,
                    " (limit " + std::to_string(*call.limit) + ")");
      }
      return BuildSimpleToolCard(in, std::move(hdr), "file", "files", c);
    }
    case BuiltinToolCall::Kind::kLs: {
      std::string hdr = ToolStatusPrefix(in.state, c.exp, t) + title("ls") +
                        " " + ToolPath(call.path, t, ".");
      if (call.limit) {
        hdr += t.Fg(ThemeToken::kToolOutput,
                    " (limit " + std::to_string(*call.limit) + ")");
      }
      return BuildSimpleToolCard(in, std::move(hdr), "item", "items", c);
    }
    case BuiltinToolCall::Kind::kToolSearch: {
      std::string hdr =
          ToolStatusPrefix(in.state, c.exp, t) + title("tool_search");
      if (call.query && !call.query->empty()) {
        hdr += " " +
               t.Fg(ThemeToken::kAccent, SanitizeUntrustedOneLine(*call.query));
      }
      if (call.limit) {
        hdr += t.Fg(ThemeToken::kToolOutput,
                    " (limit " + std::to_string(*call.limit) + ")");
      }
      return BuildSimpleToolCard(in, std::move(hdr), "line", "lines", c);
    }
    case BuiltinToolCall::Kind::kCodemode:
      return BuildCodemodeCard(in, call, c);
    case BuiltinToolCall::Kind::kGeneric:
      return BuildGenericCard(in, c);
  }
  return BuildGenericCard(in, c);
}

PreparedCard PrepareThinkingCard(std::string_view reasoning, int width,
                                 const Theme& theme,
                                 const ThinkingCardOptions& opts) {
  width = std::max(1, width);
  const auto layout = ComputeOutputLayout(opts.output_pad, width);
  const std::string fg = theme.FgSgr(ThemeToken::kThinkingText);
  PreparedCard card;
  card.header =
      ThinkingStatusPrefix(opts.expanded, theme) +
      ApplyBaseStyle(opts.streaming ? "Thinking..." : "Thinking", fg, "", true);
  card.max_visible_lines = std::max(1, opts.max_visible_lines);
  card.layout_pad = layout.pad;
  card.content_w = layout.content_w;
  card.expanded = opts.expanded;
  card.scrollable = opts.scrollable;
  card.rail_token = ThemeToken::kBorderMuted;

  const auto tr = TrimAscii(reasoning);
  if (!opts.expanded || tr.empty()) return card;

  const int rail_w =
      layout.content_w >= 6 ? 4 : (layout.content_w >= 3 ? 2 : 0);
  const int plain_w = std::max(1, layout.content_w - rail_w);
  const bool can_sb = opts.scrollable && (layout.content_w >= rail_w + 3);
  const int sb_w =
      can_sb ? std::max(1, layout.content_w - rail_w - 2) : plain_w;
  const MarkdownRenderOptions md_opts{
      .hyperlinks = opts.hyperlinks,
      .code_block_indent = opts.code_block_indent,
  };

  auto render_md = [&](int w) {
    auto raw = RenderMarkdownLines(tr, w, theme, md_opts);
    for (auto& l : raw) {
      if (!l.empty()) l = ApplyBaseStyle(l, fg, "", true);
    }
    return raw;
  };

  auto lines = render_md(plain_w);
  if (can_sb && static_cast<int>(lines.size()) > card.max_visible_lines) {
    lines = render_md(sb_w);
    card.body_content_w = sb_w;
    card.has_scrollbar = true;
  } else {
    card.body_content_w = plain_w;
    card.has_scrollbar = false;
  }
  card.body_lines = std::move(lines);
  return card;
}

MaterializedCard MaterializeCard(const PreparedCard& card, int scroll_offset,
                                 int width, const Theme& theme) {
  MaterializedCard out;
  const int pad = std::max(0, card.layout_pad);
  const int content_w = std::max(1, card.content_w);
  const std::string left_pad(static_cast<std::size_t>(pad), ' ');

  if (!card.expanded) {
    for (const auto& w : WrapAnsiText(card.header, content_w)) {
      out.lines.push_back(w.empty() ? std::string{} : (left_pad + w));
    }
    out.header_line_count = static_cast<int>(out.lines.size());
    out.body_start_offset = out.header_line_count;
    for (const auto& sub : card.collapsed_sublines) {
      out.lines.push_back(sub.empty() ? std::string{}
                                      : (left_pad + "  " + sub));
    }
    return out;
  }

  const int total = static_cast<int>(card.body_lines.size());
  const int max_vis = std::max(1, card.max_visible_lines);
  const bool windowed = card.scrollable && total > max_vis;
  const int visible = windowed ? max_vis : total;
  const int max_scroll = std::max(0, total - visible);
  const int clamped = std::clamp(scroll_offset, 0, max_scroll);

  std::string hdr = card.header;
  if (windowed) {
    hdr += "  " +
           theme.Fg(ThemeToken::kDim, std::to_string(clamped + 1) + "–" +
                                          std::to_string(clamped + visible) +
                                          "/" + std::to_string(total));
  }
  for (const auto& w : WrapAnsiText(hdr, content_w)) {
    out.lines.push_back(w.empty() ? std::string{} : (left_pad + w));
  }
  out.header_line_count = static_cast<int>(out.lines.size());
  out.body_start_offset = out.header_line_count;
  out.body_line_count = visible;
  out.total_body_lines = total;
  out.scroll_offset = clamped;
  if (visible <= 0) return out;

  const std::string rail =
      content_w >= 6   ? (left_pad + "  " + theme.Fg(card.rail_token, "│ "))
      : content_w >= 3 ? (left_pad + theme.Fg(card.rail_token, "│ "))
                       : left_pad;
  const bool show_sb = windowed && card.has_scrollbar &&
                       (pad + content_w - 1) >= VisibleWidth(rail) + 1 &&
                       (pad + content_w - 1) < std::max(1, width);
  const int sb_col = show_sb ? (pad + content_w - 1) : -1;
  out.scrollbar_col = sb_col;
  const CardScrollbarThumb thumb =
      show_sb ? ComputeCardScrollbarThumb(visible, total, clamped)
              : CardScrollbarThumb{};
  const std::string sb_thumb =
      show_sb ? theme.Fg(ThemeToken::kScrollbarThumb, "┃") : std::string{};
  const std::string sb_track =
      show_sb ? theme.Fg(ThemeToken::kScrollbarTrack, "│") : std::string{};

  out.lines.reserve(out.lines.size() + static_cast<std::size_t>(visible));
  for (int i = 0; i < visible; ++i) {
    std::string line =
        rail + card.body_lines[static_cast<std::size_t>(clamped) +
                               static_cast<std::size_t>(i)];
    if (show_sb) {
      int vis = VisibleWidth(line);
      const int max_content_col = std::max(0, sb_col - 1);
      if (vis > max_content_col) {
        auto sliced = SliceByColumn(line, 0, max_content_col);
        line = std::move(sliced.text);
        vis = sliced.width;
      }
      if (!line.empty() && !line.ends_with("\x1b[0m")) {
        line += "\x1b[0m";
      }
      if (vis < sb_col) {
        line.append(static_cast<std::size_t>(sb_col - vis), ' ');
      }
      const bool on_thumb = i >= thumb.top && i < thumb.top + thumb.height;
      line += on_thumb ? sb_thumb : sb_track;
    }
    out.lines.push_back(std::move(line));
  }
  return out;
}

std::vector<std::string> RenderToolExecutionCard(const ToolCardInput& in,
                                                 int width, const Theme& t,
                                                 const ToolCardOptions& opts) {
  const auto prepared = PrepareToolExecutionCard(in, width, t, opts);
  return MaterializeCard(prepared, 0, width, t).lines;
}

}  // namespace pike::tui
