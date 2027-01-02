#pragma once

#include "pike/support/JsonCodec.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>

namespace pike {

// Upstream vision image and PDF limits (ADR-0009).
inline constexpr std::size_t kMaxImageAttachmentBytes =
    std::size_t{10} * 1024U * 1024U;
inline constexpr std::size_t kMaxPdfAttachmentBytes =
    std::size_t{20} * 1024U * 1024U;
inline constexpr std::size_t kMaxAttachmentsPerTurn = 100U;
inline constexpr std::size_t kMaxTotalImageBytesPerTurn =
    std::size_t{80} * 1024U * 1024U;
inline constexpr std::uint32_t kMaxActivePdfPages = 100U;
inline constexpr std::size_t kMaxActiveBase64Bytes =
    std::size_t{24} * 1024U * 1024U;

// Lightweight persisted/wire metadata pointing to an immutable blob in
// `<data_dir>/blobs/<sha256>`.
struct MediaRef {
  std::string sha256{};
  std::string mime_type{};
  std::uint64_t byte_size{0};
  std::string filename{};
  std::optional<std::uint32_t> page_count{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = MediaRef;
    return std::tuple{
        Field("sha256", &T::sha256, {.required = true, .non_empty = true}),
        Field("mime_type", &T::mime_type,
              {.required = true, .non_empty = true}),
        Field("byte_size", &T::byte_size),
        Field("filename", &T::filename, {.omit_empty = true}),
        Field("page_count", &T::page_count),
    };
  }

  bool operator==(const MediaRef&) const = default;
};

// Wire input for an image or PDF attachment accepted across `startTurn`,
// `steerTurn`, and `daemon_generate_text`: either a local `path` or inline
// Base64 `data`.
struct AttachmentInput {
  std::optional<std::string> path{};
  std::optional<std::string> data{};
  std::optional<std::string> mime_type{};
  std::optional<std::string> filename{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = AttachmentInput;
    return std::tuple{
        Field("path", &T::path),
        Field("data", &T::data),
        Field("mime_type", &T::mime_type),
        Field("filename", &T::filename),
    };
  }

  bool operator==(const AttachmentInput&) const = default;
};

struct ValidatedMedia {
  std::string mime_type{};
  std::string sha256{};
  std::uint64_t byte_size{0};
  std::optional<std::uint32_t> page_count{};

  bool operator==(const ValidatedMedia&) const = default;
};

// Detects supported upstream media MIME types from magic bytes:
//   - image/png (non-APNG), image/jpeg (non-JPEG-LS), image/gif, image/webp
//   - application/pdf (`%PDF-`)
// Rejects `image/bmp` and unrecognized/unsupported formats.
[[nodiscard]] std::optional<std::string> DetectSupportedMediaMimeType(
    std::span<const std::uint8_t> bytes);

// Lightweight, bounded uncompressed PDF page-count estimator inspecting
// `/Type /Pages` `/Count N` and `/Type /Page` dictionaries while skipping
// comments, literal strings, and binary `stream ... endstream` payloads.
// Returns `std::nullopt` when bytes are not a PDF or page count cannot be
// determined from uncompressed objects.
[[nodiscard]] std::optional<std::uint32_t> EstimatePdfPageCount(
    std::span<const std::uint8_t> bytes);

// Validates magic bytes and per-type byte limits (`10 MiB` image, `20 MiB`
// PDF), computes lowercase SHA-256 hex digest, and estimates PDF page count.
[[nodiscard]] Result<ValidatedMedia> ValidateMediaBytes(
    std::span<const std::uint8_t> bytes);

// Reads a regular file safely up to `max_bytes`, failing fast if the file
// exceeds `max_bytes`, does not exist, or is not a regular file.
[[nodiscard]] Result<std::string> ReadMediaFileBounded(
    std::string_view path, std::size_t max_bytes = kMaxPdfAttachmentBytes);

// Content-addressed immutable blob store under `<data_dir>/blobs/<sha256>`
// (directory mode `0700`, blob mode `0600`, atomic temp+fsync+rename,
// idempotent SHA-256 deduplication).
class MediaBlobStore {
 public:
  explicit MediaBlobStore(std::string data_dir);

  [[nodiscard]] std::string BlobsDir() const;
  [[nodiscard]] Result<std::string> BlobPath(std::string_view sha256) const;

  [[nodiscard]] Result<MediaRef> StoreBytes(std::span<const std::uint8_t> bytes,
                                            std::string filename = {}) const;
  [[nodiscard]] Result<MediaRef> StoreFile(std::string_view path,
                                           std::string filename = {}) const;
  // Checks the SHA-256 of a private regular file. Returns kInvalidArgument
  // above kMaxPdfAttachmentBytes and kIoError for a digest mismatch.
  [[nodiscard]] Result<std::string> ReadBytes(std::string_view sha256) const;
  // True only when ReadBytes would return verified content.
  [[nodiscard]] bool Contains(std::string_view sha256) const;

 private:
  std::string data_dir_{};
};

}  // namespace pike
