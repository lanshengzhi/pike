#include "TextLayout.hpp"

#include "Unicode.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace pike::tui {

std::size_t MatchAnsiSequence(std::string_view text, std::size_t pos) {
  if (pos >= text.size() || text[pos] != '\x1b') return 0;
  if (pos + 1 >= text.size()) return 1;
  const char next = text[pos + 1];
  if (next == '[') {
    for (std::size_t i = pos + 2; i < text.size(); ++i) {
      const auto c = static_cast<unsigned char>(text[i]);
      if (c >= 0x40 && c <= 0x7E) return (i + 1) - pos;
    }
    return text.size() - pos;
  }
  if (next == ']' || next == '_' || next == 'P') {
    for (std::size_t i = pos + 2; i < text.size(); ++i) {
      if (text[i] == '\x07') return (i + 1) - pos;
      if (text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == '\\') {
        return (i + 2) - pos;
      }
    }
    return text.size() - pos;
  }
  return (next == 'O' && pos + 2 < text.size()) ? 3 : 2;
}

namespace {

struct AnsiStyleTracker {
  std::string sgr_active{};
  std::string active_osc8{};

  void Observe(std::string_view seq) {
    if (seq.size() >= 3 && seq[0] == '\x1b' && seq[1] == '[' &&
        seq.back() == 'm') {
      const std::string_view params = seq.substr(2, seq.size() - 3);
      if (params.empty() || params == "0")
        sgr_active.clear();
      else
        sgr_active.append(seq);
      return;
    }
    if (seq.starts_with("\x1b]8;")) {
      if (const std::size_t semi = seq.find(';', 4);
          semi != std::string_view::npos) {
        std::size_t uri_end = seq.size();
        if (seq.ends_with("\x07"))
          uri_end -= 1;
        else if (seq.ends_with("\x1b\\"))
          uri_end -= 2;
        if (semi + 1 >= uri_end)
          active_osc8.clear();
        else
          active_osc8.assign(seq);
      }
    }
  }

  void AppendRestorePrefix(std::string& out) const {
    out.append(sgr_active);
    out.append(active_osc8);
  }

  void AppendCloseSuffix(std::string& out) const {
    if (!active_osc8.empty()) out.append("\x1b]8;;\x07");
    if (!sgr_active.empty()) out.append("\x1b[0m");
  }
};

inline bool IsStandalonePrintableAscii(std::string_view text,
                                       std::size_t pos) noexcept {
  const auto c = static_cast<unsigned char>(text[pos]);
  if (c < 0x20 || c >= 0x7F) return false;
  return pos + 1 >= text.size() ||
         static_cast<unsigned char>(text[pos + 1]) < 0x80;
}

inline Grapheme FastNextGrapheme(std::string_view text,
                                 std::size_t pos) noexcept {
  return IsStandalonePrintableAscii(text, pos)
             ? Grapheme{.begin = pos, .end = pos + 1, .width = 1}
             : NextGrapheme(text, pos);
}

void SplitLineAtLastSpace(std::vector<std::string>& lines, std::string& current,
                          int& current_width, std::size_t& last_space_pos,
                          int& width_at_last_space,
                          const AnsiStyleTracker& style_at_last_space) {
  std::string tail = current.substr(last_space_pos);
  current.resize(last_space_pos);
  while (!current.empty() && current.back() == ' ') current.pop_back();
  style_at_last_space.AppendCloseSuffix(current);
  lines.push_back(std::move(current));

  current.clear();
  style_at_last_space.AppendRestorePrefix(current);
  std::size_t tail_start = 0;
  while (tail_start < tail.size() && tail[tail_start] == ' ') ++tail_start;
  current.append(tail.substr(tail_start));
  current_width = VisibleWidth(current);
  last_space_pos = std::string::npos;
  width_at_last_space = 0;
}

}  // namespace

int VisibleWidth(std::string_view text) {
  int total = 0;
  for (std::size_t pos = 0; pos < text.size();) {
    const auto c = static_cast<unsigned char>(text[pos]);
    if (c == 0x1B) {
      pos += MatchAnsiSequence(text, pos);
    } else if (c == '\n' || c == '\r') {
      ++pos;
    } else if (IsStandalonePrintableAscii(text, pos)) {
      ++total;
      ++pos;
    } else {
      const Grapheme g = NextGrapheme(text, pos);
      total += g.width;
      pos = g.end;
    }
  }
  return total;
}

std::string StripAnsi(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t pos = 0; pos < text.size();) {
    if (text[pos] == '\x1b') {
      pos += MatchAnsiSequence(text, pos);
    } else {
      out.push_back(text[pos++]);
    }
  }
  return out;
}

std::vector<std::string> WrapAnsiText(std::string_view text, int width) {
  width = std::max(1, width);
  std::vector<std::string> lines;
  AnsiStyleTracker style, style_at_space;
  std::string current;
  int current_width = 0, width_at_space = 0;
  std::size_t last_space_pos = std::string::npos;

  auto push_line = [&]() {
    style.AppendCloseSuffix(current);
    lines.push_back(std::move(current));
    current.clear();
    style.AppendRestorePrefix(current);
    current_width = width_at_space = 0;
    last_space_pos = std::string::npos;
  };

  for (std::size_t pos = 0; pos < text.size();) {
    if (text[pos] == '\r') {
      ++pos;
      if (pos < text.size() && text[pos] == '\n') {
        push_line();
        ++pos;
      }
      continue;
    }
    if (text[pos] == '\n') {
      push_line();
      ++pos;
      continue;
    }
    if (text[pos] == '\x1b') {
      const std::size_t len = MatchAnsiSequence(text, pos);
      const std::string_view seq = text.substr(pos, len);
      style.Observe(seq);
      current.append(seq);
      pos += len;
      continue;
    }
    const Grapheme g = FastNextGrapheme(text, pos);
    const std::string_view cluster = text.substr(g.begin, g.end - g.begin);
    if (current_width > 0 && current_width + g.width > width) {
      if (cluster == " ") {
        push_line();
        pos = g.end;
        continue;
      }
      if (last_space_pos != std::string::npos && width_at_space > 0) {
        SplitLineAtLastSpace(lines, current, current_width, last_space_pos,
                             width_at_space, style_at_space);
        if (current_width > 0 && current_width + g.width > width) push_line();
      } else {
        push_line();
      }
    }
    current.append(cluster);
    current_width += g.width;
    if (cluster == " ") {
      last_space_pos = current.size();
      width_at_space = current_width;
      style_at_space = style;
    }
    pos = g.end;
  }
  style.AppendCloseSuffix(current);
  lines.push_back(std::move(current));
  return lines;
}

ColumnRange ExpandColumnRangeToGraphemes(std::string_view line, int start_col,
                                         int end_col, int max_width) {
  start_col = std::max(0, start_col);
  if (max_width >= 0) end_col = std::min(end_col, max_width);
  if (end_col <= start_col || end_col <= 0) return {start_col, start_col};

  int aligned_start = start_col, aligned_end = end_col, col = 0;
  for (std::size_t pos = 0; pos < line.size() && col < end_col;) {
    if (line[pos] == '\x1b') {
      pos += MatchAnsiSequence(line, pos);
      continue;
    }
    if (line[pos] == '\n' || line[pos] == '\r') {
      ++pos;
      continue;
    }
    const Grapheme g = FastNextGrapheme(line, pos);
    const int next_col = col + g.width;
    if (max_width >= 0 && next_col > max_width) {
      aligned_start = std::min(aligned_start, col);
      aligned_end = std::min(aligned_end, col);
      break;
    }
    if (g.width > 0) {
      if (col < start_col && next_col > start_col) aligned_start = col;
      if (col < end_col && next_col > end_col) aligned_end = next_col;
    }
    col = next_col;
    pos = g.end;
  }
  return aligned_end <= aligned_start
             ? ColumnRange{aligned_start, aligned_start}
             : ColumnRange{aligned_start, aligned_end};
}

SlicedSegment SliceByColumn(std::string_view line, int start_col, int end_col) {
  SlicedSegment out;
  start_col = std::max(0, start_col);
  if (end_col <= start_col || end_col <= 0) return out;

  AnsiStyleTracker style;
  bool started = false;
  int col = 0;
  for (std::size_t pos = 0; pos < line.size();) {
    if (line[pos] == '\x1b') {
      const std::size_t len = MatchAnsiSequence(line, pos);
      const std::string_view seq = line.substr(pos, len);
      style.Observe(seq);
      if (started) out.text.append(seq);
      pos += len;
      continue;
    }
    if (line[pos] == '\n' || line[pos] == '\r') {
      ++pos;
      continue;
    }
    const Grapheme g = FastNextGrapheme(line, pos);
    const int next_col = col + g.width;
    if (next_col > end_col || (g.width == 0 && col >= end_col)) break;
    if (col >= start_col || next_col > start_col) {
      if (!started) {
        style.AppendRestorePrefix(out.text);
        started = true;
      }
      if (col >= start_col) {
        out.text.append(line.substr(g.begin, g.end - g.begin));
        out.width += g.width;
      } else {
        const int overlap = std::min(next_col, end_col) - start_col;
        out.text.append(static_cast<std::size_t>(overlap), ' ');
        out.width += overlap;
      }
    }
    col = next_col;
    pos = g.end;
  }
  if (started) style.AppendCloseSuffix(out.text);
  return out;
}

std::string TruncateToWidth(std::string_view line, int max_width,
                            std::string_view ellipsis) {
  if (max_width <= 0) return {};
  const int ellipsis_w = VisibleWidth(ellipsis);
  const int body_limit = std::max(0, max_width - ellipsis_w);

  AnsiStyleTracker style, prefix_style;
  std::string prefix;
  bool prefix_open = true, prefix_started = false;
  int col = 0;
  for (std::size_t pos = 0; pos < line.size();) {
    if (line[pos] == '\x1b') {
      const std::size_t len = MatchAnsiSequence(line, pos);
      const std::string_view seq = line.substr(pos, len);
      style.Observe(seq);
      if (prefix_open && prefix_started) prefix.append(seq);
      pos += len;
      continue;
    }
    if (line[pos] == '\n' || line[pos] == '\r') {
      ++pos;
      continue;
    }
    const Grapheme g = FastNextGrapheme(line, pos);
    const int next_col = col + g.width;
    if (next_col > max_width) {
      if (ellipsis_w >= max_width) {
        return SliceByColumn(ellipsis, 0, max_width).text;
      }
      if (prefix_open) prefix_style = style;
      if (prefix_started) prefix_style.AppendCloseSuffix(prefix);
      prefix.append(ellipsis);
      return prefix;
    }
    if (prefix_open) {
      if (next_col > body_limit || (g.width == 0 && col >= body_limit)) {
        prefix_style = style;
        prefix_open = false;
      } else if (body_limit > 0) {
        if (!prefix_started) {
          style.AppendRestorePrefix(prefix);
          prefix_started = true;
        }
        prefix.append(line.substr(g.begin, g.end - g.begin));
      }
    }
    col = next_col;
    pos = g.end;
  }
  return std::string{line};
}

std::string PadToWidth(std::string_view line, int target_width) {
  const int w = VisibleWidth(line);
  if (w >= target_width) return std::string{line};
  std::string out{line};
  out.append(static_cast<std::size_t>(target_width - w), ' ');
  return out;
}

std::string FormatHyperlink(std::string_view text, std::string_view url,
                            bool hyperlinks_enabled, std::string_view link_sgr,
                            std::string_view url_sgr) {
  if (url.empty()) return std::string{text};
  const std::string_view label = text.empty() ? url : text;
  auto append_styled = [](std::string& out, std::string_view sgr,
                          std::string_view body) {
    if (!sgr.empty()) out.append(sgr);
    out.append(body);
    if (!sgr.empty()) out.append("\x1b[0m");
  };
  std::string out;
  if (hyperlinks_enabled) {
    out += "\x1b]8;;";
    out.append(url);
    out.push_back('\x07');
    append_styled(out, link_sgr, label);
    out += "\x1b]8;;\x07";
    return out;
  }
  append_styled(out, link_sgr, label);
  if (label != url) {
    out.push_back(' ');
    append_styled(out, url_sgr, "(" + std::string{url} + ")");
  }
  return out;
}

std::string OneLine(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out.push_back((c == '\n' || c == '\r' || c == '\t') ? ' ' : c);
  }
  return out;
}

std::string RepeatRule(int count) {
  if (count <= 0) return {};
  std::string out;
  out.reserve(static_cast<std::size_t>(count) * 3);
  for (int i = 0; i < count; ++i) out += "─";
  return out;
}

std::string JoinStrings(std::span<const std::string> items,
                        std::string_view sep) {
  std::string out;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i > 0) out.append(sep);
    out += items[i];
  }
  return out;
}

std::string ExpandTabs(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    if (c == '\t')
      out += "   ";
    else
      out.push_back(c);
  }
  return out;
}

std::string FirstLineTrimmed(std::string_view text) {
  const auto eol = text.find_first_of("\r\n");
  return std::string{pike::TrimAscii(
      eol == std::string_view::npos ? text : text.substr(0, eol))};
}

std::string CanonicalPathKey(std::string_view path) {
  if (path.empty()) return {};
  std::error_code ec;
  std::filesystem::path p{path};
  auto canon = std::filesystem::weakly_canonical(p, ec);
  if (ec) canon = p.lexically_normal();
  std::string out = canon.string();
  while (out.size() > 1 && out.back() == '/') out.pop_back();
  return out;
}

std::string ShortenHomePath(std::string_view path) {
  if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
    const std::string_view h{home};
    if (path == h) return "~";
    if (path.size() > h.size() && path.starts_with(h) &&
        path[h.size()] == '/') {
      return "~" + std::string{path.substr(h.size())};
    }
  }
  return std::string{path};
}

std::string_view PathBasename(std::string_view path) noexcept {
  while (!path.empty() && path.back() == '/') path.remove_suffix(1);
  const auto slash = path.rfind('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

}  // namespace pike::tui
