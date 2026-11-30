#include "ReadInternal.hpp"
#include "pike/support/Overloaded.hpp"

#include <glaze/glaze.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <format>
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
  if (bytes < 1024U) return std::format("{} B", bytes);
  if (bytes < std::uint64_t{1024} * 1024U) {
    return std::format("{} KB", (bytes + 1023U) / 1024U);
  }
  return std::format("{:.1f} MB",
                     static_cast<double>(bytes) / (1024.0 * 1024.0));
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
             ? std::format("offset={}, limit={}", next.offset, req.limit)
             : std::format("offset={}", next.offset);
}

std::string FormatTextNotes(const ReadOutcome& outcome,
                            const TextProjection& text) {
  std::vector<std::string> notes;
  if (text.encoding != TextEncoding::kUtf8) {
    notes.push_back(std::format("decoded from {}; edit/write expect UTF-8",
                                TextEncodingName(text.encoding)));
  } else if (text.has_bom) {
    notes.push_back("file has a UTF-8 BOM");
  }
  if (text.line_endings == LineEndings::kCrLf ||
      text.line_endings == LineEndings::kCr ||
      text.line_endings == LineEndings::kMixed) {
    notes.push_back(std::format("file uses {} line endings",
                                LineEndingsName(text.line_endings)));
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
               ? std::format(
                     "File: {} (offset {} is past EOF; empty file, 0 lines)",
                     path, text.requested_offset)
               : std::format("File: {} (empty file, 0 lines)", path);
  }
  if (text.past_eof == PastEofKind::kAtEof) {
    const std::uint64_t total = text.total_lines.value_or(0U);
    return std::format("File: {} (offset {} is past EOF; file has {} {})", path,
                       text.requested_offset, total,
                       Plural(total, "line", "lines"));
  }
  if (text.past_eof == PastEofKind::kTailFallback && !text.page.lines.empty()) {
    const std::uint64_t total = text.total_lines.value_or(0U);
    if (text.line_numbers_omitted) {
      const std::uint64_t c = text.page.lines.size();
      return std::format(
          "File: {} (offset {} is past EOF; file has {} {} — showing last {} "
          "{}; line numbers omitted)",
          path, text.requested_offset, total, Plural(total, "line", "lines"), c,
          Plural(c, "line", "lines"));
    }
    return std::format(
        "File: {} (offset {} is past EOF; file has {} {} — showing lines "
        "{}-{})",
        path, text.requested_offset, total, Plural(total, "line", "lines"),
        text.page.lines.front().line_number,
        text.page.lines.back().line_number);
  }
  if (text.line_numbers_omitted) {
    const std::uint64_t c = text.page.lines.size();
    const std::string sz = FormatByteSize(outcome.identity.size);
    return text.has_more
               ? std::format(
                     "File: {} (showing {} {} from tail of {} file; "
                     "line numbers omitted, truncated)",
                     path, c, Plural(c, "line", "lines"), sz)
               : std::format(
                     "File: {} (last {} {} of {} file; line numbers omitted)",
                     path, c, Plural(c, "line", "lines"), sz);
  }
  if (text.page.lines.empty()) return std::format("File: {} (0 lines)", path);
  const std::int64_t first = text.page.lines.front().line_number;
  const std::int64_t last = text.page.lines.back().line_number;
  if (text.total_lines.has_value()) {
    const std::string_view suffix =
        text.has_more ? ", truncated" : (first > 1 ? ", end of file" : "");
    return std::format("File: {} (lines {}-{} of {}{})", path, first, last,
                       *text.total_lines, suffix);
  }
  return std::format("File: {} (lines {}-{} of {} file, {})", path, first, last,
                     FormatByteSize(outcome.identity.size),
                     text.has_more ? "truncated" : "end of file");
}

std::string FormatContinuationFooter(
    const PageStop& stop, const ReadRequest& req, std::string_view label,
    std::optional<std::pair<std::uint64_t, std::uint64_t>> unknown_scan = {}) {
  return std::visit(
      pike::Overloaded{
          [](const EndOfFile&) -> std::string { return {}; },
          [](const EmptyFile&) -> std::string { return {}; },
          [&](const LineLimitReached& s) {
            return std::format("[{} limit reached. Continue with {}.]", label,
                               FormatContinueArgs(s.next, req));
          },
          [&](const BudgetExhausted& s) {
            if (unknown_scan.has_value()) {
              return std::format(
                  "[Truncated at budget limit (scanned {} / {}). Continue with "
                  "{}.]",
                  FormatByteSize(unknown_scan->first),
                  FormatByteSize(unknown_scan->second),
                  FormatContinueArgs(s.next, req));
            }
            return std::format("[Truncated at budget limit. Continue with {}.]",
                               FormatContinueArgs(s.next, req));
          },
          [](const LineTruncated&) -> std::string {
            return "[Line exceeded page budget; showing prefix. Inspect full "
                   "line with bash/jq/python.]";
          },
      },
      stop);
}

template <typename Wire>
pike::Result<std::string> ToJson(const Wire& wire, const char* what) {
  std::string json;
  if (glz::write_json(wire, json)) {
    return pike::Fail(
        pike::ErrorCode::kInternal,
        std::format("read: failed to serialize {} details JSON", what));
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
            return std::format("File: {} ({}, {}x{}, {} bytes)", path,
                               ImageMimeName(img.mime), img.width, img.height,
                               img.bytes.size());
          },
          [&](const DirectoryProjection& dir) -> pike::Result<std::string> {
            if (std::holds_alternative<EmptyFile>(dir.stop)) {
              return dir.past_end
                         ? std::format(
                               "Directory: {} (offset {} is past the end; "
                               "empty directory, 0 entries)",
                               path, dir.requested_offset)
                         : std::format(
                               "Directory: {} (empty directory, 0 entries)",
                               path);
            }
            if (dir.past_end) {
              return std::format(
                  "Directory: {} (offset {} is past the end; directory has {} "
                  "{})",
                  path, dir.requested_offset, dir.total_entries,
                  Plural(dir.total_entries, "entry", "entries"));
            }
            const std::uint64_t end_e =
                dir.entries.empty()
                    ? 0U
                    : (dir.start_entry + dir.entries.size() - 1U);
            const std::string_view suffix =
                dir.has_more
                    ? ", truncated"
                    : (dir.start_entry > 1U ? ", end of directory" : "");
            std::string out =
                std::format("Directory: {} (entries {}-{} of {}{})\n", path,
                            dir.start_entry, end_e, dir.total_entries, suffix);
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
                  out += std::format(
                      " ... [line truncated at {} chars; inspect full line "
                      "with bash/jq/python]",
                      s.soft_truncated_kept_chars);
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
                    .page_hash = std::format("{:016x}", text.page_hash),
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
                    .page_hash = std::format("{:016x}", dir.page_hash),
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
                    .page_hash = std::format("{:016x}", img.page_hash),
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
            std::string msg =
                std::format("cannot open '{}': No such file or directory", p);
            if (!e.detail.empty()) msg += "\n" + SanitizeUtf8(e.detail);
            return pike::MakeError(pike::ErrorCode::kNotFound, std::move(msg));
          },
          [&](const PermissionDenied&) {
            return pike::MakeError(
                pike::ErrorCode::kPermissionDenied,
                std::format("cannot open '{}': Permission denied", p));
          },
          [&](const UnsupportedFileKind& e) {
            return pike::MakeError(
                pike::ErrorCode::kInvalidArgument,
                std::format("cannot open '{}': unsupported file kind ({}), not "
                            "a regular file or directory",
                            p, FileKindName(e.kind)));
          },
          [&](const BinaryFile& e) {
            return pike::MakeError(
                pike::ErrorCode::kToolExecutionFailed,
                std::format("cannot read '{}': binary file ({}, {} bytes)", p,
                            e.detected_kind, e.size_bytes));
          },
          [&](const CapabilityUnsupported& e) {
            return pike::MakeError(
                pike::ErrorCode::kToolExecutionFailed,
                std::format("cannot read image '{}' ({}, {}x{}, {} bytes): "
                            "active model does not support image input",
                            p, ImageMimeName(e.mime), e.width, e.height,
                            e.size_bytes));
          },
          [&](const ImageTooLarge& e) {
            return pike::MakeError(
                pike::ErrorCode::kToolExecutionFailed,
                std::format("cannot read image '{}' ({}, {}x{}, {} bytes): "
                            "image exceeds size/dimension limit; {}",
                            p, ImageMimeName(e.mime), e.width, e.height,
                            e.size_bytes, e.resize_hint));
          },
          [&](const MalformedImage& e) {
            return pike::MakeError(
                pike::ErrorCode::kToolExecutionFailed,
                std::format("cannot read image '{}' ({}): malformed image ({})",
                            p, ImageMimeName(e.mime), e.reason));
          },
          [&](const ImageMutatedDuringRead&) {
            return pike::MakeError(
                pike::ErrorCode::kIoError,
                std::format("cannot read image '{}': file was modified "
                            "concurrently during read",
                            p));
          },
          [](const Cancelled&) {
            return pike::MakeError(pike::ErrorCode::kCancelled,
                                   "Operation aborted");
          },
          [&](const IoError& e) {
            return pike::MakeError(pike::ErrorCode::kIoError,
                                   std::format("cannot read '{}': {}", p,
                                               std::strerror(e.err_no)))
                .WithSysOrHttpCode(e.err_no);
          },
      },
      error);
}

}  // namespace pike::tools::read_kernel
