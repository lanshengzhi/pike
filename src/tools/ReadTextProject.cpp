#include "ReadTextProject.hpp"

#include "ReadDecode.hpp"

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

class PageHasher {
 public:
  void Update(std::string_view bytes) noexcept {
    for (const char ch : bytes) {
      hash_ ^= static_cast<std::uint8_t>(ch);
      hash_ *= kFnvPrime;
    }
  }

  void UpdateByte(std::uint8_t value) noexcept {
    hash_ ^= value;
    hash_ *= kFnvPrime;
  }

  [[nodiscard]] std::uint64_t Finalize() const noexcept {
    std::uint64_t h = hash_;
    h ^= h >> 33U;
    h *= kMix1;
    h ^= h >> 33U;
    h *= kMix2;
    h ^= h >> 33U;
    return h == 0U ? 1U : h;
  }

 private:
  static constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
  static constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
  static constexpr std::uint64_t kMix1 = 0xff51afd7ed558ccdULL;
  static constexpr std::uint64_t kMix2 = 0xc4ceb9fe1a85ec53ULL;
  std::uint64_t hash_{kFnvOffset};
};

struct CodepointSlice {
  std::size_t byte_len{0};
  std::uint64_t codepoints{0};
  std::uint64_t token_quarters{0};
};

struct DecodedScalar {
  std::uint32_t codepoint{0};
  std::size_t byte_len{1};
};

constexpr DecodedScalar NextUtf8Scalar(std::string_view text,
                                       std::size_t pos) noexcept {
  const auto b0 = static_cast<unsigned char>(text[pos]);
  if (b0 < 0x80U) {
    return DecodedScalar{.codepoint = b0, .byte_len = 1U};
  }
  if ((b0 & 0xE0U) == 0xC0U && pos + 2U <= text.size()) {
    const auto b1 = static_cast<unsigned char>(text[pos + 1U]);
    const std::uint32_t cp = ((static_cast<std::uint32_t>(b0 & 0x1FU) << 6U) |
                              static_cast<std::uint32_t>(b1 & 0x3FU));
    return DecodedScalar{.codepoint = cp, .byte_len = 2U};
  }
  if ((b0 & 0xF0U) == 0xE0U && pos + 3U <= text.size()) {
    const auto b1 = static_cast<unsigned char>(text[pos + 1U]);
    const auto b2 = static_cast<unsigned char>(text[pos + 2U]);
    const std::uint32_t cp = ((static_cast<std::uint32_t>(b0 & 0x0FU) << 12U) |
                              (static_cast<std::uint32_t>(b1 & 0x3FU) << 6U) |
                              static_cast<std::uint32_t>(b2 & 0x3FU));
    return DecodedScalar{.codepoint = cp, .byte_len = 3U};
  }
  if ((b0 & 0xF8U) == 0xF0U && pos + 4U <= text.size()) {
    const auto b1 = static_cast<unsigned char>(text[pos + 1U]);
    const auto b2 = static_cast<unsigned char>(text[pos + 2U]);
    const auto b3 = static_cast<unsigned char>(text[pos + 3U]);
    const std::uint32_t cp = ((static_cast<std::uint32_t>(b0 & 0x07U) << 18U) |
                              (static_cast<std::uint32_t>(b1 & 0x3FU) << 12U) |
                              (static_cast<std::uint32_t>(b2 & 0x3FU) << 6U) |
                              static_cast<std::uint32_t>(b3 & 0x3FU));
    return DecodedScalar{.codepoint = cp, .byte_len = 4U};
  }
  return DecodedScalar{.codepoint = 0xFFFDU, .byte_len = 1U};
}

constexpr bool IsWideOrCjkCodepoint(std::uint32_t cp) noexcept {
  return (cp >= 0x1100U && cp <= 0x11FFU) || (cp >= 0x2E80U && cp <= 0xA4CFU) ||
         (cp >= 0xA960U && cp <= 0xA97FU) || (cp >= 0xAC00U && cp <= 0xD7FFU) ||
         (cp >= 0xF900U && cp <= 0xFAFFU) || (cp >= 0xFE10U && cp <= 0xFE1FU) ||
         (cp >= 0xFE30U && cp <= 0xFE6FU) || (cp >= 0xFF00U && cp <= 0xFFEFU) ||
         (cp >= 0x1B000U && cp <= 0x1B2FFU) ||
         (cp >= 0x1F000U && cp <= 0x1FAFFU) ||
         (cp >= 0x20000U && cp <= 0x3FFFFU);
}

// Deterministic O(1)-per-codepoint token weight in quarter-tokens:
// ASCII = 1 (0.25 tok/char), CJK/wide/emoji = 4 (1.0 tok/char),
// other non-ASCII = 2 (0.5 tok/char).
constexpr std::uint64_t CodepointTokenQuarters(std::uint32_t cp) noexcept {
  if (cp <= 0x7FU) {
    return 1U;
  }
  if (IsWideOrCjkCodepoint(cp)) {
    return 4U;
  }
  return 2U;
}

CodepointSlice MeasureUtf8Segment(std::string_view text) noexcept {
  std::size_t i = 0;
  std::uint64_t count = 0;
  std::uint64_t quarters = 0;
  while (i < text.size()) {
    const auto b0 = static_cast<unsigned char>(text[i]);
    if (b0 < 0x80U) {
      ++i;
      ++count;
      ++quarters;
      continue;
    }
    const DecodedScalar scalar = NextUtf8Scalar(text, i);
    i += scalar.byte_len;
    ++count;
    quarters += CodepointTokenQuarters(scalar.codepoint);
  }
  return CodepointSlice{
      .byte_len = i, .codepoints = count, .token_quarters = quarters};
}

CodepointSlice SliceUtf8ToBudget(std::string_view text,
                                 std::uint64_t max_codepoints,
                                 std::uint64_t max_token_quarters) noexcept {
  std::size_t i = 0;
  std::uint64_t count = 0;
  std::uint64_t quarters = 0;
  while (i < text.size() && count < max_codepoints) {
    const DecodedScalar scalar = NextUtf8Scalar(text, i);
    const std::uint64_t q = CodepointTokenQuarters(scalar.codepoint);
    if (quarters + q > max_token_quarters) {
      break;
    }
    i += scalar.byte_len;
    ++count;
    quarters += q;
  }
  return CodepointSlice{
      .byte_len = i, .codepoints = count, .token_quarters = quarters};
}

CodepointSlice SkipUtf8Codepoints(std::string_view text,
                                  std::uint64_t max_skip) noexcept {
  std::size_t i = 0;
  std::uint64_t count = 0;
  while (i < text.size() && count < max_skip) {
    const DecodedScalar scalar = NextUtf8Scalar(text, i);
    i += scalar.byte_len;
    ++count;
  }
  return CodepointSlice{
      .byte_len = i, .codepoints = count, .token_quarters = 0U};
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

std::string_view TerminatorText(LineEndings ending) noexcept {
  switch (ending) {
    case LineEndings::kLf:
      return "\n";
    case LineEndings::kCrLf:
      return "\r\n";
    case LineEndings::kCr:
      return "\r";
    case LineEndings::kNone:
    case LineEndings::kMixed:
      return {};
  }
  return {};
}

struct LineCountCursor {
  std::uint64_t completed_lines{0};
  bool in_line{false};
  bool prev_cr{false};
};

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
    if (ch == '\r') {
      ++cursor.completed_lines;
      cursor.in_line = false;
      cursor.prev_cr = true;
    } else if (ch == '\n') {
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
}

std::expected<std::uint64_t, ReadError> CountRemainingLinesToEof(
    ByteSourceView source, std::uint64_t file_offset,
    std::string_view unread_decoded, LineCountCursor cursor,
    DecodeState decode_state, const StopCheck& stop) {
  ScanLineCountBuffer(unread_decoded, cursor);
  std::vector<std::byte> buf(kPeekChunkBytes);
  std::string decoded_buf;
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
      DecodeChunk(std::span<const std::byte>{buf.data(), *n}, /*is_eof=*/false,
                  decode_state, decoded_buf);
      ScanLineCountBuffer(decoded_buf, cursor);
    }
  }
  if (decode_state.encoding != TextEncoding::kUtf8) {
    DecodeChunk({}, /*is_eof=*/true, decode_state, decoded_buf);
    ScanLineCountBuffer(decoded_buf, cursor);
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
  const ReadRequest& request;
  const ReadBudget& budget;
  TextProjection proj{};
  PageHasher hasher{};
  DecodeState decode{};

  std::uint64_t start_line{1};
  std::uint64_t current_line{1};
  std::uint64_t completed_lines{0};
  std::optional<std::int64_t> relative_tail_start{};
  std::uint64_t start_line_skip_remaining{0};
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

  [[nodiscard]] std::int64_t CurrentDisplayLine() const noexcept {
    if (relative_tail_start.has_value()) {
      return *relative_tail_start +
             static_cast<std::int64_t>(current_line - 1U);
    }
    return static_cast<std::int64_t>(current_line);
  }

  [[nodiscard]] std::uint64_t CurrentLineStartCol() const noexcept {
    return (current_line == start_line) ? request.column_offset : 1U;
  }

  void AppendToCurrentLine(std::string_view seg) {
    if (seg.empty()) {
      return;
    }
    in_current_line = true;
    if (current_line < start_line) {
      return;
    }
    if (current_line == start_line && start_line_skip_remaining > 0U) {
      const CodepointSlice skipped =
          SkipUtf8Codepoints(seg, start_line_skip_remaining);
      start_line_skip_remaining -= skipped.codepoints;
      seg.remove_prefix(skipped.byte_len);
      if (seg.empty()) {
        return;
      }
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

    const std::uint64_t avail_chars =
        proj.budget_used.lines == 0U
            ? budget.max_chars
            : (budget.max_chars > proj.budget_used.chars
                   ? (budget.max_chars - proj.budget_used.chars)
                   : 0U);
    const std::uint64_t avail_quarters =
        proj.budget_used.lines == 0U
            ? max_token_quarters
            : (max_token_quarters > used_token_quarters
                   ? (max_token_quarters - used_token_quarters)
                   : 0U);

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

  void CommitLineSlice(
      std::string_view payload, std::uint64_t codepoints,
      std::uint64_t token_quarters,
      std::optional<std::uint64_t> soft_next_col = std::nullopt) {
    const auto offset = static_cast<std::uint32_t>(proj.page.arena.size());
    proj.page.arena.append(payload);
    hasher.Update(payload);
    hasher.UpdateByte(0U);
    proj.page.lines.push_back(LineSlice{
        .line_number = CurrentDisplayLine(),
        .start_col = CurrentLineStartCol(),
        .byte_offset = offset,
        .byte_len = static_cast<std::uint32_t>(payload.size()),
        .soft_truncated_next_col = soft_next_col,
    });
    ++proj.budget_used.lines;
    proj.budget_used.chars += codepoints;
    used_token_quarters += token_quarters;
    proj.budget_used.est_tokens = (used_token_quarters + 3U) / 4U;
  }

  void HandleOverflowedLine(bool mid_line) {
    proj.has_more = true;
    stop_scanning = true;
    stopped_mid_line = mid_line;
    if (proj.budget_used.lines >= 1U) {
      proj.stop = BudgetExhausted{.next = ReadCursor{
                                      .line_offset = CurrentDisplayLine(),
                                      .column_offset = 1U,
                                  }};
      return;
    }
    const CodepointSlice slice =
        SliceUtf8ToBudget(line_buf, budget.max_chars, max_token_quarters);
    const std::uint64_t start_col = CurrentLineStartCol();
    CommitLineSlice(std::string_view{line_buf}.substr(0U, slice.byte_len),
                    slice.codepoints, slice.token_quarters);
    proj.stop = LineTruncated{.next = ReadCursor{
                                  .line_offset = CurrentDisplayLine(),
                                  .column_offset = start_col + slice.codepoints,
                              }};
  }

  void FlushCompletedLine(LineEndings ending) {
    RecordLineEnding(proj.line_endings, ending);
    if (current_line < start_line) {
      ++completed_lines;
      ++current_line;
      in_current_line = false;
      return;
    }

    const std::string_view term =
        request.raw ? TerminatorText(ending) : std::string_view{};
    if (request.raw && !term.empty()) {
      AppendToCurrentLine(term);
    }

    const std::uint64_t line_cps = line_buf_codepoints;
    const std::uint64_t line_quarters =
        line_buf_token_quarters == 0U ? 1U : line_buf_token_quarters;

    if (line_buf_overflowed ||
        proj.budget_used.chars + line_cps > budget.max_chars ||
        used_token_quarters + line_quarters > max_token_quarters) {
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

    const std::optional<std::uint64_t> soft_next_col =
        line_soft_truncated
            ? std::optional<std::uint64_t>{CurrentLineStartCol() + line_cps}
            : std::nullopt;
    CommitLineSlice(line_buf, line_cps, line_quarters, soft_next_col);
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
        proj.stop = LineLimitReached{.next = ReadCursor{
                                         .line_offset = CurrentDisplayLine(),
                                         .column_offset = 1U,
                                     }};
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
    const TextClass& text_class, bool raw, const StopCheck& stop) {
  DecodeState decode{};
  decode.encoding = text_class.encoding;
  decode.strip_leading_bom = !raw;

  LineCountCursor cursor{};
  const bool initial_eof = (initial_peek.size() < kPeekChunkBytes);

  if (text_class.encoding == TextEncoding::kUtf8) {
    std::span<const std::byte> peek_span = initial_peek;
    if (!raw && text_class.has_bom && peek_span.size() >= 3U) {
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

  std::string decoded;
  DecodeChunk(initial_peek, initial_eof, decode, decoded);
  ScanLineCountBuffer(decoded, cursor);
  if (initial_eof) {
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
                        std::uint64_t tail_count, ReverseChunkScan& state) {
  const std::size_t unit = (encoding == TextEncoding::kUtf8) ? 1U : 2U;
  std::size_t idx = chunk.size() - (chunk.size() % unit);
  if (idx == 0U) {
    return;
  }

  if (state.at_eof) {
    state.at_eof = false;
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

  std::uint64_t cursor =
      (unit == 2U) ? (file_size - (file_size % 2U)) : file_size;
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
                       chunk_start, text_class.encoding, tail_count, scan);
    if (scan.found) {
      ReverseTailWindow win{
          .start_offset = scan.start_offset,
          .line_count = scan.lines_found,
          .reverse_bytes_scanned = file_size - chunk_start,
      };
      if (chunks_read == 1U) {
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
    const ReadBudget& budget, std::uint64_t tail_count, const StopCheck& stop) {
  auto tail = LocateLargeFileTail(source, initial_identity.size, text_class,
                                  tail_count, stop);
  if (!tail.has_value()) {
    return std::unexpected(std::move(tail.error()));
  }

  const std::int64_t rel_start = -static_cast<std::int64_t>(tail->line_count);
  ProjectionState st{
      .request = request,
      .budget = budget,
      .start_line = 1U,
      .relative_tail_start = rel_start,
      .start_line_skip_remaining = 0U,
      .max_token_quarters = budget.max_est_tokens * 4U,
      .soft_cap_active = !request.raw && budget.max_lines > 1U &&
                         budget.per_line_soft_cap > 0U,
  };
  st.proj.encoding = text_class.encoding;
  st.proj.has_bom = text_class.has_bom;
  st.proj.relative_tail_lines = true;
  st.proj.bytes_scanned = tail->reverse_bytes_scanned;
  st.decode.encoding = text_class.encoding;
  st.decode.strip_leading_bom = (!request.raw && tail->start_offset == 0U);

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
          st.proj.stop =
              LineLimitReached{.next = ReadCursor{
                                   .line_offset = st.CurrentDisplayLine(),
                                   .column_offset = 1U,
                               }};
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
  st.proj.total_lines = std::nullopt;
  if (!st.stop_scanning) {
    st.proj.has_more = false;
    st.proj.stop = EndOfFile{};
  }
  return std::move(st.proj);
}

TextProjection MakeEmptyProjection(TextEncoding encoding, bool has_bom = false,
                                   std::uint64_t bytes_scanned = 0U) noexcept {
  PageHasher empty_hasher;
  return TextProjection{
      .page = {},
      .encoding = encoding,
      .line_endings = LineEndings::kNone,
      .has_bom = has_bom,
      .lossy = false,
      .relative_tail_lines = false,
      .has_more = false,
      .total_lines = std::uint64_t{0},
      .bytes_scanned = bytes_scanned,
      .page_hash = empty_hasher.Finalize(),
      .budget_used = {},
      .stop = EmptyFile{},
  };
}

std::optional<InvalidArgument> ValidateProjectArgs(const ReadRequest& request,
                                                   const ReadBudget& budget) {
  if (request.line_offset == 0) {
    return InvalidArgument{.detail = "line_offset must be non-zero"};
  }
  if (request.column_offset == 0U) {
    return InvalidArgument{.detail = "column_offset must be >= 1"};
  }
  if (request.line_offset < 0 && request.column_offset > 1U) {
    return InvalidArgument{
        .detail =
            "negative line_offset cannot be combined with column_offset > 1"};
  }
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
        st.proj.stop =
            LineLimitReached{.next = ReadCursor{
                                 .line_offset = st.CurrentDisplayLine(),
                                 .column_offset = 1U,
                             }};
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

}  // namespace

std::expected<TextProjection, ReadError> ProjectText(
    ByteSourceView source, const FileIdentity& initial_identity,
    std::span<const std::byte> initial_peek, const TextClass& text_class,
    const ReadRequest& request, const ReadBudget& budget,
    const StopCheck& stop) {
  if (IsStopped(stop)) {
    return std::unexpected(Cancelled{});
  }
  if (auto invalid = ValidateProjectArgs(request, budget);
      invalid.has_value()) {
    return std::unexpected(std::move(*invalid));
  }

  // 0-byte empty file handling: default/1 and negative tail return EmptyFile;
  // positive offset > 1 returns OffsetOutOfRange(total=0).
  if (initial_peek.empty()) {
    if (request.line_offset > 1) {
      return std::unexpected(OffsetOutOfRange{
          .requested_line = request.line_offset,
          .total_lines = 0U,
      });
    }
    return MakeEmptyProjection(text_class.encoding);
  }

  std::uint64_t resolved_start_line = 1U;
  std::optional<std::uint64_t> known_total_lines{};
  if (request.line_offset < 0) {
    const std::uint64_t tail_count =
        std::uint64_t{0} - static_cast<std::uint64_t>(request.line_offset);
    if (initial_identity.size > kSmallFileLineCountThreshold) {
      return ProjectLargeFileTail(source, initial_identity, text_class, request,
                                  budget, tail_count, stop);
    }
    auto total = CountTotalLinesFromStart(source, initial_peek, text_class,
                                          request.raw, stop);
    if (!total.has_value()) {
      return std::unexpected(std::move(total.error()));
    }
    if (*total == 0U) {
      return MakeEmptyProjection(text_class.encoding, text_class.has_bom,
                                 initial_peek.size());
    }
    known_total_lines = *total;
    resolved_start_line =
        (tail_count >= *total) ? 1U : (*total - tail_count + 1U);
  } else {
    resolved_start_line = static_cast<std::uint64_t>(request.line_offset);
  }

  ProjectionState st{
      .request = request,
      .budget = budget,
      .start_line = resolved_start_line,
      .start_line_skip_remaining =
          request.column_offset > 1U ? (request.column_offset - 1U) : 0U,
      .max_token_quarters = budget.max_est_tokens * 4U,
      .soft_cap_active = !request.raw && request.column_offset == 1U &&
                         budget.max_lines > 1U && budget.per_line_soft_cap > 0U,
  };
  st.proj.encoding = text_class.encoding;
  st.proj.has_bom = text_class.has_bom;
  st.decode.encoding = text_class.encoding;
  st.decode.strip_leading_bom = !request.raw;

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

  // Offset out of range check (reached EOF without emitting a single line).
  if (!st.stop_scanning && st.proj.page.lines.empty()) {
    const std::uint64_t total = st.completed_lines;
    if (total == 0U && request.line_offset <= 1) {
      st.proj.total_lines = 0U;
      st.proj.has_more = false;
      st.proj.stop = EmptyFile{};
      return std::move(st.proj);
    }
    if (st.start_line > total) {
      return std::unexpected(OffsetOutOfRange{
          .requested_line = request.line_offset,
          .total_lines = total,
      });
    }
  }

  if (!st.stop_scanning) {
    st.proj.total_lines = st.completed_lines;
    st.proj.has_more = false;
    st.proj.stop = EndOfFile{};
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

}  // namespace pike::tools::read_kernel
