#include "ReadRender.hpp"

#include "ReadDecode.hpp"
#include "pike/support/Overloaded.hpp"

#include <glaze/glaze.hpp>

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

// UTF-8 encoding of U+2192 RIGHTWARDS ARROW ('→').
constexpr std::string_view kLineArrow = "\xE2\x86\x92";

std::string EffectiveDisplayPath(const ReadOutcome& outcome,
                                 const ReadRequest& request) {
  const std::string_view raw =
      !outcome.resolved_display_path.empty()
          ? std::string_view{outcome.resolved_display_path}
          : std::string_view{request.display_path};
  return SanitizeUtf8(raw);
}

std::string FormatByteSize(std::uint64_t bytes) {
  if (bytes < 1024U) {
    return std::format("{} B", bytes);
  }
  if (bytes < std::uint64_t{1024} * 1024U) {
    return std::format("{} KB", (bytes + 1023U) / 1024U);
  }
  const double mib = static_cast<double>(bytes) / (1024.0 * 1024.0);
  return std::format("{:.1f} MB", mib);
}

std::string Plural(std::uint64_t count, std::string_view singular,
                   std::string_view plural) {
  return std::string{count == 1U ? singular : plural};
}

std::optional<ReadCursor> NextCursorFor(const PageStop& stop) noexcept {
  return std::visit(
      [](const auto& s) -> std::optional<ReadCursor> {
        using T = std::decay_t<decltype(s)>;
        if constexpr (std::same_as<T, LineLimitReached> ||
                      std::same_as<T, BudgetExhausted>) {
          return s.next;
        } else if constexpr (std::same_as<T, EndOfFile> ||
                             std::same_as<T, EmptyFile> ||
                             std::same_as<T, LineTruncated>) {
          return std::nullopt;
        } else {
          static_assert(false, "unhandled PageStop alternative");
        }
      },
      stop);
}

std::optional<tool_wire::ReadWire> BuildNextRead(const PageStop& stop,
                                                 std::string_view display_path,
                                                 const ReadRequest& request) {
  const auto next = NextCursorFor(stop);
  if (!next.has_value()) {
    return std::nullopt;
  }
  return tool_wire::ReadWire{
      .path = std::string{display_path},
      .offset = next->offset,
      .limit = request.limit,
  };
}

std::string FormatContinueArgs(const ReadCursor& next,
                               const ReadRequest& request) {
  std::string out = "offset=" + std::to_string(next.offset);
  if (request.limit != kDefaultLineLimit) {
    out += ", limit=" + std::to_string(request.limit);
  }
  return out;
}

bool IsNotableLineEndings(LineEndings endings) noexcept {
  return endings == LineEndings::kCrLf || endings == LineEndings::kCr ||
         endings == LineEndings::kMixed;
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
  if (IsNotableLineEndings(text.line_endings)) {
    notes.push_back(std::format("file uses {} line endings",
                                LineEndingsName(text.line_endings)));
  }
  if (text.lossy) {
    notes.push_back("invalid byte sequences were replaced with U+FFFD");
  }
  if (outcome.mutated_during_read) {
    notes.push_back("file was modified externally during read");
  }
  if (notes.empty()) {
    return {};
  }
  std::string out = "[Note: ";
  for (std::size_t i = 0U; i < notes.size(); ++i) {
    if (i > 0U) {
      out += "; ";
    }
    out += notes[i];
  }
  out += ".]";
  return out;
}

std::string FormatTextHeader(const ReadOutcome& outcome,
                             const TextProjection& text,
                             std::string_view display_path) {
  if (std::holds_alternative<EmptyFile>(text.stop)) {
    if (text.past_eof == PastEofKind::kAtEof) {
      return std::format(
          "File: {} (offset {} is past EOF; empty file, 0 lines)", display_path,
          text.requested_offset);
    }
    return std::format("File: {} (empty file, 0 lines)", display_path);
  }

  if (text.past_eof == PastEofKind::kAtEof) {
    const std::uint64_t total = text.total_lines.value_or(0U);
    return std::format("File: {} (offset {} is past EOF; file has {} {})",
                       display_path, text.requested_offset, total,
                       Plural(total, "line", "lines"));
  }

  if (text.past_eof == PastEofKind::kTailFallback && !text.page.lines.empty()) {
    const std::uint64_t total = text.total_lines.value_or(0U);
    if (text.line_numbers_omitted) {
      const std::uint64_t count = text.page.lines.size();
      return std::format(
          "File: {} (offset {} is past EOF; file has {} {} — showing last {} "
          "{}; line numbers omitted)",
          display_path, text.requested_offset, total,
          Plural(total, "line", "lines"), count,
          Plural(count, "line", "lines"));
    }
    const std::int64_t first = text.page.lines.front().line_number;
    const std::int64_t last = text.page.lines.back().line_number;
    return std::format(
        "File: {} (offset {} is past EOF; file has {} {} — showing lines "
        "{}-{})",
        display_path, text.requested_offset, total,
        Plural(total, "line", "lines"), first, last);
  }

  if (text.line_numbers_omitted) {
    const std::uint64_t count = text.page.lines.size();
    const std::string size_str = FormatByteSize(outcome.identity.size);
    if (text.has_more) {
      return std::format(
          "File: {} (showing {} {} from tail of {} file; line numbers "
          "omitted, truncated)",
          display_path, count, Plural(count, "line", "lines"), size_str);
    }
    return std::format("File: {} (last {} {} of {} file; line numbers omitted)",
                       display_path, count, Plural(count, "line", "lines"),
                       size_str);
  }

  if (text.page.lines.empty()) {
    return std::format("File: {} (0 lines)", display_path);
  }

  const std::int64_t first = text.page.lines.front().line_number;
  const std::int64_t last = text.page.lines.back().line_number;
  if (text.total_lines.has_value()) {
    const std::uint64_t total = *text.total_lines;
    if (text.has_more) {
      return std::format("File: {} (lines {}-{} of {}, truncated)",
                         display_path, first, last, total);
    }
    if (first > 1) {
      return std::format("File: {} (lines {}-{} of {}, end of file)",
                         display_path, first, last, total);
    }
    return std::format("File: {} (lines {}-{} of {})", display_path, first,
                       last, total);
  }

  const std::string size_str = FormatByteSize(outcome.identity.size);
  if (text.has_more) {
    return std::format("File: {} (lines {}-{} of {} file, truncated)",
                       display_path, first, last, size_str);
  }
  return std::format("File: {} (lines {}-{} of {} file, end of file)",
                     display_path, first, last, size_str);
}

std::string FormatContinuationFooter(
    const PageStop& stop, const ReadRequest& request,
    std::string_view limit_label,
    std::optional<std::pair<std::uint64_t, std::uint64_t>> unknown_total_scan =
        std::nullopt) {
  return std::visit(
      pike::Overloaded{
          [](const EndOfFile&) -> std::string { return {}; },
          [](const EmptyFile&) -> std::string { return {}; },
          [&](const LineLimitReached& s) -> std::string {
            return std::format("[{} limit reached. Continue with {}.]",
                               limit_label,
                               FormatContinueArgs(s.next, request));
          },
          [&](const BudgetExhausted& s) -> std::string {
            if (unknown_total_scan.has_value()) {
              return std::format(
                  "[Truncated at budget limit (scanned {} / {}). Continue with "
                  "{}.]",
                  FormatByteSize(unknown_total_scan->first),
                  FormatByteSize(unknown_total_scan->second),
                  FormatContinueArgs(s.next, request));
            }
            return std::format("[Truncated at budget limit. Continue with {}.]",
                               FormatContinueArgs(s.next, request));
          },
          [](const LineTruncated&) -> std::string {
            return "[Line exceeded page budget; showing prefix. Inspect full "
                   "line with bash/jq/python.]";
          },
      },
      stop);
}

std::string RenderDirectoryModelView(const DirectoryProjection& dir,
                                     std::string_view display_path,
                                     const ReadRequest& request) {
  if (std::holds_alternative<EmptyFile>(dir.stop)) {
    if (dir.past_end) {
      return std::format(
          "Directory: {} (offset {} is past the end; empty directory, 0 "
          "entries)",
          display_path, dir.requested_offset);
    }
    return std::format("Directory: {} (empty directory, 0 entries)",
                       display_path);
  }

  if (dir.past_end) {
    return std::format(
        "Directory: {} (offset {} is past the end; directory has {} {})",
        display_path, dir.requested_offset, dir.total_entries,
        Plural(dir.total_entries, "entry", "entries"));
  }

  const std::uint64_t end_entry =
      dir.entries.empty() ? 0U : (dir.start_entry + dir.entries.size() - 1U);
  std::string out;
  if (dir.has_more) {
    out = std::format("Directory: {} (entries {}-{} of {}, truncated)\n",
                      display_path, dir.start_entry, end_entry,
                      dir.total_entries);
  } else if (dir.start_entry > 1U) {
    out = std::format("Directory: {} (entries {}-{} of {}, end of directory)\n",
                      display_path, dir.start_entry, end_entry,
                      dir.total_entries);
  } else {
    out = std::format("Directory: {} (entries {}-{} of {})\n", display_path,
                      dir.start_entry, end_entry, dir.total_entries);
  }

  for (const std::string& entry : dir.entries) {
    out += SanitizeUtf8(entry);
    out.push_back('\n');
  }

  const std::string cont = FormatContinuationFooter(dir.stop, request, "Entry");
  if (!cont.empty()) {
    out += cont;
  }
  return out;
}

}  // namespace

std::string_view FileKindName(FileKind kind) noexcept {
  switch (kind) {
    case FileKind::kRegular:
      return "regular";
    case FileKind::kDirectory:
      return "directory";
    case FileKind::kFifo:
      return "fifo";
    case FileKind::kSocket:
      return "socket";
    case FileKind::kCharDevice:
      return "char_device";
    case FileKind::kBlockDevice:
      return "block_device";
    case FileKind::kUnknown:
      return "unknown";
  }
  return "unknown";
}

std::string_view TextEncodingName(TextEncoding encoding) noexcept {
  switch (encoding) {
    case TextEncoding::kUtf8:
      return "utf-8";
    case TextEncoding::kUtf16Le:
      return "utf-16le";
    case TextEncoding::kUtf16Be:
      return "utf-16be";
  }
  return "utf-8";
}

std::string_view LineEndingsName(LineEndings endings) noexcept {
  switch (endings) {
    case LineEndings::kNone:
      return "none";
    case LineEndings::kLf:
      return "lf";
    case LineEndings::kCrLf:
      return "crlf";
    case LineEndings::kCr:
      return "cr";
    case LineEndings::kMixed:
      return "mixed";
  }
  return "none";
}

std::string_view ImageMimeName(ImageMime mime) noexcept {
  switch (mime) {
    case ImageMime::kPng:
      return "image/png";
    case ImageMime::kJpeg:
      return "image/jpeg";
    case ImageMime::kGif:
      return "image/gif";
    case ImageMime::kWebp:
      return "image/webp";
  }
  return "image/png";
}

std::string_view PageStopName(const PageStop& stop) noexcept {
  return std::visit(
      [](const auto& s) -> std::string_view {
        using T = std::decay_t<decltype(s)>;
        if constexpr (std::same_as<T, EndOfFile>) {
          return "end_of_file";
        } else if constexpr (std::same_as<T, EmptyFile>) {
          return "empty_file";
        } else if constexpr (std::same_as<T, LineLimitReached>) {
          return "line_limit_reached";
        } else if constexpr (std::same_as<T, BudgetExhausted>) {
          return "budget_exhausted";
        } else if constexpr (std::same_as<T, LineTruncated>) {
          return "line_truncated";
        } else {
          static_assert(false, "unhandled PageStop alternative");
        }
      },
      stop);
}

std::string_view PastEofKindName(PastEofKind kind) noexcept {
  switch (kind) {
    case PastEofKind::kNone:
      return "none";
    case PastEofKind::kAtEof:
      return "at_eof";
    case PastEofKind::kTailFallback:
      return "tail_fallback";
  }
  return "none";
}

pike::Result<std::string> RenderModelView(const ReadOutcome& outcome,
                                          const ReadRequest& raw_request) {
  const ReadRequest request = NormalizeReadRequest(raw_request);
  const std::string display_path = EffectiveDisplayPath(outcome, request);
  return std::visit(
      pike::Overloaded{
          [&](const ImageProjection& image) -> pike::Result<std::string> {
            return std::format("File: {} ({}, {}x{}, {} bytes)", display_path,
                               ImageMimeName(image.mime), image.width,
                               image.height, image.bytes.size());
          },
          [&](const DirectoryProjection& dir) -> pike::Result<std::string> {
            return RenderDirectoryModelView(dir, display_path, request);
          },
          [&](const TextProjection& text) -> pike::Result<std::string> {
            std::string out = FormatTextHeader(outcome, text, display_path);
            if (text.past_eof == PastEofKind::kAtEof ||
                std::holds_alternative<EmptyFile>(text.stop)) {
              return out;
            }
            if (!text.page.lines.empty()) {
              out.push_back('\n');
              out.reserve(out.size() + text.page.arena.size() +
                          text.page.lines.size() * 10U);
              for (const LineSlice& slice : text.page.lines) {
                if (!text.line_numbers_omitted) {
                  out += std::to_string(slice.line_number);
                  out.append(kLineArrow);
                }
                out.append(text.page.arena, slice.byte_offset, slice.byte_len);
                if (slice.soft_truncated_kept_chars > 0U) {
                  out += std::format(
                      " ... [line truncated at {} chars; inspect full line "
                      "with bash/jq/python]",
                      slice.soft_truncated_kept_chars);
                }
                out.push_back('\n');
              }
            }

            const std::optional<std::pair<std::uint64_t, std::uint64_t>>
                unknown_scan =
                    !text.total_lines.has_value()
                        ? std::optional<
                              std::pair<std::uint64_t,
                                        std::uint64_t>>{{text.bytes_scanned,
                                                         outcome.identity.size}}
                        : std::nullopt;
            const std::string cont = FormatContinuationFooter(
                text.stop, request, "Line", unknown_scan);
            const std::string notes = FormatTextNotes(outcome, text);
            if (!cont.empty()) {
              if (!out.empty() && out.back() != '\n') {
                out.push_back('\n');
              }
              out += cont;
            }
            if (!notes.empty()) {
              if (!out.empty() && out.back() != '\n') {
                out.push_back('\n');
              }
              out += notes;
            }
            return out;
          },
      },
      outcome.content);
}

pike::Result<std::string> RenderStructuredJson(const ReadOutcome& outcome,
                                               const ReadRequest& raw_request) {
  const ReadRequest request = NormalizeReadRequest(raw_request);
  const std::string display_path = EffectiveDisplayPath(outcome, request);
  const std::string canonical_path = SanitizeUtf8(outcome.canonical_path);
  return std::visit(
      pike::Overloaded{
          [&](const TextProjection& text) -> pike::Result<std::string> {
            render_wire::RangeReturnedWire range{
                .start_line = text.page.lines.empty()
                                  ? 0
                                  : text.page.lines.front().line_number,
                .end_line = text.page.lines.empty()
                                ? 0
                                : text.page.lines.back().line_number,
                .line_count = text.page.lines.size(),
                .total_lines = text.total_lines,
                .bytes_scanned = text.bytes_scanned,
                .line_numbers_omitted = text.line_numbers_omitted,
                .past_eof = std::string{PastEofKindName(text.past_eof)},
            };

            render_wire::TextStructuredWire wire{
                .canonical_path = canonical_path,
                .file_kind = std::string{FileKindName(outcome.file_kind)},
                .file_identity = outcome.identity,
                .page_hash = std::format("{:016x}", text.page_hash),
                .mutated_during_read = outcome.mutated_during_read,
                .encoding = std::string{TextEncodingName(text.encoding)},
                .line_endings = std::string{LineEndingsName(text.line_endings)},
                .bom = text.has_bom,
                .lossy = text.lossy,
                .range_returned = range,
                .page_stop = std::string{PageStopName(text.stop)},
                .budget_used = text.budget_used,
                .next_read = BuildNextRead(text.stop, display_path, request),
            };

            std::string json;
            if (const auto ec = glz::write_json(wire, json); ec) {
              return pike::Fail(pike::ErrorCode::kInternal,
                                "read: failed to serialize text details JSON");
            }
            return json;
          },
          [&](const DirectoryProjection& dir) -> pike::Result<std::string> {
            render_wire::DirectoryRangeWire range{
                .start_entry = dir.start_entry,
                .end_entry = dir.entries.empty()
                                 ? 0U
                                 : (dir.start_entry + dir.entries.size() - 1U),
                .entry_count = dir.entries.size(),
                .total_entries = dir.total_entries,
                .past_end = dir.past_end,
            };

            render_wire::DirectoryStructuredWire wire{
                .canonical_path = canonical_path,
                .file_kind = std::string{FileKindName(outcome.file_kind)},
                .file_identity = outcome.identity,
                .page_hash = std::format("{:016x}", dir.page_hash),
                .range_returned = range,
                .page_stop = std::string{PageStopName(dir.stop)},
                .budget_used = dir.budget_used,
                .next_read = BuildNextRead(dir.stop, display_path, request),
            };

            std::string json;
            if (const auto ec = glz::write_json(wire, json); ec) {
              return pike::Fail(
                  pike::ErrorCode::kInternal,
                  "read: failed to serialize directory details JSON");
            }
            return json;
          },
          [&](const ImageProjection& image) -> pike::Result<std::string> {
            render_wire::ImageStructuredWire wire{
                .canonical_path = canonical_path,
                .file_kind = std::string{FileKindName(outcome.file_kind)},
                .file_identity = outcome.identity,
                .page_hash = std::format("{:016x}", image.page_hash),
                .mutated_during_read = outcome.mutated_during_read,
                .image_meta =
                    render_wire::ImageMetaWire{
                        .mime_type = std::string{ImageMimeName(image.mime)},
                        .width = image.width,
                        .height = image.height,
                        .byte_size = image.bytes.size(),
                    },
            };
            std::string json;
            if (const auto ec = glz::write_json(wire, json); ec) {
              return pike::Fail(pike::ErrorCode::kInternal,
                                "read: failed to serialize image details JSON");
            }
            return json;
          },
      },
      outcome.content);
}

pike::Error RenderReadError(const ReadError& error,
                            std::string_view display_path) {
  const std::string path = SanitizeUtf8(display_path);
  return std::visit(
      [&](const auto& err) -> pike::Error {
        using T = std::decay_t<decltype(err)>;
        if constexpr (std::same_as<T, InvalidArgument>) {
          return pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                                 "read: " + SanitizeUtf8(err.detail));
        } else if constexpr (std::same_as<T, NotFound>) {
          std::string msg =
              "cannot open '" + path + "': No such file or directory";
          if (!err.detail.empty()) {
            msg.push_back('\n');
            msg += SanitizeUtf8(err.detail);
          }
          return pike::MakeError(pike::ErrorCode::kNotFound, std::move(msg));
        } else if constexpr (std::same_as<T, PermissionDenied>) {
          return pike::MakeError(
              pike::ErrorCode::kPermissionDenied,
              "cannot open '" + path + "': Permission denied");
        } else if constexpr (std::same_as<T, PathPolicyViolation>) {
          return pike::MakeError(pike::ErrorCode::kPermissionDenied,
                                 "cannot open '" + path +
                                     "': path policy violation (" +
                                     SanitizeUtf8(err.detail) + ")");
        } else if constexpr (std::same_as<T, UnsupportedFileKind>) {
          return pike::MakeError(pike::ErrorCode::kInvalidArgument,
                                 "cannot open '" + path +
                                     "': unsupported file kind (" +
                                     std::string{FileKindName(err.kind)} +
                                     "), not a regular file or directory");
        } else if constexpr (std::same_as<T, BinaryFile>) {
          return pike::MakeError(
              pike::ErrorCode::kToolExecutionFailed,
              "cannot read '" + path + "': binary file (" + err.detected_kind +
                  ", " + std::to_string(err.size_bytes) + " bytes)");
        } else if constexpr (std::same_as<T, CapabilityUnsupported>) {
          return pike::MakeError(
              pike::ErrorCode::kToolExecutionFailed,
              "cannot read image '" + path + "' (" +
                  std::string{ImageMimeName(err.mime)} + ", " +
                  std::to_string(err.width) + "x" + std::to_string(err.height) +
                  ", " + std::to_string(err.size_bytes) +
                  " bytes): active model does not support image input");
        } else if constexpr (std::same_as<T, ImageTooLarge>) {
          return pike::MakeError(
              pike::ErrorCode::kToolExecutionFailed,
              "cannot read image '" + path + "' (" +
                  std::string{ImageMimeName(err.mime)} + ", " +
                  std::to_string(err.width) + "x" + std::to_string(err.height) +
                  ", " + std::to_string(err.size_bytes) +
                  " bytes): image exceeds size/dimension limit; " +
                  err.resize_hint);
        } else if constexpr (std::same_as<T, MalformedImage>) {
          return pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                 "cannot read image '" + path + "' (" +
                                     std::string{ImageMimeName(err.mime)} +
                                     "): malformed image (" + err.reason + ")");
        } else if constexpr (std::same_as<T, ImageMutatedDuringRead>) {
          return pike::MakeError(
              pike::ErrorCode::kIoError,
              "cannot read image '" + path +
                  "': file was modified concurrently during read");
        } else if constexpr (std::same_as<T, Cancelled>) {
          return pike::MakeError(pike::ErrorCode::kCancelled,
                                 "Operation aborted");
        } else if constexpr (std::same_as<T, IoError>) {
          return pike::MakeError(
                     pike::ErrorCode::kIoError,
                     "cannot read '" + path + "': " + std::strerror(err.err_no))
              .WithSysOrHttpCode(err.err_no);
        } else {
          static_assert(false, "unhandled ReadError alternative");
        }
      },
      error);
}

}  // namespace pike::tools::read_kernel
