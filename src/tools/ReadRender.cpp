#include "ReadRender.hpp"

#include "pike/support/Overloaded.hpp"

#include <glaze/glaze.hpp>

#include <cstdint>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>

namespace pike::tools::read_kernel {

namespace render_wire {

struct RangeReturnedWire {
  std::int64_t start_line{0};
  std::int64_t end_line{0};
  std::uint64_t start_col{1};
  std::uint64_t line_count{0};
  std::optional<std::uint64_t> total_lines{};
  std::uint64_t bytes_scanned{0};
  bool relative_tail_lines{false};
};

struct NextReadWire {
  std::string path{};
  std::int64_t line_offset{1};
  std::optional<std::uint64_t> column_offset{};
  std::uint64_t limit{kDefaultLineLimit};
  std::optional<std::uint64_t> max_chars{};
  std::optional<bool> raw{};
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
  std::optional<NextReadWire> next_read{};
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

std::optional<ReadCursor> NextCursorFor(const PageStop& stop) noexcept {
  return std::visit(
      [](const auto& s) -> std::optional<ReadCursor> {
        using T = std::decay_t<decltype(s)>;
        if constexpr (std::same_as<T, LineLimitReached> ||
                      std::same_as<T, BudgetExhausted> ||
                      std::same_as<T, LineTruncated>) {
          return s.next;
        } else if constexpr (std::same_as<T, EndOfFile> ||
                             std::same_as<T, EmptyFile>) {
          return std::nullopt;
        } else {
          static_assert(false, "unhandled PageStop alternative");
        }
      },
      stop);
}

std::optional<render_wire::NextReadWire> BuildNextRead(
    const TextProjection& proj, const ReadRequest& request) {
  const auto next = NextCursorFor(proj.stop);
  if (!next.has_value()) {
    return std::nullopt;
  }
  if (next->line_offset < 0 && next->column_offset > 1U) {
    return std::nullopt;
  }
  render_wire::NextReadWire wire{
      .path = request.display_path,
      .line_offset = next->line_offset,
      .limit =
          std::holds_alternative<LineTruncated>(proj.stop) ? 1U : request.limit,
  };
  if (next->column_offset > 1U) {
    wire.column_offset = next->column_offset;
  }
  if (request.max_chars != kDefaultMaxChars) {
    wire.max_chars = request.max_chars;
  }
  if (request.raw) {
    wire.raw = true;
  }
  return wire;
}

bool IsNotableLineEndings(LineEndings endings) noexcept {
  return endings == LineEndings::kCrLf || endings == LineEndings::kCr ||
         endings == LineEndings::kMixed;
}

bool ShouldEmitReadMeta(const ReadOutcome& outcome, const TextProjection& proj,
                        const ReadRequest& request) noexcept {
  if (!std::holds_alternative<EndOfFile>(proj.stop)) {
    return true;
  }
  if (proj.encoding != TextEncoding::kUtf8 || proj.has_bom || proj.lossy ||
      proj.relative_tail_lines || IsNotableLineEndings(proj.line_endings) ||
      outcome.mutated_during_read || request.line_offset < 0) {
    return true;
  }
  for (const LineSlice& slice : proj.page.lines) {
    if (slice.soft_truncated_next_col.has_value()) {
      return true;
    }
  }
  return false;
}

pike::Result<std::string> FormatNextReadJson(
    const render_wire::NextReadWire& next_read) {
  std::string out;
  if (const auto ec = glz::write_json(next_read, out); ec) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "read: failed to serialize next_read JSON");
  }
  return out;
}

pike::Result<std::string> FormatReadMetaEnvelope(const ReadOutcome& outcome,
                                                 const TextProjection& proj,
                                                 const ReadRequest& request) {
  std::string meta = "<read_meta>";
  bool first = true;
  auto append_kv = [&](std::string_view key, std::string_view value) {
    if (!first) {
      meta.push_back(' ');
    }
    first = false;
    meta.append(key);
    meta.push_back('=');
    meta.append(value);
  };

  auto format_line_range = [&]() -> std::string {
    const std::int64_t first_line = proj.page.lines.front().line_number;
    const std::int64_t last_line = proj.page.lines.back().line_number;
    const std::string_view sep = (first_line < 0) ? ".." : "-";
    return std::to_string(first_line) + std::string{sep} +
           std::to_string(last_line);
  };

  if (std::holds_alternative<EmptyFile>(proj.stop)) {
    append_kv("status", "empty_file");
    append_kv("total_lines", "0");
  } else if (!std::holds_alternative<EndOfFile>(proj.stop)) {
    append_kv("stop", PageStopName(proj.stop));
    if (!proj.page.lines.empty()) {
      append_kv("range", format_line_range());
    }
    if (proj.total_lines.has_value()) {
      append_kv("total_lines", std::to_string(*proj.total_lines));
    } else {
      append_kv("bytes_scanned", std::to_string(proj.bytes_scanned) + "/" +
                                     std::to_string(outcome.identity.size));
    }
  } else if (request.line_offset < 0 && !proj.page.lines.empty()) {
    append_kv("range", format_line_range());
    if (proj.total_lines.has_value()) {
      append_kv("total_lines", std::to_string(*proj.total_lines));
    } else {
      append_kv("bytes_scanned", std::to_string(proj.bytes_scanned) + "/" +
                                     std::to_string(outcome.identity.size));
    }
  }

  if (request.column_offset > 1U) {
    append_kv("column_offset", std::to_string(request.column_offset));
  }
  std::uint64_t soft_truncated_count = 0;
  for (const LineSlice& slice : proj.page.lines) {
    if (slice.soft_truncated_next_col.has_value()) {
      ++soft_truncated_count;
    }
  }
  if (soft_truncated_count > 0U) {
    append_kv("soft_truncated_lines", std::to_string(soft_truncated_count));
  }

  if (proj.encoding != TextEncoding::kUtf8) {
    append_kv("encoding", TextEncodingName(proj.encoding));
  }
  if (proj.has_bom) {
    append_kv("bom", "true");
  }
  if (IsNotableLineEndings(proj.line_endings)) {
    append_kv("line_endings", LineEndingsName(proj.line_endings));
  }
  if (proj.lossy) {
    append_kv("lossy", "true");
  }
  if (proj.relative_tail_lines) {
    append_kv("relative_tail_lines", "true");
  }
  if (outcome.mutated_during_read) {
    append_kv("mutated_during_read", "true");
  }
  if (const auto next = BuildNextRead(proj, request); next.has_value()) {
    PIKE_ASSIGN_OR_RETURN(std::string next_json, FormatNextReadJson(*next));
    append_kv("next_read", next_json);
  } else if (std::holds_alternative<LineTruncated>(proj.stop) &&
             proj.relative_tail_lines) {
    std::string note =
        "\"relative tail line truncated; column_offset cannot be combined "
        "with negative line_offset (raise max_chars up to " +
        std::to_string(kMaxCharsCeiling) + " or use a positive line_offset";
    if (!proj.page.lines.empty() && proj.page.lines.front().line_number < -1) {
      note += ", or pass line_offset=" +
              std::to_string(proj.page.lines.front().line_number + 1) +
              " for the next tail line";
    }
    note += ")\"";
    append_kv("note", note);
  }

  meta += "</read_meta>";
  return meta;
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

pike::Result<std::string> RenderModelView(const ReadOutcome& outcome,
                                          const ReadRequest& request) {
  return std::visit(
      pike::Overloaded{
          [](const ImageProjection& image) -> pike::Result<std::string> {
            return std::format(
                "Read image file [{}]\n[Image dimensions: {}x{} ({} bytes)]",
                ImageMimeName(image.mime), image.width, image.height,
                image.bytes.size());
          },
          [&](const TextProjection& text) -> pike::Result<std::string> {
            std::string out;
            if (request.raw) {
              out = text.page.arena;
            } else {
              out.reserve(text.page.arena.size() +
                          text.page.lines.size() * 10U);
              for (const LineSlice& slice : text.page.lines) {
                out += std::to_string(slice.line_number);
                if (slice.start_col > 1U) {
                  out.push_back(':');
                  out += std::to_string(slice.start_col);
                }
                out.append(kLineArrow);
                out.append(text.page.arena, slice.byte_offset, slice.byte_len);
                if (slice.soft_truncated_next_col.has_value()) {
                  const std::uint64_t kept =
                      *slice.soft_truncated_next_col > slice.start_col
                          ? (*slice.soft_truncated_next_col - slice.start_col)
                          : 0U;
                  if (slice.line_number > 0) {
                    out += std::format(
                        " ... [line truncated at {} chars; continue with "
                        "line_offset={}, column_offset={}, limit=1]",
                        kept, slice.line_number,
                        *slice.soft_truncated_next_col);
                  } else {
                    out += std::format(
                        " ... [line truncated at {} chars; pass limit=1 or "
                        "raw=true to inspect]",
                        kept);
                  }
                }
                out.push_back('\n');
              }
            }

            if (ShouldEmitReadMeta(outcome, text, request)) {
              if (!out.empty() && out.back() != '\n') {
                out.push_back('\n');
              }
              PIKE_ASSIGN_OR_RETURN(
                  std::string meta,
                  FormatReadMetaEnvelope(outcome, text, request));
              out += meta;
            }
            return out;
          },
      },
      outcome.content);
}

pike::Result<std::string> RenderStructuredJson(const ReadOutcome& outcome,
                                               const ReadRequest& request) {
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
                .start_col = text.page.lines.empty()
                                 ? request.column_offset
                                 : text.page.lines.front().start_col,
                .line_count = text.page.lines.size(),
                .total_lines = text.total_lines,
                .bytes_scanned = text.bytes_scanned,
                .relative_tail_lines = text.relative_tail_lines,
            };

            render_wire::TextStructuredWire wire{
                .canonical_path = outcome.canonical_path,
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
                .next_read = BuildNextRead(text, request),
            };

            std::string json;
            if (const auto ec = glz::write_json(wire, json); ec) {
              return pike::Fail(pike::ErrorCode::kInternal,
                                "read: failed to serialize text details JSON");
            }
            return json;
          },
          [&](const ImageProjection& image) -> pike::Result<std::string> {
            render_wire::ImageStructuredWire wire{
                .canonical_path = outcome.canonical_path,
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
  const std::string path{display_path};
  return std::visit(
      [&](const auto& err) -> pike::Error {
        using T = std::decay_t<decltype(err)>;
        if constexpr (std::same_as<T, InvalidArgument>) {
          return pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                                 "read: " + err.detail);
        } else if constexpr (std::same_as<T, NotFound>) {
          return pike::MakeError(
              pike::ErrorCode::kNotFound,
              "cannot open '" + path + "': No such file or directory");
        } else if constexpr (std::same_as<T, PermissionDenied>) {
          return pike::MakeError(
              pike::ErrorCode::kPermissionDenied,
              "cannot open '" + path + "': Permission denied");
        } else if constexpr (std::same_as<T, PathPolicyViolation>) {
          return pike::MakeError(pike::ErrorCode::kPermissionDenied,
                                 "cannot open '" + path +
                                     "': path policy violation (" + err.detail +
                                     ")");
        } else if constexpr (std::same_as<T, UnsupportedFileKind>) {
          return pike::MakeError(pike::ErrorCode::kInvalidArgument,
                                 "cannot open '" + path +
                                     "': unsupported file kind (" +
                                     std::string{FileKindName(err.kind)} +
                                     "), not a regular file");
        } else if constexpr (std::same_as<T, BinaryFile>) {
          return pike::MakeError(
              pike::ErrorCode::kToolExecutionFailed,
              "cannot read '" + path + "': binary file (" + err.detected_kind +
                  ", " + std::to_string(err.size_bytes) + " bytes)");
        } else if constexpr (std::same_as<T, OffsetOutOfRange>) {
          return pike::MakeError(
              pike::ErrorCode::kInvalidArgument,
              "read: line_offset " + std::to_string(err.requested_line) +
                  " is out of range for '" + path +
                  "' (total_lines=" + std::to_string(err.total_lines) + ")");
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
