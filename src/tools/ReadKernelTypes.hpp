#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools::read_kernel {

constexpr std::size_t kPeekChunkBytes = std::size_t{64} * 1024U;
constexpr std::uint64_t kDefaultLineLimit = 2000U;
constexpr std::uint64_t kDefaultMaxChars = 50'000U;
constexpr std::uint64_t kMaxCharsCeiling = 200'000U;
constexpr std::uint64_t kDefaultPerLineSoftCap = 2000U;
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
  std::int64_t line_offset{1};     // Non-zero (positive 1-based or negative).
  std::uint64_t column_offset{1};  // >= 1, 1-based Unicode scalar values.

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

enum class TextEncoding : std::uint8_t {
  kUtf8 = 0,
  kUtf16Le,
  kUtf16Be,
};

enum class LineEndings : std::uint8_t {
  kNone = 0,
  kLf,
  kCrLf,
  kCr,
  kMixed,
};

enum class ImageMime : std::uint8_t {
  kPng = 0,
  kJpeg,
  kGif,
  kWebp,
};

enum class PathPolicyKind : std::uint8_t {
  kUnrestricted = 0,
  kConfinedToRoot,
};

struct PathPolicy {
  PathPolicyKind kind{PathPolicyKind::kUnrestricted};
  std::string root_dir{};

  [[nodiscard]] static PathPolicy Unrestricted() { return {}; }
  [[nodiscard]] static PathPolicy ConfinedToRoot(std::string root) {
    return PathPolicy{
        .kind = PathPolicyKind::kConfinedToRoot,
        .root_dir = std::move(root),
    };
  }
};

struct EndOfFile {};
struct EmptyFile {};
struct LineLimitReached {
  ReadCursor next{};
};
struct BudgetExhausted {
  ReadCursor next{};
};
struct LineTruncated {
  // Absent when intra-line continuation cannot be represented as a valid
  // ReadCursor (relative tail reads on > 4 MiB files where line_offset < 0
  // cannot be combined with column_offset > 1).
  std::optional<ReadCursor> next{};
};

using PageStop = std::variant<EndOfFile, EmptyFile, LineLimitReached,
                              BudgetExhausted, LineTruncated>;

struct LineSlice {
  std::int64_t line_number{0};  // Positive 1-based, or negative relative tail.
  std::uint64_t start_col{1};
  std::uint32_t byte_offset{0};
  std::uint32_t byte_len{0};
  std::optional<std::uint64_t> soft_truncated_next_col{};
};

struct TextPage {
  std::string arena{};             // Allocation 1: contiguous decoded UTF-8.
  std::vector<LineSlice> lines{};  // Allocation 2: line slices into arena.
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
  bool relative_tail_lines{false};
  bool has_more{false};
  std::optional<std::uint64_t> total_lines{};
  std::uint64_t bytes_scanned{0};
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
  FileKind file_kind{FileKind::kRegular};
  FileIdentity identity{};
  bool mutated_during_read{false};
  std::variant<TextProjection, ImageProjection> content{TextProjection{}};
};

struct InvalidArgument {
  std::string detail{};
};
struct NotFound {};
struct PermissionDenied {};
struct PathPolicyViolation {
  std::string detail{};
};
struct UnsupportedFileKind {
  FileKind kind{FileKind::kUnknown};
};
struct BinaryFile {
  std::uint64_t size_bytes{0};
  std::string detected_kind{};
};
struct OffsetOutOfRange {
  std::int64_t requested_line{0};
  std::uint64_t total_lines{0};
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
                 PathPolicyViolation, UnsupportedFileKind, BinaryFile,
                 OffsetOutOfRange, CapabilityUnsupported, ImageTooLarge,
                 MalformedImage, ImageMutatedDuringRead, Cancelled, IoError>;

struct TextClass {
  TextEncoding encoding{TextEncoding::kUtf8};
  bool has_bom{false};
};

struct ImageClass {
  ImageMime mime{ImageMime::kPng};
};

struct BinaryClass {
  std::string detected_kind{};
};

using FileClass = std::variant<TextClass, ImageClass, BinaryClass>;

struct ReadBudget {
  std::uint64_t max_lines{kDefaultLineLimit};
  std::uint64_t max_chars{kDefaultMaxChars};
  std::uint64_t max_est_tokens{(kDefaultMaxChars + 3U) / 4U};
  std::uint64_t per_line_soft_cap{kDefaultPerLineSoftCap};
};

struct ReadRequest {
  std::string display_path{};
  std::int64_t line_offset{1};
  std::uint64_t column_offset{1};
  std::uint64_t limit{kDefaultLineLimit};
  std::uint64_t max_chars{kDefaultMaxChars};
  bool raw{false};
};

[[nodiscard]] inline std::optional<InvalidArgument> ValidateReadRequest(
    const ReadRequest& request) {
  if (request.line_offset == 0) {
    return InvalidArgument{.detail = "line_offset must be non-zero"};
  }
  if (request.column_offset == 0U) {
    return InvalidArgument{.detail = "column_offset must be >= 1"};
  }
  if (request.limit == 0U) {
    return InvalidArgument{.detail = "limit must be >= 1"};
  }
  if (request.max_chars == 0U || request.max_chars > kMaxCharsCeiling) {
    return InvalidArgument{.detail = "max_chars must be between 1 and 200000"};
  }
  if (request.line_offset < 0 && request.column_offset > 1U) {
    return InvalidArgument{
        .detail =
            "negative line_offset cannot be combined with column_offset > 1"};
  }
  return std::nullopt;
}

// Optional host-injected image processing hook (default null/passthrough).
// Receives a structurally validated ImageProjection alongside the active
// raw-byte and longest-edge caps; returns the processed ImageProjection or a
// ReadError.
using ImageProcessor = std::function<std::expected<ImageProjection, ReadError>(
    ImageProjection, std::uint64_t, std::uint32_t)>;

struct ReadCapabilities {
  bool image_input{false};
  ImageProcessor image_processor{};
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

// Lightweight non-owning view over any type modeling `ByteSource`. Allows the
// kernel's compiled `.cpp` stages to remain decoupled from concrete sources
// without heap allocation or RTTI.
class ByteSourceView {
 public:
  template <ByteSource S>
  explicit ByteSourceView(S& src) noexcept
      : ctx_(&src), stat_fn_(&CallStat<S>), read_at_fn_(&CallReadAt<S>) {}

  [[nodiscard]] std::expected<FileIdentity, ReadError> Stat() const {
    return stat_fn_(ctx_);
  }

  [[nodiscard]] std::expected<std::size_t, ReadError> ReadAt(
      std::uint64_t offset, std::span<std::byte> buf) const {
    return read_at_fn_(ctx_, offset, buf);
  }

 private:
  template <ByteSource S>
  static std::expected<FileIdentity, ReadError> CallStat(void* ctx) {
    return static_cast<S*>(ctx)->Stat();
  }

  template <ByteSource S>
  static std::expected<std::size_t, ReadError> CallReadAt(
      void* ctx, std::uint64_t offset, std::span<std::byte> buf) {
    return static_cast<S*>(ctx)->ReadAt(offset, buf);
  }

  void* ctx_{nullptr};
  std::expected<FileIdentity, ReadError> (*stat_fn_)(void*){nullptr};
  std::expected<std::size_t, ReadError> (*read_at_fn_)(void*, std::uint64_t,
                                                       std::span<std::byte>){
      nullptr};
};

}  // namespace pike::tools::read_kernel
