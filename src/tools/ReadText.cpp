#include "ReadInternal.hpp"
#include "pike/support/Utf8.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools::read_kernel {

namespace {

// --- Streaming UTF-8 / UTF-16 Decoder ---

void AppendReplacement(DecodeState& st, std::string& out) {
  st.started = true;
  st.lossy = true;
  out.append(pike::utf8::kReplacement);
}

void ResetUtf8Carry(DecodeState& st) noexcept {
  st.utf8_len = 0U;
  st.utf8_expected = 0U;
  st.utf8_lower = 0x80U;
  st.utf8_upper = 0xBFU;
}

void DecodeUtf8Chunk(std::span<const std::byte> input, bool is_eof,
                     DecodeState& st, std::string& out) {
  out.reserve(input.size() + 4U);
  for (std::size_t i = 0U; i < input.size();) {
    const std::uint8_t b = ByteAt(input, i);
    if (st.utf8_expected == 0U) {
      if (b < 0x80U) {
        const std::size_t start = i++;
        while (i < input.size() && ByteAt(input, i) < 0x80U) ++i;
        st.started = true;
        out.append(reinterpret_cast<const char*>(input.data() + start),
                   i - start);
        continue;
      }
      ++i;
      if (b >= 0xC2U && b <= 0xDFU) {
        st.utf8_buf[0] = b;
        st.utf8_len = 1U;
        st.utf8_expected = 2U;
        st.utf8_lower = 0x80U;
        st.utf8_upper = 0xBFU;
      } else if (b >= 0xE0U && b <= 0xEFU) {
        st.utf8_buf[0] = b;
        st.utf8_len = 1U;
        st.utf8_expected = 3U;
        st.utf8_lower = (b == 0xE0U) ? 0xA0U : 0x80U;
        st.utf8_upper = (b == 0xEDU) ? 0x9FU : 0xBFU;
      } else if (b >= 0xF0U && b <= 0xF4U) {
        st.utf8_buf[0] = b;
        st.utf8_len = 1U;
        st.utf8_expected = 4U;
        st.utf8_lower = (b == 0xF0U) ? 0x90U : 0x80U;
        st.utf8_upper = (b == 0xF4U) ? 0x8FU : 0xBFU;
      } else {
        AppendReplacement(st, out);
      }
      continue;
    }
    if (b >= st.utf8_lower && b <= st.utf8_upper) {
      st.utf8_buf[st.utf8_len++] = b;
      st.utf8_lower = 0x80U;
      st.utf8_upper = 0xBFU;
      if (st.utf8_len == st.utf8_expected) {
        const bool is_bom = !st.started && st.strip_leading_bom &&
                            st.utf8_len == 3U && st.utf8_buf[0] == 0xEFU &&
                            st.utf8_buf[1] == 0xBBU && st.utf8_buf[2] == 0xBFU;
        st.started = true;
        if (!is_bom) {
          out.append(reinterpret_cast<const char*>(st.utf8_buf.data()),
                     st.utf8_len);
        }
        ResetUtf8Carry(st);
      }
      ++i;
    } else {
      AppendReplacement(st, out);
      ResetUtf8Carry(st);
    }
  }
  if (is_eof && st.utf8_expected > 0U) {
    AppendReplacement(st, out);
    ResetUtf8Carry(st);
  }
}

void ProcessUtf16Unit(std::uint16_t cu, DecodeState& st, std::string& out) {
  if (st.utf16_pending_high != 0U) {
    const std::uint16_t hi = std::exchange(st.utf16_pending_high, 0U);
    if (cu >= 0xDC00U && cu <= 0xDFFFU) {
      st.started = true;
      const char32_t cp =
          0x10000U + ((static_cast<char32_t>(hi - 0xD800U) << 10U) |
                      static_cast<char32_t>(cu - 0xDC00U));
      pike::utf8::AppendCodepoint(out, cp);
      return;
    }
    AppendReplacement(st, out);
  }
  if (cu >= 0xD800U && cu <= 0xDBFFU) {
    st.utf16_pending_high = cu;
    return;
  }
  if (cu >= 0xDC00U && cu <= 0xDFFFU) {
    AppendReplacement(st, out);
    return;
  }
  const bool is_bom = !st.started && st.strip_leading_bom && cu == 0xFEFFU;
  st.started = true;
  if (!is_bom) pike::utf8::AppendCodepoint(out, static_cast<char32_t>(cu));
}

constexpr std::uint16_t CombineUtf16(std::uint8_t a, std::uint8_t b,
                                     bool be) noexcept {
  return be ? static_cast<std::uint16_t>((static_cast<std::uint16_t>(a) << 8U) |
                                         b)
            : static_cast<std::uint16_t>(a |
                                         (static_cast<std::uint16_t>(b) << 8U));
}

}  // namespace

void DecodeChunk(std::span<const std::byte> input, bool is_eof, DecodeState& st,
                 std::string& out) {
  out.clear();
  if (st.encoding == TextEncoding::kUtf8) {
    DecodeUtf8Chunk(input, is_eof, st, out);
    return;
  }
  const bool be = (st.encoding == TextEncoding::kUtf16Be);
  out.reserve(input.size() + 6U);
  std::size_t i = 0U;
  if (st.utf16_has_pending_byte && !input.empty()) {
    st.utf16_has_pending_byte = false;
    ProcessUtf16Unit(CombineUtf16(st.utf16_pending_byte, ByteAt(input, 0U), be),
                     st, out);
    i = 1U;
  }
  while (i + 1U < input.size()) {
    ProcessUtf16Unit(CombineUtf16(ByteAt(input, i), ByteAt(input, i + 1U), be),
                     st, out);
    i += 2U;
  }
  if (i < input.size()) {
    st.utf16_has_pending_byte = true;
    st.utf16_pending_byte = ByteAt(input, i);
  }
  if (is_eof) {
    if (st.utf16_pending_high != 0U) {
      st.utf16_pending_high = 0U;
      AppendReplacement(st, out);
    }
    if (st.utf16_has_pending_byte) {
      st.utf16_has_pending_byte = false;
      AppendReplacement(st, out);
    }
  }
}

namespace {

// --- UTF-8 Codepoint / Quarter-Token Measurement ---

constexpr std::uint64_t TokenQuarters(char32_t cp) noexcept {
  if (cp <= 0x7FU) return 1U;
  const bool wide =
      (cp >= 0x1100U && cp <= 0x11FFU) || (cp >= 0x2E80U && cp <= 0xA4CFU) ||
      (cp >= 0xA960U && cp <= 0xA97FU) || (cp >= 0xAC00U && cp <= 0xD7FFU) ||
      (cp >= 0xF900U && cp <= 0xFAFFU) || (cp >= 0xFE10U && cp <= 0xFE1FU) ||
      (cp >= 0xFE30U && cp <= 0xFE6FU) || (cp >= 0xFF00U && cp <= 0xFFEFU) ||
      (cp >= 0x1B000U && cp <= 0x1B2FFU) ||
      (cp >= 0x1F000U && cp <= 0x1FAFFU) || (cp >= 0x20000U && cp <= 0x3FFFFU);
  return wide ? 4U : 2U;
}

CodepointSlice SliceUtf8(std::string_view text, std::uint64_t max_cps,
                         std::uint64_t max_q) noexcept {
  std::size_t i = 0U;
  std::uint64_t count = 0U, quarters = 0U;
  while (i < text.size() && count < max_cps) {
    std::size_t next = i;
    char32_t cp = 0xFFFDU;
    if (!pike::utf8::DecodeNext(text, next, cp)) {
      next = i + 1U;
      cp = 0xFFFDU;
    }
    const std::uint64_t q = TokenQuarters(cp);
    if (quarters + q > max_q) break;
    i = next;
    ++count;
    quarters += q;
  }
  return CodepointSlice{
      .byte_len = i, .codepoints = count, .token_quarters = quarters};
}

// --- Line Counting & Reverse Tail Scan ---

constexpr std::uint64_t DecimalDigits(std::uint64_t v) noexcept {
  std::uint64_t d = 1U;
  while (v >= 10U) {
    v /= 10U;
    ++d;
  }
  return d;
}

void RecordLineEnding(LineEndings& cur, LineEndings obs) noexcept {
  if (obs == LineEndings::kNone) return;
  cur = (cur == LineEndings::kNone) ? obs
                                    : (cur == obs ? cur : LineEndings::kMixed);
}

struct LineCountCursor {
  std::uint64_t completed{0};
  bool in_line{false};
  bool prev_cr{false};

  void Advance(std::uint16_t u) noexcept {
    if (u == '\r') {
      ++completed;
      in_line = false;
      prev_cr = true;
    } else if (u == '\n') {
      if (prev_cr) {
        prev_cr = false;
      } else {
        ++completed;
        in_line = false;
      }
    } else {
      prev_cr = false;
      in_line = true;
    }
  }

  void ScanUtf8(std::string_view data) noexcept {
    if (data.empty()) return;
    if (!prev_cr && std::memchr(data.data(), '\r', data.size()) == nullptr) {
      std::size_t pos = 0U;
      while (pos < data.size()) {
        const void* nl =
            std::memchr(data.data() + pos, '\n', data.size() - pos);
        if (nl == nullptr) {
          in_line = true;
          return;
        }
        ++completed;
        in_line = false;
        pos = static_cast<std::size_t>(static_cast<const char*>(nl) -
                                       data.data()) +
              1U;
      }
      return;
    }
    for (const char ch : data) Advance(static_cast<unsigned char>(ch));
  }

  void ScanUtf16(std::span<const std::byte> data, bool be, bool& has_pend,
                 std::uint8_t& pend) noexcept {
    std::size_t pos = 0U;
    if (has_pend && !data.empty()) {
      has_pend = false;
      Advance(CombineUtf16(pend, ByteAt(data, 0U), be));
      pos = 1U;
    }
    while (pos + 2U <= data.size()) {
      Advance(CombineUtf16(ByteAt(data, pos), ByteAt(data, pos + 1U), be));
      pos += 2U;
    }
    if (pos < data.size()) {
      has_pend = true;
      pend = ByteAt(data, pos);
    }
  }
};

std::expected<std::uint64_t, ReadError> CountRemainingLines(
    ByteSourceView source, std::uint64_t file_offset,
    std::string_view unread_decoded, LineCountCursor cur, DecodeState dec,
    const StopCheck& stop) {
  cur.ScanUtf8(unread_decoded);
  std::vector<std::byte> buf(kPeekChunkBytes);
  std::uint64_t off = file_offset;
  const bool be = (dec.encoding == TextEncoding::kUtf16Be);
  for (;;) {
    if (IsStopped(stop)) return std::unexpected(Cancelled{});
    auto n = source.ReadAt(off, buf);
    if (!n.has_value()) return std::unexpected(std::move(n.error()));
    if (*n == 0U) break;
    off += *n;
    if (dec.encoding == TextEncoding::kUtf8) {
      cur.ScanUtf8({reinterpret_cast<const char*>(buf.data()), *n});
    } else {
      cur.ScanUtf16({buf.data(), *n}, be, dec.utf16_has_pending_byte,
                    dec.utf16_pending_byte);
    }
  }
  if (dec.encoding != TextEncoding::kUtf8 &&
      (dec.utf16_has_pending_byte || dec.utf16_pending_high != 0U)) {
    cur.prev_cr = false;
    cur.in_line = true;
  }
  return cur.completed + (cur.in_line ? 1U : 0U);
}

std::expected<std::uint64_t, ReadError> CountTotalLines(
    ByteSourceView source, std::span<const std::byte> peek, const TextClass& tc,
    const StopCheck& stop) {
  DecodeState dec{.encoding = tc.encoding, .strip_leading_bom = true};
  LineCountCursor cur{};
  const std::size_t bom =
      tc.has_bom ? (tc.encoding == TextEncoding::kUtf8 ? 3U : 2U) : 0U;
  const auto span =
      peek.size() >= bom ? peek.subspan(bom) : std::span<const std::byte>{};
  if (tc.encoding == TextEncoding::kUtf8) {
    cur.ScanUtf8({reinterpret_cast<const char*>(span.data()), span.size()});
  } else {
    cur.ScanUtf16(span, tc.encoding == TextEncoding::kUtf16Be,
                  dec.utf16_has_pending_byte, dec.utf16_pending_byte);
  }
  if (peek.size() < kPeekChunkBytes) {
    if (tc.encoding != TextEncoding::kUtf8 && dec.utf16_has_pending_byte) {
      cur.prev_cr = false;
      cur.in_line = true;
    }
    return cur.completed + (cur.in_line ? 1U : 0U);
  }
  return CountRemainingLines(source, peek.size(), {}, cur, dec, stop);
}

std::uint16_t ReadUnit(std::span<const std::byte> b, std::size_t pos,
                       TextEncoding enc) noexcept {
  if (enc == TextEncoding::kUtf8) return ByteAt(b, pos);
  return enc == TextEncoding::kUtf16Be ? ReadU16Be(b, pos) : ReadU16Le(b, pos);
}

struct ReverseTailWindow {
  std::uint64_t start_offset{0};
  std::uint64_t line_count{0};
  std::uint64_t reverse_bytes_scanned{0};
  std::vector<std::byte> single_chunk_cache{};
  std::uint64_t single_chunk_offset{0};
};

std::expected<ReverseTailWindow, ReadError> LocateLargeFileTail(
    ByteSourceView source, std::uint64_t file_size, const TextClass& tc,
    std::uint64_t tail_count, const StopCheck& stop) {
  const std::size_t unit = (tc.encoding == TextEncoding::kUtf8) ? 1U : 2U;
  std::uint64_t min_off = file_size > kMaxReverseScanBytes
                              ? (file_size - kMaxReverseScanBytes)
                              : 0U;
  if (unit == 2U && (min_off & 1U) != 0U) ++min_off;
  const bool trailing_odd = (unit == 2U) && ((file_size & 1U) != 0U);
  std::uint64_t cursor = trailing_odd ? (file_size - 1U) : file_size;

  std::vector<std::byte> buf(kPeekChunkBytes);
  std::size_t last_len = 0U;
  std::uint64_t chunks = 0U, lines_found = 0U;
  std::optional<std::uint64_t> first_nl_after{};
  bool next_starts_lf = false, at_eof = true;

  while (cursor > min_off) {
    const std::uint64_t step =
        std::min<std::uint64_t>(kPeekChunkBytes, cursor - min_off);
    const std::uint64_t len = (unit == 2U) ? (step & ~std::uint64_t{1}) : step;
    if (len == 0U) break;
    const std::uint64_t start = cursor - len;
    auto n = ReadFullChunk(source, start, {buf.data(), len}, stop);
    if (!n.has_value()) return std::unexpected(std::move(n.error()));
    if (*n == 0U) break;
    ++chunks;
    last_len = *n;

    const std::span<const std::byte> chunk{buf.data(), *n};
    std::size_t idx = chunk.size() - (chunk.size() % unit);
    if (idx > 0U && at_eof) {
      at_eof = false;
      if (!trailing_odd) {
        const std::uint16_t last = ReadUnit(chunk, idx - unit, tc.encoding);
        if (last == '\n') {
          idx -= unit;
          if (idx >= unit && ReadUnit(chunk, idx - unit, tc.encoding) == '\r') {
            idx -= unit;
          }
        } else if (last == '\r') {
          idx -= unit;
        }
      }
    }
    while (idx >= unit) {
      idx -= unit;
      const std::uint16_t u = ReadUnit(chunk, idx, tc.encoding);
      const bool is_nl =
          (u == '\n') ||
          (u == '\r' && !(idx + unit == chunk.size() && next_starts_lf));
      if (!is_nl) continue;
      const std::uint64_t term_end = start + idx + unit;
      if (u == '\n' && idx >= unit &&
          ReadUnit(chunk, idx - unit, tc.encoding) == '\r') {
        idx -= unit;
      }
      ++lines_found;
      first_nl_after = term_end;
      if (lines_found == tail_count) {
        ReverseTailWindow win{
            .start_offset = term_end,
            .line_count = lines_found,
            .reverse_bytes_scanned = file_size - start,
        };
        if (chunks == 1U && start + *n == file_size) {
          buf.resize(*n);
          win.single_chunk_cache = std::move(buf);
          win.single_chunk_offset = start;
        }
        return win;
      }
    }
    if (chunk.size() >= unit) {
      next_starts_lf = (ReadUnit(chunk, 0U, tc.encoding) == '\n');
    }
    cursor = start;
  }

  const std::uint64_t scanned = file_size - cursor;
  if (cursor == 0U) {
    return ReverseTailWindow{0U, lines_found + 1U, scanned, {}, 0U};
  }
  if (first_nl_after.has_value()) {
    return ReverseTailWindow{*first_nl_after, lines_found, scanned, {}, 0U};
  }
  std::uint64_t start_off = cursor;
  if (tc.encoding == TextEncoding::kUtf8) {
    std::size_t skip = 0U;
    while (skip < 3U && skip < last_len &&
           pike::utf8::IsContinuationByte(ByteAt(buf, skip))) {
      ++skip;
    }
    start_off += skip;
  }
  return ReverseTailWindow{start_off, 1U, scanned, {}, 0U};
}

// --- Core Text Projection State Machine ---

struct ProjectionState {
  const ReadBudget& budget;
  TextProjection proj{};
  PageHasher hasher{};
  DecodeState decode{};

  std::uint64_t start_line{1};
  std::uint64_t current_line{1};
  std::uint64_t completed_lines{0};
  std::optional<std::int64_t> tail_cursor_start{};
  std::uint64_t used_q{0};
  std::uint64_t max_q{0};
  bool soft_cap_active{false};
  std::string line_buf{};
  std::uint64_t line_cps{0};
  std::uint64_t line_q{0};
  bool line_overflowed{false};
  bool line_soft_truncated{false};
  bool in_line{false};
  bool pending_cr{false};
  bool stop_scanning{false};
  bool need_more_check{false};
  bool stopped_mid_line{false};

  std::int64_t CursorOffset() const noexcept {
    return tail_cursor_start.has_value()
               ? (*tail_cursor_start +
                  static_cast<std::int64_t>(current_line - 1U))
               : static_cast<std::int64_t>(current_line);
  }

  std::uint64_t PrefixChars() const noexcept {
    return proj.line_numbers_omitted ? 0U : (DecimalDigits(current_line) + 1U);
  }
  std::uint64_t PrefixQuarters() const noexcept {
    return proj.line_numbers_omitted ? 0U : (DecimalDigits(current_line) + 2U);
  }

  std::pair<std::uint64_t, std::uint64_t> PayloadRoom() const noexcept {
    const std::uint64_t pc = PrefixChars(), pq = PrefixQuarters();
    if (proj.budget_used.lines == 0U) {
      return {budget.max_chars > pc ? (budget.max_chars - pc) : 1U,
              max_q > pq ? std::max<std::uint64_t>(4U, max_q - pq) : 4U};
    }
    const std::uint64_t uc = proj.budget_used.chars + pc;
    const std::uint64_t uq = used_q + pq;
    return {budget.max_chars > uc ? (budget.max_chars - uc) : 0U,
            max_q > uq ? (max_q - uq) : 0U};
  }

  void AppendSegment(std::string_view seg) {
    if (seg.empty()) return;
    in_line = true;
    if (current_line < start_line || line_overflowed || line_soft_truncated) {
      return;
    }
    std::string_view eff = seg;
    bool hit_soft = false;
    if (soft_cap_active) {
      const std::uint64_t room = budget.per_line_soft_cap > line_cps
                                     ? (budget.per_line_soft_cap - line_cps)
                                     : 0U;
      const CodepointSlice capped = SliceUtf8(seg, room, UINT64_MAX);
      if (capped.byte_len < seg.size()) {
        eff = seg.substr(0U, capped.byte_len);
        hit_soft = true;
      }
    }
    const auto [ac, aq] = PayloadRoom();
    const CodepointSlice m = MeasureUtf8Segment(eff);
    if (line_cps + m.codepoints <= ac && line_q + m.token_quarters <= aq) {
      line_buf.append(eff);
      line_cps += m.codepoints;
      line_q += m.token_quarters;
      if (hit_soft) line_soft_truncated = true;
      return;
    }
    const std::uint64_t cr = ac > line_cps ? (ac - line_cps) : 0U;
    const std::uint64_t qr = aq > line_q ? (aq - line_q) : 0U;
    const CodepointSlice sl = SliceUtf8(eff, cr, qr);
    line_buf.append(eff.substr(0U, sl.byte_len));
    line_cps += sl.codepoints;
    line_q += sl.token_quarters;
    line_overflowed = true;
  }

  void CommitLine(std::string_view payload, std::uint64_t cps,
                  std::uint64_t quarters, std::uint64_t soft_kept = 0U) {
    const auto off = static_cast<std::uint32_t>(proj.page.arena.size());
    proj.page.arena.append(payload);
    hasher.Update(payload);
    hasher.UpdateByte(0U);
    proj.page.lines.push_back(LineSlice{
        .line_number = proj.line_numbers_omitted
                           ? 0
                           : static_cast<std::int64_t>(current_line),
        .byte_offset = off,
        .byte_len = static_cast<std::uint32_t>(payload.size()),
        .soft_truncated_kept_chars = soft_kept,
    });
    ++proj.budget_used.lines;
    proj.budget_used.chars += PrefixChars() + cps;
    used_q += PrefixQuarters() + quarters;
    proj.budget_used.est_tokens = (used_q + 3U) / 4U;
  }

  void HandleOverflow(bool mid_line) {
    proj.has_more = true;
    stop_scanning = true;
    stopped_mid_line = mid_line;
    if (proj.budget_used.lines >= 1U) {
      proj.stop = BudgetExhausted{.next = ReadCursor{.offset = CursorOffset()}};
      return;
    }
    const auto [ac, aq] = PayloadRoom();
    const CodepointSlice sl = SliceUtf8(line_buf, ac, aq);
    CommitLine(std::string_view{line_buf}.substr(0U, sl.byte_len),
               sl.codepoints, sl.token_quarters, sl.codepoints);
    proj.stop = LineTruncated{};
  }

  void ResetLine() noexcept {
    line_buf.clear();
    line_cps = 0U;
    line_q = 0U;
    line_overflowed = false;
    line_soft_truncated = false;
    in_line = false;
  }

  void FlushLine(LineEndings ending) {
    RecordLineEnding(proj.line_endings, ending);
    if (current_line < start_line) {
      ++completed_lines;
      ++current_line;
      in_line = false;
      return;
    }
    const std::uint64_t lq = line_q == 0U ? 1U : line_q;
    if (line_overflowed ||
        proj.budget_used.chars + PrefixChars() + line_cps > budget.max_chars ||
        used_q + PrefixQuarters() + lq > max_q) {
      HandleOverflow(false);
      ++completed_lines;
      ResetLine();
      return;
    }
    CommitLine(line_buf, line_cps, lq, line_soft_truncated ? line_cps : 0U);
    ResetLine();
    ++completed_lines;
    ++current_line;
    if (proj.budget_used.lines >= budget.max_lines) need_more_check = true;
  }

  std::size_t ProcessChunk(std::string_view chunk) {
    std::size_t pos = 0U;
    if (pending_cr) {
      pending_cr = false;
      if (!chunk.empty() && chunk[0] == '\n') {
        pos = 1U;
        FlushLine(LineEndings::kCrLf);
      } else {
        FlushLine(LineEndings::kCr);
      }
      if (stop_scanning) return pos;
    }
    while (pos < chunk.size() && !stop_scanning) {
      if (need_more_check) {
        proj.has_more = true;
        proj.stop =
            LineLimitReached{.next = ReadCursor{.offset = CursorOffset()}};
        stop_scanning = true;
        return pos;
      }
      const std::size_t sep = chunk.find_first_of("\r\n", pos);
      const std::size_t seg_end =
          (sep == std::string_view::npos) ? chunk.size() : sep;
      AppendSegment(chunk.substr(pos, seg_end - pos));
      if (line_overflowed && current_line >= start_line) {
        HandleOverflow(true);
        return seg_end;
      }
      if (sep == std::string_view::npos) return chunk.size();
      pos = sep + 1U;
      if (chunk[sep] == '\n') {
        FlushLine(LineEndings::kLf);
      } else if (pos < chunk.size()) {
        if (chunk[pos] == '\n') {
          ++pos;
          FlushLine(LineEndings::kCrLf);
        } else {
          FlushLine(LineEndings::kCr);
        }
      } else {
        pending_cr = true;
      }
    }
    return pos;
  }

  void FinalizeEof(std::string& decoded_chunk, std::size_t& stop_pos) {
    if (stop_scanning) return;
    DecodeChunk({}, true, decode, decoded_chunk);
    if (!decoded_chunk.empty()) stop_pos = ProcessChunk(decoded_chunk);
    if (!stop_scanning && pending_cr) {
      pending_cr = false;
      FlushLine(LineEndings::kCr);
    }
    if (!stop_scanning && in_line) FlushLine(LineEndings::kNone);
  }
};

// Shared chunk streaming loop used by both forward reads and large-file tails.
std::expected<std::size_t, ReadError> StreamFromSource(
    ByteSourceView source, std::uint64_t& file_offset, std::uint64_t end_limit,
    bool track_bytes_scanned, ProjectionState& st, std::string& decoded_chunk,
    const StopCheck& stop) {
  std::vector<std::byte> buf(kPeekChunkBytes);
  std::size_t stop_pos = 0U;
  while (!st.stop_scanning && file_offset < end_limit) {
    if (st.need_more_check) {
      if (IsStopped(stop)) return std::unexpected(Cancelled{});
      std::byte probe{};
      auto more = source.ReadAt(file_offset, std::span<std::byte>{&probe, 1U});
      if (!more.has_value()) return std::unexpected(std::move(more.error()));
      if (*more > 0U) {
        st.proj.has_more = true;
        st.proj.stop =
            LineLimitReached{.next = ReadCursor{.offset = st.CursorOffset()}};
        st.stop_scanning = true;
      }
      break;
    }
    if (IsStopped(stop)) return std::unexpected(Cancelled{});
    auto n = source.ReadAt(file_offset, buf);
    if (!n.has_value()) return std::unexpected(std::move(n.error()));
    if (*n == 0U) break;
    file_offset += *n;
    if (track_bytes_scanned) st.proj.bytes_scanned = file_offset;
    DecodeChunk({buf.data(), *n}, false, st.decode, decoded_chunk);
    stop_pos = st.ProcessChunk(decoded_chunk);
  }
  st.FinalizeEof(decoded_chunk, stop_pos);
  return stop_pos;
}

std::expected<TextProjection, ReadError> ProjectLargeFileTail(
    ByteSourceView source, const FileIdentity& id, const TextClass& tc,
    const ReadRequest& req, const ReadBudget& budget, std::uint64_t tail_count,
    std::optional<std::uint64_t> known_total, const StopCheck& stop) {
  auto tail = LocateLargeFileTail(source, id.size, tc, tail_count, stop);
  if (!tail.has_value()) return std::unexpected(std::move(tail.error()));

  ProjectionState st{
      .budget = budget,
      .tail_cursor_start = -static_cast<std::int64_t>(tail->line_count),
      .max_q = budget.max_est_tokens * 4U,
      .soft_cap_active = budget.per_line_soft_cap > 0U,
  };
  st.proj.encoding = tc.encoding;
  st.proj.has_bom = tc.has_bom;
  st.proj.line_numbers_omitted = true;
  st.proj.requested_offset = req.offset;
  st.proj.bytes_scanned = tail->reverse_bytes_scanned;
  st.decode = {.encoding = tc.encoding,
               .strip_leading_bom = (tail->start_offset == 0U)};

  std::string decoded;
  std::size_t stop_pos = 0U;
  if (!tail->single_chunk_cache.empty() &&
      tail->start_offset >= tail->single_chunk_offset) {
    const auto rel = static_cast<std::size_t>(tail->start_offset -
                                              tail->single_chunk_offset);
    DecodeChunk(
        std::span<const std::byte>{tail->single_chunk_cache}.subspan(rel), true,
        st.decode, decoded);
    stop_pos = st.ProcessChunk(decoded);
    if (!st.stop_scanning && st.pending_cr) {
      st.pending_cr = false;
      st.FlushLine(LineEndings::kCr);
    }
    if (!st.stop_scanning && st.in_line) st.FlushLine(LineEndings::kNone);
  } else {
    std::uint64_t off = tail->start_offset;
    auto res = StreamFromSource(source, off, id.size, false, st, decoded, stop);
    if (!res.has_value()) return std::unexpected(std::move(res.error()));
    stop_pos = *res;
  }
  (void)stop_pos;

  st.proj.lossy = st.decode.lossy;
  st.proj.page_hash = st.hasher.Finalize();
  st.proj.total_lines = known_total;
  if (!st.stop_scanning) {
    st.proj.has_more = false;
    st.proj.stop = EndOfFile{};
  }
  return std::move(st.proj);
}

std::expected<TextProjection, ReadError> RunForwardProjection(
    ByteSourceView source, const FileIdentity& id,
    std::span<const std::byte> peek, const TextClass& tc,
    std::uint64_t start_line, std::int64_t req_offset, const ReadBudget& budget,
    std::optional<std::uint64_t> known_total, const StopCheck& stop) {
  ProjectionState st{
      .budget = budget,
      .start_line = start_line,
      .max_q = budget.max_est_tokens * 4U,
      .soft_cap_active = budget.per_line_soft_cap > 0U,
  };
  st.proj.encoding = tc.encoding;
  st.proj.has_bom = tc.has_bom;
  st.proj.requested_offset = req_offset;
  st.decode = {.encoding = tc.encoding, .strip_leading_bom = true};

  std::string decoded;
  const bool initial_eof = (peek.size() < kPeekChunkBytes);
  DecodeChunk(peek, initial_eof, st.decode, decoded);
  st.proj.bytes_scanned = peek.size();
  std::size_t stop_pos = st.ProcessChunk(decoded);
  std::uint64_t file_offset = peek.size();

  if (initial_eof) {
    st.FinalizeEof(decoded, stop_pos);
  } else {
    auto res = StreamFromSource(source, file_offset, UINT64_MAX, true, st,
                                decoded, stop);
    if (!res.has_value()) return std::unexpected(std::move(res.error()));
    if (file_offset > peek.size() || !st.stop_scanning) stop_pos = *res;
  }

  st.proj.lossy = st.decode.lossy;
  st.proj.page_hash = st.hasher.Finalize();

  if (!st.stop_scanning) {
    st.proj.total_lines = st.completed_lines;
    st.proj.has_more = false;
    if (st.completed_lines == 0U) {
      st.proj.stop = EmptyFile{};
      if (req_offset > 1) st.proj.past_eof = PastEofKind::kAtEof;
    } else {
      st.proj.stop = EndOfFile{};
    }
    return std::move(st.proj);
  }

  if (known_total.has_value()) {
    st.proj.total_lines = known_total;
  } else if (id.size <= kSmallFileLineCountThreshold) {
    const std::string_view unread =
        stop_pos <= decoded.size() ? std::string_view{decoded}.substr(stop_pos)
                                   : std::string_view{};
    auto total = CountRemainingLines(
        source, file_offset, unread,
        LineCountCursor{st.completed_lines, st.stopped_mid_line, st.pending_cr},
        st.decode, stop);
    if (!total.has_value()) return std::unexpected(std::move(total.error()));
    st.proj.total_lines = *total;
  }
  return std::move(st.proj);
}

TextProjection MakeEmptyProjection(TextEncoding enc, std::int64_t req_offset,
                                   bool has_bom = false,
                                   std::uint64_t scanned = 0U) noexcept {
  PageHasher hasher;
  return TextProjection{
      .encoding = enc,
      .has_bom = has_bom,
      .past_eof = req_offset > 1 ? PastEofKind::kAtEof : PastEofKind::kNone,
      .requested_offset = req_offset,
      .total_lines = std::uint64_t{0},
      .bytes_scanned = scanned,
      .page_hash = hasher.Finalize(),
      .stop = EmptyFile{},
  };
}

}  // namespace

std::string SanitizeUtf8(std::string_view raw) {
  if (raw.empty()) return {};
  DecodeState st{.encoding = TextEncoding::kUtf8, .strip_leading_bom = false};
  std::string out;
  DecodeChunk({reinterpret_cast<const std::byte*>(raw.data()), raw.size()},
              true, st, out);
  return out;
}

CodepointSlice MeasureUtf8Segment(std::string_view text) noexcept {
  return SliceUtf8(text, UINT64_MAX, UINT64_MAX);
}

CodepointSlice SkipUtf8Codepoints(std::string_view text,
                                  std::uint64_t max_codepoints) noexcept {
  return SliceUtf8(text, max_codepoints, UINT64_MAX);
}

CodepointSlice SliceUtf8ToBudget(std::string_view text, std::uint64_t max_chars,
                                 std::uint64_t max_token_quarters) noexcept {
  return SliceUtf8(text, max_chars, max_token_quarters);
}

std::expected<TextProjection, ReadError> ProjectText(
    ByteSourceView source, const FileIdentity& initial_identity,
    std::span<const std::byte> initial_peek, const TextClass& text_class,
    const ReadRequest& raw_request, const ReadBudget& budget,
    const StopCheck& stop) {
  if (IsStopped(stop)) return std::unexpected(Cancelled{});
  if (budget.max_lines == 0U || budget.max_chars == 0U) {
    return std::unexpected(
        InvalidArgument{.detail = "read budget limits must be >= 1"});
  }
  const ReadRequest req = NormalizeReadRequest(raw_request);
  if (initial_peek.empty()) {
    return MakeEmptyProjection(text_class.encoding, req.offset);
  }

  std::uint64_t start_line = 1U;
  std::optional<std::uint64_t> known_total{};
  if (req.offset < 0) {
    const std::uint64_t tail_count =
        std::uint64_t{0} - static_cast<std::uint64_t>(req.offset);
    if (initial_identity.size > kSmallFileLineCountThreshold) {
      return ProjectLargeFileTail(source, initial_identity, text_class, req,
                                  budget, tail_count, std::nullopt, stop);
    }
    auto total = CountTotalLines(source, initial_peek, text_class, stop);
    if (!total.has_value()) return std::unexpected(std::move(total.error()));
    if (*total == 0U) {
      return MakeEmptyProjection(text_class.encoding, req.offset,
                                 text_class.has_bom, initial_peek.size());
    }
    known_total = *total;
    start_line = (tail_count >= *total) ? 1U : (*total - tail_count + 1U);
  } else {
    start_line = static_cast<std::uint64_t>(req.offset);
  }

  auto result =
      RunForwardProjection(source, initial_identity, initial_peek, text_class,
                           start_line, req.offset, budget, known_total, stop);
  if (!result.has_value()) return result;

  if (result->page.lines.empty() && result->total_lines.has_value() &&
      *result->total_lines > 0U && req.offset > 0 &&
      start_line > *result->total_lines) {
    const std::uint64_t total = *result->total_lines;
    if (start_line == total + 1U) {
      result->past_eof = PastEofKind::kAtEof;
      return result;
    }
    const std::uint64_t eff_tail = std::min(
        std::min<std::uint64_t>(budget.max_lines, kPastEofTailLines), total);
    ReadBudget tail_budget = budget;
    tail_budget.max_lines = eff_tail;
    auto fb =
        (initial_identity.size > kSmallFileLineCountThreshold)
            ? ProjectLargeFileTail(source, initial_identity, text_class, req,
                                   tail_budget, eff_tail, total, stop)
            : RunForwardProjection(source, initial_identity, initial_peek,
                                   text_class, total - eff_tail + 1U,
                                   req.offset, tail_budget, total, stop);
    if (!fb.has_value()) return fb;
    fb->past_eof = PastEofKind::kTailFallback;
    fb->requested_offset = req.offset;
    fb->total_lines = total;
    return fb;
  }
  return result;
}

}  // namespace pike::tools::read_kernel
