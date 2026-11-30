#include "ReadTextProject.hpp"

#include "ReadDecode.hpp"
#include "ReadHash.hpp"

#include <algorithm>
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

constexpr std::uint64_t DecimalDigits(std::uint64_t value) noexcept {
  std::uint64_t digits = 1U;
  while (value >= 10U) {
    value /= 10U;
    ++digits;
  }
  return digits;
}

void RecordLineEnding(LineEndings& current, LineEndings observed) noexcept {
  if (observed == LineEndings::kNone) {
    return;
  }
  if (current == LineEndings::kNone) {
    current = observed;
  } else if (current != observed) {
    current = LineEndings::kMixed;
  }
}

struct LineCountCursor {
  std::uint64_t completed_lines{0};
  bool in_line{false};
  bool prev_cr{false};
};

void AdvanceLineCountUnit(std::uint16_t unit,
                          LineCountCursor& cursor) noexcept {
  if (unit == '\r') {
    ++cursor.completed_lines;
    cursor.in_line = false;
    cursor.prev_cr = true;
  } else if (unit == '\n') {
    if (cursor.prev_cr) {
      cursor.prev_cr = false;
    } else {
      ++cursor.completed_lines;
      cursor.in_line = false;
    }
  } else {
    cursor.prev_cr = false;
    cursor.in_line = true;
  }
}

void ScanLineCountBuffer(std::string_view data,
                         LineCountCursor& cursor) noexcept {
  if (data.empty()) {
    return;
  }
  // Fast path when no CR is pending or present: scan LF with std::memchr.
  if (!cursor.prev_cr &&
      std::memchr(data.data(), '\r', data.size()) == nullptr) {
    std::size_t pos = 0;
    while (pos < data.size()) {
      const void* nl = std::memchr(data.data() + pos, '\n', data.size() - pos);
      if (nl == nullptr) {
        cursor.in_line = true;
        return;
      }
      ++cursor.completed_lines;
      cursor.in_line = false;
      pos =
          static_cast<std::size_t>(static_cast<const char*>(nl) - data.data()) +
          1U;
    }
    return;
  }

  for (const char ch : data) {
    AdvanceLineCountUnit(static_cast<unsigned char>(ch), cursor);
  }
}

void ScanUtf16LineCountBuffer(std::span<const std::byte> data,
                              TextEncoding encoding, bool& has_pending_byte,
                              std::uint8_t& pending_byte,
                              LineCountCursor& cursor) noexcept {
  auto make_unit = [encoding](std::uint8_t b0,
                              std::uint8_t b1) noexcept -> std::uint16_t {
    if (encoding == TextEncoding::kUtf16Be) {
      return static_cast<std::uint16_t>((static_cast<std::uint16_t>(b0) << 8U) |
                                        b1);
    }
    return static_cast<std::uint16_t>(b0 |
                                      (static_cast<std::uint16_t>(b1) << 8U));
  };

  std::size_t pos = 0U;
  if (has_pending_byte && !data.empty()) {
    const auto b1 = std::to_integer<std::uint8_t>(data[0]);
    has_pending_byte = false;
    AdvanceLineCountUnit(make_unit(pending_byte, b1), cursor);
    pos = 1U;
  }
  while (pos + 2U <= data.size()) {
    const auto b0 = std::to_integer<std::uint8_t>(data[pos]);
    const auto b1 = std::to_integer<std::uint8_t>(data[pos + 1U]);
    AdvanceLineCountUnit(make_unit(b0, b1), cursor);
    pos += 2U;
  }
  if (pos < data.size()) {
    has_pending_byte = true;
    pending_byte = std::to_integer<std::uint8_t>(data[pos]);
  }
}

std::expected<std::uint64_t, ReadError> CountRemainingLinesToEof(
    ByteSourceView source, std::uint64_t file_offset,
    std::string_view unread_decoded, LineCountCursor cursor,
    DecodeState decode_state, const StopCheck& stop) {
  ScanLineCountBuffer(unread_decoded, cursor);
  std::vector<std::byte> buf(kPeekChunkBytes);
  std::uint64_t offset = file_offset;
  for (;;) {
    if (IsStopped(stop)) {
      return std::unexpected(Cancelled{});
    }
    auto n = source.ReadAt(offset, buf);
    if (!n.has_value()) {
      return std::unexpected(std::move(n.error()));
    }
    if (*n == 0U) {
      break;
    }
    offset += *n;
    if (decode_state.encoding == TextEncoding::kUtf8) {
      const std::string_view view{reinterpret_cast<const char*>(buf.data()),
                                  *n};
      ScanLineCountBuffer(view, cursor);
    } else {
      ScanUtf16LineCountBuffer(std::span<const std::byte>{buf.data(), *n},
                               decode_state.encoding,
                               decode_state.utf16_has_pending_byte,
                               decode_state.utf16_pending_byte, cursor);
    }
  }
  if (decode_state.encoding != TextEncoding::kUtf8 &&
      (decode_state.utf16_has_pending_byte ||
       decode_state.utf16_pending_high_surrogate != 0U)) {
    cursor.prev_cr = false;
    cursor.in_line = true;
  }
  return cursor.completed_lines + (cursor.in_line ? 1U : 0U);
}

std::expected<bool, ReadError> PeekHasMoreBytes(ByteSourceView source,
                                                std::uint64_t file_offset,
                                                const StopCheck& stop) {
  if (IsStopped(stop)) {
    return std::unexpected(Cancelled{});
  }
  std::byte probe{};
  auto n = source.ReadAt(file_offset, std::span<std::byte>{&probe, 1U});
  if (!n.has_value()) {
    return std::unexpected(std::move(n.error()));
  }
  return *n > 0U;
}

struct ProjectionState {
  const ReadBudget& budget;
  TextProjection proj{};
  PageHasher hasher{};
  DecodeState decode{};

  std::uint64_t start_line{1};
  std::uint64_t current_line{1};
  std::uint64_t completed_lines{0};
  // Present only on >4 MiB reverse-scan tail reads so continuation cursors
  // remain valid negative offsets while rendered line numbers are omitted.
  std::optional<std::int64_t> tail_cursor_start{};
  std::uint64_t used_token_quarters{0};
  std::uint64_t max_token_quarters{0};
  bool soft_cap_active{false};
  std::string line_buf{};
  std::uint64_t line_buf_codepoints{0};
  std::uint64_t line_buf_token_quarters{0};
  bool line_buf_overflowed{false};
  bool line_soft_truncated{false};
  bool in_current_line{false};
  bool pending_cr{false};
  bool stop_scanning{false};
  bool need_more_check{false};
  bool stopped_mid_line{false};

  [[nodiscard]] std::int64_t CurrentCursorOffset() const noexcept {
    if (tail_cursor_start.has_value()) {
      return *tail_cursor_start + static_cast<std::int64_t>(current_line - 1U);
    }
    return static_cast<std::int64_t>(current_line);
  }

  [[nodiscard]] std::int64_t CurrentRenderedLineNumber() const noexcept {
    if (proj.line_numbers_omitted) {
      return 0;
    }
    return static_cast<std::int64_t>(current_line);
  }

  // Account for the rendered "{line}→" prefix using the same codepoint and
  // quarter-token weights as ReadDecode (ASCII digits = 1, '→' U+2192 = 2).
  [[nodiscard]] std::uint64_t CurrentLinePrefixChars() const noexcept {
    if (proj.line_numbers_omitted) {
      return 0U;
    }
    return DecimalDigits(current_line) + 1U;
  }

  [[nodiscard]] std::uint64_t CurrentLinePrefixQuarters() const noexcept {
    if (proj.line_numbers_omitted) {
      return 0U;
    }
    return DecimalDigits(current_line) + 2U;
  }

  [[nodiscard]] std::pair<std::uint64_t, std::uint64_t>
  CurrentLineAvailablePayloadRoom() const noexcept {
    const std::uint64_t prefix_chars = CurrentLinePrefixChars();
    const std::uint64_t prefix_quarters = CurrentLinePrefixQuarters();
    if (proj.budget_used.lines == 0U) {
      // Guarantee forward progress on the first line even under tiny budgets.
      const std::uint64_t chars = budget.max_chars > prefix_chars
                                      ? (budget.max_chars - prefix_chars)
                                      : 1U;
      const std::uint64_t quarters =
          max_token_quarters > prefix_quarters
              ? std::max<std::uint64_t>(4U,
                                        max_token_quarters - prefix_quarters)
              : 4U;
      return {chars, quarters};
    }
    const std::uint64_t used_chars = proj.budget_used.chars + prefix_chars;
    const std::uint64_t used_q = used_token_quarters + prefix_quarters;
    return {
        budget.max_chars > used_chars ? (budget.max_chars - used_chars) : 0U,
        max_token_quarters > used_q ? (max_token_quarters - used_q) : 0U,
    };
  }

  void AppendToCurrentLine(std::string_view seg) {
    if (seg.empty()) {
      return;
    }
    in_current_line = true;
    if (current_line < start_line) {
      return;
    }
    if (line_buf_overflowed || line_soft_truncated) {
      return;
    }

    std::string_view effective = seg;
    bool hit_soft_cap = false;
    if (soft_cap_active) {
      const std::uint64_t soft_room =
          budget.per_line_soft_cap > line_buf_codepoints
              ? (budget.per_line_soft_cap - line_buf_codepoints)
              : 0U;
      const CodepointSlice capped = SkipUtf8Codepoints(seg, soft_room);
      if (capped.byte_len < seg.size()) {
        effective = seg.substr(0U, capped.byte_len);
        hit_soft_cap = true;
      }
    }

    const auto [avail_chars, avail_quarters] =
        CurrentLineAvailablePayloadRoom();

    const CodepointSlice seg_measure = MeasureUtf8Segment(effective);
    if (line_buf_codepoints + seg_measure.codepoints <= avail_chars &&
        line_buf_token_quarters + seg_measure.token_quarters <=
            avail_quarters) {
      line_buf.append(effective);
      line_buf_codepoints += seg_measure.codepoints;
      line_buf_token_quarters += seg_measure.token_quarters;
      if (hit_soft_cap) {
        line_soft_truncated = true;
      }
      return;
    }

    const std::uint64_t char_room = avail_chars > line_buf_codepoints
                                        ? (avail_chars - line_buf_codepoints)
                                        : 0U;
    const std::uint64_t quarter_room =
        avail_quarters > line_buf_token_quarters
            ? (avail_quarters - line_buf_token_quarters)
            : 0U;
    const CodepointSlice slice =
        SliceUtf8ToBudget(effective, char_room, quarter_room);
    line_buf.append(effective.substr(0U, slice.byte_len));
    line_buf_codepoints += slice.codepoints;
    line_buf_token_quarters += slice.token_quarters;
    line_buf_overflowed = true;
  }

  void CommitLineSlice(std::string_view payload, std::uint64_t codepoints,
                       std::uint64_t token_quarters,
                       std::uint64_t soft_truncated_kept_chars = 0U) {
    const auto offset = static_cast<std::uint32_t>(proj.page.arena.size());
    proj.page.arena.append(payload);
    hasher.Update(payload);
    hasher.UpdateByte(0U);
    proj.page.lines.push_back(LineSlice{
        .line_number = CurrentRenderedLineNumber(),
        .byte_offset = offset,
        .byte_len = static_cast<std::uint32_t>(payload.size()),
        .soft_truncated_kept_chars = soft_truncated_kept_chars,
    });
    ++proj.budget_used.lines;
    proj.budget_used.chars += CurrentLinePrefixChars() + codepoints;
    used_token_quarters += CurrentLinePrefixQuarters() + token_quarters;
    proj.budget_used.est_tokens = (used_token_quarters + 3U) / 4U;
  }

  void HandleOverflowedLine(bool mid_line) {
    proj.has_more = true;
    stop_scanning = true;
    stopped_mid_line = mid_line;
    if (proj.budget_used.lines >= 1U) {
      proj.stop = BudgetExhausted{
          .next = ReadCursor{.offset = CurrentCursorOffset()},
      };
      return;
    }
    const auto [avail_chars, avail_quarters] =
        CurrentLineAvailablePayloadRoom();
    const CodepointSlice slice =
        SliceUtf8ToBudget(line_buf, avail_chars, avail_quarters);
    CommitLineSlice(std::string_view{line_buf}.substr(0U, slice.byte_len),
                    slice.codepoints, slice.token_quarters, slice.codepoints);
    proj.stop = LineTruncated{};
  }

  void FlushCompletedLine(LineEndings ending) {
    RecordLineEnding(proj.line_endings, ending);
    if (current_line < start_line) {
      ++completed_lines;
      ++current_line;
      in_current_line = false;
      return;
    }

    const std::uint64_t line_cps = line_buf_codepoints;
    const std::uint64_t line_quarters =
        line_buf_token_quarters == 0U ? 1U : line_buf_token_quarters;
    const std::uint64_t total_line_chars = CurrentLinePrefixChars() + line_cps;
    const std::uint64_t total_line_quarters =
        CurrentLinePrefixQuarters() + line_quarters;

    if (line_buf_overflowed ||
        proj.budget_used.chars + total_line_chars > budget.max_chars ||
        used_token_quarters + total_line_quarters > max_token_quarters) {
      HandleOverflowedLine(/*mid_line=*/false);
      // This line's terminator was already consumed when flushing.
      ++completed_lines;
      in_current_line = false;
      line_buf.clear();
      line_buf_codepoints = 0;
      line_buf_token_quarters = 0;
      line_buf_overflowed = false;
      line_soft_truncated = false;
      return;
    }

    const std::uint64_t kept = line_soft_truncated ? line_cps : 0U;
    CommitLineSlice(line_buf, line_cps, line_quarters, kept);
    line_buf.clear();
    line_buf_codepoints = 0;
    line_buf_token_quarters = 0;
    line_buf_overflowed = false;
    line_soft_truncated = false;
    ++completed_lines;
    ++current_line;
    in_current_line = false;

    if (proj.budget_used.lines >= budget.max_lines) {
      need_more_check = true;
    }
  }

  // Returns the byte position inside `chunk` where scanning stopped.
  std::size_t ProcessDecodedChunk(std::string_view chunk) {
    std::size_t pos = 0;
    if (pending_cr) {
      pending_cr = false;
      if (!chunk.empty() && chunk[0] == '\n') {
        pos = 1U;
        FlushCompletedLine(LineEndings::kCrLf);
      } else {
        FlushCompletedLine(LineEndings::kCr);
      }
      if (stop_scanning) {
        return pos;
      }
    }

    while (pos < chunk.size() && !stop_scanning) {
      if (need_more_check) {
        proj.has_more = true;
        proj.stop = LineLimitReached{
            .next = ReadCursor{.offset = CurrentCursorOffset()},
        };
        stop_scanning = true;
        return pos;
      }

      const std::size_t sep = chunk.find_first_of("\r\n", pos);
      const std::size_t seg_end =
          (sep == std::string_view::npos) ? chunk.size() : sep;
      AppendToCurrentLine(chunk.substr(pos, seg_end - pos));

      if (line_buf_overflowed && current_line >= start_line) {
        HandleOverflowedLine(/*mid_line=*/true);
        return seg_end;
      }

      if (sep == std::string_view::npos) {
        return chunk.size();
      }

      if (chunk[sep] == '\n') {
        pos = sep + 1U;
        FlushCompletedLine(LineEndings::kLf);
      } else {
        pos = sep + 1U;
        if (pos < chunk.size()) {
          if (chunk[pos] == '\n') {
            ++pos;
            FlushCompletedLine(LineEndings::kCrLf);
          } else {
            FlushCompletedLine(LineEndings::kCr);
          }
        } else {
          pending_cr = true;
        }
      }
    }
    return pos;
  }
};

std::uint16_t ReadCodeUnit(std::span<const std::byte> bytes,
                           std::size_t byte_pos,
                           TextEncoding encoding) noexcept {
  const auto b0 = std::to_integer<std::uint8_t>(bytes[byte_pos]);
  if (encoding == TextEncoding::kUtf8) {
    return b0;
  }
  const auto b1 = std::to_integer<std::uint8_t>(bytes[byte_pos + 1U]);
  if (encoding == TextEncoding::kUtf16Be) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(b0) << 8U) |
                                      b1);
  }
  return static_cast<std::uint16_t>(b0 |
                                    (static_cast<std::uint16_t>(b1) << 8U));
}

std::expected<std::size_t, ReadError> ReadFullChunk(ByteSourceView source,
                                                    std::uint64_t offset,
                                                    std::span<std::byte> buf,
                                                    const StopCheck& stop) {
  std::size_t filled = 0;
  while (filled < buf.size()) {
    if (IsStopped(stop)) {
      return std::unexpected(Cancelled{});
    }
    auto n = source.ReadAt(offset + filled, buf.subspan(filled));
    if (!n.has_value()) {
      return std::unexpected(std::move(n.error()));
    }
    if (*n == 0U) {
      break;
    }
    filled += *n;
  }
  return filled;
}

std::expected<std::uint64_t, ReadError> CountTotalLinesFromStart(
    ByteSourceView source, std::span<const std::byte> initial_peek,
    const TextClass& text_class, const StopCheck& stop) {
  DecodeState decode{};
  decode.encoding = text_class.encoding;
  decode.strip_leading_bom = true;

  LineCountCursor cursor{};
  const bool initial_eof = (initial_peek.size() < kPeekChunkBytes);

  if (text_class.encoding == TextEncoding::kUtf8) {
    std::span<const std::byte> peek_span = initial_peek;
    if (text_class.has_bom && peek_span.size() >= 3U) {
      peek_span = peek_span.subspan(3U);
    }
    const std::string_view peek_view{
        reinterpret_cast<const char*>(peek_span.data()), peek_span.size()};
    ScanLineCountBuffer(peek_view, cursor);
    if (initial_eof) {
      return cursor.completed_lines + (cursor.in_line ? 1U : 0U);
    }
    return CountRemainingLinesToEof(source, initial_peek.size(), {}, cursor,
                                    decode, stop);
  }

  std::span<const std::byte> peek_span = initial_peek;
  if (text_class.has_bom && peek_span.size() >= 2U) {
    peek_span = peek_span.subspan(2U);
  }
  ScanUtf16LineCountBuffer(peek_span, text_class.encoding,
                           decode.utf16_has_pending_byte,
                           decode.utf16_pending_byte, cursor);
  if (initial_eof) {
    if (decode.utf16_has_pending_byte) {
      cursor.prev_cr = false;
      cursor.in_line = true;
    }
    return cursor.completed_lines + (cursor.in_line ? 1U : 0U);
  }
  return CountRemainingLinesToEof(source, initial_peek.size(), {}, cursor,
                                  decode, stop);
}

struct ReverseTailWindow {
  std::uint64_t start_offset{0};
  std::uint64_t line_count{0};
  std::uint64_t reverse_bytes_scanned{0};
  std::vector<std::byte> single_chunk_cache{};
  std::uint64_t single_chunk_offset{0};
};

struct ReverseChunkScan {
  bool found{false};
  std::uint64_t start_offset{0};
  std::uint64_t lines_found{0};
  std::optional<std::uint64_t> first_newline_after{};
  bool next_chunk_starts_with_lf{false};
  bool at_eof{true};
};

void ScanChunkBackwards(std::span<const std::byte> chunk,
                        std::uint64_t chunk_start, TextEncoding encoding,
                        std::uint64_t tail_count, bool has_trailing_odd_byte,
                        ReverseChunkScan& state) {
  const std::size_t unit = (encoding == TextEncoding::kUtf8) ? 1U : 2U;
  std::size_t idx = chunk.size() - (chunk.size() % unit);
  if (idx == 0U) {
    return;
  }

  if (state.at_eof) {
    state.at_eof = false;
    if (!has_trailing_odd_byte) {
      const std::uint16_t last = ReadCodeUnit(chunk, idx - unit, encoding);
      if (last == '\n') {
        idx -= unit;
        if (idx >= unit && ReadCodeUnit(chunk, idx - unit, encoding) == '\r') {
          idx -= unit;
        }
      } else if (last == '\r') {
        idx -= unit;
      }
    }
  }

  while (idx >= unit) {
    idx -= unit;
    const std::uint16_t u = ReadCodeUnit(chunk, idx, encoding);
    if (u == '\n') {
      const std::uint64_t term_end = chunk_start + idx + unit;
      if (idx >= unit && ReadCodeUnit(chunk, idx - unit, encoding) == '\r') {
        idx -= unit;
      }
      ++state.lines_found;
      state.first_newline_after = term_end;
      if (state.lines_found == tail_count) {
        state.found = true;
        state.start_offset = term_end;
        return;
      }
    } else if (u == '\r') {
      if (idx + unit == chunk.size() && state.next_chunk_starts_with_lf) {
        continue;
      }
      const std::uint64_t term_end = chunk_start + idx + unit;
      ++state.lines_found;
      state.first_newline_after = term_end;
      if (state.lines_found == tail_count) {
        state.found = true;
        state.start_offset = term_end;
        return;
      }
    }
  }

  state.next_chunk_starts_with_lf = (ReadCodeUnit(chunk, 0U, encoding) == '\n');
}

std::expected<ReverseTailWindow, ReadError> LocateLargeFileTail(
    ByteSourceView source, std::uint64_t file_size, const TextClass& text_class,
    std::uint64_t tail_count, const StopCheck& stop) {
  const std::size_t unit =
      (text_class.encoding == TextEncoding::kUtf8) ? 1U : 2U;
  std::uint64_t min_offset = file_size > kMaxReverseScanBytes
                                 ? (file_size - kMaxReverseScanBytes)
                                 : 0U;
  if (unit == 2U && (min_offset % 2U) != 0U) {
    ++min_offset;
  }

  const bool has_trailing_odd_byte = (unit == 2U) && ((file_size % 2U) != 0U);
  std::uint64_t cursor = has_trailing_odd_byte ? (file_size - 1U) : file_size;
  std::vector<std::byte> chunk_buf(kPeekChunkBytes);
  std::size_t last_chunk_len = 0;
  std::uint64_t chunks_read = 0;
  ReverseChunkScan scan{};

  while (cursor > min_offset) {
    const std::uint64_t max_step =
        std::min<std::uint64_t>(kPeekChunkBytes, cursor - min_offset);
    const std::uint64_t chunk_len =
        (unit == 2U) ? (max_step - (max_step % 2U)) : max_step;
    if (chunk_len == 0U) {
      break;
    }
    const std::uint64_t chunk_start = cursor - chunk_len;
    auto n =
        ReadFullChunk(source, chunk_start,
                      std::span<std::byte>{chunk_buf.data(), chunk_len}, stop);
    if (!n.has_value()) {
      return std::unexpected(std::move(n.error()));
    }
    if (*n == 0U) {
      break;
    }
    ++chunks_read;
    last_chunk_len = *n;

    ScanChunkBackwards(std::span<const std::byte>{chunk_buf.data(), *n},
                       chunk_start, text_class.encoding, tail_count,
                       has_trailing_odd_byte, scan);
    if (scan.found) {
      ReverseTailWindow win{
          .start_offset = scan.start_offset,
          .line_count = scan.lines_found,
          .reverse_bytes_scanned = file_size - chunk_start,
      };
      if (chunks_read == 1U && chunk_start + *n == file_size) {
        chunk_buf.resize(*n);
        win.single_chunk_cache = std::move(chunk_buf);
        win.single_chunk_offset = chunk_start;
      }
      return win;
    }
    cursor = chunk_start;
  }

  const std::uint64_t scanned = file_size - cursor;
  if (cursor == 0U) {
    return ReverseTailWindow{
        .start_offset = 0U,
        .line_count = scan.lines_found + 1U,
        .reverse_bytes_scanned = scanned,
    };
  }
  if (scan.first_newline_after.has_value()) {
    return ReverseTailWindow{
        .start_offset = *scan.first_newline_after,
        .line_count = scan.lines_found,
        .reverse_bytes_scanned = scanned,
    };
  }

  std::uint64_t start_off = cursor;
  if (text_class.encoding == TextEncoding::kUtf8) {
    std::size_t skip = 0;
    while (skip < 3U && skip < last_chunk_len &&
           (std::to_integer<std::uint8_t>(chunk_buf[skip]) & 0xC0U) == 0x80U) {
      ++skip;
    }
    start_off += skip;
  }
  return ReverseTailWindow{
      .start_offset = start_off,
      .line_count = 1U,
      .reverse_bytes_scanned = scanned,
  };
}

std::expected<TextProjection, ReadError> ProjectLargeFileTail(
    ByteSourceView source, const FileIdentity& initial_identity,
    const TextClass& text_class, const ReadRequest& request,
    const ReadBudget& budget, std::uint64_t tail_count,
    std::optional<std::uint64_t> known_total_lines, const StopCheck& stop) {
  auto tail = LocateLargeFileTail(source, initial_identity.size, text_class,
                                  tail_count, stop);
  if (!tail.has_value()) {
    return std::unexpected(std::move(tail.error()));
  }

  const std::int64_t rel_start = -static_cast<std::int64_t>(tail->line_count);

  ProjectionState st{
      .budget = budget,
      .start_line = 1U,
      .current_line = 1U,
      .tail_cursor_start = rel_start,
      .max_token_quarters = budget.max_est_tokens * 4U,
      .soft_cap_active = budget.per_line_soft_cap > 0U,
  };
  st.proj.encoding = text_class.encoding;
  st.proj.has_bom = text_class.has_bom;
  st.proj.line_numbers_omitted = true;
  st.proj.requested_offset = request.offset;
  st.proj.bytes_scanned = tail->reverse_bytes_scanned;
  st.decode.encoding = text_class.encoding;
  st.decode.strip_leading_bom = (tail->start_offset == 0U);

  std::string decoded_chunk;
  if (!tail->single_chunk_cache.empty() &&
      tail->start_offset >= tail->single_chunk_offset) {
    const std::size_t rel = static_cast<std::size_t>(tail->start_offset -
                                                     tail->single_chunk_offset);
    const auto slice =
        std::span<const std::byte>{tail->single_chunk_cache}.subspan(rel);
    DecodeChunk(slice, /*is_eof=*/true, st.decode, decoded_chunk);
    (void)st.ProcessDecodedChunk(decoded_chunk);
  } else {
    std::vector<std::byte> read_buf(kPeekChunkBytes);
    std::uint64_t file_offset = tail->start_offset;
    while (!st.stop_scanning && file_offset < initial_identity.size) {
      if (st.need_more_check) {
        auto more = PeekHasMoreBytes(source, file_offset, stop);
        if (!more.has_value()) {
          return std::unexpected(std::move(more.error()));
        }
        if (*more) {
          st.proj.has_more = true;
          st.proj.stop = LineLimitReached{
              .next = ReadCursor{.offset = st.CurrentCursorOffset()},
          };
          st.stop_scanning = true;
        }
        break;
      }
      if (IsStopped(stop)) {
        return std::unexpected(Cancelled{});
      }
      auto n = source.ReadAt(file_offset, read_buf);
      if (!n.has_value()) {
        return std::unexpected(std::move(n.error()));
      }
      if (*n == 0U) {
        break;
      }
      file_offset += *n;
      const auto span = std::span<const std::byte>{read_buf.data(), *n};
      DecodeChunk(span, /*is_eof=*/false, st.decode, decoded_chunk);
      (void)st.ProcessDecodedChunk(decoded_chunk);
    }
    if (!st.stop_scanning) {
      DecodeChunk({}, /*is_eof=*/true, st.decode, decoded_chunk);
      if (!decoded_chunk.empty()) {
        (void)st.ProcessDecodedChunk(decoded_chunk);
      }
    }
  }

  if (!st.stop_scanning && st.pending_cr) {
    st.pending_cr = false;
    st.FlushCompletedLine(LineEndings::kCr);
  }
  if (!st.stop_scanning && st.in_current_line) {
    st.FlushCompletedLine(LineEndings::kNone);
  }

  st.proj.lossy = st.decode.lossy;
  st.proj.page_hash = st.hasher.Finalize();
  st.proj.total_lines = known_total_lines;
  if (!st.stop_scanning) {
    st.proj.has_more = false;
    st.proj.stop = EndOfFile{};
  }
  return std::move(st.proj);
}

TextProjection MakeEmptyProjection(TextEncoding encoding,
                                   std::int64_t requested_offset,
                                   bool has_bom = false,
                                   std::uint64_t bytes_scanned = 0U) noexcept {
  PageHasher empty_hasher;
  return TextProjection{
      .page = {},
      .encoding = encoding,
      .line_endings = LineEndings::kNone,
      .has_bom = has_bom,
      .lossy = false,
      .line_numbers_omitted = false,
      .past_eof =
          requested_offset > 1 ? PastEofKind::kAtEof : PastEofKind::kNone,
      .requested_offset = requested_offset,
      .has_more = false,
      .total_lines = std::uint64_t{0},
      .bytes_scanned = bytes_scanned,
      .page_hash = empty_hasher.Finalize(),
      .budget_used = {},
      .stop = EmptyFile{},
  };
}

std::optional<InvalidArgument> ValidateBudget(const ReadBudget& budget) {
  if (budget.max_lines == 0U || budget.max_chars == 0U) {
    return InvalidArgument{.detail = "read budget limits must be >= 1"};
  }
  return std::nullopt;
}

std::expected<std::size_t, ReadError> StreamForwardChunks(
    ByteSourceView source, std::span<const std::byte> initial_peek,
    ProjectionState& st, std::string& decoded_chunk, std::uint64_t& file_offset,
    const StopCheck& stop) {
  std::vector<std::byte> read_buf(kPeekChunkBytes);
  file_offset = initial_peek.size();
  const bool initial_eof = (initial_peek.size() < kPeekChunkBytes);

  DecodeChunk(initial_peek, initial_eof, st.decode, decoded_chunk);
  st.proj.bytes_scanned = initial_peek.size();
  std::size_t stop_pos = st.ProcessDecodedChunk(decoded_chunk);

  while (!st.stop_scanning && !initial_eof) {
    if (st.need_more_check) {
      auto more = PeekHasMoreBytes(source, file_offset, stop);
      if (!more.has_value()) {
        return std::unexpected(std::move(more.error()));
      }
      if (*more) {
        st.proj.has_more = true;
        st.proj.stop = LineLimitReached{
            .next = ReadCursor{.offset = st.CurrentCursorOffset()},
        };
        st.stop_scanning = true;
      }
      break;
    }

    if (IsStopped(stop)) {
      return std::unexpected(Cancelled{});
    }
    auto n = source.ReadAt(file_offset, read_buf);
    if (!n.has_value()) {
      return std::unexpected(std::move(n.error()));
    }
    if (*n == 0U) {
      break;
    }
    file_offset += *n;
    st.proj.bytes_scanned = file_offset;
    const auto span = std::span<const std::byte>{read_buf.data(), *n};
    DecodeChunk(span, /*is_eof=*/false, st.decode, decoded_chunk);
    stop_pos = st.ProcessDecodedChunk(decoded_chunk);
  }

  if (!st.stop_scanning) {
    DecodeChunk({}, /*is_eof=*/true, st.decode, decoded_chunk);
    if (!decoded_chunk.empty()) {
      stop_pos = st.ProcessDecodedChunk(decoded_chunk);
    }
    if (!st.stop_scanning && st.pending_cr) {
      st.pending_cr = false;
      st.FlushCompletedLine(LineEndings::kCr);
    }
    if (!st.stop_scanning && st.in_current_line) {
      st.FlushCompletedLine(LineEndings::kNone);
    }
  }
  return stop_pos;
}

std::expected<TextProjection, ReadError> RunForwardProjection(
    ByteSourceView source, const FileIdentity& initial_identity,
    std::span<const std::byte> initial_peek, const TextClass& text_class,
    std::uint64_t resolved_start_line, std::int64_t requested_offset,
    const ReadBudget& budget, std::optional<std::uint64_t> known_total_lines,
    const StopCheck& stop) {
  ProjectionState st{
      .budget = budget,
      .start_line = resolved_start_line,
      .max_token_quarters = budget.max_est_tokens * 4U,
      .soft_cap_active = budget.per_line_soft_cap > 0U,
  };
  st.proj.encoding = text_class.encoding;
  st.proj.has_bom = text_class.has_bom;
  st.proj.requested_offset = requested_offset;
  st.decode.encoding = text_class.encoding;
  st.decode.strip_leading_bom = true;

  std::string decoded_chunk;
  std::uint64_t file_offset = 0;
  auto stop_pos_res = StreamForwardChunks(source, initial_peek, st,
                                          decoded_chunk, file_offset, stop);
  if (!stop_pos_res.has_value()) {
    return std::unexpected(std::move(stop_pos_res.error()));
  }
  const std::size_t stop_pos_in_decoded = *stop_pos_res;

  st.proj.lossy = st.decode.lossy;
  st.proj.page_hash = st.hasher.Finalize();

  if (!st.stop_scanning) {
    st.proj.total_lines = st.completed_lines;
    st.proj.has_more = false;
    if (st.completed_lines == 0U) {
      st.proj.stop = EmptyFile{};
      if (requested_offset > 1) {
        st.proj.past_eof = PastEofKind::kAtEof;
      }
    } else {
      st.proj.stop = EndOfFile{};
    }
    return std::move(st.proj);
  }

  // Early stop (LineLimitReached / BudgetExhausted / LineTruncated):
  // For files <= 4 MiB, report exact total_lines (reusing pre-count if known).
  if (known_total_lines.has_value()) {
    st.proj.total_lines = known_total_lines;
  } else if (initial_identity.size <= kSmallFileLineCountThreshold) {
    const std::string_view unread =
        stop_pos_in_decoded <= decoded_chunk.size()
            ? std::string_view{decoded_chunk}.substr(stop_pos_in_decoded)
            : std::string_view{};
    const LineCountCursor cursor{
        .completed_lines = st.completed_lines,
        .in_line = st.stopped_mid_line,
        .prev_cr = st.pending_cr,
    };
    auto total = CountRemainingLinesToEof(source, file_offset, unread, cursor,
                                          st.decode, stop);
    if (!total.has_value()) {
      return std::unexpected(std::move(total.error()));
    }
    st.proj.total_lines = *total;
  }

  return std::move(st.proj);
}

}  // namespace

std::expected<TextProjection, ReadError> ProjectText(
    ByteSourceView source, const FileIdentity& initial_identity,
    std::span<const std::byte> initial_peek, const TextClass& text_class,
    const ReadRequest& raw_request, const ReadBudget& budget,
    const StopCheck& stop) {
  if (IsStopped(stop)) {
    return std::unexpected(Cancelled{});
  }
  if (auto invalid = ValidateBudget(budget); invalid.has_value()) {
    return std::unexpected(std::move(*invalid));
  }
  const ReadRequest request = NormalizeReadRequest(raw_request);

  if (initial_peek.empty()) {
    return MakeEmptyProjection(text_class.encoding, request.offset);
  }

  std::uint64_t resolved_start_line = 1U;
  std::optional<std::uint64_t> known_total_lines{};
  if (request.offset < 0) {
    const std::uint64_t tail_count =
        std::uint64_t{0} - static_cast<std::uint64_t>(request.offset);
    if (initial_identity.size > kSmallFileLineCountThreshold) {
      return ProjectLargeFileTail(source, initial_identity, text_class, request,
                                  budget, tail_count, std::nullopt, stop);
    }
    auto total =
        CountTotalLinesFromStart(source, initial_peek, text_class, stop);
    if (!total.has_value()) {
      return std::unexpected(std::move(total.error()));
    }
    if (*total == 0U) {
      return MakeEmptyProjection(text_class.encoding, request.offset,
                                 text_class.has_bom, initial_peek.size());
    }
    known_total_lines = *total;
    resolved_start_line =
        (tail_count >= *total) ? 1U : (*total - tail_count + 1U);
  } else {
    resolved_start_line = static_cast<std::uint64_t>(request.offset);
  }

  auto result = RunForwardProjection(
      source, initial_identity, initial_peek, text_class, resolved_start_line,
      request.offset, budget, known_total_lines, stop);
  if (!result.has_value()) {
    return result;
  }

  // Handle positive offset past EOF cleanly:
  // - offset == total + 1 (e.g. stepping past final page): explicit EOF header.
  // - offset > total + 1 (stale offset after file shrank): disclosed tail
  //   fallback of up to min(limit, kPastEofTailLines) lines.
  if (result->page.lines.empty() && result->total_lines.has_value() &&
      *result->total_lines > 0U && request.offset > 0 &&
      resolved_start_line > *result->total_lines) {
    const std::uint64_t total = *result->total_lines;
    if (resolved_start_line == total + 1U) {
      result->past_eof = PastEofKind::kAtEof;
      return result;
    }

    const std::uint64_t tail_count =
        std::min<std::uint64_t>(budget.max_lines, kPastEofTailLines);
    const std::uint64_t effective_tail = std::min(tail_count, total);
    ReadBudget tail_budget = budget;
    tail_budget.max_lines = effective_tail;

    std::expected<TextProjection, ReadError> fallback =
        (initial_identity.size > kSmallFileLineCountThreshold)
            ? ProjectLargeFileTail(source, initial_identity, text_class,
                                   request, tail_budget, effective_tail, total,
                                   stop)
            : RunForwardProjection(source, initial_identity, initial_peek,
                                   text_class, total - effective_tail + 1U,
                                   request.offset, tail_budget, total, stop);
    if (!fallback.has_value()) {
      return fallback;
    }
    fallback->past_eof = PastEofKind::kTailFallback;
    fallback->requested_offset = request.offset;
    fallback->total_lines = total;
    return fallback;
  }

  return result;
}

}  // namespace pike::tools::read_kernel
