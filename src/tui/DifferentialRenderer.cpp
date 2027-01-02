#include "DifferentialRenderer.hpp"

#include "InlineImage.hpp"
#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "Unicode.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

constexpr std::string_view kBeginSync = "\x1b[?2026h";
constexpr std::string_view kEndSync = "\x1b[?2026l";
constexpr std::string_view kSegmentReset = "\x1b[0m\x1b]8;;\x07";
constexpr std::string_view kEnterAltScreen = "\x1b[?1049h";
constexpr std::string_view kExitAltScreen = "\x1b[?1049l";
constexpr std::string_view kDisableAutowrap = "\x1b[?7l";
constexpr std::string_view kEnableAutowrap = "\x1b[?7h";
constexpr std::string_view kEnableMouse = "\x1b[?1000h\x1b[?1002h\x1b[?1006h";
constexpr std::string_view kDisableMouse = "\x1b[?1006l\x1b[?1002l\x1b[?1000l";
constexpr std::string_view kEnablePaste = "\x1b[?2004h";
constexpr std::string_view kDisablePaste = "\x1b[?2004l";
constexpr std::string_view kEnableColorSchemeUpdates = "\x1b[?2031h";
constexpr std::string_view kDisableColorSchemeUpdates = "\x1b[?2031l";
constexpr std::string_view kCellSizeQuery = "\x1b[16t";
// Flags 5 = disambiguate (1) | alternate keys (4); omit event types (2).
constexpr std::string_view kPushKittyKeyboard = "\x1b[>5u\x1b[?u";
constexpr std::string_view kPopKittyKeyboard = "\x1b[<u";
constexpr std::string_view kDeviceAttributesQuery = "\x1b[c";
constexpr std::string_view kEnableModifyOtherKeys = "\x1b[>4;2m";
constexpr std::string_view kDisableModifyOtherKeys = "\x1b[>4;0m";

std::string MoveCursorVertical(int delta) {
  if (delta < 0) return "\x1b[" + std::to_string(-delta) + "A";
  if (delta > 0) return "\x1b[" + std::to_string(delta) + "B";
  return {};
}

std::string MoveCursor(int row, int col) {
  return "\x1b[" + std::to_string(row + 1) + ";" + std::to_string(col + 1) +
         "H";
}

struct DiffToken {
  std::size_t size{0};
  int width{0};
};

DiffToken DiffTokenAt(std::string_view line, std::size_t pos) {
  if (line[pos] == '\x1b') return {MatchAnsiSequence(line, pos), 0};
  const auto ch = static_cast<unsigned char>(line[pos]);
  if (ch >= 0x20 && ch < 0x7F &&
      (pos + 1 == line.size() ||
       static_cast<unsigned char>(line[pos + 1]) < 0x80)) {
    return {1, 1};
  }
  const Grapheme g = NextGrapheme(line, pos);
  return {g.end - pos, g.width};
}

constexpr std::uint16_t kSgrBoldBit = 1U << 0U;
constexpr std::uint16_t kSgrDimBit = 1U << 1U;
constexpr std::uint16_t kSgrItalicBit = 1U << 2U;
constexpr std::uint16_t kSgrUnderlineBit = 1U << 3U;
constexpr std::uint16_t kSgrInverseBit = 1U << 4U;
constexpr std::uint16_t kSgrStrikeBit = 1U << 5U;
constexpr std::uint16_t kSgrFgBit = 1U << 6U;
constexpr std::uint16_t kSgrBgBit = 1U << 7U;
constexpr std::uint16_t kSgrUnknownBit = 1U << 8U;

struct SgrState {
  std::uint16_t bits{0};
  bool hyperlinked{false};
  bool has_unknown_escape{false};

  [[nodiscard]] bool IsClean() const noexcept {
    return bits == 0U && !hyperlinked && !has_unknown_escape;
  }
};

void ApplySimpleSgrCode(int code, std::uint16_t& bits) noexcept {
  switch (code) {
    case 0:
      bits = 0U;
      return;
    case 1:
      bits |= kSgrBoldBit;
      return;
    case 2:
      bits |= kSgrDimBit;
      return;
    case 22:
      bits &= static_cast<std::uint16_t>(~(kSgrBoldBit | kSgrDimBit));
      return;
    case 3:
      bits |= kSgrItalicBit;
      return;
    case 23:
      bits &= static_cast<std::uint16_t>(~kSgrItalicBit);
      return;
    case 4:
      bits |= kSgrUnderlineBit;
      return;
    case 24:
      bits &= static_cast<std::uint16_t>(~kSgrUnderlineBit);
      return;
    case 7:
      bits |= kSgrInverseBit;
      return;
    case 27:
      bits &= static_cast<std::uint16_t>(~kSgrInverseBit);
      return;
    case 9:
      bits |= kSgrStrikeBit;
      return;
    case 29:
      bits &= static_cast<std::uint16_t>(~kSgrStrikeBit);
      return;
    case 39:
      bits &= static_cast<std::uint16_t>(~kSgrFgBit);
      return;
    case 49:
      bits &= static_cast<std::uint16_t>(~kSgrBgBit);
      return;
    default:
      break;
  }
  if ((code >= 30 && code <= 37) || (code >= 90 && code <= 97)) {
    bits |= kSgrFgBit;
  } else if ((code >= 40 && code <= 47) || (code >= 100 && code <= 107)) {
    bits |= kSgrBgBit;
  } else {
    bits |= kSgrUnknownBit;
  }
}

std::optional<int> ParseUnsignedSgrInt(std::string_view tok) noexcept {
  if (tok.empty()) return 0;  // ECMA-48: empty SGR parameter defaults to 0.
  int code = 0;
  for (const char ch : tok) {
    if (ch < '0' || ch > '9') return std::nullopt;
    code = code * 10 + (ch - '0');
  }
  return code;
}

void ApplySgrParams(std::string_view params, std::uint16_t& bits) noexcept {
  if (params.empty()) {
    bits = 0U;
    return;
  }
  std::size_t pos = 0U;
  while (pos <= params.size()) {
    const std::size_t semi = params.find(';', pos);
    const std::string_view tok = semi == std::string_view::npos
                                     ? params.substr(pos)
                                     : params.substr(pos, semi - pos);
    const auto code = ParseUnsignedSgrInt(tok);
    if (!code) {
      bits |= kSgrUnknownBit;
    } else if (*code == 38 || *code == 48) {
      bits |= (*code == 38) ? kSgrFgBit : kSgrBgBit;
      if (semi == std::string_view::npos) break;
      pos = semi + 1U;
      const std::size_t s2 = params.find(';', pos);
      const std::string_view mode = s2 == std::string_view::npos
                                        ? params.substr(pos)
                                        : params.substr(pos, s2 - pos);
      int skip = (mode == "5") ? 1 : (mode == "2" ? 3 : 0);
      if (s2 == std::string_view::npos) break;
      pos = s2 + 1U;
      while (skip > 0) {
        const std::size_t sn = params.find(';', pos);
        if (sn == std::string_view::npos) return;
        pos = sn + 1U;
        --skip;
      }
      continue;
    } else {
      ApplySimpleSgrCode(*code, bits);
    }
    if (semi == std::string_view::npos) break;
    pos = semi + 1U;
  }
}

bool IsStandardSgr(std::string_view seq) noexcept {
  return seq.size() >= 3U && seq[0] == '\x1b' && seq[1] == '[' &&
         seq.back() == 'm';
}

bool IsSgrResetOnly(std::string_view seq) noexcept {
  if (!IsStandardSgr(seq)) return false;
  const std::string_view params = seq.substr(2U, seq.size() - 3U);
  return params.empty() || params == "0";
}

void ObserveEscape(std::string_view seq, SgrState& st) noexcept {
  if (IsStandardSgr(seq)) {
    ApplySgrParams(seq.substr(2U, seq.size() - 3U), st.bits);
    return;
  }
  if (seq.starts_with("\x1b]133;")) {
    return;
  }
  if (seq.starts_with("\x1b]8;")) {
    if (const std::size_t semi = seq.find(';', 4U);
        semi != std::string_view::npos) {
      std::size_t uri_end = seq.size();
      if (seq.ends_with("\x07")) {
        uri_end -= 1U;
      } else if (seq.ends_with("\x1b\\")) {
        uri_end -= 2U;
      } else {
        st.has_unknown_escape = true;
        return;
      }
      st.hyperlinked = (semi + 1U < uri_end);
      return;
    }
  }
  st.has_unknown_escape = true;
}

bool HasLongUnstyledBlankRun(std::string_view text) {
  SgrState st;
  int run = 0;
  for (std::size_t pos = 0U; pos < text.size();) {
    if (text[pos] == '\x1b') {
      const std::size_t len = MatchAnsiSequence(text, pos);
      if (len == 0U) break;
      ObserveEscape(text.substr(pos, len), st);
      pos += len;
      continue;
    }
    const DiffToken tok = DiffTokenAt(text, pos);
    if (tok.size == 0U) break;
    if (text.substr(pos, tok.size) == " " && st.IsClean()) {
      if (++run >= 12) return true;
    } else {
      run = 0;
    }
    pos += tok.size;
  }
  return false;
}

void EmitLineText(int row, int start_col, std::string_view text,
                  bool line_is_cleared, std::string& out) {
  SgrState st;
  std::string active_sgr;
  std::string target_sgr;
  std::string_view reset_seq = "\x1b[0m";
  int col = start_col;
  int blank_start = -1;

  auto flush_sgr = [&]() {
    if (target_sgr == active_sgr) return;
    if (target_sgr.empty()) {
      out += reset_seq;
    } else if (active_sgr.empty()) {
      out += target_sgr;
    } else if (target_sgr.starts_with(active_sgr)) {
      out.append(target_sgr.data() + active_sgr.size(),
                 target_sgr.size() - active_sgr.size());
    } else {
      out += "\x1b[0m";
      out += target_sgr;
    }
    active_sgr = target_sgr;
    reset_seq = "\x1b[0m";
  };

  auto flush_blanks = [&](int end_col, bool line_end) {
    if (blank_start < 0) return;
    const int count = end_col - blank_start;
    if (count >= 12) {
      if (!line_end) out += MoveCursor(row, end_col);
    } else {
      if (!active_sgr.empty()) {
        out += reset_seq;
        active_sgr.clear();
        reset_seq = "\x1b[0m";
      }
      out.append(static_cast<std::size_t>(count), ' ');
    }
    blank_start = -1;
  };

  for (std::size_t pos = 0U; pos < text.size();) {
    if (text[pos] == '\x1b') {
      const std::size_t len = MatchAnsiSequence(text, pos);
      const std::string_view seq = text.substr(pos, len);
      ObserveEscape(seq, st);
      if (IsStandardSgr(seq)) {
        if (IsSgrResetOnly(seq)) {
          if (!target_sgr.empty()) {
            target_sgr.clear();
            reset_seq = "\x1b[0m";
          }
        } else if (st.bits == 0U && !st.has_unknown_escape) {
          if (!target_sgr.empty()) {
            reset_seq = (target_sgr == active_sgr) ? seq : "\x1b[0m";
            target_sgr.clear();
          }
        } else if (seq.starts_with("\x1b[0;") || seq.starts_with("\x1b[;")) {
          target_sgr.assign(seq);
        } else {
          target_sgr.append(seq);
        }
      } else {
        flush_blanks(col, false);
        flush_sgr();
        out += seq;
      }
      pos += len;
      continue;
    }
    const DiffToken token = DiffTokenAt(text, pos);
    const std::string_view cluster = text.substr(pos, token.size);
    if (line_is_cleared && cluster == " " && st.IsClean()) {
      if (blank_start < 0) blank_start = col;
    } else {
      flush_blanks(col, false);
      flush_sgr();
      out += cluster;
    }
    col += token.width;
    pos += token.size;
  }
  flush_blanks(col, true);
  if (target_sgr != active_sgr) {
    flush_sgr();
  }
}

struct CommonPrefixInfo {
  std::size_t prev_byte{0};
  std::size_t next_byte{0};
  int width{0};
  bool clean_at_boundary{true};
};

CommonPrefixInfo ComputeCommonPrefix(std::string_view prev,
                                     std::string_view next) {
  CommonPrefixInfo info;
  SgrState st;
  while (info.prev_byte < prev.size() && info.next_byte < next.size()) {
    const DiffToken pt = DiffTokenAt(prev, info.prev_byte);
    const DiffToken nt = DiffTokenAt(next, info.next_byte);
    if (pt.size == 0U || pt.size != nt.size ||
        prev.substr(info.prev_byte, pt.size) !=
            next.substr(info.next_byte, nt.size)) {
      break;
    }
    if (prev[info.prev_byte] == '\x1b') {
      ObserveEscape(prev.substr(info.prev_byte, pt.size), st);
    }
    info.prev_byte += pt.size;
    info.next_byte += nt.size;
    info.width += pt.width;
  }
  info.clean_at_boundary = st.IsClean();
  return info;
}

// Finds the earliest byte offset in `line` >= `min_byte` that sits on a clean
// (unstyled, non-hyperlinked) token boundary.
std::optional<std::size_t> FindCleanSuffixStart(std::string_view line,
                                                std::size_t min_byte,
                                                int& out_col_at_start) {
  SgrState st;
  int col = 0;
  std::optional<std::size_t> found;
  for (std::size_t pos = 0U; pos < line.size();) {
    if (!found.has_value() && pos >= min_byte && st.IsClean()) {
      found = pos;
      out_col_at_start = col;
    }
    if (line[pos] == '\x1b') {
      const std::size_t len = MatchAnsiSequence(line, pos);
      if (len == 0U) return std::nullopt;
      ObserveEscape(line.substr(pos, len), st);
      pos += len;
      continue;
    }
    const DiffToken tok = DiffTokenAt(line, pos);
    if (tok.size == 0U) break;
    col += tok.width;
    pos += tok.size;
  }
  return st.has_unknown_escape ? std::nullopt : found;
}

bool TryEmitMiddleDiff(std::string_view prev, std::string_view next,
                       const CommonPrefixInfo& pfx, int prev_w, int next_w,
                       int row, std::size_t full_cost, std::string& out) {
  if (prev_w != next_w) return false;
  // Find longest identical trailing byte suffix not overlapping prefix.
  const std::size_t max_suffix =
      std::min(prev.size() - pfx.prev_byte, next.size() - pfx.next_byte);
  std::size_t raw_suffix = 0U;
  while (raw_suffix < max_suffix && prev[prev.size() - 1U - raw_suffix] ==
                                        next[next.size() - 1U - raw_suffix]) {
    ++raw_suffix;
  }
  if (raw_suffix == 0U) return false;

  int next_suf_col = 0;
  const auto next_suf_pos =
      FindCleanSuffixStart(next, next.size() - raw_suffix, next_suf_col);
  if (!next_suf_pos.has_value() || *next_suf_pos >= next.size() ||
      next_suf_col <= pfx.width) {
    return false;
  }
  const std::size_t suffix_len = next.size() - *next_suf_pos;
  const std::size_t prev_suf_pos = prev.size() - suffix_len;

  // Verify `prev` is also at a clean style state and exact same column at
  // `prev_suf_pos` so leaving the suffix untouched is 100% pixel-identical.
  int prev_suf_col = 0;
  const auto checked_prev =
      FindCleanSuffixStart(prev, prev_suf_pos, prev_suf_col);
  if (!checked_prev.has_value() || *checked_prev != prev_suf_pos ||
      prev_suf_col != next_suf_col) {
    return false;
  }

  std::string mid;
  if (pfx.clean_at_boundary) {
    mid.assign(next.data() + pfx.next_byte, *next_suf_pos - pfx.next_byte);
  } else {
    mid = SliceByColumn(next, pfx.width, next_suf_col).text;
    if (!mid.empty() && !mid.ends_with("\x1b[0m")) {
      mid += "\x1b[0m";
    }
  }
  std::string coalesced_mid;
  coalesced_mid.reserve(mid.size());
  EmitLineText(row, pfx.width, mid, /*line_is_cleared=*/false, coalesced_mid);
  const std::string cursor = MoveCursor(row, pfx.width);
  if (cursor.size() + coalesced_mid.size() >= full_cost) return false;
  out += cursor;
  out += coalesced_mid;
  return true;
}

constexpr std::string_view kKittyPrefix = "\x1b_G";
constexpr std::string_view kKittyTerminator = "\x1b\\";

std::optional<std::string_view> FindKittyControlValue(std::string_view controls,
                                                      char key) noexcept {
  for (std::size_t pos = 0U; pos < controls.size();) {
    const std::size_t comma = controls.find(',', pos);
    const std::string_view part = comma == std::string_view::npos
                                      ? controls.substr(pos)
                                      : controls.substr(pos, comma - pos);
    if (part.size() >= 3U && part[0] == key && part[1] == '=') {
      return part.substr(2U);
    }
    if (comma == std::string_view::npos) break;
    pos = comma + 1U;
  }
  return std::nullopt;
}

std::optional<int> ParsePositiveKittyInt(std::string_view controls,
                                         char key) noexcept {
  const auto val = FindKittyControlValue(controls, key);
  if (!val.has_value()) return std::nullopt;
  const auto parsed = ParseIntExact<int>(*val);
  return (parsed && *parsed > 0) ? parsed : std::nullopt;
}

void HashFnv1aBytes(std::uint64_t& hash, std::string_view data) noexcept {
  for (const char ch : data) {
    hash ^= static_cast<std::uint8_t>(ch);
    hash *= 1099511628211ULL;
  }
}

struct ParsedKittyTransmit {
  std::size_t seq_end{0};
  std::uint32_t id{0};
  int cols{0};
  int rows{0};
  bool move_cursor{false};
  std::uint64_t payload_hash{0};
};

std::optional<ParsedKittyTransmit> TryParseKittyTransmitAt(
    std::string_view line, std::size_t start) noexcept {
  const std::size_t ctl_start = start + kKittyPrefix.size();
  const std::size_t semi = line.find(';', ctl_start);
  const std::size_t st = line.find(kKittyTerminator, ctl_start);
  if (semi == std::string_view::npos || st == std::string_view::npos ||
      semi > st) {
    return std::nullopt;
  }
  const std::string_view ctl = line.substr(ctl_start, semi - ctl_start);
  if (FindKittyControlValue(ctl, 'a') != "T") return std::nullopt;
  const auto id = ParsePositiveKittyInt(ctl, 'i');
  if (!id.has_value()) return std::nullopt;

  ParsedKittyTransmit out;
  out.id = static_cast<std::uint32_t>(*id);
  out.cols = ParsePositiveKittyInt(ctl, 'c').value_or(0);
  out.rows = ParsePositiveKittyInt(ctl, 'r').value_or(0);
  out.move_cursor = (FindKittyControlValue(ctl, 'C') != "1");
  out.payload_hash = 14695981039346656037ULL;
  HashFnv1aBytes(out.payload_hash, line.substr(semi + 1U, st - (semi + 1U)));

  std::size_t cursor = st + kKittyTerminator.size();
  bool more = (FindKittyControlValue(ctl, 'm') == "1");
  while (more && line.substr(cursor).starts_with(kKittyPrefix)) {
    const std::size_t c_ctl_start = cursor + kKittyPrefix.size();
    const std::size_t c_semi = line.find(';', c_ctl_start);
    const std::size_t c_st = line.find(kKittyTerminator, c_ctl_start);
    if (c_semi == std::string_view::npos || c_st == std::string_view::npos ||
        c_semi > c_st) {
      break;
    }
    const std::string_view c_ctl =
        line.substr(c_ctl_start, c_semi - c_ctl_start);
    HashFnv1aBytes(out.payload_hash,
                   line.substr(c_semi + 1U, c_st - (c_semi + 1U)));
    cursor = c_st + kKittyTerminator.size();
    more = (FindKittyControlValue(c_ctl, 'm') == "1");
  }
  out.seq_end = cursor;
  return out;
}

std::string RewriteKittyLineForWire(
    std::string_view line,
    std::unordered_map<std::uint32_t, std::uint64_t>& uploaded) {
  std::size_t first = line.find(kKittyPrefix);
  if (first == std::string_view::npos) return std::string{line};

  std::string out;
  out.reserve(line.size());
  std::size_t pos = 0U;
  while (first != std::string_view::npos) {
    out.append(line.substr(pos, first - pos));
    if (const auto tx = TryParseKittyTransmitAt(line, first); tx.has_value()) {
      const auto it = uploaded.find(tx->id);
      if (it != uploaded.end() && it->second == tx->payload_hash) {
        out +=
            EncodeKittyPlacement(tx->cols, tx->rows, tx->id, tx->move_cursor);
      } else {
        out.append(line.substr(first, tx->seq_end - first));
        uploaded[tx->id] = tx->payload_hash;
      }
      pos = tx->seq_end;
    } else {
      out.append(kKittyPrefix);
      pos = first + kKittyPrefix.size();
    }
    first = line.find(kKittyPrefix, pos);
  }
  out.append(line.substr(pos));
  return out;
}

void EmitFullscreenLine(
    const std::string* prev, std::string_view next, int row,
    std::unordered_map<std::uint32_t, std::uint64_t>& uploaded_kitty_ids,
    std::string& out) {
  if ((prev != nullptr && IsImageLine(*prev)) || IsImageLine(next)) {
    out += MoveCursor(row, 0);
    out += "\x1b[2K";
    out += IsImageLine(next) ? RewriteKittyLineForWire(next, uploaded_kitty_ids)
                             : std::string{next};
    return;
  }
  if (prev == nullptr) {
    out += MoveCursor(row, 0);
    out += "\x1b[2K";
    EmitLineText(row, 0, next, /*line_is_cleared=*/true, out);
    return;
  }

  const bool has_shell_marker =
      prev->find("\x1b]133;") != std::string::npos ||
      next.find("\x1b]133;") != std::string_view::npos;
  const std::size_t full_cost = MoveCursor(row, 0).size() + 4U + next.size();
  if (!has_shell_marker) {
    const CommonPrefixInfo pfx = ComputeCommonPrefix(*prev, next);
    const int prev_w = VisibleWidth(*prev);
    const int next_w = VisibleWidth(next);
    if (TryEmitMiddleDiff(*prev, next, pfx, prev_w, next_w, row, full_cost,
                          out)) {
      return;
    }

    const std::string tail = next_w > pfx.width
                                 ? SliceByColumn(next, pfx.width, next_w).text
                                 : std::string{};
    const bool erase_tail = prev_w > next_w || (prev_w > pfx.width &&
                                                HasLongUnstyledBlankRun(tail));
    const std::string partial_cursor = MoveCursor(row, pfx.width);
    const std::size_t partial_cost =
        partial_cursor.size() + tail.size() + (erase_tail ? 3U : 0U);
    if (partial_cost < full_cost) {
      out += partial_cursor;
      if (erase_tail) out += "\x1b[K";
      EmitLineText(row, pfx.width, tail, /*line_is_cleared=*/erase_tail, out);
      return;
    }
  }
  out += MoveCursor(row, 0);
  out += "\x1b[2K";
  EmitLineText(row, 0, next, /*line_is_cleared=*/true, out);
}

std::size_t EstimateFullscreenCost(const std::vector<std::string>& prev,
                                   const std::vector<std::string>& next,
                                   int transcript_h, int scroll,
                                   std::size_t cutoff) {
  std::size_t cost = scroll > 0 ? 32U : 0U;
  for (int y = 0; y < static_cast<int>(next.size()); ++y) {
    const auto idx = static_cast<std::size_t>(y);
    const int prev_y = y < transcript_h ? y + scroll : y;
    if (prev_y >= 0 && prev_y < static_cast<int>(prev.size()) &&
        (y >= transcript_h || prev_y < transcript_h)) {
      if (prev[static_cast<std::size_t>(prev_y)] == next[idx]) continue;
    } else if (next[idx].empty()) {
      continue;
    }
    cost += next[idx].size() + 16U;
    if (cost >= cutoff) return cost;
  }
  return cost;
}

int ChooseFullscreenScroll(const std::vector<std::string>& prev,
                           const std::vector<std::string>& next,
                           int transcript_h) {
  if (transcript_h < 2 || prev.size() != next.size()) return 0;
  int changed_transcript_rows = 0;
  std::size_t best_cost = 0U;
  for (int y = 0; y < static_cast<int>(next.size()); ++y) {
    const auto idx = static_cast<std::size_t>(y);
    if (IsImageLine(prev[idx]) || IsImageLine(next[idx])) return 0;
    if (prev[idx] != next[idx]) {
      best_cost += next[idx].size() + 16U;
      if (y < transcript_h) ++changed_transcript_rows;
    }
  }
  if (changed_transcript_rows <= 2) return 0;

  int best_scroll = 0;
  for (int scroll = 1; scroll < transcript_h; ++scroll) {
    const std::size_t cost =
        EstimateFullscreenCost(prev, next, transcript_h, scroll, best_cost);
    if (cost < best_cost) {
      best_cost = cost;
      best_scroll = scroll;
    }
  }
  return best_scroll;
}

void EmitFullscreenScroll(int transcript_h, int scroll, std::string& out) {
  out += kSegmentReset;
  out += "\x1b[1;" + std::to_string(transcript_h) + "r";
  out += "\x1b[" + std::to_string(scroll) + "S";
  out += "\x1b[r";
}

std::string CompositeLine(std::string_view base, std::string_view overlay_line,
                          int start_col, int ov_w, int total_w) {
  const SlicedSegment ov = SliceByColumn(overlay_line, 0, ov_w);
  const int ov_pad = std::max(0, ov_w - ov.width);
  if (IsImageLine(base)) {
    std::string out{base};
    out += "\x1b[" + std::to_string(start_col + 1) + "G";
    out += kSegmentReset;
    out += ov.text;
    out.append(static_cast<std::size_t>(ov_pad), ' ');
    out += kSegmentReset;
    return out;
  }
  const SlicedSegment before = SliceByColumn(base, 0, start_col);
  const SlicedSegment after = SliceByColumn(base, start_col + ov_w, total_w);
  const int after_target =
      std::max(0, total_w - std::max(start_col, before.width) -
                      std::max(ov_w, ov.width));
  std::string out;
  out.reserve(base.size() + overlay_line.size() + 64);
  out += before.text;
  out.append(static_cast<std::size_t>(std::max(0, start_col - before.width)),
             ' ');
  out += kSegmentReset;
  out += ov.text;
  out.append(static_cast<std::size_t>(ov_pad), ' ');
  out += kSegmentReset;
  out += after.text;
  out.append(static_cast<std::size_t>(std::max(0, after_target - after.width)),
             ' ');
  return VisibleWidth(out) > total_w ? SliceByColumn(out, 0, total_w).text
                                     : out;
}

std::string ClipRegularLine(std::string_view l, int width) {
  if (IsImageLine(l) || l.empty()) return std::string{l};
  if (VisibleWidth(l) > width)
    return SliceByColumn(l, 0, width).text + "\x1b[0m";
  std::string out;
  out.reserve(l.size() + 4);
  out.append(l);
  out += "\x1b[0m";
  return out;
}

std::string DeleteKittyImages(
    const std::set<std::uint32_t>& ids,
    std::unordered_map<std::uint32_t, std::uint64_t>& uploaded,
    const std::set<std::uint32_t>* keep = nullptr) {
  std::string out;
  for (const std::uint32_t id : ids) {
    if (keep == nullptr || !keep->contains(id)) {
      out += DeleteKittyImage(id);
      uploaded.erase(id);
    }
  }
  return out;
}

std::set<std::uint32_t> CollectKittyIds(const std::vector<std::string>& lines) {
  std::set<std::uint32_t> out;
  for (const std::string& l : lines) {
    if (l.find("\x1b_G") == std::string::npos) continue;
    for (const std::uint32_t id : ExtractKittyImageIds(l)) out.insert(id);
  }
  return out;
}

struct ChangedLineRange {
  int first{-1};
  int last{-1};
};

ChangedLineRange FindChangedLineRange(const std::vector<std::string>& prev,
                                      const std::vector<std::string>& next,
                                      int start_row) {
  const int pn = static_cast<int>(prev.size());
  const int nn = static_cast<int>(next.size());
  const int max_rows = std::max(pn, nn);
  ChangedLineRange range;
  for (int i = std::clamp(start_row, 0, max_rows); i < max_rows; ++i) {
    if (i < pn && i < nn &&
        prev[static_cast<std::size_t>(i)] ==
            next[static_cast<std::size_t>(i)]) {
      continue;
    }
    if (range.first < 0) range.first = i;
    range.last = i;
  }
  return range;
}

void EmitRegularPartialDiff(
    const std::vector<std::string>& prev, const std::vector<std::string>& next,
    const ChangedLineRange& range, int& cur_row,
    std::unordered_map<std::uint32_t, std::uint64_t>& uploaded_kitty_ids,
    std::string& out) {
  const int pn = static_cast<int>(prev.size());
  const int nn = static_cast<int>(next.size());
  for (int i = range.first; i <= range.last; ++i) {
    if (i < pn && i < nn &&
        prev[static_cast<std::size_t>(i)] ==
            next[static_cast<std::size_t>(i)]) {
      continue;
    }
    if (i < pn) {
      if (const int d = i - cur_row; d == 1) {
        out += "\r\n";
      } else {
        out += '\r';
        out += MoveCursorVertical(d);
      }
    } else {
      if (cur_row < pn - 1) {
        out += '\r';
        out += MoveCursorVertical((pn - 1) - cur_row);
        cur_row = pn - 1;
      }
      while (cur_row < i) {
        out += "\r\n";
        ++cur_row;
      }
    }
    out += "\r\x1b[2K";
    if (i < nn) {
      out += RewriteKittyLineForWire(next[static_cast<std::size_t>(i)],
                                     uploaded_kitty_ids);
    }
    cur_row = i;
  }
}

}  // namespace

void CompositeOverlay(std::vector<std::string>& screen_lines,
                      const OverlaySpec& overlay, int screen_width,
                      int screen_height, int viewport_start) {
  if (overlay.lines.empty() || screen_width <= 0 || screen_height <= 0) return;
  int ov_w = overlay.width;
  if (ov_w <= 0) {
    for (const auto& l : overlay.lines) ov_w = std::max(ov_w, VisibleWidth(l));
  }
  ov_w = std::clamp(ov_w, 1, screen_width);
  const int max_h = overlay.max_height > 0
                        ? std::min(overlay.max_height, screen_height)
                        : screen_height;
  const int ov_h =
      std::min(static_cast<int>(overlay.lines.size()), std::max(1, max_h));
  const int start_row =
      overlay.row >= 0
          ? std::clamp(overlay.row, 0, std::max(0, screen_height - ov_h))
          : std::max(0, (screen_height - ov_h) / 2);
  const int start_col =
      overlay.col >= 0
          ? std::clamp(overlay.col, 0, std::max(0, screen_width - ov_w))
          : std::max(0, (screen_width - ov_w) / 2);
  HideImagesUnderOverlay(screen_lines, start_row, start_col, ov_w, ov_h,
                         viewport_start);
  const auto base_row = static_cast<std::size_t>(viewport_start) +
                        static_cast<std::size_t>(start_row);
  if (const auto need = base_row + static_cast<std::size_t>(ov_h);
      screen_lines.size() < need) {
    screen_lines.resize(need);
  }
  for (int i = 0; i < ov_h; ++i) {
    const auto idx = base_row + static_cast<std::size_t>(i);
    screen_lines[idx] = CompositeLine(
        screen_lines[idx], overlay.lines[static_cast<std::size_t>(i)],
        start_col, ov_w, screen_width);
  }
}

DifferentialRenderer::DifferentialRenderer(OutputSink output_sink, TuiMode mode)
    : output_sink_(std::move(output_sink)), mode_(mode) {
  viewport_.SetEnabled(mode_ == TuiMode::kFullscreen);
}

void DifferentialRenderer::ResetFrameState() noexcept {
  previous_lines_.clear();
  previous_kitty_ids_.clear();
  uploaded_kitty_ids_.clear();
  ResetRegularCache();
  hardware_cursor_row_ = 0;
  hardware_cursor_col_ = 0;
  force_full_redraw_ = true;
}

void DifferentialRenderer::ResetRegularCache() noexcept {
  regular_cache_width_ = 0;
  regular_raw_transcript_.clear();
  regular_clipped_transcript_.clear();
}

void DifferentialRenderer::SetMode(TuiMode mode) {
  if (mode_ == mode) return;
  const bool was_started = started_;
  if (was_started) Suspend();
  mode_ = mode;
  viewport_.SetEnabled(mode_ == TuiMode::kFullscreen);
  ResetFrameState();
  if (was_started) Start();
}

void DifferentialRenderer::SetSize(int columns, int rows) {
  columns = std::clamp(columns, 20, 400);
  rows = std::clamp(rows, 6, 200);
  if (columns == columns_ && rows == rows_) return;
  if (columns != columns_) force_full_redraw_ = true;
  columns_ = columns;
  rows_ = rows;
}

void DifferentialRenderer::Write(std::string_view text) {
  if (!text.empty() && output_sink_) output_sink_(text);
}

void DifferentialRenderer::Start() {
  if (started_) return;
  started_ = true;
  kitty_keyboard_pushed_ = true;
  ++pending_keyboard_da_queries_;
  program_status_supported_ =
      program_status_override_ == ProgramStatusOverride::kForceEnable;
  program_status_query_pending_ =
      program_status_override_ == ProgramStatusOverride::kAuto;
  std::string seq;
  if (mode_ == TuiMode::kFullscreen) {
    seq += kEnterAltScreen;
    seq += kDisableAutowrap;
    seq += kEnableMouse;
  }
  seq += kEnablePaste;
  seq += kEnableColorSchemeUpdates;
  seq += kCellSizeQuery;
  seq += kPushKittyKeyboard;
  if (program_status_query_pending_) seq += kProgramStatusQuery;
  seq += kDeviceAttributesQuery;
  if (program_status_supported_ && last_program_status_) {
    seq += FormatProgramStatus(*last_program_status_);
  }
  Write(seq);
}

void DifferentialRenderer::AppendTeardownPrelude(std::string& out) {
  if (!previous_kitty_ids_.empty()) {
    out += DeleteKittyImages(previous_kitty_ids_, uploaded_kitty_ids_);
  }
  uploaded_kitty_ids_.clear();
  if (std::exchange(terminal_progress_active_, false)) {
    out += FormatTerminalProgress(false);
  }
  if (program_status_supported_ && last_program_status_) {
    out += FormatProgramStatus({.state = ProgramStatusState::kClear});
  }
  program_status_supported_ = false;
  program_status_query_pending_ = false;
  out += kDisableColorSchemeUpdates;
  out += kDisablePaste;
  if (kitty_keyboard_pushed_ || kitty_keyboard_active_)
    out += kPopKittyKeyboard;
  if (modify_other_keys_active_) out += kDisableModifyOtherKeys;
  kitty_keyboard_pushed_ = false;
  kitty_keyboard_active_ = false;
  modify_other_keys_active_ = false;
  pending_keyboard_da_queries_ = 0;
  // Always undo screen modes on teardown: an external editor killed by a
  // signal may have entered the alternate screen or changed mouse/autowrap.
  out += kDisableMouse;
  out += kEnableAutowrap;
  out += "\x1b[?25h\x1b[0m";
  out += kExitAltScreen;
}

void DifferentialRenderer::Suspend() {
  if (!started_) return;
  started_ = false;
  std::string seq;
  AppendTeardownPrelude(seq);
  if (mode_ != TuiMode::kFullscreen) seq += "\x1b[?25h\x1b[0m\r\n";
  Write(seq);
}

void DifferentialRenderer::Resume() {
  ResetFrameState();
  Start();
}

void DifferentialRenderer::EnableModifyOtherKeysIfNeeded() {
  if (!kitty_keyboard_active_ && !modify_other_keys_active_) {
    Write(kEnableModifyOtherKeys);
    modify_other_keys_active_ = true;
  }
}

void DifferentialRenderer::OnKittyKeyboardProtocolReply(int flags) {
  if (flags != 0) {
    if (std::exchange(modify_other_keys_active_, false)) {
      Write(kDisableModifyOtherKeys);
    }
    kitty_keyboard_active_ = true;
    return;
  }
  EnableModifyOtherKeysIfNeeded();
}

void DifferentialRenderer::OnDeviceAttributesReply() {
  if (pending_keyboard_da_queries_ == 0) return;
  if (--pending_keyboard_da_queries_ == 0) {
    program_status_query_pending_ = false;
  }
  EnableModifyOtherKeysIfNeeded();
}

void DifferentialRenderer::OnProgramStatusReply() {
  if (!std::exchange(program_status_query_pending_, false)) return;
  program_status_supported_ = true;
  if (last_program_status_) Write(FormatProgramStatus(*last_program_status_));
}

void DifferentialRenderer::SetProgramStatus(const ProgramStatus& status) {
  if (status.state == ProgramStatusState::kClear)
    last_program_status_.reset();
  else
    last_program_status_ = status;
  if (program_status_supported_) Write(FormatProgramStatus(status));
}

void DifferentialRenderer::SetWindowTitle(std::string_view title) {
  Write(FormatWindowTitle(title));
}

void DifferentialRenderer::SetTerminalProgress(bool active) {
  terminal_progress_active_ = active;
  Write(FormatTerminalProgress(active));
}

void DifferentialRenderer::RenderFrame(
    FrameInput frame, const TranscriptRenderCallback& render_transcript) {
  if (!started_) Start();
  if (mode_ == TuiMode::kRegular) {
    if (render_transcript) {
      frame.transcript = render_transcript(std::max(1, columns_ - 1));
    }
    return RenderRegular(frame);
  }
  if (render_transcript) {
    const int dock_h = std::min(static_cast<int>(frame.dock_lines.size()),
                                std::max(1, rows_ - 1));
    frame.transcript = viewport_.LayOutTranscript(
        columns_, std::max(0, rows_ - dock_h), render_transcript);
  }
  RenderFullscreen(std::move(frame));
}

void DifferentialRenderer::RenderFullscreen(FrameInput frame) {
  const int w = columns_, h = rows_;
  const bool full = std::exchange(force_full_redraw_, false) ||
                    previous_width_ != w || previous_height_ != h ||
                    previous_lines_.empty();
  const int dock_h =
      std::min(static_cast<int>(frame.dock_lines.size()), std::max(1, h - 1));
  const int transcript_h = std::max(0, h - dock_h);

  std::vector<std::string> screen;
  screen.reserve(static_cast<std::size_t>(h));
  int dirty_start_y = 0;
  const int cw =
      viewport_.ComposeTranscript(std::move(frame.transcript), w, transcript_h,
                                  frame.theme, screen, &dirty_start_y);
  const int dock_start =
      std::max(0, static_cast<int>(frame.dock_lines.size()) - dock_h);
  for (int y = 0; y < dock_h; ++y) {
    std::string line = frame.dock_lines[static_cast<std::size_t>(dock_start) +
                                        static_cast<std::size_t>(y)];
    if (!IsImageLine(line) && VisibleWidth(line) > w) {
      line = SliceByColumn(line, 0, w).text;
    }
    screen.push_back(std::move(line));
  }
  const bool has_overlay_or_ui = frame.overlay.has_value() ||
                                 viewport_.search_active() ||
                                 viewport_.has_flash_message();
  if (frame.overlay) CompositeOverlay(screen, *frame.overlay, w, h, 0);
  viewport_.CompositeOverlays(screen, w, h, transcript_h, cw,
                              frame.overlay.has_value());
  screen.resize(static_cast<std::size_t>(h));
  for (auto& l : screen) {
    if (!IsImageLine(l) && !l.empty() && !l.ends_with("\x1b[0m")) {
      l += "\x1b[0m";
    }
  }

  const bool skip_clean_prefix =
      !full && !has_overlay_or_ui && !prev_had_overlay_or_ui_ &&
      dirty_start_y > 0 &&
      previous_lines_.size() >= static_cast<std::size_t>(h);
  const int start_y =
      skip_clean_prefix ? std::min(dirty_start_y, transcript_h) : 0;

  auto next_kitty = CollectKittyIds(screen);
  const int scroll =
      (full || skip_clean_prefix)
          ? 0
          : ChooseFullscreenScroll(previous_lines_, screen, transcript_h);
  std::string out;
  out.reserve(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 2 +
              256);
  out += kBeginSync;
  out +=
      DeleteKittyImages(previous_kitty_ids_, uploaded_kitty_ids_, &next_kitty);
  if (full) out += "\x1b[2J\x1b[H";
  if (scroll > 0) EmitFullscreenScroll(transcript_h, scroll, out);
  const std::string blank_line(static_cast<std::size_t>(w), ' ');
  for (int y = start_y; y < h; ++y) {
    const auto idx = static_cast<std::size_t>(y);
    const int prev_y = y < transcript_h ? y + scroll : y;
    const std::string* prev =
        !full && prev_y >= 0 &&
                prev_y < static_cast<int>(previous_lines_.size()) &&
                (y >= transcript_h || prev_y < transcript_h)
            ? &previous_lines_[static_cast<std::size_t>(prev_y)]
            : nullptr;
    if (prev != nullptr && screen[idx] == *prev) continue;
    if (prev == nullptr && scroll > 0 && y < transcript_h &&
        screen[idx].empty()) {
      continue;
    }
    const bool scrolled_blank =
        prev == nullptr && scroll > 0 && y < transcript_h;
    EmitFullscreenLine(scrolled_blank ? &blank_line : prev, screen[idx], y,
                       uploaded_kitty_ids_, out);
  }
  prev_had_overlay_or_ui_ = has_overlay_or_ui;
  // Always keep the terminal's cursor at the editor caret, even when the
  // hardware cursor is hidden behind a drawn cursor or an overlay: terminals
  // use the cursor position to anchor IME candidate windows.
  const bool dock_cursor_valid =
      frame.dock_cursor.visible && !viewport_.search_active();
  if (dock_cursor_valid) {
    hardware_cursor_row_ =
        std::clamp(transcript_h + frame.dock_cursor.row - dock_start, 0, h - 1);
    hardware_cursor_col_ = std::clamp(frame.dock_cursor.col, 0, w - 1);
    out += "\x1b[" + std::to_string(hardware_cursor_row_ + 1) + ";" +
           std::to_string(hardware_cursor_col_ + 1) + "H";
  }
  out += (caps_.hardware_cursor && dock_cursor_valid && !frame.overlay)
             ? "\x1b[?25h"
             : "\x1b[?25l";
  out += kEndSync;
  Write(out);
  previous_lines_ = std::move(screen);
  previous_kitty_ids_ = std::move(next_kitty);
  previous_width_ = w;
  previous_height_ = h;
}

void DifferentialRenderer::RenderRegular(const FrameInput& frame) {
  const int w = std::max(1, columns_ - 1), h = rows_;
  const bool width_changed = previous_width_ != 0 && previous_width_ != w;
  if (regular_cache_width_ != w) {
    ResetRegularCache();
    regular_cache_width_ = w;
  }
  const std::vector<std::string>& transcript = frame.transcript.lines;
  const std::size_t tc = transcript.size();
  const std::size_t old_c = regular_raw_transcript_.size();
  regular_raw_transcript_.resize(tc);
  regular_clipped_transcript_.resize(tc);
  for (std::size_t i = 0; i < tc; ++i) {
    if (i < old_c && regular_raw_transcript_[i] == transcript[i]) continue;
    regular_raw_transcript_[i] = transcript[i];
    regular_clipped_transcript_[i] = ClipRegularLine(transcript[i], w);
  }
  std::vector<std::string> lines;
  lines.reserve(tc + frame.dock_lines.size() + 1);
  lines.insert(lines.end(), regular_clipped_transcript_.begin(),
               regular_clipped_transcript_.end());
  const int dock_offset = static_cast<int>(lines.size());
  for (const auto& l : frame.dock_lines) lines.push_back(ClipRegularLine(l, w));
  if (lines.empty()) lines.emplace_back();
  if (frame.overlay) {
    CompositeOverlay(lines, *frame.overlay, w, h,
                     std::max(0, static_cast<int>(lines.size()) - h));
  }

  auto next_kitty = CollectKittyIds(lines);
  const int pn = static_cast<int>(previous_lines_.size());
  const int nn = static_cast<int>(lines.size());
  const bool need_clear = std::exchange(force_full_redraw_, false) ||
                          width_changed || (caps_.clear_on_shrink && nn < pn);
  const bool first = previous_lines_.empty();
  const auto range =
      (first || need_clear)
          ? ChangedLineRange{}
          : FindChangedLineRange(previous_lines_, lines, std::max(0, pn - h));
  const bool dock_cursor_valid = frame.dock_cursor.visible;
  const bool focused = dock_cursor_valid && !frame.overlay;
  const int cur_r =
      dock_cursor_valid
          ? std::clamp(dock_offset + frame.dock_cursor.row, 0, nn - 1)
          : (nn - 1);
  const int cur_c =
      dock_cursor_valid ? std::clamp(frame.dock_cursor.col, 0, w - 1) : 0;

  std::string out;
  out.reserve(static_cast<std::size_t>(w) * 16 + 256);
  out += kBeginSync;
  if (first || need_clear) {
    if (need_clear) {
      out += DeleteKittyImages(previous_kitty_ids_, uploaded_kitty_ids_);
      uploaded_kitty_ids_.clear();
      out += "\x1b[2J\x1b[H\x1b[3J";
    }
    for (int i = 0; i < nn; ++i) {
      if (i > 0) out += "\r\n";
      out += RewriteKittyLineForWire(lines[static_cast<std::size_t>(i)],
                                     uploaded_kitty_ids_);
    }
    hardware_cursor_row_ = nn - 1;
  } else if (range.first >= 0) {
    out += DeleteKittyImages(previous_kitty_ids_, uploaded_kitty_ids_,
                             &next_kitty);
    EmitRegularPartialDiff(previous_lines_, lines, range, hardware_cursor_row_,
                           uploaded_kitty_ids_, out);
  }
  out += '\r';
  out += MoveCursorVertical(cur_r - hardware_cursor_row_);
  if (cur_c > 0) out += "\x1b[" + std::to_string(cur_c) + "C";
  out += (caps_.hardware_cursor && focused) ? "\x1b[?25h" : "\x1b[?25l";
  out += kEndSync;
  Write(out);

  hardware_cursor_row_ = cur_r;
  hardware_cursor_col_ = cur_c;
  previous_lines_ = std::move(lines);
  previous_kitty_ids_ = std::move(next_kitty);
  previous_width_ = w;
  previous_height_ = h;
}

void DifferentialRenderer::Finish(std::string_view resume_hint_session_id,
                                  ExitTranscriptReplay transcript_replay) {
  std::string out;
  AppendTeardownPrelude(out);
  if (mode_ == TuiMode::kFullscreen) {
    if (transcript_replay == ExitTranscriptReplay::kAllow &&
        exit_output_ == FullscreenExitOutput::kTranscript) {
      for (const auto& l : viewport_.transcript_lines()) {
        out += l;
        out += "\x1b[0m\r\n";
      }
    } else if (!resume_hint_session_id.empty()) {
      out += "Resume this session with: pike --session ";
      out.append(SanitizeUntrustedOneLine(resume_hint_session_id));
      out += "\r\n";
    }
  } else {
    if (!previous_lines_.empty()) {
      out += MoveCursorVertical(static_cast<int>(previous_lines_.size()) - 1 -
                                hardware_cursor_row_);
    }
    out += "\x1b[?25h\x1b[0m\r\n";
  }
  started_ = false;
  previous_lines_.clear();
  previous_kitty_ids_.clear();
  uploaded_kitty_ids_.clear();
  ResetRegularCache();
  Write(out);
}

}  // namespace pike::tui
