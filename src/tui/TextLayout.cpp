#include "TextLayout.hpp"

#include "Unicode.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

std::size_t MatchAnsiSequence(std::string_view text, std::size_t pos) {
  if (pos >= text.size() || text[pos] != '\x1b') {
    return 0;
  }
  if (pos + 1 >= text.size()) {
    return 1;
  }
  const char next = text[pos + 1];
  // CSI: ESC [ ... final byte 0x40..0x7E
  if (next == '[') {
    for (std::size_t i = pos + 2; i < text.size(); ++i) {
      const unsigned char c = static_cast<unsigned char>(text[i]);
      if (c >= 0x40 && c <= 0x7E) {
        return (i + 1) - pos;
      }
    }
    return text.size() - pos;
  }
  // OSC (`]`), APC (`_`), DCS (`P`): terminated by BEL or ST (`ESC \`).
  if (next == ']' || next == '_' || next == 'P') {
    for (std::size_t i = pos + 2; i < text.size(); ++i) {
      if (text[i] == '\x07') {
        return (i + 1) - pos;
      }
      if (text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == '\\') {
        return (i + 2) - pos;
      }
    }
    return text.size() - pos;
  }
  // SS3 / 2-byte ESC sequences.
  return (next == 'O' && pos + 2 < text.size()) ? 3 : 2;
}

namespace {

// Tracks active SGR codes and OSC 8 hyperlink state in flat strings (zero
// per-escape-code vector allocations on the hot render path).
struct AnsiStyleTracker {
  std::string sgr_active{};
  std::string active_osc8{};

  void Observe(std::string_view seq) {
    if (seq.size() >= 3 && seq[0] == '\x1b' && seq[1] == '[' &&
        seq.back() == 'm') {
      const std::string_view params = seq.substr(2, seq.size() - 3);
      if (params.empty() || params == "0") {
        sgr_active.clear();
      } else {
        sgr_active.append(seq);
      }
      return;
    }
    if (seq.starts_with("\x1b]8;")) {
      const std::size_t second_semi = seq.find(';', 4);
      if (second_semi != std::string_view::npos) {
        std::size_t uri_end = seq.size();
        if (seq.ends_with("\x07")) {
          uri_end -= 1;
        } else if (seq.ends_with("\x1b\\")) {
          uri_end -= 2;
        }
        if (second_semi + 1 >= uri_end) {
          active_osc8.clear();
        } else {
          active_osc8.assign(seq);
        }
      }
    }
  }

  void AppendRestorePrefix(std::string& out) const {
    out.append(sgr_active);
    out.append(active_osc8);
  }

  void AppendCloseSuffix(std::string& out) const {
    if (!active_osc8.empty()) {
      out.append("\x1b]8;;\x07");
    }
    if (!sgr_active.empty()) {
      out.append("\x1b[0m");
    }
  }
};

void SplitLineAtLastSpace(std::vector<std::string>& lines, std::string& current,
                          int& current_width, std::size_t& last_space_pos,
                          int& width_at_last_space,
                          const AnsiStyleTracker& style_at_last_space) {
  std::string tail = current.substr(last_space_pos);
  current.resize(last_space_pos);
  while (!current.empty() && current.back() == ' ') {
    current.pop_back();
  }
  style_at_last_space.AppendCloseSuffix(current);
  lines.push_back(std::move(current));

  current.clear();
  style_at_last_space.AppendRestorePrefix(current);
  std::size_t tail_start = 0;
  while (tail_start < tail.size() && tail[tail_start] == ' ') {
    ++tail_start;
  }
  current.append(tail.substr(tail_start));
  current_width = VisibleWidth(current);
  last_space_pos = std::string::npos;
  width_at_last_space = 0;
}

inline bool IsStandalonePrintableAscii(std::string_view text,
                                       std::size_t pos) noexcept {
  const unsigned char c = static_cast<unsigned char>(text[pos]);
  if (c < 0x20 || c >= 0x7F) return false;
  return pos + 1 >= text.size() ||
         static_cast<unsigned char>(text[pos + 1]) < 0x80;
}

}  // namespace

int VisibleWidth(std::string_view text) {
  int total = 0;
  std::size_t pos = 0;
  while (pos < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[pos]);
    if (c == 0x1B) {
      pos += MatchAnsiSequence(text, pos);
      continue;
    }
    if (c == '\n' || c == '\r') {
      ++pos;
      continue;
    }
    if (IsStandalonePrintableAscii(text, pos)) {
      ++total;
      ++pos;
      continue;
    }
    const Grapheme g = NextGrapheme(text, pos);
    total += g.width;
    pos = g.end;
  }
  return total;
}

std::string StripAnsi(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  std::size_t pos = 0;
  while (pos < text.size()) {
    if (text[pos] == '\x1b') {
      pos += MatchAnsiSequence(text, pos);
      continue;
    }
    out.push_back(text[pos++]);
  }
  return out;
}

std::vector<std::string> WrapAnsiText(std::string_view text, int width) {
  width = std::max(1, width);
  std::vector<std::string> lines;
  AnsiStyleTracker style;
  AnsiStyleTracker style_at_last_space;
  std::string current;
  int current_width = 0;
  std::size_t last_space_pos = std::string::npos;
  int width_at_last_space = 0;

  const auto push_line = [&]() {
    style.AppendCloseSuffix(current);
    lines.push_back(std::move(current));
    current.clear();
    style.AppendRestorePrefix(current);
    current_width = 0;
    last_space_pos = std::string::npos;
    width_at_last_space = 0;
  };

  std::size_t pos = 0;
  while (pos < text.size()) {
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
      const std::size_t seq_len = MatchAnsiSequence(text, pos);
      const std::string_view seq = text.substr(pos, seq_len);
      style.Observe(seq);
      current.append(seq);
      pos += seq_len;
      continue;
    }

    const Grapheme g = NextGrapheme(text, pos);
    const std::string_view cluster = text.substr(g.begin, g.end - g.begin);

    if (current_width > 0 && current_width + g.width > width) {
      if (cluster == " ") {
        push_line();
        pos = g.end;
        continue;
      }
      if (last_space_pos != std::string::npos && width_at_last_space > 0) {
        SplitLineAtLastSpace(lines, current, current_width, last_space_pos,
                             width_at_last_space, style_at_last_space);
        if (current_width > 0 && current_width + g.width > width) {
          push_line();
        }
      } else {
        push_line();
      }
    }

    current.append(cluster);
    current_width += g.width;
    if (cluster == " ") {
      last_space_pos = current.size();
      width_at_last_space = current_width;
      style_at_last_space = style;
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
  if (max_width >= 0) {
    end_col = std::min(end_col, max_width);
  }
  if (end_col <= start_col || end_col <= 0) {
    return {.start_col = start_col, .end_col = start_col};
  }

  int aligned_start = start_col;
  int aligned_end = end_col;
  int col = 0;
  std::size_t pos = 0;
  while (pos < line.size()) {
    if (line[pos] == '\x1b') {
      pos += MatchAnsiSequence(line, pos);
      continue;
    }
    if (line[pos] == '\n' || line[pos] == '\r') {
      ++pos;
      continue;
    }
    const Grapheme g = IsStandalonePrintableAscii(line, pos)
                           ? Grapheme{.begin = pos, .end = pos + 1, .width = 1}
                           : NextGrapheme(line, pos);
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
    if (col >= end_col) {
      break;
    }
  }
  return aligned_end <= aligned_start
             ? ColumnRange{.start_col = aligned_start, .end_col = aligned_start}
             : ColumnRange{.start_col = aligned_start, .end_col = aligned_end};
}

SlicedSegment SliceByColumn(std::string_view line, int start_col, int end_col) {
  SlicedSegment out;
  start_col = std::max(0, start_col);
  if (end_col <= start_col || end_col <= 0) {
    return out;
  }

  AnsiStyleTracker style;
  bool started = false;
  int col = 0;
  std::size_t pos = 0;
  while (pos < line.size()) {
    if (line[pos] == '\x1b') {
      const std::size_t seq_len = MatchAnsiSequence(line, pos);
      const std::string_view seq = line.substr(pos, seq_len);
      style.Observe(seq);
      if (started) {
        out.text.append(seq);
      }
      pos += seq_len;
      continue;
    }
    if (line[pos] == '\n' || line[pos] == '\r') {
      ++pos;
      continue;
    }
    const Grapheme g = IsStandalonePrintableAscii(line, pos)
                           ? Grapheme{.begin = pos, .end = pos + 1, .width = 1}
                           : NextGrapheme(line, pos);
    const int next_col = col + g.width;
    if (next_col > end_col || (g.width == 0 && col >= end_col)) {
      break;
    }
    if (col >= start_col) {
      if (!started) {
        style.AppendRestorePrefix(out.text);
        started = true;
      }
      out.text.append(line.substr(g.begin, g.end - g.begin));
      out.width += g.width;
    } else if (next_col > start_col) {
      if (!started) {
        style.AppendRestorePrefix(out.text);
        started = true;
      }
      const int overlap = std::min(next_col, end_col) - start_col;
      out.text.append(static_cast<std::size_t>(overlap), ' ');
      out.width += overlap;
    }
    col = next_col;
    pos = g.end;
  }

  if (started) {
    style.AppendCloseSuffix(out.text);
  }
  return out;
}

std::string TruncateToWidth(std::string_view line, int max_width,
                            std::string_view ellipsis) {
  if (max_width <= 0) {
    return {};
  }
  const int ellipsis_w = VisibleWidth(ellipsis);
  const int body_limit = std::max(0, max_width - ellipsis_w);

  // Single pass: accumulate the styled prefix up to `body_limit` columns while
  // checking whether the total visible width actually exceeds `max_width`.
  AnsiStyleTracker style;
  AnsiStyleTracker prefix_style;
  std::string prefix;
  bool prefix_open = true;
  bool prefix_started = false;
  int col = 0;
  std::size_t pos = 0;
  while (pos < line.size()) {
    if (line[pos] == '\x1b') {
      const std::size_t seq_len = MatchAnsiSequence(line, pos);
      const std::string_view seq = line.substr(pos, seq_len);
      style.Observe(seq);
      if (prefix_open && prefix_started) {
        prefix.append(seq);
      }
      pos += seq_len;
      continue;
    }
    if (line[pos] == '\n' || line[pos] == '\r') {
      ++pos;
      continue;
    }
    const Grapheme g = IsStandalonePrintableAscii(line, pos)
                           ? Grapheme{.begin = pos, .end = pos + 1, .width = 1}
                           : NextGrapheme(line, pos);
    const int next_col = col + g.width;
    if (next_col > max_width) {
      if (ellipsis_w >= max_width) {
        return SliceByColumn(ellipsis, 0, max_width).text;
      }
      if (prefix_open) {
        prefix_style = style;
      }
      if (prefix_started) {
        prefix_style.AppendCloseSuffix(prefix);
      }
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
  if (w >= target_width) {
    return std::string{line};
  }
  std::string out{line};
  out.append(static_cast<std::size_t>(target_width - w), ' ');
  return out;
}

std::string FormatHyperlink(std::string_view text, std::string_view url,
                            bool hyperlinks_enabled, std::string_view link_sgr,
                            std::string_view url_sgr) {
  if (url.empty()) {
    return std::string{text};
  }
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
    if (!url_sgr.empty()) out.append(url_sgr);
    out.push_back('(');
    out.append(url);
    out.push_back(')');
    if (!url_sgr.empty()) out.append("\x1b[0m");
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

}  // namespace pike::tui
