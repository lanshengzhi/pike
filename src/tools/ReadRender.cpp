#include "ReadInternal.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/StrFormat.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools::read_kernel {

namespace render_wire {

struct RangeReturnedWire {
  std::int64_t start_line{0};
  std::int64_t end_line{0};
  std::uint64_t line_count{0};
  std::optional<std::uint64_t> total_lines{};
  std::uint64_t bytes_scanned{0};
  bool line_numbers_omitted{false};
  std::string past_eof{};
};

struct DirectoryRangeWire {
  std::uint64_t start_entry{0};
  std::uint64_t end_entry{0};
  std::uint64_t entry_count{0};
  std::uint64_t total_entries{0};
  bool past_end{false};
};

struct TextStructuredWire {
  std::string canonical_path{};
  std::string file_kind{};
  FileIdentity file_identity{};
  std::string page_hash{};
  bool mutated_during_read{false};
  std::string encoding{};
  std::string line_endings{};
  bool bom{false};
  bool lossy{false};
  RangeReturnedWire range_returned{};
  std::string page_stop{};
  BudgetUsage budget_used{};
  std::optional<tool_wire::ReadWire> next_read{};
};

struct DirectoryStructuredWire {
  std::string canonical_path{};
  std::string file_kind{};
  FileIdentity file_identity{};
  std::string page_hash{};
  DirectoryRangeWire range_returned{};
  std::string page_stop{};
  BudgetUsage budget_used{};
  std::optional<tool_wire::ReadWire> next_read{};
};

struct ImageMetaWire {
  std::string mime_type{};
  std::uint32_t width{0};
  std::uint32_t height{0};
  std::uint64_t byte_size{0};
};

struct ImageStructuredWire {
  std::string canonical_path{};
  std::string file_kind{};
  FileIdentity file_identity{};
  std::string page_hash{};
  bool mutated_during_read{false};
  ImageMetaWire image_meta{};
};

}  // namespace render_wire

namespace {

constexpr std::string_view kLineArrow = "\xE2\x86\x92";

constexpr std::array<std::string_view, 7> kFileKindNames = {
    "regular",     "directory",    "fifo",   "socket",
    "char_device", "block_device", "unknown"};
constexpr std::array<std::string_view, 3> kEncodingNames = {"utf-8", "utf-16le",
                                                            "utf-16be"};
constexpr std::array<std::string_view, 5> kLineEndingNames = {
    "none", "lf", "crlf", "cr", "mixed"};
constexpr std::array<std::string_view, 4> kImageMimeNames = {
    "image/png", "image/jpeg", "image/gif", "image/webp"};
constexpr std::array<std::string_view, 3> kPastEofNames = {"none", "at_eof",
                                                           "tail_fallback"};

std::string_view FileKindName(FileKind k) noexcept {
  const auto i = static_cast<std::size_t>(k);
  return i < kFileKindNames.size() ? kFileKindNames[i] : "unknown";
}
std::string_view TextEncodingName(TextEncoding e) noexcept {
  const auto i = static_cast<std::size_t>(e);
  return i < kEncodingNames.size() ? kEncodingNames[i] : "utf-8";
}
std::string_view LineEndingsName(LineEndings e) noexcept {
  const auto i = static_cast<std::size_t>(e);
  return i < kLineEndingNames.size() ? kLineEndingNames[i] : "none";
}
std::string_view PastEofKindName(PastEofKind k) noexcept {
  const auto i = static_cast<std::size_t>(k);
  return i < kPastEofNames.size() ? kPastEofNames[i] : "none";
}

std::string_view PageStopName(const PageStop& stop) noexcept {
  static constexpr std::array<std::string_view, 5> kStopNames = {
      "end_of_file", "empty_file", "line_limit_reached", "budget_exhausted",
      "line_truncated"};
  return kStopNames[stop.index()];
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

std::string_view Plural(std::uint64_t n, std::string_view s,
                        std::string_view p) noexcept {
  return n == 1U ? s : p;
}

std::optional<tool_wire::ReadWire> BuildNextRead(const PageStop& stop,
                                                 std::string_view display_path,
                                                 const ReadRequest& req) {
  std::optional<ReadCursor> next;
  if (const auto* s = std::get_if<LineLimitReached>(&stop))
    next = s->next;
  else if (const auto* b = std::get_if<BudgetExhausted>(&stop))
    next = b->next;
  if (!next.has_value()) return std::nullopt;
  return tool_wire::ReadWire{
      .path = std::string{display_path},
      .offset = next->offset,
      .limit = req.limit,
  };
}

std::string FormatContinueArgs(const ReadCursor& next, const ReadRequest& req) {
  return req.limit != kDefaultLineLimit
             ? pike::StrCat({"offset=", std::to_string(next.offset),
                             ", limit=", std::to_string(req.limit)})
             : pike::StrCat({"offset=", std::to_string(next.offset)});
}

std::string FormatTextNotes(const ReadOutcome& outcome,
                            const TextProjection& text) {
  std::vector<std::string> notes;
  if (text.encoding != TextEncoding::kUtf8) {
    notes.push_back(
        pike::StrCat({"decoded from ", TextEncodingName(text.encoding),
                      "; edit/write expect UTF-8"}));
  } else if (text.has_bom) {
    notes.push_back("file has a UTF-8 BOM");
  }
  if (text.line_endings == LineEndings::kCrLf ||
      text.line_endings == LineEndings::kCr ||
      text.line_endings == LineEndings::kMixed) {
    notes.push_back(pike::StrCat(
        {"file uses ", LineEndingsName(text.line_endings), " line endings"}));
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
    if (text.line_numbers_omitted) {
      const std::uint64_t c = text.page.lines.size();
      return pike::StrCat(
          {"File: ", path, " (offset ", std::to_string(text.requested_offset),
           " is past EOF; file has ", std::to_string(total), " ",
           Plural(total, "line", "lines"), " — showing last ",
           std::to_string(c), " ", Plural(c, "line", "lines"),
           "; line numbers omitted)"});
    }
    return pike::StrCat(
        {"File: ", path, " (offset ", std::to_string(text.requested_offset),
         " is past EOF; file has ", std::to_string(total), " ",
         Plural(total, "line", "lines"), " — showing lines ",
         std::to_string(text.page.lines.front().line_number), "-",
         std::to_string(text.page.lines.back().line_number), ")"});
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
          [](const LineTruncated&) -> std::string {
            return "[Line exceeded page budget; showing prefix. Inspect full "
                   "line with bash/jq/python.]";
          },
      },
      stop);
}

void WriteFileIdentity(pike::json::Writer& w, const FileIdentity& id) {
  w.BeginObject("file_identity");
  w.Field("dev", id.dev);
  w.Field("ino", id.ino);
  w.Field("size", id.size);
  w.Field("mtime_ns", id.mtime_ns);
  w.EndObject();
}

void WriteBudgetUsage(pike::json::Writer& w, const BudgetUsage& b) {
  w.BeginObject("budget_used");
  w.Field("lines", b.lines);
  w.Field("chars", b.chars);
  w.Field("est_tokens", b.est_tokens);
  w.EndObject();
}

void WriteOptNextRead(pike::json::Writer& w,
                      const std::optional<tool_wire::ReadWire>& next) {
  if (!next.has_value()) {
    return;
  }
  w.BeginObject("next_read");
  w.OptField("path", next->path);
  w.OptField("offset", next->offset);
  w.OptField("limit", next->limit);
  w.EndObject();
}

void WriteStructuredWire(pike::json::Writer& w,
                         const render_wire::TextStructuredWire& wire) {
  w.BeginObject();
  w.Field("canonical_path", wire.canonical_path);
  w.Field("file_kind", wire.file_kind);
  WriteFileIdentity(w, wire.file_identity);
  w.Field("page_hash", wire.page_hash);
  w.Field("mutated_during_read", wire.mutated_during_read);
  w.Field("encoding", wire.encoding);
  w.Field("line_endings", wire.line_endings);
  w.Field("bom", wire.bom);
  w.Field("lossy", wire.lossy);
  w.BeginObject("range_returned");
  w.Field("start_line", wire.range_returned.start_line);
  w.Field("end_line", wire.range_returned.end_line);
  w.Field("line_count", wire.range_returned.line_count);
  w.OptField("total_lines", wire.range_returned.total_lines);
  w.Field("bytes_scanned", wire.range_returned.bytes_scanned);
  w.Field("line_numbers_omitted", wire.range_returned.line_numbers_omitted);
  w.Field("past_eof", wire.range_returned.past_eof);
  w.EndObject();
  w.Field("page_stop", wire.page_stop);
  WriteBudgetUsage(w, wire.budget_used);
  WriteOptNextRead(w, wire.next_read);
  w.EndObject();
}

void WriteStructuredWire(pike::json::Writer& w,
                         const render_wire::DirectoryStructuredWire& wire) {
  w.BeginObject();
  w.Field("canonical_path", wire.canonical_path);
  w.Field("file_kind", wire.file_kind);
  WriteFileIdentity(w, wire.file_identity);
  w.Field("page_hash", wire.page_hash);
  w.BeginObject("range_returned");
  w.Field("start_entry", wire.range_returned.start_entry);
  w.Field("end_entry", wire.range_returned.end_entry);
  w.Field("entry_count", wire.range_returned.entry_count);
  w.Field("total_entries", wire.range_returned.total_entries);
  w.Field("past_end", wire.range_returned.past_end);
  w.EndObject();
  w.Field("page_stop", wire.page_stop);
  WriteBudgetUsage(w, wire.budget_used);
  WriteOptNextRead(w, wire.next_read);
  w.EndObject();
}

void WriteStructuredWire(pike::json::Writer& w,
                         const render_wire::ImageStructuredWire& wire) {
  w.BeginObject();
  w.Field("canonical_path", wire.canonical_path);
  w.Field("file_kind", wire.file_kind);
  WriteFileIdentity(w, wire.file_identity);
  w.Field("page_hash", wire.page_hash);
  w.Field("mutated_during_read", wire.mutated_during_read);
  w.BeginObject("image_meta");
  w.Field("mime_type", wire.image_meta.mime_type);
  w.Field("width", wire.image_meta.width);
  w.Field("height", wire.image_meta.height);
  w.Field("byte_size", wire.image_meta.byte_size);
  w.EndObject();
  w.EndObject();
}

template <typename Wire>
pike::Result<std::string> ToJson(const Wire& wire, const char* what) {
  pike::json::Writer w;
  WriteStructuredWire(w, wire);
  std::string json = w.Finish();
  if (json.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInternal,
        pike::StrCat({"read: failed to serialize ", what, " details JSON"}));
  }
  return json;
}

}  // namespace

std::string_view ImageMimeName(ImageMime mime) noexcept {
  const auto i = static_cast<std::size_t>(mime);
  return i < kImageMimeNames.size() ? kImageMimeNames[i] : "image/png";
}

pike::Result<std::string> RenderModelView(const ReadOutcome& outcome,
                                          const ReadRequest& raw_request) {
  const ReadRequest req = NormalizeReadRequest(raw_request);
  const std::string path = EffectiveDisplayPath(outcome, req);
  return std::visit(
      pike::Overloaded{
          [&](const ImageProjection& img) -> pike::Result<std::string> {
            return pike::StrCat({"File: ", path, " (", ImageMimeName(img.mime),
                                 ", ", std::to_string(img.width), "x",
                                 std::to_string(img.height), ", ",
                                 std::to_string(img.bytes.size()), " bytes)"});
          },
          [&](const DirectoryProjection& dir) -> pike::Result<std::string> {
            if (std::holds_alternative<EmptyFile>(dir.stop)) {
              return dir.past_end
                         ? pike::StrCat(
                               {"Directory: ", path, " (offset ",
                                std::to_string(dir.requested_offset),
                                " is past the end; empty directory, 0 ",
                                "entries)"})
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
            std::string out = FormatTextHeader(outcome, text, path);
            if (text.past_eof == PastEofKind::kAtEof ||
                std::holds_alternative<EmptyFile>(text.stop)) {
              return out;
            }
            if (!text.page.lines.empty()) {
              out.push_back('\n');
              out.reserve(out.size() + text.page.arena.size() +
                          text.page.lines.size() * 10U);
              for (const LineSlice& s : text.page.lines) {
                if (!text.line_numbers_omitted) {
                  out += std::to_string(s.line_number);
                  out.append(kLineArrow);
                }
                out.append(text.page.arena, s.byte_offset, s.byte_len);
                if (s.soft_truncated_kept_chars > 0U) {
                  pike::StrAppend(
                      out, {" ... [line truncated at ",
                            std::to_string(s.soft_truncated_kept_chars),
                            " chars; inspect full line with bash/jq/python]"});
                }
                out.push_back('\n');
              }
            }
            const auto unknown_scan =
                !text.total_lines.has_value()
                    ? std::optional<std::pair<
                          std::uint64_t, std::uint64_t>>{{text.bytes_scanned,
                                                          outcome.identity
                                                              .size}}
                    : std::nullopt;
            for (const std::string& footer : {
                     FormatContinuationFooter(text.stop, req, "Line",
                                              unknown_scan),
                     FormatTextNotes(outcome, text),
                 }) {
              if (!footer.empty()) {
                if (!out.empty() && out.back() != '\n') out.push_back('\n');
                out += footer;
              }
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
  const std::string kind{FileKindName(outcome.file_kind)};
  return std::visit(
      pike::Overloaded{
          [&](const TextProjection& text) {
            return ToJson(
                render_wire::TextStructuredWire{
                    .canonical_path = canon,
                    .file_kind = kind,
                    .file_identity = outcome.identity,
                    .page_hash = pike::FormatHex16(text.page_hash),
                    .mutated_during_read = outcome.mutated_during_read,
                    .encoding = std::string{TextEncodingName(text.encoding)},
                    .line_endings =
                        std::string{LineEndingsName(text.line_endings)},
                    .bom = text.has_bom,
                    .lossy = text.lossy,
                    .range_returned =
                        {
                            .start_line =
                                text.page.lines.empty()
                                    ? 0
                                    : text.page.lines.front().line_number,
                            .end_line =
                                text.page.lines.empty()
                                    ? 0
                                    : text.page.lines.back().line_number,
                            .line_count = text.page.lines.size(),
                            .total_lines = text.total_lines,
                            .bytes_scanned = text.bytes_scanned,
                            .line_numbers_omitted = text.line_numbers_omitted,
                            .past_eof =
                                std::string{PastEofKindName(text.past_eof)},
                        },
                    .page_stop = std::string{PageStopName(text.stop)},
                    .budget_used = text.budget_used,
                    .next_read = BuildNextRead(text.stop, disp, req),
                },
                "text");
          },
          [&](const DirectoryProjection& dir) {
            return ToJson(
                render_wire::DirectoryStructuredWire{
                    .canonical_path = canon,
                    .file_kind = kind,
                    .file_identity = outcome.identity,
                    .page_hash = pike::FormatHex16(dir.page_hash),
                    .range_returned =
                        {
                            .start_entry = dir.start_entry,
                            .end_entry = dir.entries.empty()
                                             ? 0U
                                             : (dir.start_entry +
                                                dir.entries.size() - 1U),
                            .entry_count = dir.entries.size(),
                            .total_entries = dir.total_entries,
                            .past_end = dir.past_end,
                        },
                    .page_stop = std::string{PageStopName(dir.stop)},
                    .budget_used = dir.budget_used,
                    .next_read = BuildNextRead(dir.stop, disp, req),
                },
                "directory");
          },
          [&](const ImageProjection& img) {
            return ToJson(
                render_wire::ImageStructuredWire{
                    .canonical_path = canon,
                    .file_kind = kind,
                    .file_identity = outcome.identity,
                    .page_hash = pike::FormatHex16(img.page_hash),
                    .mutated_during_read = outcome.mutated_during_read,
                    .image_meta =
                        {
                            .mime_type = std::string{ImageMimeName(img.mime)},
                            .width = img.width,
                            .height = img.height,
                            .byte_size = img.bytes.size(),
                        },
                },
                "image");
          },
      },
      outcome.content);
}

pike::Error RenderReadError(const ReadError& error,
                            std::string_view display_path) {
  const std::string p = SanitizeUtf8(display_path);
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
                              FileKindName(e.kind),
                              "), not a regular file or directory"}));
          },
          [&](const BinaryFile& e) {
            return pike::MakeError(
                pike::ErrorCode::kToolExecutionFailed,
                pike::StrCat({"cannot read '", p, "': binary file (",
                              e.detected_kind, ", ",
                              std::to_string(e.size_bytes), " bytes)"}));
          },
          [&](const CapabilityUnsupported& e) {
            return pike::MakeError(
                pike::ErrorCode::kToolExecutionFailed,
                pike::StrCat({"cannot read image '", p, "' (",
                              ImageMimeName(e.mime), ", ",
                              std::to_string(e.width), "x",
                              std::to_string(e.height), ", ",
                              std::to_string(e.size_bytes),
                              " bytes): active model does not support image ",
                              "input"}));
          },
          [&](const ImageTooLarge& e) {
            return pike::MakeError(
                pike::ErrorCode::kToolExecutionFailed,
                pike::StrCat({"cannot read image '", p, "' (",
                              ImageMimeName(e.mime), ", ",
                              std::to_string(e.width), "x",
                              std::to_string(e.height), ", ",
                              std::to_string(e.size_bytes),
                              " bytes): image exceeds size/dimension limit; ",
                              e.resize_hint}));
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
