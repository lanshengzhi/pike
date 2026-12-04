#pragma once

#include "pike/support/JsonCodec.hpp"
#include "pike/support/Result.hpp"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools::read_kernel {

// Single authoritative Wire Struct for the `read` tool contract: drives JSON
// Schema derivation, argument parsing (`ToolWireSchemas.cpp`), execution
// (`BuiltinFileTools.cpp`), and replayable `next_read` serialization
// (`ReadRender.cpp`).
struct ReadArgs {
  std::string path{};
  std::optional<std::int64_t> offset{};
  std::optional<std::uint64_t> limit{};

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
            "limit", &ReadArgs::limit,
            {.description =
                 "Maximum number of lines or directory entries to read "
                 "(default: 2000)",
             .minimum = 0}),
    };
  }
};

constexpr std::size_t kPeekChunkBytes = std::size_t{64} * 1024U;
constexpr std::uint64_t kDefaultLineLimit = 2000U;
constexpr std::uint64_t kDefaultMaxChars = 50'000U;
constexpr std::uint64_t kDefaultPerLineSoftCap = 2000U;
constexpr std::uint64_t kPastEofTailLines = 100U;
constexpr std::size_t kMaxRecoveryScanEntries = 2048U;
constexpr std::uint64_t kSmallFileLineCountThreshold =
    std::uint64_t{4} * 1024U * 1024U;
constexpr std::uint64_t kMaxReverseScanBytes = std::uint64_t{8} * 1024U * 1024U;
constexpr std::uint64_t kMaxImageBytes =
    std::uint64_t{3} * 1024U * 1024U + std::uint64_t{768} * 1024U;  // 3.75 MiB
constexpr std::uint32_t kMaxImageDimension = 8000U;

struct FileIdentity {
  std::uint64_t dev{0};
  std::uint64_t ino{0};
  std::uint64_t size{0};
  std::int64_t mtime_ns{0};
  bool operator==(const FileIdentity&) const = default;
};

struct ReadCursor {
  std::int64_t offset{1};
  bool operator==(const ReadCursor&) const = default;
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
enum class ImageMime : std::uint8_t { kPng = 0, kJpeg, kGif, kWebp };
enum class PastEofKind : std::uint8_t { kNone = 0, kAtEof, kTailFallback };

struct EndOfFile {};
struct EmptyFile {};
struct LineLimitReached {
  ReadCursor next{};
};
struct BudgetExhausted {
  ReadCursor next{};
};
struct LineTruncated {};

using PageStop = std::variant<EndOfFile, EmptyFile, LineLimitReached,
                              BudgetExhausted, LineTruncated>;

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
  std::uint64_t page_hash{0};
  std::vector<std::byte> bytes{};
};

struct ReadOutcome {
  std::string canonical_path{};
  std::string resolved_display_path{};
  FileKind file_kind{FileKind::kRegular};
  FileIdentity identity{};
  bool mutated_during_read{false};
  std::variant<TextProjection, DirectoryProjection, ImageProjection> content{
      TextProjection{}};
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
struct CapabilityUnsupported {
  ImageMime mime{ImageMime::kPng};
  std::uint32_t width{0};
  std::uint32_t height{0};
  std::uint64_t size_bytes{0};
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
struct Cancelled {};
struct IoError {
  int err_no{0};
};

using ReadError =
    std::variant<InvalidArgument, NotFound, PermissionDenied,
                 UnsupportedFileKind, BinaryFile, CapabilityUnsupported,
                 ImageTooLarge, MalformedImage, ImageMutatedDuringRead,
                 Cancelled, IoError>;

struct ReadRequest {
  std::string display_path{};
  std::int64_t offset{1};
  std::uint64_t limit{kDefaultLineLimit};
};

[[nodiscard]] inline ReadRequest NormalizeReadRequest(
    const ReadRequest& request) {
  ReadRequest n = request;
  if (n.offset == 0) {
    n.offset = 1;
  }
  if (n.limit == 0U) {
    n.limit = kDefaultLineLimit;
  }
  return n;
}

struct ReadCapabilities {
  bool image_input{false};
};

using StopCheck = std::function<bool()>;

[[nodiscard]] inline bool IsStopped(const StopCheck& stop) noexcept {
  return static_cast<bool>(stop) && stop();
}

template <typename S>
concept ByteSource =
    requires(S& src, std::uint64_t offset, std::span<std::byte> buf) {
      { src.Stat() } -> std::same_as<std::expected<FileIdentity, ReadError>>;
      {
        src.ReadAt(offset, buf)
      } -> std::same_as<std::expected<std::size_t, ReadError>>;
    };

class ByteSourceView {
 public:
  template <ByteSource S>
  explicit ByteSourceView(S& src) noexcept
      : ctx_(&src),
        stat_fn_([](void* p) { return static_cast<S*>(p)->Stat(); }),
        read_at_fn_([](void* p, std::uint64_t off, std::span<std::byte> b) {
          return static_cast<S*>(p)->ReadAt(off, b);
        }) {}

  [[nodiscard]] std::expected<FileIdentity, ReadError> Stat() const {
    return stat_fn_(ctx_);
  }
  [[nodiscard]] std::expected<std::size_t, ReadError> ReadAt(
      std::uint64_t offset, std::span<std::byte> buf) const {
    return read_at_fn_(ctx_, offset, buf);
  }

 private:
  void* ctx_{nullptr};
  std::expected<FileIdentity, ReadError> (*stat_fn_)(void*){nullptr};
  std::expected<std::size_t, ReadError> (*read_at_fn_)(void*, std::uint64_t,
                                                       std::span<std::byte>){
      nullptr};
};

[[nodiscard]] std::expected<ReadOutcome, ReadError> ReadFromByteSourceView(
    ByteSourceView source, std::string canonical_path,
    const ReadRequest& request, const ReadCapabilities& capabilities,
    const StopCheck& stop);

template <ByteSource S>
[[nodiscard]] std::expected<ReadOutcome, ReadError> ReadFromByteSource(
    S& source, std::string canonical_path, const ReadRequest& request,
    const ReadCapabilities& capabilities = {}, const StopCheck& stop = {}) {
  return ReadFromByteSourceView(ByteSourceView{source},
                                std::move(canonical_path), request,
                                capabilities, stop);
}

[[nodiscard]] std::expected<ReadOutcome, ReadError> ReadFromPath(
    std::string_view resolved_path, const ReadRequest& request,
    const ReadCapabilities& capabilities = {}, const StopCheck& stop = {});

[[nodiscard]] std::string_view ImageMimeName(ImageMime mime) noexcept;

[[nodiscard]] pike::Result<std::string> RenderModelView(
    const ReadOutcome& outcome, const ReadRequest& request);
[[nodiscard]] pike::Result<std::string> RenderStructuredJson(
    const ReadOutcome& outcome, const ReadRequest& request);
[[nodiscard]] pike::Error RenderReadError(const ReadError& error,
                                          std::string_view display_path);

}  // namespace pike::tools::read_kernel
