#include "pike/support/MediaBlobStore.hpp"

#include "pike/support/FileUtils.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Sha256.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike {
namespace {

constexpr std::string_view kPdfMagic = "%PDF-";
constexpr std::uint32_t kMaxSanePdfPages = 1'000'000U;
constexpr std::size_t kMaxPdfDictDepth = 32U;
constexpr std::size_t kMaxPdfScanSteps = 4'000'000U;

bool IsPdfWhitespace(std::uint8_t b) noexcept {
  return b == 0x00 || b == 0x09 || b == 0x0A || b == 0x0C || b == 0x0D ||
         b == 0x20;
}

bool IsPdfDelimiter(std::uint8_t b) noexcept {
  return b == '(' || b == ')' || b == '<' || b == '>' || b == '[' || b == ']' ||
         b == '{' || b == '}' || b == '/' || b == '%';
}

bool IsPdfTokenBoundary(std::uint8_t b) noexcept {
  return IsPdfWhitespace(b) || IsPdfDelimiter(b);
}

bool HasPdfMagic(std::span<const std::uint8_t> bytes) noexcept {
  if (bytes.size() < kPdfMagic.size()) {
    return false;
  }
  for (std::size_t i = 0; i < kPdfMagic.size(); ++i) {
    if (bytes[i] != static_cast<std::uint8_t>(kPdfMagic[i])) {
      return false;
    }
  }
  return true;
}

bool IsValidSha256Hex(std::string_view hex) noexcept {
  if (hex.size() != 64U) {
    return false;
  }
  for (const char ch : hex) {
    const bool digit = (ch >= '0' && ch <= '9');
    const bool lower_hex = (ch >= 'a' && ch <= 'f');
    if (!digit && !lower_hex) {
      return false;
    }
  }
  return true;
}

std::string BasenameOfPath(std::string_view path) {
  while (!path.empty() && path.back() == '/') {
    path.remove_suffix(1U);
  }
  const std::size_t slash = path.find_last_of('/');
  if (slash == std::string_view::npos) {
    return std::string{path};
  }
  return std::string{path.substr(slash + 1U)};
}

void SkipPdfWhitespaceAndComments(std::span<const std::uint8_t> bytes,
                                  std::size_t& pos) noexcept {
  const std::size_t n = bytes.size();
  while (pos < n) {
    if (IsPdfWhitespace(bytes[pos])) {
      ++pos;
      continue;
    }
    if (bytes[pos] == '%') {
      ++pos;
      while (pos < n && bytes[pos] != '\n' && bytes[pos] != '\r') {
        ++pos;
      }
      continue;
    }
    break;
  }
}

void SkipPdfLiteralString(std::span<const std::uint8_t> bytes,
                          std::size_t& pos) noexcept {
  const std::size_t n = bytes.size();
  if (pos >= n || bytes[pos] != '(') {
    return;
  }
  ++pos;
  std::size_t depth = 1U;
  while (pos < n && depth > 0U) {
    const std::uint8_t c = bytes[pos++];
    if (c == '\\') {
      if (pos < n) {
        ++pos;
      }
      continue;
    }
    if (c == '(') {
      ++depth;
    } else if (c == ')') {
      --depth;
    }
  }
}

std::string_view ReadPdfName(std::span<const std::uint8_t> bytes,
                             std::size_t& pos) noexcept {
  const std::size_t n = bytes.size();
  if (pos >= n || bytes[pos] != '/') {
    return {};
  }
  ++pos;
  const std::size_t start = pos;
  while (pos < n && !IsPdfTokenBoundary(bytes[pos])) {
    ++pos;
  }
  return std::string_view{reinterpret_cast<const char*>(bytes.data() + start),
                          pos - start};
}

std::string_view ReadPdfWord(std::span<const std::uint8_t> bytes,
                             std::size_t& pos) noexcept {
  const std::size_t n = bytes.size();
  const std::size_t start = pos;
  while (pos < n && !IsPdfTokenBoundary(bytes[pos])) {
    ++pos;
  }
  return std::string_view{reinterpret_cast<const char*>(bytes.data() + start),
                          pos - start};
}

bool MatchesAsciiAt(std::span<const std::uint8_t> bytes, std::size_t pos,
                    std::string_view lit) noexcept {
  if (pos + lit.size() > bytes.size()) {
    return false;
  }
  for (std::size_t i = 0; i < lit.size(); ++i) {
    if (bytes[pos + i] != static_cast<std::uint8_t>(lit[i])) {
      return false;
    }
  }
  return true;
}

bool SkipPdfStreamBody(std::span<const std::uint8_t> bytes,
                       std::size_t& pos) noexcept {
  const std::size_t n = bytes.size();
  // PDF spec 7.3.8.1: `stream` keyword is followed by CRLF or LF (some
  // generators also emit CR).
  if (pos < n && bytes[pos] == '\r') {
    ++pos;
    if (pos < n && bytes[pos] == '\n') {
      ++pos;
    }
  } else if (pos < n && bytes[pos] == '\n') {
    ++pos;
  } else {
    return false;
  }

  constexpr std::string_view kEndStream = "endstream";
  while (pos + kEndStream.size() <= n) {
    if (bytes[pos] == 'e' && MatchesAsciiAt(bytes, pos, kEndStream)) {
      const bool left_ok = pos == 0U || IsPdfTokenBoundary(bytes[pos - 1U]);
      const std::size_t after = pos + kEndStream.size();
      const bool right_ok = after == n || IsPdfTokenBoundary(bytes[after]);
      if (left_ok && right_ok) {
        pos = after;
        return true;
      }
    }
    ++pos;
  }
  pos = n;
  return true;
}

std::optional<std::uint32_t> ParsePositiveUint32(
    std::string_view token) noexcept {
  if (token.empty()) {
    return std::nullopt;
  }
  std::uint32_t val = 0U;
  const auto [ptr, ec] =
      std::from_chars(token.data(), token.data() + token.size(), val);
  if (ec != std::errc{} || ptr != token.data() + token.size() || val == 0U ||
      val > kMaxSanePdfPages) {
    return std::nullopt;
  }
  return val;
}

bool LooksLikeIndirectRefTail(std::span<const std::uint8_t> bytes,
                              std::size_t pos) noexcept {
  SkipPdfWhitespaceAndComments(bytes, pos);
  const std::string_view gen = ReadPdfWord(bytes, pos);
  if (gen.empty()) {
    return false;
  }
  for (const char c : gen) {
    if (c < '0' || c > '9') {
      return false;
    }
  }
  SkipPdfWhitespaceAndComments(bytes, pos);
  const std::string_view r = ReadPdfWord(bytes, pos);
  return r == "R";
}

struct PdfDictState {
  bool is_pages{false};
  bool is_page{false};
  std::optional<std::uint32_t> count{};
};

void SkipPdfHexString(std::span<const std::uint8_t> view,
                      std::size_t& pos) noexcept {
  ++pos;
  while (pos < view.size() && view[pos] != '>') {
    ++pos;
  }
  if (pos < view.size()) {
    ++pos;
  }
}

void HandlePdfDictName(std::span<const std::uint8_t> view, std::size_t& pos,
                       std::string_view name, PdfDictState& state) noexcept {
  if (name == "Type") {
    const std::size_t saved = pos;
    SkipPdfWhitespaceAndComments(view, pos);
    if (pos < view.size() && view[pos] == '/') {
      const std::string_view type_name = ReadPdfName(view, pos);
      if (type_name == "Pages") {
        state.is_pages = true;
      } else if (type_name == "Page") {
        state.is_page = true;
      }
      return;
    }
    pos = saved;
    return;
  }
  if (name == "Count") {
    const std::size_t saved = pos;
    SkipPdfWhitespaceAndComments(view, pos);
    const std::string_view num_tok = ReadPdfWord(view, pos);
    if (const auto count = ParsePositiveUint32(num_tok);
        count.has_value() && !LooksLikeIndirectRefTail(view, pos)) {
      state.count = count;
      return;
    }
    pos = saved;
  }
}

void ClosePdfDict(std::vector<PdfDictState>& stack,
                  std::uint32_t& max_pages_count,
                  std::uint32_t& leaf_page_count) noexcept {
  if (stack.empty()) {
    return;
  }
  const PdfDictState closed = stack.back();
  stack.pop_back();
  if (closed.is_pages && closed.count.has_value()) {
    max_pages_count = std::max(max_pages_count, *closed.count);
  } else if (closed.is_page && leaf_page_count < kMaxSanePdfPages) {
    ++leaf_page_count;
  }
}

}  // namespace

std::optional<std::string> DetectSupportedMediaMimeType(
    std::span<const std::uint8_t> bytes) {
  if (HasPdfMagic(bytes)) {
    return std::string{"application/pdf"};
  }
  const auto img_mime = DetectSupportedImageMimeType(bytes);
  if (!img_mime.has_value()) {
    return std::nullopt;
  }
  // ADR-0009 drops image/bmp from upstream vision encoding.
  if (*img_mime == "image/bmp") {
    return std::nullopt;
  }
  return img_mime;
}

std::optional<std::uint32_t> EstimatePdfPageCount(
    std::span<const std::uint8_t> bytes) {
  if (!HasPdfMagic(bytes)) {
    return std::nullopt;
  }
  const std::size_t limit = std::min(bytes.size(), kMaxPdfAttachmentBytes);
  const std::span<const std::uint8_t> view = bytes.subspan(0U, limit);

  std::vector<PdfDictState> stack;
  stack.reserve(8U);

  std::uint32_t max_pages_count = 0U;
  std::uint32_t leaf_page_count = 0U;
  std::size_t pos = kPdfMagic.size();
  std::size_t steps = 0U;

  while (pos < view.size() && steps < kMaxPdfScanSteps) {
    ++steps;
    SkipPdfWhitespaceAndComments(view, pos);
    if (pos >= view.size()) {
      break;
    }
    const std::uint8_t ch = view[pos];
    if (ch == '(') {
      SkipPdfLiteralString(view, pos);
      continue;
    }
    if (ch == '<') {
      if (pos + 1U < view.size() && view[pos + 1U] == '<') {
        pos += 2U;
        if (stack.size() < kMaxPdfDictDepth) {
          stack.push_back(PdfDictState{});
        }
      } else {
        SkipPdfHexString(view, pos);
      }
      continue;
    }
    if (ch == '>' && pos + 1U < view.size() && view[pos + 1U] == '>') {
      pos += 2U;
      ClosePdfDict(stack, max_pages_count, leaf_page_count);
      continue;
    }
    if (ch == '/') {
      const std::string_view name = ReadPdfName(view, pos);
      if (!stack.empty()) {
        HandlePdfDictName(view, pos, name, stack.back());
      }
      continue;
    }
    if (IsPdfDelimiter(ch)) {
      ++pos;
      continue;
    }
    if (ReadPdfWord(view, pos) == "stream" && stack.empty()) {
      (void)SkipPdfStreamBody(view, pos);
    }
  }

  if (max_pages_count > 0U) {
    return max_pages_count;
  }
  if (leaf_page_count > 0U) {
    return leaf_page_count;
  }
  return std::nullopt;
}

Result<ValidatedMedia> ValidateMediaBytes(std::span<const std::uint8_t> bytes) {
  if (bytes.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "media attachment cannot be empty");
  }
  const auto mime = DetectSupportedMediaMimeType(bytes);
  if (!mime.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "unsupported media format (allowed: PNG [non-APNG], JPEG, GIF, "
                "WebP, PDF)");
  }
  const bool is_pdf = (*mime == "application/pdf");
  const std::size_t limit =
      is_pdf ? kMaxPdfAttachmentBytes : kMaxImageAttachmentBytes;
  if (bytes.size() > limit) {
    return Fail(
        ErrorCode::kInvalidArgument,
        StrCat({is_pdf ? "PDF" : "image", " attachment exceeds ",
                std::to_string(limit / (std::size_t{1024} * std::size_t{1024})),
                " MiB limit (", std::to_string(bytes.size()), " bytes)"}));
  }

  const std::string_view view{reinterpret_cast<const char*>(bytes.data()),
                              bytes.size()};
  ValidatedMedia out{
      .mime_type = *mime,
      .sha256 = Sha256Hex(view),
      .byte_size = static_cast<std::uint64_t>(bytes.size()),
  };
  if (is_pdf) {
    out.page_count = EstimatePdfPageCount(bytes);
  }
  return out;
}

Result<std::string> ReadMediaFileBounded(std::string_view path,
                                         std::size_t max_bytes) {
  if (path.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "attachment path must be non-empty");
  }
  const std::string path_str{path};
  const int raw_fd = ::open(path_str.c_str(), O_RDONLY | O_CLOEXEC);
  if (raw_fd < 0) {
    const int saved = errno;
    return Fail(saved == ENOENT ? ErrorCode::kNotFound : ErrorCode::kIoError,
                StrCat({"cannot open attachment '", path,
                        "': ", std::strerror(saved)}))
        .WithSysOrHttpCode(saved);
  }
  UniqueFd fd{raw_fd};

  struct stat st{};
  if (::fstat(fd.Get(), &st) != 0) {
    const int saved = errno;
    return Fail(ErrorCode::kIoError, StrCat({"cannot stat attachment '", path,
                                             "': ", std::strerror(saved)}))
        .WithSysOrHttpCode(saved);
  }
  if (!S_ISREG(st.st_mode)) {
    return Fail(ErrorCode::kInvalidArgument,
                StrCat({"attachment '", path, "' is not a regular file"}));
  }
  if (st.st_size > 0 && static_cast<std::uint64_t>(st.st_size) > max_bytes) {
    return Fail(
        ErrorCode::kInvalidArgument,
        StrCat({"attachment '", path, "' exceeds maximum allowed size (",
                std::to_string(max_bytes), " bytes)"}));
  }

  std::string content;
  if (st.st_size > 0) {
    content.reserve(static_cast<std::size_t>(st.st_size));
  }
  std::array<char, 16384> buffer{};
  while (true) {
    const ssize_t n = ::read(fd.Get(), buffer.data(), buffer.size());
    if (n > 0) {
      if (content.size() + static_cast<std::size_t>(n) > max_bytes) {
        return Fail(
            ErrorCode::kInvalidArgument,
            StrCat({"attachment '", path, "' exceeds maximum allowed size (",
                    std::to_string(max_bytes), " bytes)"}));
      }
      content.append(buffer.data(), static_cast<std::size_t>(n));
      continue;
    }
    if (n == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    const int saved = errno;
    return Fail(ErrorCode::kIoError, StrCat({"cannot read attachment '", path,
                                             "': ", std::strerror(saved)}))
        .WithSysOrHttpCode(saved);
  }
  (void)fd.Close();
  return content;
}

MediaBlobStore::MediaBlobStore(std::string data_dir)
    : data_dir_(std::move(data_dir)) {}

std::string MediaBlobStore::BlobsDir() const {
  if (data_dir_.empty()) {
    return "blobs";
  }
  if (data_dir_.back() == '/') {
    return data_dir_ + "blobs";
  }
  return data_dir_ + "/blobs";
}

Result<std::string> MediaBlobStore::BlobPath(std::string_view sha256) const {
  if (!IsValidSha256Hex(sha256)) {
    return Fail(ErrorCode::kInvalidArgument,
                "invalid media blob sha256 digest");
  }
  if (data_dir_.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "media blob store data_dir must be non-empty");
  }
  return BlobsDir() + "/" + std::string{sha256};
}

Result<MediaRef> MediaBlobStore::StoreBytes(std::span<const std::uint8_t> bytes,
                                            std::string filename) const {
  PIKE_ASSIGN_OR_RETURN(const ValidatedMedia meta, ValidateMediaBytes(bytes));
  PIKE_ASSIGN_OR_RETURN(const std::string target_path, BlobPath(meta.sha256));

  const std::string_view view{reinterpret_cast<const char*>(bytes.data()),
                              bytes.size()};
  // Compare the complete stored content with the validated input, including
  // after publication. A matching length alone cannot justify deduplication.
  const auto read_stored = [&] {
    return ReadSecureRegularFile(target_path, "media blob", view.size());
  };
  if (read_stored() != view) {
    PIKE_TRY(WriteFileAtomically(target_path, view,
                                 AtomicWriteOptions{
                                     .mode = 0600,
                                     .enforce_mode = true,
                                     .create_parent_dirs = true,
                                     .parent_dir_mode = 0700,
                                     .enforce_parent_dir_mode = true,
                                     .fsync = true,
                                     .label = "media blob",
                                 }));
    PIKE_ASSIGN_OR_RETURN(const std::string stored, read_stored());
    if (stored != view) {
      return Fail(
          ErrorCode::kIoError,
          "media blob content mismatch after writing '" + target_path + "'");
    }
  }

  return MediaRef{
      .sha256 = meta.sha256,
      .mime_type = meta.mime_type,
      .byte_size = meta.byte_size,
      .filename = std::move(filename),
      .page_count = meta.page_count,
  };
}

Result<MediaRef> MediaBlobStore::StoreFile(std::string_view path,
                                           std::string filename) const {
  PIKE_ASSIGN_OR_RETURN(const std::string raw,
                        ReadMediaFileBounded(path, kMaxPdfAttachmentBytes));
  if (filename.empty()) {
    filename = BasenameOfPath(path);
  }
  const std::span<const std::uint8_t> span{
      reinterpret_cast<const std::uint8_t*>(raw.data()), raw.size()};
  return StoreBytes(span, std::move(filename));
}

Result<std::string> MediaBlobStore::ReadBytes(std::string_view sha256) const {
  PIKE_ASSIGN_OR_RETURN(const std::string target_path, BlobPath(sha256));
  PIKE_ASSIGN_OR_RETURN(
      std::string bytes,
      ReadSecureRegularFile(target_path, "media blob", kMaxPdfAttachmentBytes));
  if (Sha256Hex(bytes) != sha256) {
    return Fail(ErrorCode::kIoError,
                "media blob SHA-256 mismatch for '" + target_path + "'");
  }
  return bytes;
}

bool MediaBlobStore::Contains(std::string_view sha256) const {
  return ReadBytes(sha256).has_value();
}

}  // namespace pike
