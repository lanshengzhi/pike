#pragma once

#include "pike/support/JsonCodec.hpp"
#include "pike/support/Result.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

namespace pike::tools::read_kernel {

// Single authoritative Wire Struct for the `read` tool contract.
struct ReadArgs {
  std::string path{};
  std::optional<std::int64_t> offset{};
  std::optional<std::uint64_t> column_offset{};
  std::optional<std::uint64_t> limit{};
  bool anchored{false};
  bool structured{false};

  static constexpr auto JsonFields() noexcept {
    return std::tuple{
        pike::json::Field(
            "path", &ReadArgs::path,
            {.description =
                 "Path to the file or directory to read (relative or absolute)",
             .required = true}),
        pike::json::Field(
            "offset", &ReadArgs::offset,
            {.description =
                 "1-based line number or directory entry to start reading from "
                 "(default: 1; negative counts backwards from EOF for files)"}),
        pike::json::Field(
            "column_offset", &ReadArgs::column_offset,
            {.description =
                 "0-based Unicode codepoint offset within the first line of a "
                 "file read; copy continuation arguments to resume a long "
                 "line (default: 0)",
             .minimum = 0}),
        pike::json::Field(
            "limit", &ReadArgs::limit,
            {.description =
                 "Maximum number of lines or directory entries to read "
                 "(default: 2000)",
             .minimum = 1}),
        pike::json::Field(
            "anchored", &ReadArgs::anchored,
            {.description =
                 "For text files, return a numbered view with a whole-file "
                 "snapshot token for line_edits; default raw view is "
                 "unchanged"}),
        pike::json::Field(
            "structured", &ReadArgs::structured,
            {.description =
                 "In nested calls, return raw lines or directory entries and "
                 "pagination metadata instead of formatted text"}),
    };
  }
};

constexpr std::size_t kPeekChunkBytes = std::size_t{64} * 1024U;
constexpr std::uint64_t kDefaultLineLimit = 2000U;
constexpr std::uint64_t kDefaultMaxChars = 50'000U;
constexpr std::uint64_t kNestedReadMaxChars = std::uint64_t{1024} * 1024U;
constexpr std::uint64_t kBlindLargeFileThresholdBytes = 24'000U;
constexpr std::uint64_t kBlindLargeFilePreviewLines = 500U;
constexpr std::uint64_t kBlindLargeFilePreviewMaxChars = 20'000U;
constexpr std::uint64_t kDefaultPerLineSoftCap = 2000U;
constexpr std::size_t kMaxRecoveryScanEntries = 2048U;
constexpr std::uint64_t kSmallFileLineCountThreshold =
    std::uint64_t{4} * 1024U * 1024U;
constexpr std::uint64_t kMaxReverseScanBytes = std::uint64_t{8} * 1024U * 1024U;
constexpr std::uint64_t kMaxImageBytes =
    std::uint64_t{3} * 1024U * 1024U + std::uint64_t{768} * 1024U;  // 3.75 MiB
constexpr std::uint64_t kMaxRawImageReadBytes =
    std::uint64_t{20} * 1024U * 1024U;  // 20 MiB
constexpr std::uint32_t kMaxImageDimension = 8000U;
constexpr std::uint32_t kAutoResizeMaxDimension = 2000U;
constexpr std::size_t kAutoResizeMaxBase64Bytes = std::size_t{4500} * 1024U;

struct FileIdentity {
  std::uint64_t dev{0};
  std::uint64_t ino{0};
  std::uint64_t size{0};
  std::int64_t mtime_ns{0};
  bool operator==(const FileIdentity&) const = default;
};

struct ReadCursor {
  std::int64_t offset{1};
  std::uint64_t column_offset{0};

  [[nodiscard]] bool IsValid() const noexcept {
    return offset != 0 && offset >= -INT32_MAX && offset <= INT32_MAX &&
           column_offset <= INT32_MAX;
  }
};

enum class FileKind : std::uint8_t {
  kRegular = 0,
  kDirectory,
  kFifo,
  kSocket,
  kCharDevice,
  kBlockDevice,
  kUnknown,
};

enum class TextEncoding : std::uint8_t { kUtf8 = 0, kUtf16Le, kUtf16Be };
enum class LineEndings : std::uint8_t { kNone = 0, kLf, kCrLf, kCr, kMixed };
enum class ImageMime : std::uint8_t { kPng = 0, kJpeg, kGif, kWebp, kBmp };
enum class PastEofKind : std::uint8_t { kNone = 0, kAtEof, kBeyondEof };

struct EndOfFile {};
struct EmptyFile {};
struct LineLimitReached {
  ReadCursor next{};
};
struct BudgetExhausted {
  ReadCursor next{};
};
struct LineTruncated {
  ReadCursor next{};
};

using PageStop = std::variant<EndOfFile, EmptyFile, LineLimitReached,
                              BudgetExhausted, LineTruncated>;

[[nodiscard]] inline std::optional<ReadCursor> NextCursorOf(
    const PageStop& stop) noexcept {
  if (const auto* s = std::get_if<LineLimitReached>(&stop)) return s->next;
  if (const auto* b = std::get_if<BudgetExhausted>(&stop)) return b->next;
  if (const auto* line = std::get_if<LineTruncated>(&stop)) return line->next;
  return std::nullopt;
}

struct LineSlice {
  std::int64_t line_number{0};
  std::uint32_t byte_offset{0};
  std::uint32_t byte_len{0};
  std::uint64_t soft_truncated_kept_chars{0};
};

struct TextPage {
  std::string arena{};
  std::vector<LineSlice> lines{};
};

struct BudgetUsage {
  std::uint64_t lines{0};
  std::uint64_t chars{0};
  std::uint64_t est_tokens{0};
};

struct TextProjection {
  TextPage page{};
  TextEncoding encoding{TextEncoding::kUtf8};
  LineEndings line_endings{LineEndings::kNone};
  bool has_bom{false};
  bool lossy{false};
  bool line_numbers_omitted{false};
  PastEofKind past_eof{PastEofKind::kNone};
  std::int64_t requested_offset{1};
  bool has_more{false};
  std::optional<std::uint64_t> total_lines{};
  std::uint64_t bytes_scanned{0};
  std::uint64_t page_hash{0};
  std::optional<std::uint64_t> snapshot_hash{};
  BudgetUsage budget_used{};
  PageStop stop{EndOfFile{}};
};

struct DirectoryProjection {
  std::vector<std::string> entries{};
  std::uint64_t start_entry{0};
  std::uint64_t total_entries{0};
  bool past_end{false};
  std::int64_t requested_offset{1};
  bool has_more{false};
  std::uint64_t page_hash{0};
  BudgetUsage budget_used{};
  PageStop stop{EndOfFile{}};
};

struct ImageProjection {
  ImageMime mime{ImageMime::kPng};
  std::uint32_t width{0};
  std::uint32_t height{0};
  std::uint32_t original_width{0};
  std::uint32_t original_height{0};
  bool was_resized{false};
  std::uint64_t page_hash{0};
  std::vector<std::byte> bytes{};
};

struct PdfProjection {
  std::optional<std::uint32_t> page_count{};
  std::uint64_t page_hash{0};
  std::vector<std::byte> bytes{};
};

struct ReadOutcome {
  std::string canonical_path{};
  std::string resolved_display_path{};
  FileKind file_kind{FileKind::kRegular};
  FileIdentity identity{};
  bool mutated_during_read{false};
  std::variant<TextProjection, DirectoryProjection, ImageProjection,
               PdfProjection>
      content{TextProjection{}};
};

struct InvalidArgument {
  std::string detail{};
};
struct NotFound {
  std::string detail{};
};
struct PermissionDenied {};
struct UnsupportedFileKind {
  FileKind kind{FileKind::kUnknown};
};
struct BinaryFile {
  std::uint64_t size_bytes{0};
  std::string detected_kind{};
};
struct PdfTooLarge {
  std::uint64_t size_bytes{0};
  std::optional<std::uint32_t> page_count{};
  std::string reason{};
};
struct ImageTooLarge {
  ImageMime mime{ImageMime::kPng};
  std::uint32_t width{0};
  std::uint32_t height{0};
  std::uint64_t size_bytes{0};
  std::string resize_hint{};
};
struct MalformedImage {
  ImageMime mime{ImageMime::kPng};
  std::string reason{};
};
struct ImageMutatedDuringRead {};
struct DirectoryTooLarge {};
struct Cancelled {};
struct IoError {
  int err_no{0};
};

using ReadError =
    std::variant<InvalidArgument, NotFound, PermissionDenied,
                 UnsupportedFileKind, BinaryFile, PdfTooLarge, ImageTooLarge,
                 MalformedImage, ImageMutatedDuringRead, DirectoryTooLarge,
                 Cancelled, IoError>;

struct ReadRequest {
  std::string display_path{};
  std::int64_t offset{1};
  std::uint64_t column_offset{0};
  std::uint64_t limit{kDefaultLineLimit};
  std::optional<std::uint64_t> max_chars{};
  bool anchored{false};
};

[[nodiscard]] inline ReadRequest NormalizeReadRequest(
    const ReadRequest& request) {
  ReadRequest n = request;
  if (n.limit == 0U) n.limit = kDefaultLineLimit;
  return n;
}

struct ReadCapabilities {
  bool auto_resize_images{true};
  std::uint32_t max_image_dimension{kAutoResizeMaxDimension};
  std::size_t max_image_base64_bytes{kAutoResizeMaxBase64Bytes};
};

using StopCheck = std::function<bool()>;

[[nodiscard]] inline bool IsStopped(const StopCheck& stop) noexcept {
  return static_cast<bool>(stop) && stop();
}

// Shared streaming UTF-8/UTF-16 decoding and budget-slicing helpers (also used
// by `BashSpill` and `UnifiedDiff`).
struct CodepointSlice {
  std::size_t byte_len{0};
  std::uint64_t codepoints{0};
  std::uint64_t token_quarters{0};
};

struct DecodeState {
  TextEncoding encoding{TextEncoding::kUtf8};
  bool strip_leading_bom{false};
  bool started{false};
  bool lossy{false};
  std::array<std::uint8_t, 4> utf8_buf{};
  std::uint8_t utf8_len{0};
  std::uint8_t utf8_expected{0};
  std::uint8_t utf8_lower{0x80U};
  std::uint8_t utf8_upper{0xBFU};
  bool utf16_has_pending_byte{false};
  std::uint8_t utf16_pending_byte{0};
  std::uint16_t utf16_pending_high{0};
};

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

void DecodeChunk(std::span<const std::byte> input, bool is_eof, DecodeState& st,
                 std::string& out);
[[nodiscard]] std::string SanitizeUtf8(std::string_view raw);
[[nodiscard]] CodepointSlice MeasureUtf8Segment(std::string_view text) noexcept;
[[nodiscard]] CodepointSlice SkipUtf8Codepoints(
    std::string_view text, std::uint64_t max_codepoints) noexcept;
[[nodiscard]] CodepointSlice SliceUtf8ToBudget(
    std::string_view text, std::uint64_t max_chars,
    std::uint64_t max_token_quarters) noexcept;

[[nodiscard]] std::expected<ReadOutcome, ReadError> ReadFromPath(
    std::string_view resolved_path, const ReadRequest& request,
    const ReadCapabilities& capabilities = {}, const StopCheck& stop = {});

[[nodiscard]] std::string_view ImageMimeName(ImageMime mime) noexcept;

[[nodiscard]] std::uint64_t HashReadSnapshotBytes(
    std::string_view bytes) noexcept;
[[nodiscard]] std::string FormatReadSnapshot(std::uint64_t hash);
[[nodiscard]] pike::Result<std::string> RenderModelView(
    const ReadOutcome& outcome, const ReadRequest& request);
[[nodiscard]] pike::Result<std::string> RenderScriptReadRawText(
    const ReadOutcome& outcome, const ReadRequest& request);
[[nodiscard]] pike::Result<std::string> RenderStructuredJson(
    const ReadOutcome& outcome, const ReadRequest& request);
[[nodiscard]] pike::Result<std::string> RenderScriptReadJson(
    const ReadOutcome& outcome, const ReadRequest& request);
[[nodiscard]] pike::Error RenderReadError(const ReadError& error,
                                          std::string_view display_path);

}  // namespace pike::tools::read_kernel
