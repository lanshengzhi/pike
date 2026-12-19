#include "ReadKernel.hpp"

#include "pike/support/ImageUtils.hpp"
#include "pike/support/MediaBlobStore.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/support/Utf8.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace pike::tools::read_kernel {

namespace {

constexpr std::int64_t kNanosPerSecond = 1'000'000'000LL;
constexpr std::size_t kMaxSuggestions = 3U;
constexpr std::size_t kStreamChunkBytes = std::size_t{256} * 1024U;

[[nodiscard]] std::size_t AsciiPrefixLen(const char* data,
                                         std::size_t len) noexcept {
  std::size_t i = 0U;
#if defined(__SSE2__)
  while (i + 16U <= len) {
    __m128i v;
    std::memcpy(&v, data + i, sizeof(v));
    const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(v));
    if (mask != 0U) {
      return i + static_cast<std::size_t>(std::countr_zero(mask));
    }
    i += 16U;
  }
#endif
  while (i < len && static_cast<unsigned char>(data[i]) < 0x80U) ++i;
  return i;
}

[[nodiscard]] std::uint64_t CountNewlinesFast(const char* data,
                                              std::size_t len) noexcept {
  std::uint64_t count = 0U;
  std::size_t i = 0U;
#if defined(__SSE2__)
  const __m128i lf = _mm_set1_epi8('\n');
  while (i + 16U <= len) {
    __m128i v;
    std::memcpy(&v, data + i, sizeof(v));
    const unsigned mask =
        static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, lf)));
    count += static_cast<std::uint64_t>(std::popcount(mask));
    i += 16U;
  }
#endif
  while (i < len) {
    if (data[i] == '\n') ++count;
    ++i;
  }
  return count;
}

struct TextClass {
  TextEncoding encoding{TextEncoding::kUtf8};
  bool has_bom{false};
};
struct ImageClass {
  ImageMime mime{ImageMime::kPng};
};
struct PdfClass {};
struct BinaryClass {
  std::string detected_kind{};
};
using FileClass = std::variant<TextClass, ImageClass, PdfClass, BinaryClass>;

struct ReadBudget {
  std::uint64_t max_lines{kDefaultLineLimit};
  std::uint64_t max_chars{kDefaultMaxChars};
  std::uint64_t max_est_tokens{(kDefaultMaxChars + 3U) / 4U};
  std::uint64_t per_line_soft_cap{kDefaultPerLineSoftCap};
};

struct PageHasher {
  void Update(std::string_view bytes) noexcept {
    for (const char ch : bytes) UpdateByte(static_cast<std::uint8_t>(ch));
  }
  void Update(std::span<const std::byte> bytes) noexcept {
    for (const std::byte b : bytes) {
      UpdateByte(std::to_integer<std::uint8_t>(b));
    }
  }
  void UpdateByte(std::uint8_t value) noexcept {
    hash ^= value;
    hash *= 1099511628211ULL;
  }
  std::uint64_t Finalize() const noexcept {
    std::uint64_t h = hash;
    h ^= h >> 33U;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33U;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33U;
    return h == 0U ? 1U : h;
  }
  std::uint64_t hash{14695981039346656037ULL};
};

constexpr std::uint8_t ByteAt(std::span<const std::byte> b,
                              std::size_t i) noexcept {
  return std::to_integer<std::uint8_t>(b[i]);
}
constexpr std::uint16_t ReadU16Le(std::span<const std::byte> b,
                                  std::size_t o) noexcept {
  return static_cast<std::uint16_t>(
      ByteAt(b, o) | (static_cast<std::uint16_t>(ByteAt(b, o + 1U)) << 8U));
}
constexpr std::uint16_t ReadU16Be(std::span<const std::byte> b,
                                  std::size_t o) noexcept {
  return static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(ByteAt(b, o)) << 8U) | ByteAt(b, o + 1U));
}
constexpr std::uint32_t ReadU24Le(std::span<const std::byte> b,
                                  std::size_t o) noexcept {
  return static_cast<std::uint32_t>(ByteAt(b, o)) |
         (static_cast<std::uint32_t>(ByteAt(b, o + 1U)) << 8U) |
         (static_cast<std::uint32_t>(ByteAt(b, o + 2U)) << 16U);
}
constexpr std::uint32_t ReadU32Le(std::span<const std::byte> b,
                                  std::size_t o) noexcept {
  return static_cast<std::uint32_t>(ByteAt(b, o)) |
         (static_cast<std::uint32_t>(ByteAt(b, o + 1U)) << 8U) |
         (static_cast<std::uint32_t>(ByteAt(b, o + 2U)) << 16U) |
         (static_cast<std::uint32_t>(ByteAt(b, o + 3U)) << 24U);
}
constexpr std::uint32_t ReadU32Be(std::span<const std::byte> b,
                                  std::size_t o) noexcept {
  return (static_cast<std::uint32_t>(ByteAt(b, o)) << 24U) |
         (static_cast<std::uint32_t>(ByteAt(b, o + 1U)) << 16U) |
         (static_cast<std::uint32_t>(ByteAt(b, o + 2U)) << 8U) |
         static_cast<std::uint32_t>(ByteAt(b, o + 3U));
}

bool StartsWithBytes(std::span<const std::byte> bytes, std::size_t off,
                     std::string_view pat) noexcept {
  return bytes.size() >= off && bytes.size() - off >= pat.size() &&
         std::memcmp(bytes.data() + off, pat.data(), pat.size()) == 0;
}

// --- Streaming UTF-8 / UTF-16 Decoder ---

void AppendReplacement(DecodeState& st, std::string& out) {
  st.started = true;
  st.lossy = true;
  out.append(pike::utf8::kReplacement);
}

void ResetUtf8Carry(DecodeState& st) noexcept {
  st.utf8_len = 0U;
  st.utf8_expected = 0U;
  st.utf8_lower = 0x80U;
  st.utf8_upper = 0xBFU;
}

void DecodeUtf8Chunk(std::span<const std::byte> input, bool is_eof,
                     DecodeState& st, std::string& out) {
  out.reserve(input.size() + 4U);
  for (std::size_t i = 0U; i < input.size();) {
    const std::uint8_t b = ByteAt(input, i);
    if (st.utf8_expected == 0U) {
      if (b < 0x80U) {
        const std::size_t run = AsciiPrefixLen(
            reinterpret_cast<const char*>(input.data() + i), input.size() - i);
        st.started = true;
        out.append(reinterpret_cast<const char*>(input.data() + i), run);
        i += run;
        continue;
      }
      ++i;
      if (b >= 0xC2U && b <= 0xDFU) {
        st.utf8_buf[0] = b;
        st.utf8_len = 1U;
        st.utf8_expected = 2U;
        st.utf8_lower = 0x80U;
        st.utf8_upper = 0xBFU;
      } else if (b >= 0xE0U && b <= 0xEFU) {
        st.utf8_buf[0] = b;
        st.utf8_len = 1U;
        st.utf8_expected = 3U;
        st.utf8_lower = (b == 0xE0U) ? 0xA0U : 0x80U;
        st.utf8_upper = (b == 0xEDU) ? 0x9FU : 0xBFU;
      } else if (b >= 0xF0U && b <= 0xF4U) {
        st.utf8_buf[0] = b;
        st.utf8_len = 1U;
        st.utf8_expected = 4U;
        st.utf8_lower = (b == 0xF0U) ? 0x90U : 0x80U;
        st.utf8_upper = (b == 0xF4U) ? 0x8FU : 0xBFU;
      } else {
        AppendReplacement(st, out);
      }
      continue;
    }
    if (b >= st.utf8_lower && b <= st.utf8_upper) {
      st.utf8_buf[st.utf8_len++] = b;
      st.utf8_lower = 0x80U;
      st.utf8_upper = 0xBFU;
      if (st.utf8_len == st.utf8_expected) {
        const bool is_bom = !st.started && st.strip_leading_bom &&
                            st.utf8_len == 3U && st.utf8_buf[0] == 0xEFU &&
                            st.utf8_buf[1] == 0xBBU && st.utf8_buf[2] == 0xBFU;
        st.started = true;
        if (!is_bom) {
          out.append(reinterpret_cast<const char*>(st.utf8_buf.data()),
                     st.utf8_len);
        }
        ResetUtf8Carry(st);
      }
      ++i;
    } else {
      AppendReplacement(st, out);
      ResetUtf8Carry(st);
    }
  }
  if (is_eof && st.utf8_expected > 0U) {
    AppendReplacement(st, out);
    ResetUtf8Carry(st);
  }
}

void ProcessUtf16Unit(std::uint16_t cu, DecodeState& st, std::string& out) {
  if (st.utf16_pending_high != 0U) {
    const std::uint16_t hi = std::exchange(st.utf16_pending_high, 0U);
    if (cu >= 0xDC00U && cu <= 0xDFFFU) {
      st.started = true;
      pike::utf8::AppendCodepoint(
          out, 0x10000U + ((static_cast<char32_t>(hi - 0xD800U) << 10U) |
                           static_cast<char32_t>(cu - 0xDC00U)));
      return;
    }
    AppendReplacement(st, out);
  }
  if (cu >= 0xD800U && cu <= 0xDBFFU) {
    st.utf16_pending_high = cu;
    return;
  }
  if (cu >= 0xDC00U && cu <= 0xDFFFU) {
    AppendReplacement(st, out);
    return;
  }
  const bool is_bom = !st.started && st.strip_leading_bom && cu == 0xFEFFU;
  st.started = true;
  if (!is_bom) pike::utf8::AppendCodepoint(out, static_cast<char32_t>(cu));
}

constexpr std::uint16_t CombineUtf16(std::uint8_t a, std::uint8_t b,
                                     bool be) noexcept {
  return be ? static_cast<std::uint16_t>((static_cast<std::uint16_t>(a) << 8U) |
                                         b)
            : static_cast<std::uint16_t>(a |
                                         (static_cast<std::uint16_t>(b) << 8U));
}

CodepointSlice SliceUtf8(std::string_view text, std::uint64_t max_cps,
                         std::uint64_t max_q) noexcept {
  std::size_t i = 0U;
  std::uint64_t count = 0U, quarters = 0U;
  while (i < text.size() && count < max_cps && quarters < max_q) {
    if (static_cast<unsigned char>(text[i]) < 0x80U) {
      const auto limit = static_cast<std::size_t>(std::min<std::uint64_t>(
          {text.size() - i, max_cps - count, max_q - quarters}));
      const std::size_t run = AsciiPrefixLen(text.data() + i, limit);
      i += run;
      count += run;
      quarters += run;
      continue;
    }
    std::size_t next = i;
    char32_t cp = 0xFFFDU;
    if (!pike::utf8::DecodeNext(text, next, cp)) {
      next = i + 1U;
      cp = 0xFFFDU;
    }
    const std::uint64_t q = TokenQuarters(cp);
    if (quarters + q > max_q) break;
    i = next;
    ++count;
    quarters += q;
  }
  return CodepointSlice{
      .byte_len = i, .codepoints = count, .token_quarters = quarters};
}

// --- OS File & Directory Acquisition ---

struct DirCloser {
  void operator()(DIR* d) const noexcept {
    if (d != nullptr) (void)::closedir(d);
  }
};
using UniqueDir = std::unique_ptr<DIR, DirCloser>;

struct DirectoryEntry {
  std::string name{};
  FileKind kind{FileKind::kUnknown};
};

FileKind ClassifyMode(mode_t mode) noexcept {
  if (S_ISREG(mode)) return FileKind::kRegular;
  if (S_ISDIR(mode)) return FileKind::kDirectory;
  if (S_ISFIFO(mode)) return FileKind::kFifo;
  if (S_ISSOCK(mode)) return FileKind::kSocket;
  if (S_ISCHR(mode)) return FileKind::kCharDevice;
  if (S_ISBLK(mode)) return FileKind::kBlockDevice;
  return FileKind::kUnknown;
}

FileIdentity IdentityFromStat(const struct stat& st) noexcept {
  return FileIdentity{
      .dev = static_cast<std::uint64_t>(st.st_dev),
      .ino = static_cast<std::uint64_t>(st.st_ino),
      .size = st.st_size > 0 ? static_cast<std::uint64_t>(st.st_size) : 0U,
      .mtime_ns =
          static_cast<std::int64_t>(st.st_mtim.tv_sec) * kNanosPerSecond +
          static_cast<std::int64_t>(st.st_mtim.tv_nsec),
  };
}

std::string ResolveCanonicalPathFromFd(int fd, const std::string& fallback) {
  std::array<char, PATH_MAX> buf{};
  const std::string proc = "/proc/self/fd/" + std::to_string(fd);
  if (const ssize_t n = ::readlink(proc.c_str(), buf.data(), buf.size() - 1U);
      n > 0 && buf[0] == '/') {
    return std::string{buf.data(), static_cast<std::size_t>(n)};
  }
  if (::realpath(fallback.c_str(), buf.data()) != nullptr) {
    return std::string{buf.data()};
  }
  return fallback;
}

struct OsByteSource {
  std::expected<FileIdentity, ReadError> Stat() const {
    if (!fd) return std::unexpected(IoError{.err_no = EBADF});
    struct stat st{};
    if (::fstat(fd.Get(), &st) != 0) {
      return std::unexpected(IoError{.err_no = errno});
    }
    return IdentityFromStat(st);
  }

  std::expected<std::size_t, ReadError> ReadAt(std::uint64_t offset,
                                               std::span<std::byte> buf) const {
    if (!fd) return std::unexpected(IoError{.err_no = EBADF});
    if (buf.empty()) return std::size_t{0};
    if (offset >
        static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
      return std::unexpected(IoError{.err_no = EINVAL});
    }
    for (;;) {
      const ssize_t n =
          ::pread(fd.Get(), buf.data(), buf.size(), static_cast<off_t>(offset));
      if (n >= 0) return static_cast<std::size_t>(n);
      if (errno != EINTR) return std::unexpected(IoError{.err_no = errno});
    }
  }

  std::expected<std::size_t, ReadError> ReadFullChunk(
      std::uint64_t offset, std::span<std::byte> buf,
      const StopCheck& stop) const {
    std::size_t filled = 0U;
    while (filled < buf.size()) {
      if (IsStopped(stop)) return std::unexpected(Cancelled{});
      auto n = ReadAt(offset + filled, buf.subspan(filled));
      if (!n.has_value()) return std::unexpected(std::move(n.error()));
      if (*n == 0U) break;
      filled += *n;
    }
    return filled;
  }

  pike::UniqueFd fd{};
  FileIdentity initial_identity{};
  std::string canonical_path{};
};

bool DirEntryLess(const DirectoryEntry& a, const DirectoryEntry& b) noexcept {
  const bool a_dir = (a.kind == FileKind::kDirectory);
  const bool b_dir = (b.kind == FileKind::kDirectory);
  if (a_dir != b_dir) return a_dir;
  const std::size_t n = std::min(a.name.size(), b.name.size());
  for (std::size_t i = 0U; i < n; ++i) {
    const char lc = pike::ToLowerAsciiChar(a.name[i]);
    const char rc = pike::ToLowerAsciiChar(b.name[i]);
    if (lc != rc) return lc < rc;
  }
  return a.name.size() != b.name.size() ? a.name.size() < b.name.size()
                                        : a.name < b.name;
}

struct OsDirectorySource {
  std::expected<std::vector<DirectoryEntry>, ReadError> ListEntries(
      const StopCheck& stop, std::size_t max_entries = 0U,
      bool sort_entries = true) const {
    if (!fd) return std::unexpected(IoError{.err_no = EBADF});
    if (IsStopped(stop)) return std::unexpected(Cancelled{});
    const int raw_dup = ::fcntl(fd.Get(), F_DUPFD_CLOEXEC, 0);
    if (raw_dup < 0) return std::unexpected(IoError{.err_no = errno});
    pike::UniqueFd dup_fd{raw_dup};
    if (::lseek(dup_fd.Get(), 0, SEEK_SET) < 0 && errno != ESPIPE) {
      return std::unexpected(IoError{.err_no = errno});
    }
    UniqueDir dir{::fdopendir(dup_fd.Get())};
    if (!dir) return std::unexpected(IoError{.err_no = errno});
    (void)dup_fd.Release();

    std::vector<DirectoryEntry> entries;
    std::size_t seen = 0U;
    for (;;) {
      if ((seen & 255U) == 0U && IsStopped(stop)) {
        return std::unexpected(Cancelled{});
      }
      if (max_entries > 0U && entries.size() >= max_entries) break;
      errno = 0;
      const struct dirent* ent = ::readdir(dir.get());
      if (ent == nullptr) {
        if (errno != 0) return std::unexpected(IoError{.err_no = errno});
        break;
      }
      ++seen;
      const std::string_view name{ent->d_name};
      if (name == "." || name == "..") continue;
      FileKind kind = FileKind::kUnknown;
      if (ent->d_type == DT_REG)
        kind = FileKind::kRegular;
      else if (ent->d_type == DT_DIR)
        kind = FileKind::kDirectory;
      else if (ent->d_type == DT_FIFO)
        kind = FileKind::kFifo;
      else if (ent->d_type == DT_SOCK)
        kind = FileKind::kSocket;
      else if (ent->d_type == DT_CHR)
        kind = FileKind::kCharDevice;
      else if (ent->d_type == DT_BLK)
        kind = FileKind::kBlockDevice;
      else {
        struct stat st{};
        if (::fstatat(fd.Get(), ent->d_name, &st, 0) == 0) {
          kind = ClassifyMode(st.st_mode);
        }
      }
      entries.push_back(DirectoryEntry{std::string{name}, kind});
    }
    if (sort_entries) std::sort(entries.begin(), entries.end(), DirEntryLess);
    return entries;
  }

  pike::UniqueFd fd{};
  FileIdentity initial_identity{};
  std::string canonical_path{};
};

using AcquiredTarget = std::variant<OsByteSource, OsDirectorySource>;

std::expected<AcquiredTarget, ReadError> AcquireTarget(std::string_view path) {
  if (path.empty()) {
    return std::unexpected(
        InvalidArgument{.detail = "path must be a non-empty string"});
  }
  if (path.find('\0') != std::string_view::npos) {
    return std::unexpected(
        InvalidArgument{.detail = "path must not contain NUL bytes"});
  }
  const std::string path_str{path};
  int raw_fd = -1;
  for (;;) {
    raw_fd =
        ::open(path_str.c_str(), O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (raw_fd >= 0) break;
    if (errno == EINTR) continue;
    const int saved = errno;
    if (saved == ENOENT || saved == ENOTDIR) return std::unexpected(NotFound{});
    if (saved == EACCES || saved == EPERM) {
      return std::unexpected(PermissionDenied{});
    }
    if (saved == ENXIO || saved == EOPNOTSUPP) {
      struct stat st{};
      if (::stat(path_str.c_str(), &st) == 0) {
        const FileKind k = ClassifyMode(st.st_mode);
        if (k != FileKind::kRegular && k != FileKind::kDirectory) {
          return std::unexpected(UnsupportedFileKind{.kind = k});
        }
      }
    }
    return std::unexpected(IoError{.err_no = saved});
  }
  pike::UniqueFd fd{raw_fd};
  struct stat st{};
  if (::fstat(fd.Get(), &st) != 0) {
    return std::unexpected(IoError{.err_no = errno});
  }
  const FileKind kind = ClassifyMode(st.st_mode);
  if (kind == FileKind::kRegular) {
    std::string canon = ResolveCanonicalPathFromFd(fd.Get(), path_str);
    return AcquiredTarget{
        OsByteSource{std::move(fd), IdentityFromStat(st), std::move(canon)}};
  }
  if (kind == FileKind::kDirectory) {
    std::string canon = ResolveCanonicalPathFromFd(fd.Get(), path_str);
    return AcquiredTarget{OsDirectorySource{std::move(fd), IdentityFromStat(st),
                                            std::move(canon)}};
  }
  return std::unexpected(UnsupportedFileKind{.kind = kind});
}

// --- Not-Found Sibling Path Recovery ---

std::pair<std::string_view, std::string_view> SplitParentAndBase(
    std::string_view path) noexcept {
  while (path.size() > 1U && path.ends_with('/')) path.remove_suffix(1U);
  const std::size_t slash = path.find_last_of('/');
  if (slash == std::string_view::npos) return {".", path};
  if (slash == 0U) return {"/", path.substr(1U)};
  return {path.substr(0U, slash), path.substr(slash + 1U)};
}

std::string JoinDirAndName(std::string_view dir, std::string_view name) {
  if (dir.empty() || dir == ".") return std::string{name};
  if (dir == "/") return "/" + std::string{name};
  std::string out{dir};
  if (out.back() != '/') out.push_back('/');
  out.append(name);
  return out;
}

std::string_view StemOf(std::string_view name) noexcept {
  const std::size_t dot = name.find_last_of('.');
  return (dot == std::string_view::npos || dot == 0U) ? name
                                                      : name.substr(0U, dot);
}

std::size_t EditDistance(std::string_view a, std::string_view b) {
  std::vector<std::size_t> prev(b.size() + 1U), cur(b.size() + 1U);
  for (std::size_t j = 0U; j <= b.size(); ++j) prev[j] = j;
  for (std::size_t i = 1U; i <= a.size(); ++i) {
    cur[0] = i;
    for (std::size_t j = 1U; j <= b.size(); ++j) {
      cur[j] = std::min({prev[j] + 1U, cur[j - 1U] + 1U,
                         prev[j - 1U] + (a[i - 1U] == b[j - 1U] ? 0U : 1U)});
    }
    std::swap(prev, cur);
  }
  return prev[b.size()];
}

std::string CanonicalizeFilename(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  for (std::size_t i = 0U; i < name.size();) {
    const std::size_t start = i;
    char32_t cp = 0U;
    if (!pike::utf8::DecodeNext(name, i, cp)) {
      out.push_back(name[i++]);
      continue;
    }
    if (cp == 0x00A0U || cp == 0x202FU || cp == 0x3000U ||
        (cp >= 0x2000U && cp <= 0x200AU)) {
      out.push_back(' ');
    } else if (cp >= 0x2018U && cp <= 0x201BU) {
      out.push_back('\'');
    } else if (cp >= 0x201CU && cp <= 0x201FU) {
      out.push_back('"');
    } else if ((cp >= 0x2010U && cp <= 0x2015U) || cp == 0x2212U) {
      out.push_back('-');
    } else {
      out.append(name.substr(start, i - start));
    }
  }
  return out;
}

struct NotFoundRecovery {
  std::optional<std::pair<std::string, std::string>> recovered{};
  std::string detail{};
};

std::expected<NotFoundRecovery, ReadError> RecoverNotFoundInParent(
    std::string_view resolved, std::string_view display,
    const StopCheck& stop) {
  if (IsStopped(stop)) return std::unexpected(Cancelled{});
  const auto [res_dir, res_base] = SplitParentAndBase(resolved);
  if (res_base.empty() || res_base == "." || res_base == "..") {
    return NotFoundRecovery{};
  }
  auto target = AcquireTarget(res_dir);
  if (!target.has_value()) return NotFoundRecovery{};
  const auto* dir = std::get_if<OsDirectorySource>(&(*target));
  if (dir == nullptr) return NotFoundRecovery{};
  auto listed = dir->ListEntries(stop, kMaxRecoveryScanEntries, false);
  if (!listed.has_value()) {
    return std::holds_alternative<Cancelled>(listed.error())
               ? std::expected<NotFoundRecovery, ReadError>{std::unexpected(
                     Cancelled{})}
               : std::expected<NotFoundRecovery, ReadError>{NotFoundRecovery{}};
  }
  const auto [disp_dir, disp_base] = SplitParentAndBase(display);
  (void)disp_base;

  const std::string target_canon = CanonicalizeFilename(res_base);
  std::optional<std::string> unique_match;
  bool ambiguous = false;
  for (const DirectoryEntry& e : *listed) {
    if (e.kind == FileKind::kRegular && !e.name.empty() && e.name != res_base &&
        CanonicalizeFilename(e.name) == target_canon) {
      if (unique_match.has_value()) {
        ambiguous = true;
        break;
      }
      unique_match = e.name;
    }
  }
  if (!ambiguous && unique_match.has_value()) {
    return NotFoundRecovery{
        .recovered =
            std::pair{JoinDirAndName(res_dir, *unique_match),
                      SanitizeUtf8(JoinDirAndName(disp_dir, *unique_match))},
    };
  }

  const std::string req_lower = pike::ToLowerAscii(res_base);
  const std::string req_canon = CanonicalizeFilename(req_lower);
  const std::string_view wanted_stem = StemOf(req_lower);
  const std::size_t max_typos =
      wanted_stem.size() < 3U ? 0U : (wanted_stem.size() < 5U ? 1U : 2U);

  struct Ranked {
    std::string entry{};
    int rank{0};
    std::size_t dist{0};
  };
  std::vector<Ranked> scored;
  for (const DirectoryEntry& e : *listed) {
    if (e.name == res_base) continue;
    const std::string cand = pike::ToLowerAscii(e.name);
    const std::string_view cstem = StemOf(cand);
    int rank = 0;
    if (cand == req_lower || CanonicalizeFilename(cand) == req_canon) {
      rank = 1;
    } else if (cstem == wanted_stem) {
      rank = 2;
    } else if (std::min(cstem.size(), wanted_stem.size()) >= 3U &&
               (cand.find(req_lower) != std::string::npos ||
                req_lower.find(cand) != std::string::npos ||
                cstem.find(wanted_stem) != std::string::npos ||
                wanted_stem.find(cstem) != std::string::npos)) {
      rank = 3;
    } else if (max_typos > 0U) {
      const std::size_t diff = cstem.size() > wanted_stem.size()
                                   ? (cstem.size() - wanted_stem.size())
                                   : (wanted_stem.size() - cstem.size());
      if (diff <= max_typos && EditDistance(cstem, wanted_stem) <= max_typos) {
        rank = 4;
      }
    }
    if (rank > 0) {
      std::string label = SanitizeUtf8(e.name);
      if (e.kind == FileKind::kDirectory) label.push_back('/');
      scored.push_back(
          Ranked{std::move(label), rank, EditDistance(cand, req_lower)});
    }
  }
  if (scored.empty()) return NotFoundRecovery{};
  std::sort(scored.begin(), scored.end(), [](const Ranked& a, const Ranked& b) {
    return std::tie(a.rank, a.dist, a.entry) <
           std::tie(b.rank, b.dist, b.entry);
  });
  const std::string sanitized_dir = SanitizeUtf8(disp_dir);
  std::string detail = "Did you mean one of these?";
  for (std::size_t i = 0U; i < std::min(scored.size(), kMaxSuggestions); ++i) {
    detail += "\n  " + JoinDirAndName(sanitized_dir, scored[i].entry);
  }
  return NotFoundRecovery{.detail = std::move(detail)};
}

// --- Media Classification & Zero-Codec Image Gate ---

std::optional<ImageMime> DetectImageMagic(
    std::span<const std::byte> b) noexcept {
  if (StartsWithBytes(b, 0U, "\x89PNG\r\n\x1A\n")) return ImageMime::kPng;
  if (StartsWithBytes(b, 0U, "\xFF\xD8\xFF")) return ImageMime::kJpeg;
  if (StartsWithBytes(b, 0U, "GIF87a") || StartsWithBytes(b, 0U, "GIF89a")) {
    return ImageMime::kGif;
  }
  if (b.size() >= 12U && StartsWithBytes(b, 0U, "RIFF") &&
      StartsWithBytes(b, 8U, "WEBP")) {
    return ImageMime::kWebp;
  }
  if (b.size() >= 26U && StartsWithBytes(b, 0U, "BM")) {
    const std::span<const std::uint8_t> raw{
        reinterpret_cast<const std::uint8_t*>(b.data()), b.size()};
    if (const auto mime = pike::DetectSupportedImageMimeType(raw);
        mime.has_value() && *mime == "image/bmp") {
      return ImageMime::kBmp;
    }
  }
  return std::nullopt;
}

std::optional<std::string_view> DetectBinaryMagic(
    std::span<const std::byte> b) noexcept {
  using namespace std::string_view_literals;
  static constexpr std::array<std::pair<std::string_view, std::string_view>, 19>
      kTable{{
          {"\x7F"
           "ELF"sv,
           "elf"sv},
          {"PK\x03\x04"sv, "zip"sv},
          {"PK\x05\x06"sv, "zip"sv},
          {"PK\x07\x08"sv, "zip"sv},
          {"\x1F\x8B"sv, "gzip"sv},
          {"\x28\xB5\x2F\xFD"sv, "zstd"sv},
          {"\xFD"
           "7zXZ\x00"sv,
           "xz"sv},
          {"SQLite format 3\x00"sv, "sqlite"sv},
          {"\xFE\xED\xFA\xCE"sv, "macho"sv},
          {"\xCE\xFA\xED\xFE"sv, "macho"sv},
          {"\xFE\xED\xFA\xCF"sv, "macho"sv},
          {"\xCF\xFA\xED\xFE"sv, "macho"sv},
          {"\xCA\xFE\xBA\xBF"sv, "macho"sv},
          {"\x00"
           "asm"sv,
           "wasm"sv},
          {"7z\xBC\xAF\x27\x1C"sv, "7z"sv},
          {"\x04\x22\x4D\x18"sv, "lz4"sv},
          {"Rar!\x1A\x07"sv, "rar"sv},
          {"OggS\x00"sv, "ogg"sv},
          {"\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1"sv, "ole"sv},
      }};
  for (const auto& [prefix, kind] : kTable) {
    if (StartsWithBytes(b, 0U, prefix)) return kind;
  }
  if (StartsWithBytes(b, 0U, "\xCA\xFE\xBA\xBE"sv)) {
    const std::uint32_t w = b.size() >= 8U ? ReadU32Be(b, 4U) : 1U;
    return (w >= 1U && w <= 32U) ? "macho"sv : "java_class"sv;
  }
  if (b.size() >= 0x40U && StartsWithBytes(b, 0U, "MZ"sv)) {
    const std::uint32_t pe_off = ReadU32Le(b, 0x3CU);
    if (pe_off <= b.size() - 4U && StartsWithBytes(b, pe_off, "PE\x00\x00"sv)) {
      return "pe"sv;
    }
  }
  if (b.size() >= 10U && StartsWithBytes(b, 0U, "BZh"sv) &&
      ByteAt(b, 3U) >= '1' && ByteAt(b, 3U) <= '9' &&
      StartsWithBytes(b, 4U, "\x31\x41\x59\x26\x53\x59"sv)) {
    return "bzip2"sv;
  }
  if (b.size() >= 263U && StartsWithBytes(b, 257U, "ustar"sv) &&
      (ByteAt(b, 262U) == 0x00U || ByteAt(b, 262U) == ' ')) {
    return "tar"sv;
  }
  return std::nullopt;
}

constexpr bool IsC0Control(std::uint8_t c) noexcept {
  return (c >= 0x01U && c <= 0x08U) || (c >= 0x0EU && c <= 0x1FU);
}
constexpr bool IsAsciiText(std::uint8_t c) noexcept {
  return (c >= 0x20U && c <= 0x7EU) || (c >= 0x09U && c <= 0x0DU);
}

bool ValidateUtf16BomBody(std::span<const std::byte> body, bool be) noexcept {
  const std::size_t units = body.size() / 2U;
  std::size_t ctrl = 0U;
  for (std::size_t i = 0U; i < units; ++i) {
    const std::uint16_t cu =
        be ? ReadU16Be(body, i * 2U) : ReadU16Le(body, i * 2U);
    if (cu == 0U) return false;
    if (cu <= 0x1FU && IsC0Control(static_cast<std::uint8_t>(cu))) ++ctrl;
  }
  return ctrl * 10U <= units;
}

std::optional<TextClass> DetectUtf16(std::span<const std::byte> b,
                                     std::uint64_t file_size) noexcept {
  using namespace std::string_view_literals;
  if (StartsWithBytes(b, 0U, "\xFF\xFE\x00\x00"sv)) return std::nullopt;
  if (StartsWithBytes(b, 0U, "\xFF\xFE"sv)) {
    return ValidateUtf16BomBody(b.subspan(2U), false)
               ? std::optional<TextClass>{{TextEncoding::kUtf16Le, true}}
               : std::nullopt;
  }
  if (StartsWithBytes(b, 0U, "\xFE\xFF"sv)) {
    return ValidateUtf16BomBody(b.subspan(2U), true)
               ? std::optional<TextClass>{{TextEncoding::kUtf16Be, true}}
               : std::nullopt;
  }
  if (file_size < 4U || (file_size & 1U) != 0U || b.size() < 4U ||
      (b.size() & 1U) != 0U) {
    return std::nullopt;
  }
  const std::size_t pairs = b.size() / 2U;
  std::size_t ev_nul = 0, od_nul = 0, le_c = 0, be_c = 0, le_a = 0, be_a = 0;
  for (std::size_t i = 0U; i < pairs; ++i) {
    const std::uint8_t ev = ByteAt(b, i * 2U);
    const std::uint8_t od = ByteAt(b, i * 2U + 1U);
    if (ev == 0U && od == 0U) return std::nullopt;
    if (od == 0U) {
      ++od_nul;
      le_a += IsAsciiText(ev) ? 1U : 0U;
      le_c += IsC0Control(ev) ? 1U : 0U;
    }
    if (ev == 0U) {
      ++ev_nul;
      be_a += IsAsciiText(od) ? 1U : 0U;
      be_c += IsC0Control(od) ? 1U : 0U;
    }
  }
  auto matches = [pairs](std::size_t dom, std::size_t other, std::size_t ctrl,
                         std::size_t ascii) noexcept {
    return dom >= 2U && dom * 10U >= pairs * 3U && other * 4U <= dom &&
           (pairs >= 8U || other == 0U) && ctrl * 10U <= pairs &&
           ascii * 10U >= dom * 8U;
  };
  if (matches(od_nul, ev_nul, le_c, le_a)) {
    return TextClass{TextEncoding::kUtf16Le, false};
  }
  if (matches(ev_nul, od_nul, be_c, be_a)) {
    return TextClass{TextEncoding::kUtf16Be, false};
  }
  return std::nullopt;
}

FileClass ClassifyHeader(std::span<const std::byte> peek_bytes,
                         std::uint64_t file_size) {
  if (peek_bytes.empty()) return TextClass{};
  if (const auto mime = DetectImageMagic(peek_bytes)) {
    return ImageClass{.mime = *mime};
  }
  if (StartsWithBytes(peek_bytes, 0U, "%PDF-")) {
    return PdfClass{};
  }
  if (const auto kind = DetectBinaryMagic(peek_bytes)) {
    return BinaryClass{.detected_kind = std::string{*kind}};
  }
  if (const auto u16 = DetectUtf16(peek_bytes, file_size)) return *u16;
  if (std::memchr(peek_bytes.data(), 0, peek_bytes.size()) != nullptr) {
    return BinaryClass{.detected_kind = "binary"};
  }
  std::size_t ctrl = 0U;
  for (const std::byte b : peek_bytes) {
    ctrl += IsC0Control(std::to_integer<std::uint8_t>(b)) ? 1U : 0U;
  }
  if (ctrl * 10U > peek_bytes.size()) {
    return BinaryClass{.detected_kind = "binary"};
  }
  return TextClass{.encoding = TextEncoding::kUtf8,
                   .has_bom = StartsWithBytes(peek_bytes, 0U, "\xEF\xBB\xBF")};
}

struct ImageDims {
  std::uint32_t width{0};
  std::uint32_t height{0};
};

constexpr bool IsJpegSof(std::uint8_t m) noexcept {
  return (m >= 0xC0U && m <= 0xC3U) || (m >= 0xC5U && m <= 0xC7U) ||
         (m >= 0xC9U && m <= 0xCBU) || (m >= 0xCDU && m <= 0xCFU);
}

std::optional<ImageDims> ParseWebpFirstChunk(std::span<const std::byte> b,
                                             std::uint32_t sz) noexcept {
  if (StartsWithBytes(b, 12U, "VP8X")) {
    if (sz < 10U || b.size() < 30U) return std::nullopt;
    return ImageDims{1U + ReadU24Le(b, 24U), 1U + ReadU24Le(b, 27U)};
  }
  if (StartsWithBytes(b, 12U, "VP8L")) {
    if (sz < 5U || b.size() < 25U || ByteAt(b, 20U) != 0x2FU) {
      return std::nullopt;
    }
    const std::uint32_t bits = ReadU32Le(b, 21U);
    return ImageDims{(bits & 0x3FFFU) + 1U, ((bits >> 14U) & 0x3FFFU) + 1U};
  }
  if (StartsWithBytes(b, 12U, "VP8 ")) {
    if (sz < 10U || b.size() < 30U || ByteAt(b, 23U) != 0x9DU ||
        ByteAt(b, 24U) != 0x01U || ByteAt(b, 25U) != 0x2AU) {
      return std::nullopt;
    }
    const std::uint32_t w = ReadU16Le(b, 26U) & 0x3FFFU;
    const std::uint32_t h = ReadU16Le(b, 28U) & 0x3FFFU;
    return (w > 0U && h > 0U) ? std::optional<ImageDims>{ImageDims{w, h}}
                              : std::nullopt;
  }
  return std::nullopt;
}

ImageDims BestEffortDims(std::span<const std::byte> b,
                         ImageMime mime) noexcept {
  if (mime == ImageMime::kPng && b.size() >= 24U && ReadU32Be(b, 8U) == 13U &&
      StartsWithBytes(b, 12U, "IHDR")) {
    return ImageDims{ReadU32Be(b, 16U), ReadU32Be(b, 20U)};
  }
  if (mime == ImageMime::kGif && b.size() >= 10U) {
    return ImageDims{ReadU16Le(b, 6U), ReadU16Le(b, 8U)};
  }
  if (mime == ImageMime::kWebp && b.size() >= 20U) {
    return ParseWebpFirstChunk(b, ReadU32Le(b, 16U)).value_or(ImageDims{});
  }
  if (mime == ImageMime::kJpeg && b.size() >= 4U && ByteAt(b, 0U) == 0xFFU &&
      ByteAt(b, 1U) == 0xD8U) {
    for (std::size_t pos = 2U; pos + 4U <= b.size();) {
      while (pos < b.size() && ByteAt(b, pos) != 0xFFU) ++pos;
      while (pos < b.size() && ByteAt(b, pos) == 0xFFU) ++pos;
      if (pos >= b.size()) break;
      const std::uint8_t m = ByteAt(b, pos++);
      if (m == 0xD9U || m == 0xDAU) break;
      if (m == 0x01U || (m >= 0xD0U && m <= 0xD7U)) continue;
      if (pos + 2U > b.size()) break;
      const std::uint16_t len = ReadU16Be(b, pos);
      if (len < 2U || pos + len > b.size()) break;
      if (IsJpegSof(m) && len >= 7U) {
        const std::uint32_t h = ReadU16Be(b, pos + 3U);
        const std::uint32_t w = ReadU16Be(b, pos + 5U);
        return (w > 0U && h > 0U) ? ImageDims{w, h} : ImageDims{};
      }
      pos += len;
    }
  }
  if (mime == ImageMime::kBmp) {
    const std::span<const std::uint8_t> raw{
        reinterpret_cast<const std::uint8_t*>(b.data()), b.size()};
    if (const auto dims = pike::ParseImageDimensions(raw, "image/bmp")) {
      return ImageDims{dims->width, dims->height};
    }
    return {};
  }
  return {};
}

std::expected<ImageDims, MalformedImage> ValidatePng(
    std::span<const std::byte> b) {
  auto fail = [](const char* r) {
    return std::unexpected(MalformedImage{ImageMime::kPng, r});
  };
  if (b.size() < 33U || !StartsWithBytes(b, 0U, "\x89PNG\r\n\x1A\n")) {
    return fail("truncated PNG");
  }
  ImageDims dims{};
  bool saw_ihdr = false, saw_idat = false;
  for (std::size_t off = 8U; off < b.size();) {
    if (b.size() - off < 12U) return fail("truncated PNG chunk header");
    const std::uint32_t len = ReadU32Be(b, off);
    if (len > 0x7FFFFFFFU || len > b.size() - off - 12U) {
      return fail("truncated PNG chunk payload");
    }
    if (!saw_ihdr) {
      if (len != 13U || !StartsWithBytes(b, off + 4U, "IHDR")) {
        return fail("missing or invalid PNG IHDR");
      }
      dims = {ReadU32Be(b, off + 8U), ReadU32Be(b, off + 12U)};
      if (dims.width == 0U || dims.height == 0U || dims.width > 0x7FFFFFFFU ||
          dims.height > 0x7FFFFFFFU) {
        return fail("invalid PNG IHDR dimensions");
      }
      saw_ihdr = true;
    } else if (StartsWithBytes(b, off + 4U, "IDAT")) {
      saw_idat = true;
    } else if (StartsWithBytes(b, off + 4U, "IEND")) {
      if (len != 0U) return fail("non-empty PNG IEND chunk");
      if (!saw_idat) return fail("missing PNG IDAT image data");
      return dims;
    }
    off += 12U + static_cast<std::size_t>(len);
  }
  return fail("missing PNG IEND trailer");
}

bool SkipJpegEntropyScan(std::span<const std::byte> b,
                         std::size_t& pos) noexcept {
  while (pos < b.size()) {
    if (ByteAt(b, pos) != 0xFFU) {
      ++pos;
      continue;
    }
    std::size_t next = pos + 1U;
    while (next < b.size() && ByteAt(b, next) == 0xFFU) ++next;
    if (next >= b.size()) return false;
    const std::uint8_t sm = ByteAt(b, next);
    if (sm == 0x00U || (sm >= 0xD0U && sm <= 0xD7U)) {
      pos = next + 1U;
      continue;
    }
    pos = next - 1U;
    return true;
  }
  return false;
}

std::expected<ImageDims, MalformedImage> ValidateJpeg(
    std::span<const std::byte> b) {
  auto fail = [](const char* r) {
    return std::unexpected(MalformedImage{ImageMime::kJpeg, r});
  };
  if (b.size() < 4U || !StartsWithBytes(b, 0U, "\xFF\xD8\xFF")) {
    return fail("invalid JPEG SOI header");
  }
  ImageDims dims{};
  bool saw_sof = false, saw_sos = false;
  for (std::size_t pos = 2U; pos < b.size();) {
    if (ByteAt(b, pos) != 0xFFU) return fail("expected JPEG marker prefix");
    while (pos < b.size() && ByteAt(b, pos) == 0xFFU) ++pos;
    if (pos >= b.size()) break;
    const std::uint8_t m = ByteAt(b, pos++);
    if (m == 0xD9U) {
      if (!saw_sof) return fail("missing JPEG SOF header");
      if (!saw_sos) return fail("missing JPEG SOS scan data");
      return dims;
    }
    if (m == 0x00U || m == 0xD8U) return fail("unexpected JPEG marker");
    if (m == 0x01U || (m >= 0xD0U && m <= 0xD7U)) continue;
    if (b.size() - pos < 2U) return fail("truncated JPEG segment length");
    const std::uint16_t len = ReadU16Be(b, pos);
    if (len < 2U || len > b.size() - pos) return fail("truncated JPEG segment");
    if (IsJpegSof(m)) {
      if (len < 7U) return fail("truncated JPEG SOF segment");
      const std::uint32_t h = ReadU16Be(b, pos + 3U);
      const std::uint32_t w = ReadU16Be(b, pos + 5U);
      if (w == 0U || h == 0U) return fail("invalid JPEG SOF dimensions");
      if (!saw_sof) {
        dims = {w, h};
        saw_sof = true;
      }
    }
    pos += len;
    if (m == 0xDAU) {
      saw_sos = true;
      if (!SkipJpegEntropyScan(b, pos)) {
        return fail("missing JPEG EOI (FF D9) trailer");
      }
    }
  }
  return fail("missing JPEG EOI (FF D9) trailer");
}

std::expected<ImageDims, MalformedImage> ValidateGif(
    std::span<const std::byte> b) {
  auto fail = [](const char* r) {
    return std::unexpected(MalformedImage{ImageMime::kGif, r});
  };
  if (b.size() < 14U || (!StartsWithBytes(b, 0U, "GIF87a") &&
                         !StartsWithBytes(b, 0U, "GIF89a"))) {
    return fail("truncated GIF");
  }
  const ImageDims dims{ReadU16Le(b, 6U), ReadU16Le(b, 8U)};
  if (dims.width == 0U || dims.height == 0U) {
    return fail("invalid GIF dimensions");
  }
  std::size_t pos = 13U;
  auto skip_ct = [&](std::uint8_t packed) {
    if ((packed & 0x80U) == 0U) return true;
    const std::size_t n = std::size_t{3U} << ((packed & 0x07U) + 1U);
    if (n > b.size() - pos) return false;
    pos += n;
    return true;
  };
  auto skip_sub = [&]() {
    while (pos < b.size()) {
      const std::uint8_t len = ByteAt(b, pos++);
      if (len == 0U) return true;
      if (len > b.size() - pos) return false;
      pos += len;
    }
    return false;
  };
  if (!skip_ct(ByteAt(b, 10U))) return fail("truncated GIF color table");
  while (pos < b.size()) {
    const std::uint8_t intro = ByteAt(b, pos++);
    if (intro == 0x3BU) return dims;
    if (intro == 0x21U) {
      if (pos >= b.size()) return fail("truncated GIF extension");
      ++pos;
      if (!skip_sub()) return fail("truncated GIF extension data");
    } else if (intro == 0x2CU) {
      if (b.size() - pos < 9U) return fail("truncated GIF image descriptor");
      const std::uint8_t lp = ByteAt(b, pos + 8U);
      pos += 9U;
      if (!skip_ct(lp)) return fail("truncated GIF local color table");
      if (pos >= b.size()) return fail("truncated GIF image data");
      ++pos;
      if (!skip_sub()) return fail("truncated GIF image blocks");
    } else {
      return fail("unexpected GIF block introducer");
    }
  }
  return fail("missing GIF trailer (0x3B)");
}

std::expected<ImageDims, MalformedImage> ValidateWebp(
    std::span<const std::byte> b) {
  auto fail = [](const char* r) {
    return std::unexpected(MalformedImage{ImageMime::kWebp, r});
  };
  if (b.size() < 12U || !StartsWithBytes(b, 0U, "RIFF") ||
      !StartsWithBytes(b, 8U, "WEBP")) {
    return fail("truncated WebP");
  }
  const std::uint32_t riff_sz = ReadU32Le(b, 4U);
  if (riff_sz < 4U || static_cast<std::uint64_t>(riff_sz) + 8U != b.size()) {
    return fail("WebP RIFF container length does not match file size");
  }
  std::optional<ImageDims> dims{};
  bool saw_stream = false;
  for (std::size_t pos = 12U; pos < b.size();) {
    if (b.size() - pos < 8U) return fail("truncated WebP chunk header");
    const std::uint32_t csz = ReadU32Le(b, pos + 4U);
    const std::uint64_t padded = static_cast<std::uint64_t>(csz) + (csz & 1U);
    if (padded > b.size() - pos - 8U) {
      return fail("truncated WebP chunk payload");
    }
    if (pos == 12U) {
      dims = ParseWebpFirstChunk(b, csz);
      if (!dims.has_value()) return fail("invalid or unsupported WebP header");
    }
    if (StartsWithBytes(b, pos, "VP8 ") || StartsWithBytes(b, pos, "VP8L") ||
        (pos > 12U && StartsWithBytes(b, pos, "ANMF"))) {
      saw_stream = true;
    }
    pos += 8U + static_cast<std::size_t>(padded);
  }
  if (!dims.has_value() || dims->width == 0U || dims->height == 0U) {
    return fail("missing WebP image chunk");
  }
  if (!saw_stream) {
    return fail("WebP VP8X container missing image bitstream chunk");
  }
  return *dims;
}

std::expected<ImageDims, MalformedImage> ValidateBmp(
    std::span<const std::byte> b) {
  const std::span<const std::uint8_t> raw{
      reinterpret_cast<const std::uint8_t*>(b.data()), b.size()};
  const auto dims = pike::ParseImageDimensions(raw, "image/bmp");
  if (!dims.has_value() || dims->width == 0U || dims->height == 0U) {
    return std::unexpected(
        MalformedImage{ImageMime::kBmp, "invalid or truncated BMP header"});
  }
  if (b.size() >= 34U) {
    const std::uint32_t pixel_off = ReadU32Le(b, 10U);
    const std::uint32_t dib_size = ReadU32Le(b, 14U);
    const std::uint16_t bpp = ReadU16Le(b, 28U);
    const std::uint32_t compression = dib_size >= 40U ? ReadU32Le(b, 30U) : 0U;
    if (compression == 0U && bpp > 0U) {
      const std::uint64_t row_bits =
          static_cast<std::uint64_t>(dims->width) * bpp;
      const std::uint64_t row_stride = ((row_bits + 31U) / 32U) * 4U;
      const std::uint64_t needed =
          static_cast<std::uint64_t>(pixel_off) +
          row_stride * static_cast<std::uint64_t>(dims->height);
      if (needed > b.size()) {
        return std::unexpected(
            MalformedImage{ImageMime::kBmp, "truncated BMP pixel data"});
      }
    }
  }
  return ImageDims{dims->width, dims->height};
}

std::string BuildResizeHint(std::string_view display_path, ImageMime mime) {
  static constexpr std::array<std::string_view, 5> kExt = {"png", "jpg", "gif",
                                                           "webp", "bmp"};
  auto sq = [](std::string_view v) {
    std::string out{"'"};
    for (const char c : v) {
      if (c == '\'')
        out += "'\\''";
      else
        out.push_back(c);
    }
    return out + "'";
  };
  const std::string_view in = display_path.empty() ? "image" : display_path;
  const std::string qi = sq(in);
  const std::string qo =
      sq(pike::StrCat({in, "-resized.", kExt[static_cast<std::size_t>(mime)]}));
  return pike::StrCat(
      {"resize to <=8000px and <=3.75 MiB before re-reading, e.g.: magick ", qi,
       " -resize '2000x2000>' ", qo, " (or ffmpeg -i ", qi,
       " -vf \"scale='min(2000,iw)':'min(2000,ih)':",
       "force_original_aspect_ratio=decrease\" ", qo, ")"});
}

ImageMime ParseImageMimeName(std::string_view mime_name,
                             ImageMime fallback) noexcept {
  if (mime_name == "image/png") return ImageMime::kPng;
  if (mime_name == "image/jpeg") return ImageMime::kJpeg;
  if (mime_name == "image/gif") return ImageMime::kGif;
  if (mime_name == "image/webp") return ImageMime::kWebp;
  if (mime_name == "image/bmp") return ImageMime::kBmp;
  return fallback;
}

std::expected<std::vector<std::byte>, ReadError> ReadAllBytes(
    const OsByteSource& source, std::vector<std::byte> prefix,
    std::uint64_t expected_size, std::uint64_t max_bytes,
    const StopCheck& stop) {
  if (expected_size > prefix.size()) {
    prefix.reserve(static_cast<std::size_t>(
        std::min<std::uint64_t>(expected_size, max_bytes)));
  }
  std::vector<std::byte> chunk(kPeekChunkBytes);
  std::uint64_t offset = prefix.size();
  for (;;) {
    if (IsStopped(stop)) return std::unexpected(Cancelled{});
    auto n = source.ReadAt(offset, chunk);
    if (!n.has_value()) return std::unexpected(std::move(n.error()));
    if (*n == 0U) break;
    if (prefix.size() + *n > max_bytes) {
      prefix.insert(
          prefix.end(), chunk.begin(),
          chunk.begin() + static_cast<std::ptrdiff_t>(
                              max_bytes >= prefix.size()
                                  ? std::min<std::size_t>(
                                        *n, static_cast<std::size_t>(
                                                max_bytes - prefix.size()))
                                  : 0U));
      return prefix;
    }
    prefix.insert(prefix.end(), chunk.begin(),
                  chunk.begin() + static_cast<std::ptrdiff_t>(*n));
    offset += *n;
  }
  return prefix;
}

std::expected<ReadOutcome, ReadError> ProjectImage(
    const OsByteSource& source, std::span<const std::byte> peek_bytes,
    ImageMime initial_mime, std::string_view display_path,
    const ReadCapabilities& capabilities, const StopCheck& stop) {
  const std::uint64_t raw_read_cap =
      capabilities.auto_resize_images ? kMaxRawImageReadBytes : kMaxImageBytes;
  if (source.initial_identity.size > raw_read_cap) {
    const ImageDims d = BestEffortDims(peek_bytes, initial_mime);
    return std::unexpected(ImageTooLarge{
        initial_mime, d.width, d.height, source.initial_identity.size,
        BuildResizeHint(display_path, initial_mime)});
  }

  FileIdentity id = source.initial_identity;
  std::vector<std::byte> bytes;
  ImageMime mime = initial_mime;

  for (int attempt = 0; attempt < 2; ++attempt) {
    if (id.size > raw_read_cap) {
      const ImageDims d = BestEffortDims(peek_bytes, mime);
      return std::unexpected(
          ImageTooLarge{mime, d.width, d.height, id.size,
                        BuildResizeHint(display_path, mime)});
    }
    if (attempt == 0 && peek_bytes.size() < kPeekChunkBytes) {
      bytes.assign(peek_bytes.begin(), peek_bytes.end());
    } else {
      std::vector<std::byte> prefix;
      if (attempt == 0) prefix.assign(peek_bytes.begin(), peek_bytes.end());
      auto full = ReadAllBytes(source, std::move(prefix), id.size,
                               raw_read_cap + 1U, stop);
      if (!full.has_value()) return std::unexpected(std::move(full.error()));
      bytes = std::move(*full);
    }
    auto post = source.Stat();
    if (!post.has_value()) return std::unexpected(std::move(post.error()));
    if (*post != id) {
      if (attempt == 0) {
        id = *post;
        continue;
      }
      return std::unexpected(ImageMutatedDuringRead{});
    }
    if (attempt > 0) {
      const auto redetected = DetectImageMagic(bytes);
      if (!redetected.has_value()) {
        return std::unexpected(MalformedImage{
            mime, "image header changed to non-image format on retry"});
      }
      mime = *redetected;
    }
    break;
  }

  if (bytes.size() > raw_read_cap) {
    const ImageDims d = BestEffortDims(bytes, mime);
    return std::unexpected(ImageTooLarge{mime, d.width, d.height, bytes.size(),
                                         BuildResizeHint(display_path, mime)});
  }

  auto dims = [&] {
    switch (mime) {
      case ImageMime::kPng:
        return ValidatePng(bytes);
      case ImageMime::kJpeg:
        return ValidateJpeg(bytes);
      case ImageMime::kGif:
        return ValidateGif(bytes);
      case ImageMime::kWebp:
        return ValidateWebp(bytes);
      case ImageMime::kBmp:
        return ValidateBmp(bytes);
    }
    return std::expected<ImageDims, MalformedImage>{
        std::unexpected(MalformedImage{mime, "unsupported image format"})};
  }();
  if (!dims.has_value()) return std::unexpected(std::move(dims.error()));

  std::uint32_t out_width = dims->width;
  std::uint32_t out_height = dims->height;
  const std::uint32_t orig_width = dims->width;
  const std::uint32_t orig_height = dims->height;
  bool was_resized = false;

  const std::uint32_t max_dim = capabilities.max_image_dimension > 0U
                                    ? capabilities.max_image_dimension
                                    : kAutoResizeMaxDimension;
  const std::size_t max_b64 = capabilities.max_image_base64_bytes > 0U
                                  ? capabilities.max_image_base64_bytes
                                  : kAutoResizeMaxBase64Bytes;
  const std::size_t est_b64 = ((bytes.size() + 2U) / 3U) * 4U;

  if (mime == ImageMime::kBmp && !capabilities.auto_resize_images) {
    const std::span<const std::uint8_t> raw_span{
        reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};
    auto png = pike::TranscodeImageToPng(raw_span, "image/bmp");
    if (!png.has_value()) {
      return std::unexpected(
          MalformedImage{ImageMime::kBmp, png.error().message});
    }
    mime = ImageMime::kPng;
    bytes.resize(png->size());
    if (!bytes.empty()) {
      std::memcpy(bytes.data(), png->data(), bytes.size());
    }
  } else if ((mime == ImageMime::kBmp) ||
             (capabilities.auto_resize_images &&
              (bytes.size() > kMaxImageBytes || dims->width > max_dim ||
               dims->height > max_dim || est_b64 > max_b64))) {
    const pike::ImageResizeOptions resize_opts{
        .max_width = max_dim,
        .max_height = max_dim,
        .max_base64_bytes = max_b64,
    };
    const std::span<const std::uint8_t> raw_span{
        reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};
    auto resized =
        pike::ResizeImageBytes(raw_span, ImageMimeName(mime), resize_opts);
    if (resized.has_value()) {
      mime = ParseImageMimeName(resized->mime_type, mime);
      bytes.resize(resized->bytes.size());
      if (!bytes.empty()) {
        std::memcpy(bytes.data(), resized->bytes.data(), bytes.size());
      }
      out_width = resized->width;
      out_height = resized->height;
      was_resized = resized->was_resized;
    } else if (mime == ImageMime::kBmp) {
      return std::unexpected(
          MalformedImage{ImageMime::kBmp, resized.error().message});
    }
  }

  if (bytes.size() > kMaxImageBytes || out_width > kMaxImageDimension ||
      out_height > kMaxImageDimension) {
    return std::unexpected(ImageTooLarge{mime, out_width, out_height,
                                         bytes.size(),
                                         BuildResizeHint(display_path, mime)});
  }

  PageHasher hasher;
  hasher.Update(bytes);
  return ReadOutcome{
      .canonical_path = source.canonical_path,
      .file_kind = FileKind::kRegular,
      .identity = id,
      .content =
          ImageProjection{mime, out_width, out_height, orig_width, orig_height,
                          was_resized, hasher.Finalize(), std::move(bytes)},
  };
}

std::expected<ReadOutcome, ReadError> ProjectPdf(
    const OsByteSource& source, std::span<const std::byte> peek_bytes,
    const StopCheck& stop) {
  constexpr std::uint64_t kMaxPdfBytes = pike::kMaxPdfAttachmentBytes;
  if (source.initial_identity.size > kMaxPdfBytes) {
    return std::unexpected(PdfTooLarge{
        .size_bytes = source.initial_identity.size,
        .page_count = std::nullopt,
        .reason = "PDF exceeds 20 MiB limit; extract specific pages with "
                  "bash (e.g. pdftotext or qpdf)",
    });
  }

  FileIdentity id = source.initial_identity;
  std::vector<std::byte> bytes;
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (id.size > kMaxPdfBytes) {
      return std::unexpected(PdfTooLarge{
          .size_bytes = id.size,
          .page_count = std::nullopt,
          .reason = "PDF exceeds 20 MiB limit; extract specific pages with "
                    "bash (e.g. pdftotext or qpdf)",
      });
    }
    if (attempt == 0 && peek_bytes.size() < kPeekChunkBytes) {
      bytes.assign(peek_bytes.begin(), peek_bytes.end());
    } else {
      std::vector<std::byte> prefix;
      if (attempt == 0) prefix.assign(peek_bytes.begin(), peek_bytes.end());
      auto full = ReadAllBytes(source, std::move(prefix), id.size,
                               kMaxPdfBytes + 1U, stop);
      if (!full.has_value()) return std::unexpected(std::move(full.error()));
      bytes = std::move(*full);
    }
    auto post = source.Stat();
    if (!post.has_value()) return std::unexpected(std::move(post.error()));
    if (*post != id) {
      if (attempt == 0) {
        id = *post;
        continue;
      }
      return std::unexpected(ImageMutatedDuringRead{});
    }
    break;
  }

  if (bytes.size() > kMaxPdfBytes) {
    return std::unexpected(PdfTooLarge{
        .size_bytes = bytes.size(),
        .page_count = std::nullopt,
        .reason = "PDF exceeds 20 MiB limit; extract specific pages with "
                  "bash (e.g. pdftotext or qpdf)",
    });
  }

  const std::span<const std::uint8_t> raw_span{
      reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()};
  const std::optional<std::uint32_t> pages =
      pike::EstimatePdfPageCount(raw_span);
  if (pages.has_value() && *pages > pike::kMaxActivePdfPages) {
    return std::unexpected(PdfTooLarge{
        .size_bytes = bytes.size(),
        .page_count = pages,
        .reason = "PDF has " + std::to_string(*pages) +
                  " pages, exceeding the " +
                  std::to_string(pike::kMaxActivePdfPages) +
                  "-page limit; extract specific pages with bash (e.g. "
                  "pdftotext or qpdf)",
    });
  }

  PageHasher hasher;
  hasher.Update(bytes);
  return ReadOutcome{
      .canonical_path = source.canonical_path,
      .file_kind = FileKind::kRegular,
      .identity = id,
      .content = PdfProjection{.page_count = pages,
                               .page_hash = hasher.Finalize(),
                               .bytes = std::move(bytes)},
  };
}

// --- Text Line Counting, Reverse Tail Scan & Projection ---

constexpr std::uint64_t DecimalDigits(std::uint64_t v) noexcept {
  std::uint64_t d = 1U;
  while (v >= 10U) {
    v /= 10U;
    ++d;
  }
  return d;
}

void RecordLineEnding(LineEndings& cur, LineEndings obs) noexcept {
  if (obs == LineEndings::kNone) return;
  cur = (cur == LineEndings::kNone) ? obs
                                    : (cur == obs ? cur : LineEndings::kMixed);
}

struct LineCountCursor {
  std::uint64_t completed{0};
  bool in_line{false};
  bool prev_cr{false};

  void Advance(std::uint16_t u) noexcept {
    if (u == '\r') {
      ++completed;
      in_line = false;
      prev_cr = true;
    } else if (u == '\n') {
      if (prev_cr) {
        prev_cr = false;
      } else {
        ++completed;
        in_line = false;
      }
    } else {
      prev_cr = false;
      in_line = true;
    }
  }

  void ScanUtf8(std::string_view data) noexcept {
    if (data.empty()) return;
    if (!prev_cr && std::memchr(data.data(), '\r', data.size()) == nullptr) {
      std::size_t pos = 0U;
      while (pos < data.size()) {
        const void* nl =
            std::memchr(data.data() + pos, '\n', data.size() - pos);
        if (nl == nullptr) {
          in_line = true;
          return;
        }
        ++completed;
        in_line = false;
        pos = static_cast<std::size_t>(static_cast<const char*>(nl) -
                                       data.data()) +
              1U;
      }
      return;
    }
    for (const char ch : data) Advance(static_cast<unsigned char>(ch));
  }

  void ScanUtf16(std::span<const std::byte> data, bool be, bool& has_pend,
                 std::uint8_t& pend) noexcept {
    std::size_t pos = 0U;
    if (has_pend && !data.empty()) {
      has_pend = false;
      Advance(CombineUtf16(pend, ByteAt(data, 0U), be));
      pos = 1U;
    }
    while (pos + 2U <= data.size()) {
      Advance(CombineUtf16(ByteAt(data, pos), ByteAt(data, pos + 1U), be));
      pos += 2U;
    }
    if (pos < data.size()) {
      has_pend = true;
      pend = ByteAt(data, pos);
    }
  }
  void ScanBytes(std::span<const std::byte> data, DecodeState& dec) noexcept {
    if (dec.encoding == TextEncoding::kUtf8) {
      ScanUtf8({reinterpret_cast<const char*>(data.data()), data.size()});
    } else {
      ScanUtf16(data, dec.encoding == TextEncoding::kUtf16Be,
                dec.utf16_has_pending_byte, dec.utf16_pending_byte);
    }
  }

  std::uint64_t TotalWithPending(const DecodeState& dec) const noexcept {
    const bool has_tail =
        in_line ||
        (dec.encoding != TextEncoding::kUtf8 &&
         (dec.utf16_has_pending_byte || dec.utf16_pending_high != 0U));
    return completed + (has_tail ? 1U : 0U);
  }
};

std::expected<std::uint64_t, ReadError> CountRemainingLines(
    const OsByteSource& source, std::uint64_t file_offset,
    std::string_view unread_decoded, LineCountCursor cur, DecodeState dec,
    const StopCheck& stop) {
  cur.ScanUtf8(unread_decoded);
  std::vector<std::byte> buf(kPeekChunkBytes);
  std::uint64_t off = file_offset;
  for (;;) {
    if (IsStopped(stop)) return std::unexpected(Cancelled{});
    auto n = source.ReadAt(off, buf);
    if (!n.has_value()) return std::unexpected(std::move(n.error()));
    if (*n == 0U) break;
    off += *n;
    cur.ScanBytes({buf.data(), *n}, dec);
  }
  return cur.TotalWithPending(dec);
}

std::expected<std::uint64_t, ReadError> CountTotalLines(
    const OsByteSource& source, std::span<const std::byte> peek,
    const TextClass& tc, const StopCheck& stop) {
  DecodeState dec{.encoding = tc.encoding, .strip_leading_bom = true};
  LineCountCursor cur{};
  const std::size_t bom =
      tc.has_bom ? (tc.encoding == TextEncoding::kUtf8 ? 3U : 2U) : 0U;
  if (peek.size() > bom) cur.ScanBytes(peek.subspan(bom), dec);
  if (peek.size() < kPeekChunkBytes) return cur.TotalWithPending(dec);
  return CountRemainingLines(source, peek.size(), {}, cur, dec, stop);
}

std::expected<std::uint64_t, ReadError> HashWholeFile(
    const OsByteSource& source, const StopCheck& stop) {
  PageHasher hasher;
  std::vector<std::byte> buffer(kPeekChunkBytes);
  std::uint64_t offset = 0;
  const std::uint64_t size = source.initial_identity.size;
  while (offset < size) {
    if (IsStopped(stop)) return std::unexpected(Cancelled{});
    const std::size_t want = static_cast<std::size_t>(
        std::min<std::uint64_t>(buffer.size(), size - offset));
    std::span<std::byte> chunk{buffer.data(), want};
    auto n = source.ReadFullChunk(offset, chunk, stop);
    if (!n.has_value()) return std::unexpected(std::move(n.error()));
    if (*n == 0) break;
    hasher.Update({buffer.data(), *n});
    offset += *n;
  }
  return hasher.Finalize();
}

std::uint16_t ReadUnit(std::span<const std::byte> b, std::size_t pos,
                       TextEncoding enc) noexcept {
  if (enc == TextEncoding::kUtf8) return ByteAt(b, pos);
  return enc == TextEncoding::kUtf16Be ? ReadU16Be(b, pos) : ReadU16Le(b, pos);
}

struct ReverseTailWindow {
  std::uint64_t start_offset{0};
  std::uint64_t line_count{0};
  std::uint64_t reverse_bytes_scanned{0};
  std::vector<std::byte> single_chunk_cache{};
  std::uint64_t single_chunk_offset{0};
};

std::expected<ReverseTailWindow, ReadError> LocateLargeFileTail(
    const OsByteSource& source, std::uint64_t file_size, const TextClass& tc,
    std::uint64_t tail_count, const StopCheck& stop) {
  const std::size_t unit = (tc.encoding == TextEncoding::kUtf8) ? 1U : 2U;
  std::uint64_t min_off = file_size > kMaxReverseScanBytes
                              ? (file_size - kMaxReverseScanBytes)
                              : 0U;
  if (unit == 2U && (min_off & 1U) != 0U) ++min_off;
  const bool trailing_odd = (unit == 2U) && ((file_size & 1U) != 0U);
  std::uint64_t cursor = trailing_odd ? (file_size - 1U) : file_size;

  std::vector<std::byte> buf(kPeekChunkBytes);
  std::size_t last_len = 0U;
  std::uint64_t chunks = 0U, lines_found = 0U;
  std::optional<std::uint64_t> first_nl_after{};
  bool next_starts_lf = false, at_eof = true;

  while (cursor > min_off) {
    const std::uint64_t step =
        std::min<std::uint64_t>(kPeekChunkBytes, cursor - min_off);
    const std::uint64_t len = (unit == 2U) ? (step & ~std::uint64_t{1}) : step;
    if (len == 0U) break;
    const std::uint64_t start = cursor - len;
    auto n = source.ReadFullChunk(start, {buf.data(), len}, stop);
    if (!n.has_value()) return std::unexpected(std::move(n.error()));
    if (*n == 0U) break;
    ++chunks;
    last_len = *n;

    const std::span<const std::byte> chunk{buf.data(), *n};
    std::size_t idx = chunk.size() - (chunk.size() % unit);
    if (idx > 0U && at_eof) {
      at_eof = false;
      if (!trailing_odd) {
        const std::uint16_t last = ReadUnit(chunk, idx - unit, tc.encoding);
        if (last == '\n') {
          idx -= unit;
          if (idx >= unit && ReadUnit(chunk, idx - unit, tc.encoding) == '\r') {
            idx -= unit;
          }
        } else if (last == '\r') {
          idx -= unit;
        }
      }
    }
    while (idx >= unit) {
      idx -= unit;
      const std::uint16_t u = ReadUnit(chunk, idx, tc.encoding);
      const bool is_nl =
          (u == '\n') ||
          (u == '\r' && !(idx + unit == chunk.size() && next_starts_lf));
      if (!is_nl) continue;
      const std::uint64_t term_end = start + idx + unit;
      if (u == '\n' && idx >= unit &&
          ReadUnit(chunk, idx - unit, tc.encoding) == '\r') {
        idx -= unit;
      }
      ++lines_found;
      first_nl_after = term_end;
      if (lines_found == tail_count) {
        ReverseTailWindow win{term_end, lines_found, file_size - start, {}, 0U};
        if (chunks == 1U && start + *n == file_size) {
          buf.resize(*n);
          win.single_chunk_cache = std::move(buf);
          win.single_chunk_offset = start;
        }
        return win;
      }
    }
    if (chunk.size() >= unit) {
      next_starts_lf = (ReadUnit(chunk, 0U, tc.encoding) == '\n');
    }
    cursor = start;
  }

  const std::uint64_t scanned = file_size - cursor;
  if (cursor == 0U) {
    return ReverseTailWindow{0U, lines_found + 1U, scanned, {}, 0U};
  }
  if (first_nl_after.has_value()) {
    return ReverseTailWindow{*first_nl_after, lines_found, scanned, {}, 0U};
  }
  std::uint64_t start_off = cursor;
  if (tc.encoding == TextEncoding::kUtf8) {
    std::size_t skip = 0U;
    while (skip < 3U && skip < last_len &&
           pike::utf8::IsContinuationByte(ByteAt(buf, skip))) {
      ++skip;
    }
    start_off += skip;
  }
  return ReverseTailWindow{start_off, 1U, scanned, {}, 0U};
}

struct ProjectionState {
  const ReadBudget& budget;
  TextProjection proj{};
  PageHasher hasher{};
  DecodeState decode{};

  std::uint64_t start_line{1};
  std::uint64_t current_line{1};
  std::uint64_t completed_lines{0};
  std::optional<std::int64_t> tail_cursor_start{};
  std::uint64_t column_skip{0};
  std::uint64_t line_column_base{0};
  std::optional<ReadCursor> line_cursor{};
  std::uint64_t used_q{0};
  std::uint64_t max_q{0};
  bool soft_cap_active{false};
  std::string line_buf{};
  std::uint64_t line_cps{0};
  std::uint64_t line_q{0};
  bool line_overflowed{false};
  bool line_soft_truncated{false};
  bool in_line{false};
  bool pending_cr{false};
  bool stop_scanning{false};
  bool need_more_check{false};
  bool stopped_mid_line{false};

  std::int64_t CursorOffset() const noexcept {
    return tail_cursor_start.has_value()
               ? (*tail_cursor_start +
                  static_cast<std::int64_t>(current_line - 1U))
               : static_cast<std::int64_t>(current_line);
  }
  std::uint64_t PrefixChars() const noexcept {
    return proj.line_numbers_omitted ? 0U : (DecimalDigits(current_line) + 1U);
  }
  std::uint64_t PrefixQuarters() const noexcept {
    return proj.line_numbers_omitted ? 0U : (DecimalDigits(current_line) + 2U);
  }

  std::pair<std::uint64_t, std::uint64_t> PayloadRoom() const noexcept {
    const std::uint64_t pc = PrefixChars(), pq = PrefixQuarters();
    if (proj.budget_used.lines == 0U) {
      return {budget.max_chars > pc ? (budget.max_chars - pc) : 1U,
              max_q > pq ? std::max<std::uint64_t>(4U, max_q - pq) : 4U};
    }
    const std::uint64_t uc = proj.budget_used.chars + pc;
    const std::uint64_t uq = used_q + pq;
    return {budget.max_chars > uc ? (budget.max_chars - uc) : 0U,
            max_q > uq ? (max_q - uq) : 0U};
  }

  void AppendSegment(std::string_view seg) {
    if (seg.empty()) return;
    in_line = true;
    if (current_line < start_line || line_overflowed || line_soft_truncated) {
      return;
    }
    std::string_view eff = seg;
    if (column_skip > 0) {
      const CodepointSlice prefix = SliceUtf8(eff, column_skip, UINT64_MAX);
      if (prefix.codepoints < column_skip) {
        column_skip -= prefix.codepoints;
        return;
      }
      eff.remove_prefix(prefix.byte_len);
      column_skip = 0;
      if (eff.empty()) return;
    }
    bool hit_soft = false;
    if (soft_cap_active) {
      const std::uint64_t room = budget.per_line_soft_cap > line_cps
                                     ? (budget.per_line_soft_cap - line_cps)
                                     : 0U;
      const CodepointSlice capped = SliceUtf8(eff, room, UINT64_MAX);
      if (capped.byte_len < eff.size()) {
        eff = eff.substr(0U, capped.byte_len);
        hit_soft = true;
      }
    }
    const auto [ac, aq] = PayloadRoom();
    const CodepointSlice m = MeasureUtf8Segment(eff);
    if (line_cps + m.codepoints <= ac && line_q + m.token_quarters <= aq) {
      line_buf.append(eff);
      line_cps += m.codepoints;
      line_q += m.token_quarters;
      if (hit_soft) line_soft_truncated = true;
      return;
    }
    const CodepointSlice sl =
        SliceUtf8(eff, ac > line_cps ? (ac - line_cps) : 0U,
                  aq > line_q ? (aq - line_q) : 0U);
    line_buf.append(eff.substr(0U, sl.byte_len));
    line_cps += sl.codepoints;
    line_q += sl.token_quarters;
    line_overflowed = true;
  }

  void CommitLine(std::string_view payload, std::uint64_t cps,
                  std::uint64_t quarters, std::uint64_t soft_kept = 0U) {
    const auto off = static_cast<std::uint32_t>(proj.page.arena.size());
    proj.page.arena.append(payload);
    hasher.Update(payload);
    hasher.UpdateByte(0U);
    proj.page.lines.push_back(LineSlice{
        .line_number = proj.line_numbers_omitted
                           ? 0
                           : static_cast<std::int64_t>(current_line),
        .byte_offset = off,
        .byte_len = static_cast<std::uint32_t>(payload.size()),
        .soft_truncated_kept_chars = soft_kept,
    });
    ++proj.budget_used.lines;
    proj.budget_used.chars += PrefixChars() + cps;
    used_q += PrefixQuarters() + quarters;
    proj.budget_used.est_tokens = (used_q + 3U) / 4U;
    line_cursor = ReadCursor{CursorOffset(), line_column_base + cps};
  }

  void HandleOverflow(bool mid_line) {
    proj.has_more = true;
    stop_scanning = true;
    stopped_mid_line = mid_line;
    if (proj.budget_used.lines >= 1U) {
      proj.stop = BudgetExhausted{
          .next = ReadCursor{CursorOffset(), line_column_base + line_cps}};
      return;
    }
    const auto [ac, aq] = PayloadRoom();
    const CodepointSlice sl = SliceUtf8(line_buf, ac, aq);
    CommitLine(std::string_view{line_buf}.substr(0U, sl.byte_len),
               sl.codepoints, sl.token_quarters, sl.codepoints);
    proj.stop = LineTruncated{};
  }

  void ResetLine() noexcept {
    line_buf.clear();
    line_cps = 0U;
    line_q = 0U;
    line_overflowed = false;
    line_soft_truncated = false;
    in_line = false;
    line_column_base = 0;
    column_skip = 0;
  }

  void FlushLine(LineEndings ending) {
    RecordLineEnding(proj.line_endings, ending);
    if (current_line < start_line) {
      ++completed_lines;
      ++current_line;
      in_line = false;
      return;
    }
    const std::uint64_t lq = line_q == 0U ? 1U : line_q;
    if (line_overflowed ||
        proj.budget_used.chars + PrefixChars() + line_cps > budget.max_chars ||
        used_q + PrefixQuarters() + lq > max_q) {
      HandleOverflow(false);
      ++completed_lines;
      ResetLine();
      return;
    }
    const bool soft_truncated = line_soft_truncated;
    CommitLine(line_buf, line_cps, lq, soft_truncated ? line_cps : 0U);
    if (soft_truncated && line_cursor.has_value()) {
      proj.line_truncated_cursor = *line_cursor;
    }
    ResetLine();
    ++completed_lines;
    ++current_line;
    if (proj.budget_used.lines >= budget.max_lines) need_more_check = true;
  }

  std::size_t ProcessChunk(std::string_view chunk) {
    std::size_t pos = 0U;
    if (pending_cr) {
      pending_cr = false;
      if (!chunk.empty() && chunk[0] == '\n') {
        pos = 1U;
        FlushLine(LineEndings::kCrLf);
      } else {
        FlushLine(LineEndings::kCr);
      }
      if (stop_scanning) return pos;
    }
    while (pos < chunk.size() && !stop_scanning) {
      if (need_more_check) {
        proj.has_more = true;
        proj.stop = LineLimitReached{.next = ReadCursor{CursorOffset()}};
        stop_scanning = true;
        return pos;
      }
      const std::size_t sep = chunk.find_first_of("\r\n", pos);
      const std::size_t seg_end =
          (sep == std::string_view::npos) ? chunk.size() : sep;
      AppendSegment(chunk.substr(pos, seg_end - pos));
      if (line_overflowed && current_line >= start_line) {
        HandleOverflow(true);
        return seg_end;
      }
      if (sep == std::string_view::npos) return chunk.size();
      pos = sep + 1U;
      if (chunk[sep] == '\n') {
        FlushLine(LineEndings::kLf);
      } else if (pos < chunk.size()) {
        if (chunk[pos] == '\n') {
          ++pos;
          FlushLine(LineEndings::kCrLf);
        } else {
          FlushLine(LineEndings::kCr);
        }
      } else {
        pending_cr = true;
      }
    }
    return pos;
  }

  void FinalizeEof(std::string& decoded_chunk, std::size_t& stop_pos) {
    if (stop_scanning) return;
    DecodeChunk({}, true, decode, decoded_chunk);
    if (!decoded_chunk.empty()) stop_pos = ProcessChunk(decoded_chunk);
    if (!stop_scanning && pending_cr) {
      pending_cr = false;
      FlushLine(LineEndings::kCr);
    }
    if (!stop_scanning && in_line) FlushLine(LineEndings::kNone);
  }
};

// Returns true when the entire chunk was consumed by the fast-skip path and
// the caller can move straight to the next read without decoding.
bool TryFastSkipRawUtf8(ProjectionState& st,
                        std::span<const std::byte>& raw_span) noexcept {
  if (st.decode.encoding != TextEncoding::kUtf8 || !st.decode.started ||
      st.pending_cr || st.decode.utf8_expected != 0U) {
    return false;
  }
  const char* raw_ptr = reinterpret_cast<const char*>(raw_span.data());
  const std::size_t raw_len = raw_span.size();

  // Fast skip 1: advance past lines before start_line without decoding or
  // copying clean ASCII LF chunks.
  if (st.current_line < st.start_line &&
      AsciiPrefixLen(raw_ptr, raw_len) == raw_len &&
      std::memchr(raw_ptr, '\r', raw_len) == nullptr) {
    const std::uint64_t need = st.start_line - st.current_line;
    const std::uint64_t nls = CountNewlinesFast(raw_ptr, raw_len);
    if (nls < need) {
      if (nls > 0U) RecordLineEnding(st.proj.line_endings, LineEndings::kLf);
      st.completed_lines += nls;
      st.current_line += nls;
      st.in_line = (raw_ptr[raw_len - 1U] != '\n');
      return true;
    }
    std::size_t pos = 0U;
    for (std::uint64_t k = 0U; k < need; ++k) {
      const void* nl = std::memchr(raw_ptr + pos, '\n', raw_len - pos);
      pos =
          static_cast<std::size_t>(static_cast<const char*>(nl) - raw_ptr) + 1U;
    }
    RecordLineEnding(st.proj.line_endings, LineEndings::kLf);
    st.completed_lines += need;
    st.current_line = st.start_line;
    st.in_line = false;
    raw_span = raw_span.subspan(pos);
    return raw_span.empty();
  }

  // Fast skip 2: once the current line has hit per_line_soft_cap, skip
  // remaining ASCII bytes until the next line terminator with zero copy.
  if (st.line_soft_truncated && st.current_line >= st.start_line &&
      AsciiPrefixLen(raw_ptr, raw_len) == raw_len) {
    const void* nl = std::memchr(raw_ptr, '\n', raw_len);
    const void* cr = std::memchr(raw_ptr, '\r', raw_len);
    if (nl == nullptr && cr == nullptr) {
      st.in_line = true;
      return true;
    }
    std::size_t sep = raw_len;
    if (nl != nullptr) {
      sep = std::min(sep, static_cast<std::size_t>(
                              static_cast<const char*>(nl) - raw_ptr));
    }
    if (cr != nullptr) {
      sep = std::min(sep, static_cast<std::size_t>(
                              static_cast<const char*>(cr) - raw_ptr));
    }
    st.in_line = true;
    raw_span = raw_span.subspan(sep);
  }
  return false;
}

std::expected<std::size_t, ReadError> StreamFromSource(
    const OsByteSource& source, std::uint64_t& file_offset,
    std::uint64_t end_limit, bool track_bytes_scanned, ProjectionState& st,
    std::string& decoded_chunk, const StopCheck& stop) {
  std::vector<std::byte> buf(kStreamChunkBytes);
  std::size_t stop_pos = 0U;
  while (!st.stop_scanning && file_offset < end_limit) {
    if (st.need_more_check) {
      if (IsStopped(stop)) return std::unexpected(Cancelled{});
      std::byte probe{};
      auto more = source.ReadAt(file_offset, std::span<std::byte>{&probe, 1U});
      if (!more.has_value()) return std::unexpected(std::move(more.error()));
      if (*more > 0U) {
        st.proj.has_more = true;
        st.proj.stop = LineLimitReached{.next = ReadCursor{st.CursorOffset()}};
        st.stop_scanning = true;
      }
      break;
    }
    if (IsStopped(stop)) return std::unexpected(Cancelled{});
    const std::size_t want =
        end_limit == UINT64_MAX
            ? buf.size()
            : static_cast<std::size_t>(
                  std::min<std::uint64_t>(buf.size(), end_limit - file_offset));
    auto n = source.ReadAt(file_offset, std::span<std::byte>{buf.data(), want});
    if (!n.has_value()) return std::unexpected(std::move(n.error()));
    if (*n == 0U) break;
    file_offset += *n;
    if (track_bytes_scanned) st.proj.bytes_scanned = file_offset;

    std::span<const std::byte> raw_span{buf.data(), *n};
    if (TryFastSkipRawUtf8(st, raw_span)) continue;

    DecodeChunk(raw_span, false, st.decode, decoded_chunk);
    stop_pos = st.ProcessChunk(decoded_chunk);
  }
  st.FinalizeEof(decoded_chunk, stop_pos);
  return stop_pos;
}

std::expected<TextProjection, ReadError> ProjectLargeFileTail(
    const OsByteSource& source, const FileIdentity& id, const TextClass& tc,
    const ReadRequest& req, const ReadBudget& budget, std::uint64_t tail_count,
    std::optional<std::uint64_t> known_total, const StopCheck& stop) {
  auto tail = LocateLargeFileTail(source, id.size, tc, tail_count, stop);
  if (!tail.has_value()) return std::unexpected(std::move(tail.error()));

  ProjectionState st{
      .budget = budget,
      .tail_cursor_start = -static_cast<std::int64_t>(tail->line_count),
      .max_q = budget.max_est_tokens * 4U,
      .soft_cap_active = budget.per_line_soft_cap > 0U,
  };
  st.proj.encoding = tc.encoding;
  st.proj.has_bom = tc.has_bom;
  st.proj.line_numbers_omitted = !req.anchored;
  st.proj.requested_offset = req.offset;
  st.proj.bytes_scanned = tail->reverse_bytes_scanned;
  if (req.anchored) {
    st.start_line =
        known_total.has_value() ? *known_total - tail->line_count + 1U : 1U;
    st.current_line = st.start_line;
  }
  st.decode = {.encoding = tc.encoding,
               .strip_leading_bom = (tail->start_offset == 0U)};

  std::string decoded;
  if (!tail->single_chunk_cache.empty() &&
      tail->start_offset >= tail->single_chunk_offset) {
    const auto rel = static_cast<std::size_t>(tail->start_offset -
                                              tail->single_chunk_offset);
    DecodeChunk(
        std::span<const std::byte>{tail->single_chunk_cache}.subspan(rel), true,
        st.decode, decoded);
    std::size_t stop_pos = st.ProcessChunk(decoded);
    st.FinalizeEof(decoded, stop_pos);
  } else {
    std::uint64_t off = tail->start_offset;
    auto res = StreamFromSource(source, off, id.size, false, st, decoded, stop);
    if (!res.has_value()) return std::unexpected(std::move(res.error()));
  }

  st.proj.lossy = st.decode.lossy;
  st.proj.page_hash = st.hasher.Finalize();
  st.proj.total_lines = known_total;
  if (!st.stop_scanning) {
    st.proj.has_more = false;
    st.proj.stop = EndOfFile{};
  }
  return std::move(st.proj);
}

std::expected<TextProjection, ReadError> RunForwardProjection(
    const OsByteSource& source, const FileIdentity& id,
    std::span<const std::byte> peek, const TextClass& tc,
    std::uint64_t start_line, std::int64_t req_offset,
    std::uint64_t column_offset, const ReadBudget& budget,
    std::optional<std::uint64_t> known_total, const StopCheck& stop) {
  ProjectionState st{
      .budget = budget,
      .start_line = start_line,
      .max_q = budget.max_est_tokens * 4U,
      .soft_cap_active = budget.per_line_soft_cap > 0U,
  };
  st.proj.encoding = tc.encoding;
  st.proj.has_bom = tc.has_bom;
  st.proj.requested_offset = req_offset;
  st.line_column_base = column_offset;
  st.column_skip = column_offset;
  st.decode = {.encoding = tc.encoding, .strip_leading_bom = true};

  std::string decoded;
  const bool initial_eof = (peek.size() < kPeekChunkBytes);
  DecodeChunk(peek, initial_eof, st.decode, decoded);
  st.proj.bytes_scanned = peek.size();
  std::size_t stop_pos = st.ProcessChunk(decoded);
  std::uint64_t file_offset = peek.size();

  if (initial_eof) {
    st.FinalizeEof(decoded, stop_pos);
  } else {
    auto res = StreamFromSource(source, file_offset, UINT64_MAX, true, st,
                                decoded, stop);
    if (!res.has_value()) return std::unexpected(std::move(res.error()));
    if (file_offset > peek.size() || !st.stop_scanning) stop_pos = *res;
  }

  st.proj.lossy = st.decode.lossy;
  st.proj.page_hash = st.hasher.Finalize();
  if (!st.stop_scanning) {
    st.proj.total_lines = st.completed_lines;
    st.proj.has_more = false;
    if (st.completed_lines == 0U) {
      st.proj.stop = EmptyFile{};
      if (req_offset > 1) st.proj.past_eof = PastEofKind::kAtEof;
    } else {
      st.proj.stop = EndOfFile{};
    }
    return std::move(st.proj);
  }
  if (known_total.has_value()) {
    st.proj.total_lines = known_total;
  } else if (id.size <= kSmallFileLineCountThreshold) {
    const std::string_view unread =
        stop_pos <= decoded.size() ? std::string_view{decoded}.substr(stop_pos)
                                   : std::string_view{};
    auto total = CountRemainingLines(
        source, file_offset, unread,
        LineCountCursor{st.completed_lines, st.stopped_mid_line, st.pending_cr},
        st.decode, stop);
    if (!total.has_value()) return std::unexpected(std::move(total.error()));
    st.proj.total_lines = *total;
  }
  return std::move(st.proj);
}

TextProjection MakeEmptyProjection(TextEncoding enc, std::int64_t req_offset,
                                   bool has_bom = false,
                                   std::uint64_t scanned = 0U) noexcept {
  PageHasher hasher;
  return TextProjection{
      .encoding = enc,
      .has_bom = has_bom,
      .past_eof = req_offset > 1 ? PastEofKind::kAtEof : PastEofKind::kNone,
      .requested_offset = req_offset,
      .total_lines = std::uint64_t{0},
      .bytes_scanned = scanned,
      .page_hash = hasher.Finalize(),
      .stop = EmptyFile{},
  };
}

std::expected<TextProjection, ReadError> ProjectText(
    const OsByteSource& source, std::span<const std::byte> initial_peek,
    const TextClass& text_class, const ReadRequest& req,
    const ReadBudget& budget, const StopCheck& stop) {
  if (IsStopped(stop)) return std::unexpected(Cancelled{});
  if (budget.max_lines == 0U || budget.max_chars == 0U) {
    return std::unexpected(
        InvalidArgument{.detail = "read budget limits must be >= 1"});
  }
  if (initial_peek.empty()) {
    return MakeEmptyProjection(text_class.encoding, req.offset);
  }
  const FileIdentity& id = source.initial_identity;
  std::uint64_t start_line = 1U;
  std::optional<std::uint64_t> known_total{};
  if (req.offset < 0) {
    const std::uint64_t tail_count =
        std::uint64_t{0} - static_cast<std::uint64_t>(req.offset);
    if (id.size > kSmallFileLineCountThreshold) {
      std::optional<std::uint64_t> tail_total{};
      if (req.anchored) {
        auto total = CountTotalLines(source, initial_peek, text_class, stop);
        if (!total.has_value())
          return std::unexpected(std::move(total.error()));
        tail_total = *total;
      }
      return ProjectLargeFileTail(source, id, text_class, req, budget,
                                  tail_count, tail_total, stop);
    }
    auto total = CountTotalLines(source, initial_peek, text_class, stop);
    if (!total.has_value()) return std::unexpected(std::move(total.error()));
    if (*total == 0U) {
      return MakeEmptyProjection(text_class.encoding, req.offset,
                                 text_class.has_bom, initial_peek.size());
    }
    known_total = *total;
    start_line = (tail_count >= *total) ? 1U : (*total - tail_count + 1U);
  } else {
    start_line = static_cast<std::uint64_t>(req.offset);
  }

  auto result = RunForwardProjection(source, id, initial_peek, text_class,
                                     start_line, req.offset, req.column_offset,
                                     budget, known_total, stop);
  if (!result.has_value()) return result;
  // Bind a local: clang-tidy-19's bugprone-unchecked-optional-access cannot
  // track optionals through result-> member indirection.
  const auto& total_lines = result->total_lines;
  if (result->page.lines.empty() && total_lines.has_value() &&
      *total_lines > 0U && req.offset > 0 && start_line > *total_lines) {
    const std::uint64_t total = *total_lines;
    if (start_line == total + 1U) {
      result->past_eof = PastEofKind::kAtEof;
      return result;
    }
    const std::uint64_t eff_tail = std::min(
        std::min<std::uint64_t>(budget.max_lines, kPastEofTailLines), total);
    ReadBudget tail_budget = budget;
    tail_budget.max_lines = eff_tail;
    auto fb = (id.size > kSmallFileLineCountThreshold)
                  ? ProjectLargeFileTail(source, id, text_class, req,
                                         tail_budget, eff_tail, total, stop)
                  : RunForwardProjection(source, id, initial_peek, text_class,
                                         total - eff_tail + 1U, req.offset, 0U,
                                         tail_budget, total, stop);
    if (!fb.has_value()) return fb;
    fb->past_eof = PastEofKind::kTailFallback;
    fb->requested_offset = req.offset;
    fb->total_lines = total;
    return fb;
  }
  return result;
}

std::expected<ReadOutcome, ReadError> ProjectDirectory(
    const OsDirectorySource& dir, const ReadRequest& request,
    const StopCheck& stop) {
  if (request.offset < 0) {
    return std::unexpected(InvalidArgument{
        .detail = "negative offset is not supported for directories"});
  }
  auto listed = dir.ListEntries(stop);
  if (!listed.has_value()) return std::unexpected(std::move(listed.error()));

  const ReadBudget budget{.max_lines = request.limit};
  const std::uint64_t total = listed->size();
  const auto start_idx = static_cast<std::uint64_t>(request.offset - 1);
  DirectoryProjection proj{.total_entries = total,
                           .requested_offset = request.offset};
  PageHasher hasher;

  if (total == 0U) {
    proj.past_end = (request.offset > 1);
    proj.stop = EmptyFile{};
  } else if (start_idx >= total) {
    proj.past_end = true;
    proj.stop = EndOfFile{};
  } else {
    proj.start_entry = static_cast<std::uint64_t>(request.offset);
    const std::uint64_t max_q = budget.max_est_tokens * 4U;
    std::uint64_t used_q = 0U;
    for (std::uint64_t idx = start_idx; idx < total; ++idx) {
      if (proj.entries.size() >= budget.max_lines) {
        proj.has_more = true;
        proj.stop = LineLimitReached{
            .next = ReadCursor{static_cast<std::int64_t>(idx + 1U)}};
        break;
      }
      const DirectoryEntry& raw = (*listed)[static_cast<std::size_t>(idx)];
      std::string entry = SanitizeUtf8(raw.name);
      if (raw.kind == FileKind::kDirectory) entry.push_back('/');
      const CodepointSlice m = MeasureUtf8Segment(entry);
      const std::uint64_t eq = m.token_quarters == 0U ? 1U : m.token_quarters;
      if (!proj.entries.empty() &&
          (proj.budget_used.chars + m.codepoints > budget.max_chars ||
           used_q + eq > max_q)) {
        proj.has_more = true;
        proj.stop = BudgetExhausted{
            .next = ReadCursor{static_cast<std::int64_t>(idx + 1U)}};
        break;
      }
      hasher.Update(entry);
      hasher.UpdateByte(0U);
      proj.entries.push_back(std::move(entry));
      ++proj.budget_used.lines;
      proj.budget_used.chars += m.codepoints;
      used_q += eq;
      proj.budget_used.est_tokens = (used_q + 3U) / 4U;
    }
  }
  proj.page_hash = hasher.Finalize();
  return ReadOutcome{
      .canonical_path = dir.canonical_path,
      .file_kind = FileKind::kDirectory,
      .identity = dir.initial_identity,
      .content = std::move(proj),
  };
}

std::expected<ReadOutcome, ReadError> ReadFromFile(
    const OsByteSource& file, const ReadRequest& request,
    const ReadCapabilities& capabilities, const StopCheck& stop) {
  if (IsStopped(stop)) return std::unexpected(Cancelled{});
  std::vector<std::byte> peek(kPeekChunkBytes);
  auto filled = file.ReadFullChunk(0U, peek, stop);
  if (!filled.has_value()) return std::unexpected(std::move(filled.error()));
  peek.resize(*filled);

  return std::visit(
      pike::Overloaded{
          [&](const BinaryClass& bin) -> std::expected<ReadOutcome, ReadError> {
            return std::unexpected(
                BinaryFile{file.initial_identity.size, bin.detected_kind});
          },
          [&](const ImageClass& img) -> std::expected<ReadOutcome, ReadError> {
            return ProjectImage(file, peek, img.mime, request.display_path,
                                capabilities, stop);
          },
          [&](const PdfClass&) -> std::expected<ReadOutcome, ReadError> {
            return ProjectPdf(file, peek, stop);
          },
          [&](const TextClass& tc) -> std::expected<ReadOutcome, ReadError> {
            const std::uint64_t max_chars =
                request.max_chars.value_or(kDefaultMaxChars);
            const ReadBudget text_budget{
                .max_lines = request.limit,
                .max_chars = max_chars,
                .max_est_tokens = (max_chars + 3U) / 4U,
            };
            auto proj = ProjectText(file, peek, tc, request, text_budget, stop);
            if (!proj.has_value()) {
              return std::unexpected(std::move(proj.error()));
            }
            if (request.anchored) {
              auto snapshot = HashWholeFile(file, stop);
              if (!snapshot.has_value()) {
                return std::unexpected(std::move(snapshot.error()));
              }
              proj->snapshot_hash = *snapshot;
            }
            auto post = file.Stat();
            if (!post.has_value()) {
              return std::unexpected(std::move(post.error()));
            }
            return ReadOutcome{
                .canonical_path = file.canonical_path,
                .file_kind = FileKind::kRegular,
                .identity = file.initial_identity,
                .mutated_during_read = (*post != file.initial_identity),
                .content = std::move(*proj),
            };
          },
      },
      ClassifyHeader(peek, file.initial_identity.size));
}

}  // namespace

std::uint64_t HashReadSnapshotBytes(std::string_view bytes) noexcept {
  PageHasher hasher;
  hasher.Update(bytes);
  return hasher.Finalize();
}

std::string FormatReadSnapshot(std::uint64_t hash) {
  constexpr std::string_view kHex = "0123456789abcdef";
  std::string out(16, '0');
  for (std::size_t i = 0; i < out.size(); ++i) {
    out[out.size() - 1U - i] = kHex[hash & 0x0fU];
    hash >>= 4U;
  }
  return out;
}

void DecodeChunk(std::span<const std::byte> input, bool is_eof, DecodeState& st,
                 std::string& out) {
  out.clear();
  if (st.encoding == TextEncoding::kUtf8) {
    DecodeUtf8Chunk(input, is_eof, st, out);
    return;
  }
  const bool be = (st.encoding == TextEncoding::kUtf16Be);
  out.reserve(input.size() + 6U);
  std::size_t i = 0U;
  if (st.utf16_has_pending_byte && !input.empty()) {
    st.utf16_has_pending_byte = false;
    ProcessUtf16Unit(CombineUtf16(st.utf16_pending_byte, ByteAt(input, 0U), be),
                     st, out);
    i = 1U;
  }
  while (i + 1U < input.size()) {
    ProcessUtf16Unit(CombineUtf16(ByteAt(input, i), ByteAt(input, i + 1U), be),
                     st, out);
    i += 2U;
  }
  if (i < input.size()) {
    st.utf16_has_pending_byte = true;
    st.utf16_pending_byte = ByteAt(input, i);
  }
  if (is_eof) {
    if (st.utf16_pending_high != 0U) {
      st.utf16_pending_high = 0U;
      AppendReplacement(st, out);
    }
    if (st.utf16_has_pending_byte) {
      st.utf16_has_pending_byte = false;
      AppendReplacement(st, out);
    }
  }
}

std::string SanitizeUtf8(std::string_view raw) {
  if (raw.empty()) return {};
  DecodeState st{.encoding = TextEncoding::kUtf8, .strip_leading_bom = false};
  std::string out;
  DecodeChunk({reinterpret_cast<const std::byte*>(raw.data()), raw.size()},
              true, st, out);
  return out;
}

CodepointSlice MeasureUtf8Segment(std::string_view text) noexcept {
  return SliceUtf8(text, UINT64_MAX, UINT64_MAX);
}

CodepointSlice SkipUtf8Codepoints(std::string_view text,
                                  std::uint64_t max_codepoints) noexcept {
  return SliceUtf8(text, max_codepoints, UINT64_MAX);
}

CodepointSlice SliceUtf8ToBudget(std::string_view text, std::uint64_t max_chars,
                                 std::uint64_t max_token_quarters) noexcept {
  return SliceUtf8(text, max_chars, max_token_quarters);
}

std::expected<ReadOutcome, ReadError> ReadFromPath(
    std::string_view resolved_path, const ReadRequest& raw_request,
    const ReadCapabilities& capabilities, const StopCheck& stop) {
  if (IsStopped(stop)) return std::unexpected(Cancelled{});
  ReadRequest request = NormalizeReadRequest(raw_request);

  std::string recovered_display;
  auto acquired = AcquireTarget(resolved_path);
  if (!acquired.has_value()) {
    if (!std::holds_alternative<NotFound>(acquired.error())) {
      return std::unexpected(std::move(acquired.error()));
    }
    auto rec =
        RecoverNotFoundInParent(resolved_path, request.display_path, stop);
    if (!rec.has_value()) return std::unexpected(std::move(rec.error()));
    // Bind locals: clang-tidy-19's bugprone-unchecked-optional-access cannot
    // track nested optionals through rec->recovered-> member indirection.
    auto& recovered = rec->recovered;
    if (recovered.has_value()) {
      auto retry = AcquireTarget(recovered->first);
      if (retry.has_value() && std::holds_alternative<OsByteSource>(*retry)) {
        recovered_display = recovered->second;
        request.display_path = recovered->second;
        acquired = std::move(*retry);
      }
    }
    if (!acquired.has_value()) {
      return std::unexpected(NotFound{.detail = std::move(rec->detail)});
    }
  }

  auto result =
      std::visit(pike::Overloaded{
                     [&](const OsByteSource& file) {
                       return ReadFromFile(file, request, capabilities, stop);
                     },
                     [&](const OsDirectorySource& dir) {
                       return ProjectDirectory(dir, request, stop);
                     },
                 },
                 *acquired);
  if (result.has_value() && !recovered_display.empty()) {
    result->resolved_display_path = std::move(recovered_display);
  }
  if (result.has_value() && (request.column_offset > 0 || request.anchored) &&
      !std::holds_alternative<TextProjection>(result->content)) {
    return std::unexpected(InvalidArgument{
        .detail =
            "column_offset and anchored reads require a regular text file"});
  }
  return result;
}

}  // namespace pike::tools::read_kernel
