#include "ReadKernel.hpp"

#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/support/Utf8.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools::read_kernel {

namespace {

constexpr std::uint64_t kSymbolScanMaxBytes = std::uint64_t{1024} * 1024U;
constexpr std::size_t kSymbolMaxEntries = 24U;
constexpr std::size_t kSymbolMaxSigBytes = 36U;
constexpr std::size_t kSymbolMaxNoteBytes = 760U;

constexpr std::array<std::string_view, 17> kSymbolDefPrefixes = {{
    "export function ",
    "export class ",
    "export interface ",
    "export type ",
    "async def ",
    "pub struct ",
    "pub enum ",
    "pub fn ",
    "namespace ",
    "interface ",
    "function ",
    "struct ",
    "class ",
    "enum ",
    "func ",
    "def ",
    "fn ",
}};

bool HasAtMostOneIndentLevel(std::string_view line,
                             std::size_t& out_indent_len) noexcept {
  std::size_t spaces = 0U;
  std::size_t tabs = 0U;
  std::size_t i = 0U;
  while (i < line.size()) {
    if (line[i] == ' ') {
      ++spaces;
      ++i;
    } else if (line[i] == '\t') {
      ++tabs;
      ++i;
    } else {
      break;
    }
  }
  out_indent_len = i;
  if (tabs == 0U) return spaces <= 4U;
  if (spaces == 0U) return tabs <= 1U;
  return false;
}

bool MatchesSymbolDefPrefix(std::string_view trimmed) noexcept {
  for (const std::string_view prefix : kSymbolDefPrefixes) {
    if (trimmed.starts_with(prefix)) return true;
  }
  return false;
}

std::string FormatCompactSignature(std::string_view trimmed) {
  std::string collapsed;
  collapsed.reserve(std::min(trimmed.size(), kSymbolMaxSigBytes + 8U));
  bool prev_space = false;
  for (const char ch : trimmed) {
    if (ch == ' ' || ch == '\t') {
      if (!prev_space && !collapsed.empty()) {
        collapsed.push_back(' ');
        prev_space = true;
      }
    } else {
      collapsed.push_back(ch);
      prev_space = false;
    }
  }
  while (!collapsed.empty() &&
         (collapsed.back() == ' ' || collapsed.back() == '{' ||
          collapsed.back() == ':' || collapsed.back() == ';')) {
    collapsed.pop_back();
  }
  if (collapsed.size() > kSymbolMaxSigBytes) {
    const std::size_t cut =
        pike::utf8::SafeCutHead(collapsed, kSymbolMaxSigBytes);
    collapsed.resize(cut);
    while (!collapsed.empty() && collapsed.back() == ' ') {
      collapsed.pop_back();
    }
  }
  return SanitizeUtf8(collapsed);
}

std::string ExtractRemainingSymbolsJumpMap(const std::string& canonical_path,
                                           std::int64_t last_shown_line) {
  if (canonical_path.empty() || last_shown_line < 1) return {};
  const int raw_fd = ::open(canonical_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (raw_fd < 0) return {};
  pike::UniqueFd fd{raw_fd};

  std::string buf;
  buf.reserve(std::min<std::size_t>(kSymbolScanMaxBytes, 65536U));
  std::array<char, 16384> chunk{};
  while (buf.size() < kSymbolScanMaxBytes) {
    const std::size_t want =
        std::min<std::size_t>(chunk.size(), kSymbolScanMaxBytes - buf.size());
    const ssize_t n = ::read(fd.Get(), chunk.data(), want);
    if (n == 0) break;
    if (n < 0) {
      if (errno == EINTR) continue;
      return {};
    }
    buf.append(chunk.data(), static_cast<std::size_t>(n));
  }
  if (buf.empty()) return {};

  constexpr std::string_view kPrefix = "[Remaining symbols: ";
  constexpr std::string_view kSuffix = "]";
  std::string out{kPrefix};
  std::size_t count = 0U;
  std::int64_t line_no = 1;
  std::size_t pos = 0U;
  while (pos < buf.size() && count < kSymbolMaxEntries) {
    const std::size_t nl = buf.find('\n', pos);
    const std::size_t line_end = nl == std::string::npos ? buf.size() : nl;
    if (line_no > last_shown_line) {
      std::string_view line{buf.data() + pos, line_end - pos};
      if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);
      std::size_t indent_len = 0U;
      if (HasAtMostOneIndentLevel(line, indent_len)) {
        const std::string_view trimmed = line.substr(indent_len);
        if (MatchesSymbolDefPrefix(trimmed)) {
          const std::string sig = FormatCompactSignature(trimmed);
          if (!sig.empty()) {
            const std::string entry =
                pike::StrCat({"L", std::to_string(line_no), " ", sig});
            const std::size_t sep_len = count > 0U ? 2U : 0U;
            if (out.size() + sep_len + entry.size() + kSuffix.size() >
                kSymbolMaxNoteBytes) {
              break;
            }
            if (count > 0U) out += ", ";
            out += entry;
            ++count;
          }
        }
      }
    }
    if (nl == std::string::npos) break;
    pos = nl + 1U;
    ++line_no;
  }
  if (count == 0U) return {};
  out += kSuffix;
  return out;
}

constexpr std::array<std::string_view, 7> kFileKindNames = {
    "regular",     "directory",    "fifo",   "socket",
    "char_device", "block_device", "unknown"};
constexpr std::array<std::string_view, 3> kEncodingNames = {"utf-8", "utf-16le",
                                                            "utf-16be"};
constexpr std::array<std::string_view, 5> kLineEndingNames = {
    "none", "lf", "crlf", "cr", "mixed"};
constexpr std::array<std::string_view, 5> kImageMimeNames = {
    "image/png", "image/jpeg", "image/gif", "image/webp", "image/bmp"};
constexpr std::array<std::string_view, 3> kPastEofNames = {"none", "at_eof",
                                                           "tail_fallback"};
constexpr std::array<std::string_view, 5> kStopNames = {
    "end_of_file", "empty_file", "line_limit_reached", "budget_exhausted",
    "line_truncated"};

template <typename Enum, std::size_t N>
std::string_view EnumName(Enum e, const std::array<std::string_view, N>& names,
                          std::string_view fallback) noexcept {
  const auto i = static_cast<std::size_t>(e);
  return i < N ? names[i] : fallback;
}

std::string EffectiveDisplayPath(const ReadOutcome& outcome,
                                 const ReadRequest& req) {
  return SanitizeUtf8(!outcome.resolved_display_path.empty()
                          ? std::string_view{outcome.resolved_display_path}
                          : std::string_view{req.display_path});
}

std::string FormatByteSize(std::uint64_t bytes) {
  if (bytes < 1024U) return std::to_string(bytes) + " B";
  if (bytes < std::uint64_t{1024} * 1024U) {
    return std::to_string((bytes + 1023U) / 1024U) + " KB";
  }
  return pike::FormatFixed1(static_cast<double>(bytes) / (1024.0 * 1024.0)) +
         " MB";
}

constexpr std::string_view Plural(std::uint64_t n, std::string_view s,
                                  std::string_view p) noexcept {
  return n == 1U ? s : p;
}

std::optional<ReadCursor> NextCursorOf(const PageStop& stop) noexcept {
  if (const auto* s = std::get_if<LineLimitReached>(&stop)) return s->next;
  if (const auto* b = std::get_if<BudgetExhausted>(&stop)) return b->next;
  return std::nullopt;
}

std::optional<ReadCursor> NextTextCursor(const TextProjection& text) noexcept {
  if (text.line_truncated_cursor.has_value()) {
    return text.line_truncated_cursor;
  }
  return NextCursorOf(text.stop);
}

std::string FormatContinueArgs(const ReadCursor& next, const ReadRequest& req) {
  std::string out = "offset=" + std::to_string(next.offset);
  if (next.column_offset > 0) {
    out += ", column_offset=" + std::to_string(next.column_offset);
  }
  if (req.limit != kDefaultLineLimit) {
    out += ", limit=" + std::to_string(req.limit);
  }
  if (req.anchored) out += ", anchored=true";
  return out;
}

std::string FormatTextNotes(const ReadOutcome& outcome,
                            const TextProjection& text) {
  std::vector<std::string> notes;
  if (text.encoding != TextEncoding::kUtf8) {
    notes.push_back(pike::StrCat(
        {"decoded from ", EnumName(text.encoding, kEncodingNames, "utf-8"),
         "; edit/write expect UTF-8"}));
  } else if (text.has_bom) {
    notes.push_back("file has a UTF-8 BOM");
  }
  if (text.line_endings == LineEndings::kCrLf ||
      text.line_endings == LineEndings::kCr ||
      text.line_endings == LineEndings::kMixed) {
    notes.push_back(pike::StrCat(
        {"file uses ", EnumName(text.line_endings, kLineEndingNames, "none"),
         " line endings"}));
  }
  if (text.lossy) {
    notes.push_back("invalid byte sequences were replaced with U+FFFD");
  }
  if (outcome.mutated_during_read) {
    notes.push_back("file was modified externally during read");
  }
  if (notes.empty()) return {};
  std::string out = "[Note: ";
  for (std::size_t i = 0U; i < notes.size(); ++i) {
    if (i > 0U) out += "; ";
    out += notes[i];
  }
  return out + ".]";
}

std::string FormatTextHeader(const ReadOutcome& outcome,
                             const TextProjection& text,
                             std::string_view path) {
  if (std::holds_alternative<EmptyFile>(text.stop)) {
    return text.past_eof == PastEofKind::kAtEof
               ? pike::StrCat({"File: ", path, " (offset ",
                               std::to_string(text.requested_offset),
                               " is past EOF; empty file, 0 lines)"})
               : pike::StrCat({"File: ", path, " (empty file, 0 lines)"});
  }
  if (text.past_eof == PastEofKind::kAtEof) {
    const std::uint64_t total = text.total_lines.value_or(0U);
    return pike::StrCat({"File: ", path, " (offset ",
                         std::to_string(text.requested_offset),
                         " is past EOF; file has ", std::to_string(total), " ",
                         Plural(total, "line", "lines"), ")"});
  }
  if (text.past_eof == PastEofKind::kTailFallback && !text.page.lines.empty()) {
    const std::uint64_t total = text.total_lines.value_or(0U);
    std::string prefix = pike::StrCat(
        {"File: ", path, " (offset ", std::to_string(text.requested_offset),
         " is past EOF; file has ", std::to_string(total), " ",
         Plural(total, "line", "lines"), " — showing "});
    if (text.line_numbers_omitted) {
      const std::uint64_t c = text.page.lines.size();
      return pike::StrCat({prefix, "last ", std::to_string(c), " ",
                           Plural(c, "line", "lines"),
                           "; line numbers omitted)"});
    }
    return pike::StrCat(
        {prefix, "lines ", std::to_string(text.page.lines.front().line_number),
         "-", std::to_string(text.page.lines.back().line_number), ")"});
  }
  if (text.line_numbers_omitted) {
    const std::uint64_t c = text.page.lines.size();
    const std::string sz = FormatByteSize(outcome.identity.size);
    return text.has_more
               ? pike::StrCat({"File: ", path, " (showing ", std::to_string(c),
                               " ", Plural(c, "line", "lines"),
                               " from tail of ", sz,
                               " file; line numbers omitted, truncated)"})
               : pike::StrCat({"File: ", path, " (last ", std::to_string(c),
                               " ", Plural(c, "line", "lines"), " of ", sz,
                               " file; line numbers omitted)"});
  }
  if (text.page.lines.empty()) {
    return pike::StrCat({"File: ", path, " (0 lines)"});
  }
  const std::int64_t first = text.page.lines.front().line_number;
  const std::int64_t last = text.page.lines.back().line_number;
  if (text.total_lines.has_value()) {
    const std::string_view suffix =
        text.has_more ? ", truncated" : (first > 1 ? ", end of file" : "");
    return pike::StrCat({"File: ", path, " (lines ", std::to_string(first), "-",
                         std::to_string(last), " of ",
                         std::to_string(*text.total_lines), suffix, ")"});
  }
  return pike::StrCat({"File: ", path, " (lines ", std::to_string(first), "-",
                       std::to_string(last), " of ",
                       FormatByteSize(outcome.identity.size), " file, ",
                       text.has_more ? "truncated" : "end of file", ")"});
}

std::string FormatRangeFooter(const ReadOutcome& outcome,
                              const TextProjection& text,
                              const ReadRequest& req) {
  if (text.past_eof == PastEofKind::kTailFallback && !text.page.lines.empty()) {
    const std::uint64_t total = text.total_lines.value_or(0U);
    if (text.line_numbers_omitted) {
      const std::uint64_t c = text.page.lines.size();
      return pike::StrCat({"[offset ", std::to_string(text.requested_offset),
                           " is past EOF; file has ", std::to_string(total),
                           " ", Plural(total, "line", "lines"),
                           " — showing last ", std::to_string(c), " ",
                           Plural(c, "line", "lines"),
                           "; line numbers omitted]"});
    }
    return pike::StrCat(
        {"[offset ", std::to_string(text.requested_offset),
         " is past EOF; file has ", std::to_string(total), " ",
         Plural(total, "line", "lines"), " — showing lines ",
         std::to_string(text.page.lines.front().line_number), "-",
         std::to_string(text.page.lines.back().line_number), "]"});
  }
  if (text.line_numbers_omitted) {
    const std::uint64_t c = text.page.lines.size();
    const std::string sz = FormatByteSize(outcome.identity.size);
    return text.has_more
               ? pike::StrCat({"[Showing ", std::to_string(c), " ",
                               Plural(c, "line", "lines"), " from tail of ", sz,
                               " file; line numbers omitted, truncated]"})
               : pike::StrCat({"[Last ", std::to_string(c), " ",
                               Plural(c, "line", "lines"), " of ", sz,
                               " file; line numbers omitted]"});
  }
  if (text.page.lines.empty()) {
    return {};
  }
  const std::int64_t first = text.page.lines.front().line_number;
  const std::int64_t last = text.page.lines.back().line_number;
  if (text.has_more || text.line_truncated_cursor.has_value()) {
    const auto next = NextTextCursor(text);
    std::string range =
        text.total_lines.has_value()
            ? pike::StrCat({"Showing lines ", std::to_string(first), "-",
                            std::to_string(last), " of ",
                            std::to_string(*text.total_lines)})
            : pike::StrCat({"Showing lines ", std::to_string(first), "-",
                            std::to_string(last), " of ",
                            FormatByteSize(outcome.identity.size),
                            " file (scanned ",
                            FormatByteSize(text.bytes_scanned), " / ",
                            FormatByteSize(outcome.identity.size), ")"});
    if (next.has_value()) {
      return pike::StrCat({"[", range, ". Continue with ",
                           FormatContinueArgs(*next, req), ".]"});
    }
    return pike::StrCat({"[", range,
                         ". Line exceeded page budget; showing prefix. Inspect "
                         "full line with bash/jq/python.]"});
  }
  if (first > 1) {
    return text.total_lines.has_value()
               ? pike::StrCat({"[Lines ", std::to_string(first), "-",
                               std::to_string(last), " of ",
                               std::to_string(*text.total_lines),
                               " (end of file).]"})
               : pike::StrCat({"[Lines ", std::to_string(first), "-",
                               std::to_string(last), " of ",
                               FormatByteSize(outcome.identity.size),
                               " file (end of file).]"});
  }
  return {};
}

std::string FormatContinuationFooter(
    const PageStop& stop, const ReadRequest& req, std::string_view label,
    std::optional<std::pair<std::uint64_t, std::uint64_t>> unknown_scan = {}) {
  return std::visit(
      pike::Overloaded{
          [](const EndOfFile&) -> std::string { return {}; },
          [](const EmptyFile&) -> std::string { return {}; },
          [&](const LineLimitReached& s) {
            return pike::StrCat({"[", label, " limit reached. Continue with ",
                                 FormatContinueArgs(s.next, req), ".]"});
          },
          [&](const BudgetExhausted& s) {
            if (unknown_scan.has_value()) {
              return pike::StrCat({"[Truncated at budget limit (scanned ",
                                   FormatByteSize(unknown_scan->first), " / ",
                                   FormatByteSize(unknown_scan->second),
                                   "). Continue with ",
                                   FormatContinueArgs(s.next, req), ".]"});
            }
            return pike::StrCat({"[Truncated at budget limit. Continue with ",
                                 FormatContinueArgs(s.next, req), ".]"});
          },
          [](const LineTruncated&) -> std::string { return {}; },
      },
      stop);
}

void WriteCommonHeader(pike::json::Writer& w, std::string_view canon,
                       FileKind file_kind, const FileIdentity& id,
                       std::uint64_t page_hash) {
  w.Field("canonical_path", canon);
  w.Field("file_kind", EnumName(file_kind, kFileKindNames, "unknown"));
  w.BeginObject("file_identity");
  w.Field("dev", id.dev);
  w.Field("ino", id.ino);
  w.Field("size", id.size);
  w.Field("mtime_ns", id.mtime_ns);
  w.EndObject();
  w.Field("page_hash", pike::FormatHex16(page_hash));
}

void WriteStopBudgetAndNext(
    pike::json::Writer& w, const PageStop& stop, const BudgetUsage& budget,
    std::string_view disp, const ReadRequest& req,
    const std::optional<ReadCursor>& line_truncated_cursor = std::nullopt) {
  w.Field("page_stop", kStopNames[stop.index()]);
  w.BeginObject("budget_used");
  w.Field("lines", budget.lines);
  w.Field("chars", budget.chars);
  w.Field("est_tokens", budget.est_tokens);
  w.EndObject();
  const auto next = line_truncated_cursor.has_value() ? line_truncated_cursor
                                                      : NextCursorOf(stop);
  if (next.has_value()) {
    w.BeginObject("next_read");
    w.Field("path", disp);
    w.Field("offset", next->offset);
    if (next->column_offset > 0) {
      w.Field("column_offset", next->column_offset);
    }
    w.Field("limit", req.limit);
    if (req.anchored) w.Field("anchored", true);
    w.EndObject();
  }
}

pike::Result<std::string> RenderTextModelView(const ReadOutcome& outcome,
                                              const TextProjection& text,
                                              std::string_view path,
                                              const ReadRequest& req) {
  if (text.past_eof == PastEofKind::kAtEof ||
      std::holds_alternative<EmptyFile>(text.stop)) {
    return FormatTextHeader(outcome, text, path);
  }
  std::string out;
  if (req.anchored && text.snapshot_hash.has_value()) {
    pike::StrAppend(out, {"Anchored file: ", path, " (snapshot ",
                          FormatReadSnapshot(*text.snapshot_hash), ")\n"});
  }
  if (!text.page.lines.empty()) {
    out.reserve(text.page.arena.size() + text.page.lines.size());
    for (const LineSlice& s : text.page.lines) {
      if (req.anchored) {
        pike::StrAppend(out, {std::to_string(s.line_number), "\t"});
      }
      out.append(text.page.arena, s.byte_offset, s.byte_len);
      if (s.soft_truncated_kept_chars > 0U) {
        pike::StrAppend(out,
                        {" ... [line truncated at ",
                         std::to_string(s.soft_truncated_kept_chars),
                         " chars; inspect full line with bash/jq/python]"});
      }
      out.push_back('\n');
    }
  }
  const bool is_full_from_start =
      text.past_eof == PastEofKind::kNone && !text.line_numbers_omitted &&
      !text.has_more && !text.line_truncated_cursor.has_value() &&
      !text.page.lines.empty() && text.page.lines.front().line_number == 1;
  const std::string range_footer =
      is_full_from_start && !std::holds_alternative<LineTruncated>(text.stop)
          ? std::string{}
          : FormatRangeFooter(outcome, text, req);
  std::string symbols_footer;
  if (!text.page.lines.empty() && text.page.lines.front().line_number == 1 &&
      text.has_more && !text.line_numbers_omitted &&
      !outcome.canonical_path.empty() &&
      outcome.identity.size <= kSymbolScanMaxBytes &&
      text.encoding == TextEncoding::kUtf8) {
    symbols_footer = ExtractRemainingSymbolsJumpMap(
        outcome.canonical_path, text.page.lines.back().line_number);
  }
  for (const std::string& footer : {
           range_footer,
           symbols_footer,
           FormatTextNotes(outcome, text),
       }) {
    if (!footer.empty()) {
      if (!out.empty() && out.back() != '\n') out.push_back('\n');
      out += footer;
    }
  }
  return out;
}

}  // namespace

std::string_view ImageMimeName(ImageMime mime) noexcept {
  return EnumName(mime, kImageMimeNames, "image/png");
}

pike::Result<std::string> RenderModelView(const ReadOutcome& outcome,
                                          const ReadRequest& raw_request) {
  const ReadRequest req = NormalizeReadRequest(raw_request);
  const std::string path = EffectiveDisplayPath(outcome, req);
  return std::visit(
      pike::Overloaded{
          [&](const ImageProjection& img) -> pike::Result<std::string> {
            std::string out = pike::StrCat(
                {"File: ", path, " (", ImageMimeName(img.mime), ", ",
                 std::to_string(img.width), "x", std::to_string(img.height),
                 ", ", std::to_string(img.bytes.size()), " bytes)"});
            if (img.was_resized) {
              const std::string scale_note =
                  pike::FormatResizedImageDimensionNote(img.original_width,
                                                        img.original_height,
                                                        img.width, img.height);
              if (!scale_note.empty()) {
                out.push_back('\n');
                out += scale_note;
              }
            }
            return out;
          },
          [&](const PdfProjection& pdf) -> pike::Result<std::string> {
            if (pdf.page_count.has_value()) {
              return pike::StrCat({"File: ", path, " (application/pdf, ",
                                   std::to_string(*pdf.page_count), " ",
                                   Plural(*pdf.page_count, "page", "pages"),
                                   ", ", std::to_string(pdf.bytes.size()),
                                   " bytes)"});
            }
            return pike::StrCat({"File: ", path, " (application/pdf, ",
                                 std::to_string(pdf.bytes.size()), " bytes)"});
          },
          [&](const DirectoryProjection& dir) -> pike::Result<std::string> {
            if (std::holds_alternative<EmptyFile>(dir.stop)) {
              return dir.past_end
                         ? pike::StrCat({"Directory: ", path, " (offset ",
                                         std::to_string(dir.requested_offset),
                                         " is past the end; empty directory, ",
                                         "0 entries)"})
                         : pike::StrCat({"Directory: ", path,
                                         " (empty directory, 0 entries)"});
            }
            if (dir.past_end) {
              return pike::StrCat(
                  {"Directory: ", path, " (offset ",
                   std::to_string(dir.requested_offset),
                   " is past the end; directory has ",
                   std::to_string(dir.total_entries), " ",
                   Plural(dir.total_entries, "entry", "entries"), ")"});
            }
            const std::uint64_t end_e =
                dir.entries.empty()
                    ? 0U
                    : (dir.start_entry + dir.entries.size() - 1U);
            const std::string_view suffix =
                dir.has_more
                    ? ", truncated"
                    : (dir.start_entry > 1U ? ", end of directory" : "");
            std::string out = pike::StrCat(
                {"Directory: ", path, " (entries ",
                 std::to_string(dir.start_entry), "-", std::to_string(end_e),
                 " of ", std::to_string(dir.total_entries), suffix, ")\n"});
            for (const std::string& e : dir.entries) {
              out += SanitizeUtf8(e);
              out.push_back('\n');
            }
            if (const std::string cont =
                    FormatContinuationFooter(dir.stop, req, "Entry");
                !cont.empty()) {
              out += cont;
            }
            return out;
          },
          [&](const TextProjection& text) -> pike::Result<std::string> {
            return RenderTextModelView(outcome, text, path, req);
          },
      },
      outcome.content);
}

pike::Result<std::string> RenderScriptReadRawText(
    const ReadOutcome& outcome, const ReadRequest& raw_request) {
  const ReadRequest req = NormalizeReadRequest(raw_request);
  const std::string path = EffectiveDisplayPath(outcome, req);
  if (req.anchored) return RenderModelView(outcome, raw_request);
  return std::visit(
      pike::Overloaded{
          [&](const ImageProjection&) -> pike::Result<std::string> {
            return RenderModelView(outcome, raw_request);
          },
          [&](const PdfProjection&) -> pike::Result<std::string> {
            return RenderModelView(outcome, raw_request);
          },
          [&](const DirectoryProjection& dir) -> pike::Result<std::string> {
            if (dir.past_end || dir.entries.empty()) {
              return RenderModelView(outcome, raw_request);
            }
            std::string out;
            for (std::size_t i = 0U; i < dir.entries.size(); ++i) {
              if (i > 0U) out.push_back('\n');
              out += SanitizeUtf8(dir.entries[i]);
            }
            if (const std::string cont =
                    FormatContinuationFooter(dir.stop, req, "Entry");
                !cont.empty()) {
              if (!out.empty()) out += "\n\n";
              out += cont;
            }
            return out;
          },
          [&](const TextProjection& text) -> pike::Result<std::string> {
            if (std::holds_alternative<EmptyFile>(text.stop)) {
              return std::string{};
            }
            if (text.past_eof == PastEofKind::kAtEof) {
              return FormatTextHeader(outcome, text, path);
            }
            std::string out;
            if (!text.page.lines.empty()) {
              out.reserve(text.page.arena.size() + text.page.lines.size());
              for (std::size_t i = 0U; i < text.page.lines.size(); ++i) {
                if (i > 0U) out.push_back('\n');
                const LineSlice& s = text.page.lines[i];
                out.append(text.page.arena, s.byte_offset, s.byte_len);
                if (s.soft_truncated_kept_chars > 0U) {
                  pike::StrAppend(
                      out, {" ... [line truncated at ",
                            std::to_string(s.soft_truncated_kept_chars),
                            " chars; inspect full line with bash/jq/python]"});
                }
              }
            }
            const auto unknown_scan =
                !text.total_lines.has_value()
                    ? std::optional<std::pair<
                          std::uint64_t, std::uint64_t>>{{text.bytes_scanned,
                                                          outcome.identity
                                                              .size}}
                    : std::nullopt;
            if (const std::string cont = FormatContinuationFooter(
                    text.stop, req, "Line", unknown_scan);
                !cont.empty()) {
              if (!out.empty()) out += "\n\n";
              out += cont;
            }
            return out;
          },
      },
      outcome.content);
}

pike::Result<std::string> RenderStructuredJson(const ReadOutcome& outcome,
                                               const ReadRequest& raw_request) {
  const ReadRequest req = NormalizeReadRequest(raw_request);
  const std::string disp = EffectiveDisplayPath(outcome, req);
  const std::string canon = SanitizeUtf8(outcome.canonical_path);

  pike::json::Writer w;
  w.BeginObject();
  std::visit(
      pike::Overloaded{
          [&](const TextProjection& text) {
            WriteCommonHeader(w, canon, outcome.file_kind, outcome.identity,
                              text.page_hash);
            w.Field("mutated_during_read", outcome.mutated_during_read);
            w.Field("encoding",
                    EnumName(text.encoding, kEncodingNames, "utf-8"));
            w.Field("line_endings",
                    EnumName(text.line_endings, kLineEndingNames, "none"));
            w.Field("bom", text.has_bom);
            w.Field("lossy", text.lossy);
            w.BeginObject("range_returned");
            w.Field("start_line", text.page.lines.empty()
                                      ? std::int64_t{0}
                                      : text.page.lines.front().line_number);
            w.Field("end_line", text.page.lines.empty()
                                    ? std::int64_t{0}
                                    : text.page.lines.back().line_number);
            w.Field("line_count", text.page.lines.size());
            w.OptField("total_lines", text.total_lines);
            w.Field("bytes_scanned", text.bytes_scanned);
            w.Field("line_numbers_omitted", text.line_numbers_omitted);
            w.Field("past_eof", EnumName(text.past_eof, kPastEofNames, "none"));
            if (text.snapshot_hash.has_value()) {
              w.Field("snapshot", FormatReadSnapshot(*text.snapshot_hash));
            }
            if (req.anchored) w.Field("anchored", true);
            w.EndObject();
            WriteStopBudgetAndNext(w, text.stop, text.budget_used, disp, req,
                                   text.line_truncated_cursor);
          },
          [&](const DirectoryProjection& dir) {
            WriteCommonHeader(w, canon, outcome.file_kind, outcome.identity,
                              dir.page_hash);
            w.BeginObject("range_returned");
            w.Field("start_entry", dir.start_entry);
            w.Field("end_entry",
                    dir.entries.empty()
                        ? std::uint64_t{0}
                        : (dir.start_entry + dir.entries.size() - 1U));
            w.Field("entry_count", dir.entries.size());
            w.Field("total_entries", dir.total_entries);
            w.Field("past_end", dir.past_end);
            w.EndObject();
            WriteStopBudgetAndNext(w, dir.stop, dir.budget_used, disp, req);
          },
          [&](const ImageProjection& img) {
            WriteCommonHeader(w, canon, outcome.file_kind, outcome.identity,
                              img.page_hash);
            w.Field("mutated_during_read", outcome.mutated_during_read);
            w.BeginObject("image_meta");
            w.Field("mime_type", ImageMimeName(img.mime));
            w.Field("width", img.width);
            w.Field("height", img.height);
            w.Field("byte_size", img.bytes.size());
            if (img.was_resized) {
              w.Field("resized", true);
              w.Field("original_width", img.original_width);
              w.Field("original_height", img.original_height);
            }
            w.EndObject();
          },
          [&](const PdfProjection& pdf) {
            WriteCommonHeader(w, canon, outcome.file_kind, outcome.identity,
                              pdf.page_hash);
            w.Field("mutated_during_read", outcome.mutated_during_read);
            w.BeginObject("pdf_meta");
            w.Field("mime_type", "application/pdf");
            w.Field("byte_size", pdf.bytes.size());
            w.OptField("page_count", pdf.page_count);
            w.EndObject();
          },
      },
      outcome.content);
  w.EndObject();
  return w.Finish();
}

pike::Result<std::string> RenderScriptReadJson(const ReadOutcome& outcome,
                                               const ReadRequest& raw_request) {
  const ReadRequest req = NormalizeReadRequest(raw_request);
  const std::string path = EffectiveDisplayPath(outcome, req);
  return std::visit(
      pike::Overloaded{
          [&](const TextProjection& text) -> pike::Result<std::string> {
            pike::json::Writer w;
            w.BeginObject();
            w.Field("path", path);
            w.Field("kind", "file");
            w.OptField("total_lines", text.total_lines);
            w.Field("start_line", text.page.lines.empty()
                                      ? std::int64_t{0}
                                      : text.page.lines.front().line_number);
            w.BeginArray("lines");
            for (const LineSlice& line : text.page.lines) {
              w.Elem(std::string_view{text.page.arena}.substr(line.byte_offset,
                                                              line.byte_len));
            }
            w.EndArray();
            if (const auto next = NextTextCursor(text); next.has_value()) {
              w.Field("next_offset", next->offset);
              if (next->column_offset > 0) {
                w.Field("next_column_offset", next->column_offset);
              }
            }
            if (text.snapshot_hash.has_value()) {
              w.Field("snapshot", FormatReadSnapshot(*text.snapshot_hash));
            }
            if (req.anchored) w.Field("anchored", true);
            w.Field("truncated",
                    text.has_more ||
                        std::ranges::any_of(
                            text.page.lines, [](const LineSlice& line) {
                              return line.soft_truncated_kept_chars > 0U;
                            }));
            w.EndObject();
            return w.Finish();
          },
          [&](const DirectoryProjection& dir) -> pike::Result<std::string> {
            pike::json::Writer w;
            w.BeginObject();
            w.Field("path", path);
            w.Field("kind", "directory");
            w.Field("total_entries", dir.total_entries);
            w.Field("start_entry", dir.start_entry);
            w.BeginArray("entries");
            for (const std::string& entry : dir.entries) {
              const bool is_dir = entry.ends_with('/');
              std::string_view name{entry};
              if (is_dir) name.remove_suffix(1U);
              w.BeginObject();
              w.Field("name", name);
              w.Field("is_dir", is_dir);
              w.EndObject();
            }
            w.EndArray();
            if (const auto next = NextCursorOf(dir.stop); next.has_value()) {
              w.Field("next_offset", next->offset);
            }
            w.Field("truncated", dir.has_more);
            w.EndObject();
            return w.Finish();
          },
          [&](const ImageProjection& img) -> pike::Result<std::string> {
            pike::json::Writer w;
            w.BeginObject();
            w.Field("type", "image");
            w.Field("path", path);
            w.Field("mimeType", ImageMimeName(img.mime));
            w.Field("data",
                    pike::Base64Encode(std::span<const std::uint8_t>{
                        reinterpret_cast<const std::uint8_t*>(img.bytes.data()),
                        img.bytes.size()}));
            w.Field("width", img.width);
            w.Field("height", img.height);
            if (img.was_resized) {
              const std::string note = pike::FormatResizedImageDimensionNote(
                  img.original_width, img.original_height, img.width,
                  img.height);
              if (!note.empty()) {
                w.Field("note", note);
              }
            }
            w.EndObject();
            return w.Finish();
          },
          [&](const PdfProjection& pdf) -> pike::Result<std::string> {
            pike::json::Writer w;
            w.BeginObject();
            w.Field("type", "document");
            w.Field("path", path);
            w.Field("mimeType", "application/pdf");
            w.Field("byte_size", pdf.bytes.size());
            w.OptField("page_count", pdf.page_count);
            w.EndObject();
            return w.Finish();
          },
      },
      outcome.content);
}

pike::Error RenderReadError(const ReadError& error,
                            std::string_view display_path) {
  const std::string p = SanitizeUtf8(display_path);
  auto img_prefix = [&](ImageMime mime, std::uint32_t w, std::uint32_t h,
                        std::uint64_t sz) {
    return pike::StrCat({"cannot read image '", p, "' (", ImageMimeName(mime),
                         ", ", std::to_string(w), "x", std::to_string(h), ", ",
                         std::to_string(sz), " bytes): "});
  };
  return std::visit(
      pike::Overloaded{
          [](const InvalidArgument& e) {
            return pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                                   "read: " + SanitizeUtf8(e.detail));
          },
          [&](const NotFound& e) {
            std::string msg = pike::StrCat(
                {"cannot open '", p, "': No such file or directory"});
            if (!e.detail.empty()) msg += "\n" + SanitizeUtf8(e.detail);
            return pike::MakeError(pike::ErrorCode::kNotFound, std::move(msg));
          },
          [&](const PermissionDenied&) {
            return pike::MakeError(
                pike::ErrorCode::kPermissionDenied,
                pike::StrCat({"cannot open '", p, "': Permission denied"}));
          },
          [&](const UnsupportedFileKind& e) {
            return pike::MakeError(
                pike::ErrorCode::kInvalidArgument,
                pike::StrCat({"cannot open '", p, "': unsupported file kind (",
                              EnumName(e.kind, kFileKindNames, "unknown"),
                              "), not a regular file or directory"}));
          },
          [&](const BinaryFile& e) {
            return pike::MakeError(
                pike::ErrorCode::kToolExecutionFailed,
                pike::StrCat({"cannot read '", p, "': binary file (",
                              e.detected_kind, ", ",
                              std::to_string(e.size_bytes), " bytes)"}));
          },
          [&](const PdfTooLarge& e) {
            return pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                   pike::StrCat({"cannot read PDF '", p, "' (",
                                                 std::to_string(e.size_bytes),
                                                 " bytes): ", e.reason}));
          },
          [&](const ImageTooLarge& e) {
            return pike::MakeError(
                pike::ErrorCode::kToolExecutionFailed,
                img_prefix(e.mime, e.width, e.height, e.size_bytes) +
                    "image exceeds size/dimension limit; " + e.resize_hint);
          },
          [&](const MalformedImage& e) {
            return pike::MakeError(
                pike::ErrorCode::kToolExecutionFailed,
                pike::StrCat({"cannot read image '", p, "' (",
                              ImageMimeName(e.mime), "): malformed image (",
                              e.reason, ")"}));
          },
          [&](const ImageMutatedDuringRead&) {
            return pike::MakeError(
                pike::ErrorCode::kIoError,
                pike::StrCat(
                    {"cannot read image '", p,
                     "': file was modified concurrently during read"}));
          },
          [](const Cancelled&) {
            return pike::MakeError(pike::ErrorCode::kCancelled,
                                   "Operation aborted");
          },
          [&](const IoError& e) {
            return pike::MakeError(pike::ErrorCode::kIoError,
                                   pike::StrCat({"cannot read '", p, "': ",
                                                 std::strerror(e.err_no)}))
                .WithSysOrHttpCode(e.err_no);
          },
      },
      error);
}

}  // namespace pike::tools::read_kernel
