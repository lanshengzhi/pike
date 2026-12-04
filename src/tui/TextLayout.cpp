#include "TextLayout.hpp"

#include "Unicode.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

// Returns the byte length of an ANSI escape sequence starting at `text[pos]`,
// or 0 if `text[pos]` does not begin a recognized escape sequence.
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
    std::size_t i = pos + 2;
    while (i < text.size()) {
      const unsigned char c = static_cast<unsigned char>(text[i]);
      if (c >= 0x40 && c <= 0x7E) {
        return (i + 1) - pos;
      }
      ++i;
    }
    return text.size() - pos;
  }
  // OSC: ESC ] ... (BEL or ST)
  // APC: ESC _ ... (BEL or ST)
  // DCS: ESC P ... (BEL or ST)
  if (next == ']' || next == '_' || next == 'P') {
    std::size_t i = pos + 2;
    while (i < text.size()) {
      if (text[i] == '\x07') {
        return (i + 1) - pos;
      }
      if (text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == '\\') {
        return (i + 2) - pos;
      }
      ++i;
    }
    return text.size() - pos;
  }
  // SS3 / 2-byte ESC sequences
  if (next == 'O' && pos + 2 < text.size()) {
    return 3;
  }
  return 2;
}

namespace {

bool IsEmojiModifierOrPresentation(std::int32_t cp) {
  return cp == 0xFE0F || (cp >= 0x1F3FB && cp <= 0x1F3FF);
}

bool IsRegionalIndicator(std::int32_t cp) {
  return cp >= 0x1F1E6 && cp <= 0x1F1FF;
}

bool IsLikelyEmojiBase(std::int32_t cp) {
  return (cp >= 0x1F300 && cp <= 0x1FAFF) || (cp >= 0x2600 && cp <= 0x27BF);
}

struct Grapheme {
  std::size_t begin{0};
  std::size_t end{0};
  int width{0};
};

// Reads the next grapheme cluster starting at `pos` (assuming `text[pos]` is
// not an ESC byte). Uses UAX #29 grapheme boundary rules and computes terminal
// display width.
Grapheme NextGrapheme(std::string_view text, std::size_t pos) {
  Grapheme g{.begin = pos, .end = pos, .width = 0};
  if (pos >= text.size()) {
    return g;
  }
  const Utf8Decoded first = DecodeUtf8(text.substr(pos));
  if (first.bytes == 0 || first.codepoint < 0) {
    g.end = pos + 1;
    g.width = 1;
    return g;
  }
  const std::int32_t first_cp = first.codepoint;

  std::size_t cur = pos + first.bytes;
  std::int32_t prev_cp = first_cp;
  std::int32_t state = 0;

  int width = 0;
  if (first_cp == '\t') {
    width = 1;
  } else if (first_cp < 0x20 || first_cp == 0x7F) {
    width = 0;
  } else {
    width = CharWidth(first_cp);
    if (width < 0) {
      width = 0;
    }
  }

  bool has_vs16 = false;
  bool has_zwj = false;
  bool is_ri = IsRegionalIndicator(first_cp);

  while (cur < text.size() && text[cur] != '\x1b' && text[cur] != '\n' &&
         text[cur] != '\r') {
    const Utf8Decoded next = DecodeUtf8(text.substr(cur));
    if (next.bytes == 0 || next.codepoint < 0) {
      break;
    }
    const std::int32_t next_cp = next.codepoint;
    if (GraphemeBreakStateful(prev_cp, next_cp, state)) {
      break;
    }
    if (next_cp == 0xFE0F) {
      has_vs16 = true;
    } else if (next_cp == 0x200D) {
      has_zwj = true;
    } else if (IsEmojiModifierOrPresentation(next_cp)) {
      width = std::max(width, 2);
    }
    cur += next.bytes;
    prev_cp = next_cp;
  }

  if ((has_vs16 &&
       (IsLikelyEmojiBase(first_cp) || first_cp == 0x203C ||
        first_cp == 0x2049 || first_cp == 0x2122 || first_cp == 0x2139 ||
        (first_cp >= 0x2194 && first_cp <= 0x21AA))) ||
      has_zwj || (is_ri && cur > pos + first.bytes)) {
    width = std::max(width, 2);
  }

  g.end = cur;
  g.width = width;
  return g;
}

struct AnsiStyleTracker {
  std::vector<std::string> sgr_codes{};
  std::string active_osc8{};  // Empty when no OSC 8 hyperlink is open.

  void Observe(std::string_view seq) {
    if (seq.size() >= 3 && seq[0] == '\x1b' && seq[1] == '[' &&
        seq.back() == 'm') {
      const std::string_view params = seq.substr(2, seq.size() - 3);
      if (params.empty() || params == "0") {
        sgr_codes.clear();
      } else {
        sgr_codes.emplace_back(seq);
      }
      return;
    }
    // OSC 8 hyperlink terminated by BEL or ST.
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
          active_osc8 = std::string{seq};
        }
      }
    }
  }

  [[nodiscard]] bool Active() const noexcept {
    return !sgr_codes.empty() || !active_osc8.empty();
  }

  [[nodiscard]] std::string RestorePrefix() const {
    std::string out;
    for (const std::string& code : sgr_codes) {
      out += code;
    }
    if (!active_osc8.empty()) {
      out += active_osc8;
    }
    return out;
  }

  [[nodiscard]] std::string CloseSuffix() const {
    std::string out;
    if (!active_osc8.empty()) {
      out += "\x1b]8;;\x07";
    }
    if (!sgr_codes.empty()) {
      out += "\x1b[0m";
    }
    return out;
  }
};

}  // namespace

int VisibleWidth(std::string_view text) {
  int total = 0;
  std::size_t pos = 0;
  while (pos < text.size()) {
    if (text[pos] == '\x1b') {
      pos += MatchAnsiSequence(text, pos);
      continue;
    }
    if (text[pos] == '\n' || text[pos] == '\r') {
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
    out.push_back(text[pos]);
    ++pos;
  }
  return out;
}

namespace {

void SplitLineAtLastSpace(std::vector<std::string>& lines, std::string& current,
                          int& current_width, std::size_t& last_space_pos,
                          int& width_at_last_space,
                          const AnsiStyleTracker& style_at_last_space) {
  std::string tail = current.substr(last_space_pos);
  current.resize(last_space_pos);
  while (!current.empty() && current.back() == ' ') {
    current.pop_back();
  }
  current += style_at_last_space.CloseSuffix();
  lines.push_back(std::move(current));

  current = style_at_last_space.RestorePrefix();
  std::size_t tail_start = 0;
  while (tail_start < tail.size() && tail[tail_start] == ' ') {
    ++tail_start;
  }
  current.append(tail.substr(tail_start));
  current_width = VisibleWidth(current);
  last_space_pos = std::string::npos;
  width_at_last_space = 0;
}

}  // namespace

std::vector<std::string> WrapAnsiText(std::string_view text, int width) {
  if (width < 1) {
    width = 1;
  }
  std::vector<std::string> lines;
  AnsiStyleTracker style;
  std::string current;
  int current_width = 0;
  std::size_t last_space_pos = std::string::npos;
  int width_at_last_space = 0;
  AnsiStyleTracker style_at_last_space;

  const auto push_line = [&]() {
    current += style.CloseSuffix();
    lines.push_back(std::move(current));
    current = style.RestorePrefix();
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

  current += style.CloseSuffix();
  lines.push_back(std::move(current));
  return lines;
}

ColumnRange ExpandColumnRangeToGraphemes(std::string_view line, int start_col,
                                         int end_col, int max_width) {
  if (start_col < 0) {
    start_col = 0;
  }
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
    const Grapheme g = NextGrapheme(line, pos);
    const int next_col = col + g.width;
    if (max_width >= 0 && next_col > max_width) {
      if (aligned_start > col) {
        aligned_start = col;
      }
      if (aligned_end > col) {
        aligned_end = col;
      }
      break;
    }
    if (g.width > 0) {
      if (col < start_col && next_col > start_col) {
        aligned_start = col;
      }
      if (col < end_col && next_col > end_col) {
        aligned_end = next_col;
      }
    }
    col = next_col;
    pos = g.end;
    if (col >= end_col) {
      break;
    }
  }
  if (aligned_end <= aligned_start) {
    return {.start_col = aligned_start, .end_col = aligned_start};
  }
  return {.start_col = aligned_start, .end_col = aligned_end};
}

SlicedSegment SliceByColumn(std::string_view line, int start_col, int end_col) {
  SlicedSegment out;
  if (end_col <= start_col || end_col <= 0) {
    return out;
  }
  if (start_col < 0) {
    start_col = 0;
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
    const Grapheme g = NextGrapheme(line, pos);
    const int next_col = col + g.width;
    if (next_col > end_col || (g.width == 0 && col >= end_col)) {
      break;
    }
    if (col >= start_col) {
      if (!started) {
        out.text += style.RestorePrefix();
        started = true;
      }
      out.text.append(line.substr(g.begin, g.end - g.begin));
      out.width += g.width;
    } else if (next_col > start_col) {
      // A wide glyph straddles `start_col`: replace the right half with a space
      // so columns stay aligned.
      if (!started) {
        out.text += style.RestorePrefix();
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
    out.text += style.CloseSuffix();
  }
  return out;
}

std::string TruncateToWidth(std::string_view line, int max_width,
                            std::string_view ellipsis) {
  if (max_width <= 0) {
    return {};
  }
  if (VisibleWidth(line) <= max_width) {
    return std::string{line};
  }
  const int ellipsis_w = VisibleWidth(ellipsis);
  if (ellipsis_w >= max_width) {
    return SliceByColumn(ellipsis, 0, max_width).text;
  }
  SlicedSegment sliced = SliceByColumn(line, 0, max_width - ellipsis_w);
  sliced.text.append(ellipsis);
  return sliced.text;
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
  if (hyperlinks_enabled) {
    std::string out;
    out += "\x1b]8;;";
    out.append(url);
    out += "\x07";
    if (!link_sgr.empty()) {
      out.append(link_sgr);
    }
    out.append(label);
    if (!link_sgr.empty()) {
      out += "\x1b[0m";
    }
    out += "\x1b]8;;\x07";
    return out;
  }
  std::string out;
  if (!link_sgr.empty()) {
    out.append(link_sgr);
  }
  out.append(label);
  if (!link_sgr.empty()) {
    out += "\x1b[0m";
  }
  if (label != url) {
    out += " ";
    if (!url_sgr.empty()) {
      out.append(url_sgr);
    }
    out += "(";
    out.append(url);
    out += ")";
    if (!url_sgr.empty()) {
      out += "\x1b[0m";
    }
  }
  return out;
}

std::string OneLine(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
  }
  return out;
}

}  // namespace pike::tui
