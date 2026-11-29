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
};

std::uint64_t CountUtf8Codepoints(std::string_view text) noexcept {
  std::uint64_t count = 0;
  for (const char ch : text) {
    if ((static_cast<unsigned char>(ch) & 0xC0U) != 0x80U) {
      ++count;
    }
  }
  return count;
}

CodepointSlice SliceUtf8Codepoints(std::string_view text,
                                   std::uint64_t max_codepoints) noexcept {
  std::size_t i = 0;
  std::uint64_t count = 0;
  while (i < text.size() && count < max_codepoints) {
    const auto lead = static_cast<unsigned char>(text[i]);
    std::size_t seq_len = 1U;
    if ((lead & 0x80U) == 0U) {
      seq_len = 1U;
    } else if ((lead & 0xE0U) == 0xC0U) {
      seq_len = 2U;
    } else if ((lead & 0xF0U) == 0xE0U) {
      seq_len = 3U;
    } else if ((lead & 0xF8U) == 0xF0U) {
      seq_len = 4U;
    }
    if (i + seq_len > text.size()) {
      seq_len = text.size() - i;
    }
    i += seq_len;
    ++count;
  }
  return CodepointSlice{.byte_len = i, .codepoints = count};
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
  std::string line_buf{};
  std::uint64_t line_buf_codepoints{0};
  bool line_buf_overflowed{false};
  bool in_current_line{false};
  bool pending_cr{false};
  bool stop_scanning{false};
  bool need_more_check{false};
  bool stopped_mid_line{false};

  void AppendToCurrentLine(std::string_view seg) {
    if (seg.empty()) {
      return;
    }
    in_current_line = true;
    if (current_line < start_line) {
      return;
    }
    if (line_buf_overflowed) {
      return;
    }
    const std::uint64_t seg_cps = CountUtf8Codepoints(seg);
    const std::uint64_t max_needed = budget.max_chars + 1U;
    if (line_buf_codepoints + seg_cps <= max_needed) {
      line_buf.append(seg);
      line_buf_codepoints += seg_cps;
      return;
    }
    const std::uint64_t room = max_needed > line_buf_codepoints
                                   ? (max_needed - line_buf_codepoints)
                                   : 0U;
    const CodepointSlice slice = SliceUtf8Codepoints(seg, room);
    line_buf.append(seg.substr(0U, slice.byte_len));
    line_buf_codepoints += slice.codepoints;
    line_buf_overflowed = true;
  }

  void CommitLineSlice(std::string_view payload, std::uint64_t codepoints) {
    const auto offset = static_cast<std::uint32_t>(proj.page.arena.size());
    proj.page.arena.append(payload);
    hasher.Update(payload);
    hasher.UpdateByte(0U);
    proj.page.lines.push_back(LineSlice{
        .line_number = static_cast<std::int64_t>(current_line),
        .start_col = 1U,
        .byte_offset = offset,
        .byte_len = static_cast<std::uint32_t>(payload.size()),
    });
    ++proj.budget_used.lines;
    proj.budget_used.chars += codepoints;
    proj.budget_used.est_tokens = (proj.budget_used.chars + 3U) / 4U;
  }

  void HandleOverflowedLine(bool mid_line) {
    proj.has_more = true;
    stop_scanning = true;
    stopped_mid_line = mid_line;
    if (proj.budget_used.lines >= 1U) {
      proj.stop = BudgetExhausted{
          .next = ReadCursor{
              .line_offset = static_cast<std::int64_t>(current_line),
              .column_offset = 1U,
          }};
      return;
    }
    const CodepointSlice slice =
        SliceUtf8Codepoints(line_buf, budget.max_chars);
    CommitLineSlice(std::string_view{line_buf}.substr(0U, slice.byte_len),
                    slice.codepoints);
    proj.stop = LineTruncated{
        .next = ReadCursor{
            .line_offset = static_cast<std::int64_t>(current_line),
            .column_offset = slice.codepoints + 1U,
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
    const std::uint64_t line_cps =
        line_buf_codepoints + (request.raw ? term.size() : 0U);

    if (line_buf_overflowed ||
        proj.budget_used.chars + line_cps > budget.max_chars) {
      HandleOverflowedLine(/*mid_line=*/false);
      // This line's terminator was already consumed when flushing.
      ++completed_lines;
      in_current_line = false;
      line_buf.clear();
      line_buf_codepoints = 0;
      line_buf_overflowed = false;
      return;
    }

    if (request.raw && !term.empty()) {
      line_buf.append(term);
    }
    CommitLineSlice(line_buf, line_cps);
    line_buf.clear();
    line_buf_codepoints = 0;
    line_buf_overflowed = false;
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
            .next = ReadCursor{
                .line_offset = static_cast<std::int64_t>(current_line),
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

}  // namespace

std::expected<TextProjection, ReadError> ProjectText(
    ByteSourceView source, const FileIdentity& initial_identity,
    std::span<const std::byte> initial_peek, const TextClass& text_class,
    const ReadRequest& request, const ReadBudget& budget,
    const StopCheck& stop) {
  if (IsStopped(stop)) {
    return std::unexpected(Cancelled{});
  }
  if (request.line_offset <= 0) {
    return std::unexpected(
        InvalidArgument{.detail = "line_offset must be >= 1"});
  }
  if (budget.max_lines == 0U || budget.max_chars == 0U) {
    return std::unexpected(
        InvalidArgument{.detail = "read budget limits must be >= 1"});
  }

  // 0-byte empty file handling.
  if (initial_peek.empty()) {
    if (request.line_offset > 1) {
      return std::unexpected(OffsetOutOfRange{
          .requested_line = request.line_offset,
          .total_lines = 0U,
      });
    }
    PageHasher empty_hasher;
    return TextProjection{
        .page = {},
        .encoding = text_class.encoding,
        .line_endings = LineEndings::kNone,
        .has_bom = false,
        .lossy = false,
        .relative_tail_lines = false,
        .has_more = false,
        .total_lines = std::uint64_t{0},
        .bytes_scanned = 0U,
        .page_hash = empty_hasher.Finalize(),
        .budget_used = {},
        .stop = EmptyFile{},
    };
  }

  ProjectionState st{
      .request = request,
      .budget = budget,
      .start_line = static_cast<std::uint64_t>(request.line_offset),
  };
  st.proj.encoding = text_class.encoding;
  st.proj.has_bom = text_class.has_bom;
  st.decode.encoding = text_class.encoding;
  st.decode.strip_leading_bom = !request.raw;

  std::string decoded_chunk;
  std::vector<std::byte> read_buf(kPeekChunkBytes);
  std::uint64_t file_offset = initial_peek.size();
  const bool initial_eof = (initial_peek.size() < kPeekChunkBytes);
  std::size_t stop_pos_in_decoded = 0;

  // Process initial peek chunk (offset 0..initial_peek.size()).
  DecodeChunk(initial_peek, initial_eof, st.decode, decoded_chunk);
  st.proj.bytes_scanned = initial_peek.size();
  stop_pos_in_decoded = st.ProcessDecodedChunk(decoded_chunk);

  // Continue streaming 64 KiB chunks while needed.
  while (!st.stop_scanning && !initial_eof) {
    if (st.need_more_check) {
      auto more = PeekHasMoreBytes(source, file_offset, stop);
      if (!more.has_value()) {
        return std::unexpected(std::move(more.error()));
      }
      if (*more) {
        st.proj.has_more = true;
        st.proj.stop = LineLimitReached{
            .next = ReadCursor{
                .line_offset = static_cast<std::int64_t>(st.current_line),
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
    stop_pos_in_decoded = st.ProcessDecodedChunk(decoded_chunk);
  }

  // Handle EOF finalization if we didn't stop early.
  if (!st.stop_scanning) {
    DecodeChunk({}, /*is_eof=*/true, st.decode, decoded_chunk);
    if (!decoded_chunk.empty()) {
      stop_pos_in_decoded = st.ProcessDecodedChunk(decoded_chunk);
    }
    if (!st.stop_scanning && st.pending_cr) {
      st.pending_cr = false;
      st.FlushCompletedLine(LineEndings::kCr);
    }
    if (!st.stop_scanning && st.in_current_line) {
      st.FlushCompletedLine(LineEndings::kNone);
    }
  }

  st.proj.lossy = st.decode.lossy;
  st.proj.page_hash = st.hasher.Finalize();

  // Offset out of range check (reached EOF without emitting a single line).
  if (!st.stop_scanning && st.proj.page.lines.empty()) {
    const std::uint64_t total = st.completed_lines;
    if (total == 0U && request.line_offset == 1) {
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
  // For files <= 4 MiB, count remaining lines quickly for exact total_lines.
  if (initial_identity.size <= kSmallFileLineCountThreshold) {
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
