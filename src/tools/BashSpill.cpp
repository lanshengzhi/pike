#include "BashSpill.hpp"

#include "ReadKernel.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/support/Utf8.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace pike::tools::bash_kernel {

namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t kKiB = 1024ULL;
constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;
constexpr std::uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
constexpr std::size_t kCopyBufferBytes = std::size_t{64} * 1024U;
constexpr std::uint64_t kLineAlignScanBytes = 64ULL * 1024U;
constexpr std::size_t kSpillHeadTailBudgetBytes = std::size_t{6} * 1024U;
constexpr std::size_t kSpillDiagnosticMaxBytes = std::size_t{2} * 1024U;
constexpr std::size_t kMaxDiagnosticClusters = 3U;
constexpr std::uint64_t kDiagnosticClusterMinGapLines = 15U;
constexpr std::size_t kDiagnosticMultiClusterMaxBytes = 680U;
constexpr std::size_t kDiagnosticContextLinesBefore = 2U;
constexpr std::size_t kDiagnosticContextBeforeMaxBytes = 256U;
constexpr std::size_t kDiagnosticReadChunkBytes = std::size_t{64} * 1024U;
constexpr std::size_t kDiagnosticSingleLineReadCapBytes =
    std::size_t{16} * 1024U;
constexpr std::size_t kMaxRecycledLineCapacity = std::size_t{4} * 1024U;
constexpr std::size_t kMaxSanitizerPendingLineBytes = std::size_t{16} * 1024U;
constexpr std::size_t kMaxCsiBytes = 256U;
constexpr std::size_t kMaxOscBytes = 8192U;
constexpr std::size_t kDeferredTailCompactBytes = std::size_t{1024} * 1024U;
constexpr std::size_t kSpillWriteBufferBytes = std::size_t{256} * 1024U;
constexpr std::string_view kSpillEmDash = "\xE2\x80\x94";

[[nodiscard]] std::size_t CleanAsciiGroundPrefixLen(const char* data,
                                                    std::size_t len) noexcept {
  std::size_t i = 0U;
#if defined(__SSE2__)
  const __m128i lo = _mm_set1_epi8(0x1F);
  const __m128i hi = _mm_set1_epi8(0x7F);
  const __m128i lf = _mm_set1_epi8('\n');
  const __m128i tab = _mm_set1_epi8('\t');
  while (i + 16U <= len) {
    __m128i v;
    std::memcpy(&v, data + i, sizeof(v));
    const __m128i printable =
        _mm_and_si128(_mm_cmpgt_epi8(v, lo), _mm_cmpgt_epi8(hi, v));
    const __m128i ws =
        _mm_or_si128(_mm_cmpeq_epi8(v, lf), _mm_cmpeq_epi8(v, tab));
    const unsigned mask =
        static_cast<unsigned>(_mm_movemask_epi8(_mm_or_si128(printable, ws)));
    if (mask != 0xFFFFU) {
      return i + static_cast<std::size_t>(std::countr_zero((~mask) & 0xFFFFU));
    }
    i += 16U;
  }
#endif
  while (i < len) {
    const auto b = static_cast<unsigned char>(data[i]);
    if (!((b >= 0x20U && b < 0x7FU) || b == '\t' || b == '\n')) break;
    ++i;
  }
  return i;
}

[[nodiscard]] std::uint64_t CountNewlinesFast(std::string_view sv) noexcept {
  const char* data = sv.data();
  const std::size_t len = sv.size();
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

constexpr std::uint64_t CeilingTokens(std::uint64_t token_quarters) noexcept {
  return (token_quarters + 3U) / 4U;
}

std::string FormatScaledSize(std::uint64_t bytes, std::uint64_t unit,
                             char suffix) {
  const std::uint64_t tenths = (bytes * 10U + unit / 2U) / unit;
  const std::uint64_t whole = tenths / 10U;
  const std::uint64_t frac = tenths % 10U;
  if (frac == 0U || whole >= 10U) {
    return std::to_string((bytes + unit / 2U) / unit) + suffix;
  }
  return std::to_string(whole) + "." + std::to_string(frac) + suffix;
}

std::string FormatByteSize(std::uint64_t bytes) {
  if (bytes < kKiB) return std::to_string(bytes) + "B";
  if (bytes < kMiB) return FormatScaledSize(bytes, kKiB, 'K');
  if (bytes < kGiB) return FormatScaledSize(bytes, kMiB, 'M');
  return FormatScaledSize(bytes, kGiB, 'G');
}

constexpr bool IsStrippedControl(unsigned char b) noexcept {
  return (b < 0x20U && b != '\t' && b != '\n' && b != '\r') || b == 0x7FU;
}

void AppendEmittedAndLive(std::string& emitted, std::string* live_delta,
                          std::string_view sv) {
  emitted.append(sv);
  if (live_delta != nullptr) {
    live_delta->append(sv);
  }
}

bool WriteAllRawFd(int fd, std::string_view data, int& out_errno) noexcept {
  const pike::Status st = pike::WriteAllFd(fd, data, "spill file");
  if (!st.has_value()) {
    out_errno = st.error().sys_or_http_code != 0
                    ? static_cast<int>(st.error().sys_or_http_code)
                    : EIO;
    return false;
  }
  return true;
}

bool PreadAll(int fd, std::uint64_t offset, std::span<char> buf,
              std::size_t& out_read, int& out_errno) noexcept {
  out_read = 0U;
  while (out_read < buf.size()) {
    const auto cur_off = offset + out_read;
    if (cur_off >
        static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
      out_errno = EINVAL;
      return false;
    }
    const ssize_t n = ::pread(fd, buf.data() + out_read, buf.size() - out_read,
                              static_cast<off_t>(cur_off));
    if (n > 0) {
      out_read += static_cast<std::size_t>(n);
    } else if (n == 0) {
      return true;
    } else if (errno != EINTR) {
      out_errno = errno;
      return false;
    }
  }
  return true;
}

std::uint64_t AlignHeadEnd(int fd, std::uint64_t target,
                           std::uint64_t file_size) noexcept {
  const std::uint64_t capped = std::min(target, file_size);
  if (capped == 0U || capped == file_size) {
    return capped;
  }
  const std::uint64_t scan_len = std::min(capped, kLineAlignScanBytes);
  const std::uint64_t scan_start = capped - scan_len;
  std::string window(static_cast<std::size_t>(scan_len), '\0');
  std::size_t got = 0U;
  int err_no = 0;
  if (!PreadAll(fd, scan_start, window, got, err_no) || got == 0U) {
    return capped;
  }
  for (std::size_t i = got; i > 0U; --i) {
    if (window[i - 1U] == '\n') {
      return scan_start + i;
    }
  }
  std::array<char, 1> next_byte{};
  std::size_t next_got = 0U;
  if (PreadAll(fd, capped, next_byte, next_got, err_no) && next_got == 1U &&
      pike::utf8::IsContinuationByte(
          static_cast<unsigned char>(next_byte[0]))) {
    std::size_t cut = got;
    for (std::size_t backed = 0U;
         cut > 0U && backed < 3U &&
         pike::utf8::IsContinuationByte(
             static_cast<unsigned char>(window[cut - 1U]));
         --cut, ++backed) {
    }
    return scan_start + (cut > 0U ? cut - 1U : 0U);
  }
  return capped;
}

std::uint64_t AlignTailStart(int fd, std::uint64_t desired,
                             std::uint64_t file_size) noexcept {
  if (desired >= file_size) {
    return file_size;
  }
  const std::uint64_t scan_len =
      std::min(file_size - desired, kLineAlignScanBytes);
  std::string window(static_cast<std::size_t>(scan_len), '\0');
  std::size_t got = 0U;
  int err_no = 0;
  if (!PreadAll(fd, desired, window, got, err_no) || got == 0U) {
    return desired;
  }
  for (std::size_t i = 0U; i < got; ++i) {
    if (window[i] == '\n') {
      return desired + i + 1U;
    }
  }
  std::size_t skip = 0U;
  while (skip < got && skip < 3U &&
         pike::utf8::IsContinuationByte(
             static_cast<unsigned char>(window[skip]))) {
    ++skip;
  }
  return desired + skip;
}

bool CopyRangeBetweenFds(int src_fd, std::uint64_t src_off, int dst_fd,
                         std::uint64_t length, bool force_fallback,
                         int& out_errno) noexcept {
  std::uint64_t remaining = length;
  std::uint64_t cur_off = src_off;
  bool use_fallback = force_fallback;
  std::array<char, kCopyBufferBytes> buf{};
  while (remaining > 0U) {
    if (!use_fallback) {
      if (cur_off >
          static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
        out_errno = EINVAL;
        return false;
      }
      auto off_in = static_cast<off_t>(cur_off);
      const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(
          remaining,
          static_cast<std::uint64_t>(std::numeric_limits<ssize_t>::max())));
      const ssize_t n =
          ::copy_file_range(src_fd, &off_in, dst_fd, nullptr, chunk, 0U);
      if (n > 0) {
        cur_off += static_cast<std::uint64_t>(n);
        remaining -= static_cast<std::uint64_t>(n);
        continue;
      }
      if (n == 0) {
        out_errno = EIO;
        return false;
      }
      if (errno == EINTR) continue;
      if (errno != EXDEV && errno != ENOSYS && errno != EINVAL &&
          errno != EOPNOTSUPP) {
        out_errno = errno;
        return false;
      }
      use_fallback = true;
    }
    const auto want = static_cast<std::size_t>(
        std::min<std::uint64_t>(remaining, buf.size()));
    std::size_t got = 0U;
    if (!PreadAll(src_fd, cur_off, std::span<char>{buf.data(), want}, got,
                  out_errno)) {
      return false;
    }
    if (got == 0U) {
      out_errno = EIO;
      return false;
    }
    if (!WriteAllRawFd(dst_fd, std::string_view{buf.data(), got}, out_errno)) {
      return false;
    }
    cur_off += got;
    remaining -= got;
  }
  return true;
}

std::string ResolveNormalizedArtifactsDir(std::string_view artifacts_dir,
                                          std::string_view workspace_root) {
  if (artifacts_dir.empty()) {
    return {};
  }
  fs::path base{artifacts_dir};
  if (base.is_relative() && !workspace_root.empty()) {
    base = fs::path{workspace_root} / base;
  }
  if (base.is_relative()) {
    std::error_code ec;
    if (const fs::path abs = fs::absolute(base, ec); !ec && !abs.empty()) {
      base = abs;
    }
  }
  return base.lexically_normal().generic_string();
}

read_kernel::CodepointSlice SliceUtf8SuffixToBudget(
    std::string_view text, std::uint64_t max_chars, std::uint64_t max_quarters,
    std::size_t& out_start_byte) noexcept {
  out_start_byte = text.size();
  if (text.empty() || max_chars == 0U || max_quarters == 0U) {
    return {};
  }
  std::size_t pos = text.size();
  std::uint64_t cps = 0U;
  std::uint64_t quarters = 0U;
  while (pos > 0U && cps < max_chars && quarters < max_quarters) {
    const auto last = static_cast<unsigned char>(text[pos - 1U]);
    if (last < 0x80U) {
      --pos;
      ++cps;
      ++quarters;
      continue;
    }
    std::size_t cp_start = pos - 1U;
    for (std::size_t back = 0U; cp_start > 0U && back < 3U &&
                                pike::utf8::IsContinuationByte(
                                    static_cast<unsigned char>(text[cp_start]));
         --cp_start, ++back) {
    }
    std::size_t dec = cp_start;
    char32_t cp = 0xFFFDU;
    if (!pike::utf8::DecodeNext(text, dec, cp) || dec != pos) {
      cp_start = pos - 1U;
      cp = 0xFFFDU;
    }
    const std::uint64_t q = read_kernel::TokenQuarters(cp);
    if (quarters + q > max_quarters) {
      break;
    }
    pos = cp_start;
    ++cps;
    quarters += q;
  }
  out_start_byte = pos;
  return read_kernel::CodepointSlice{
      .byte_len = text.size() - pos,
      .codepoints = cps,
      .token_quarters = quarters,
  };
}

constexpr std::array<std::string_view, 13> kErrorAnchorMarkers{{
    "error:",
    "ERROR:",
    "FAILED",
    "FAIL:",
    "Assertion ",
    "AssertionError",
    "Traceback (most recent call last):",
    "panic:",
    "panicked at ",
    "Segmentation fault",
    "undefined reference to",
    "AddressSanitizer",
    "UndefinedBehaviorSanitizer",
}};

bool LooksLikeErrorAnchorLine(std::string_view line) noexcept {
  if (line.empty()) return false;
  for (const std::string_view marker : kErrorAnchorMarkers) {
    if (line.find(marker) != std::string_view::npos) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] std::optional<std::size_t> FindFirstErrorByteInSpan(
    std::string_view text) noexcept {
  if (text.empty()) return std::nullopt;
  std::size_t earliest = std::string_view::npos;
  for (const std::string_view marker : kErrorAnchorMarkers) {
    const std::string_view window =
        earliest == std::string_view::npos ? text : text.substr(0U, earliest);
    const std::size_t pos = window.find(marker);
    if (pos != std::string_view::npos) {
      earliest = pos;
      if (earliest == 0U) break;
    }
  }
  if (earliest == std::string_view::npos) return std::nullopt;
  return earliest;
}

std::optional<std::uint64_t> FindFirstErrorLineInSpan(
    std::string_view text, std::uint64_t start_line_1based) noexcept {
  const std::optional<std::size_t> earliest = FindFirstErrorByteInSpan(text);
  if (!earliest.has_value()) return std::nullopt;
  return start_line_1based + CountNewlinesFast(text.substr(0U, *earliest));
}

struct DiagnosticCluster {
  std::uint64_t first_line{0};
  std::uint64_t last_line{0};
  std::string text{};
};

struct DiagnosticExcerpt {
  std::vector<DiagnosticCluster> clusters{};
  std::uint64_t total_error_lines{0};
};

[[nodiscard]] DiagnosticCluster SliceSingleOversizedErrorLine(
    std::string_view line_sv, std::uint64_t line_num, std::size_t max_bytes) {
  const std::optional<std::size_t> rel = FindFirstErrorByteInSpan(line_sv);
  const std::size_t rel_err = rel.value_or(0U);
  const std::size_t pre_cap =
      std::min<std::size_t>(kDiagnosticContextBeforeMaxBytes, max_bytes / 4U);
  const std::size_t slice_start =
      rel_err + (max_bytes / 4U) <= max_bytes
          ? 0U
          : pike::utf8::SafeCutTail(line_sv.substr(0U, rel_err), pre_cap);
  const std::string_view remaining = line_sv.substr(slice_start);
  const std::size_t slice_len = pike::utf8::SafeCutHead(remaining, max_bytes);
  return DiagnosticCluster{
      .first_line = line_num,
      .last_line = line_num,
      .text = std::string{remaining.substr(0U, slice_len)},
  };
}

// Extracts up to 3 line-aligned, UTF-8-safe non-overlapping error clusters
// (<= kSpillDiagnosticMaxBytes total) from `omitted`. Returns std::nullopt
// when no error marker is present.
[[nodiscard]] std::optional<DiagnosticExcerpt> ExtractDiagnosticExcerpt(
    std::string_view omitted, std::uint64_t omitted_start_line,
    bool start_is_line_aligned, bool end_is_line_aligned) {
  std::size_t min_start = 0U;
  std::uint64_t scan_line = omitted_start_line;
  if (!start_is_line_aligned) {
    const std::size_t first_nl = omitted.find('\n');
    if (first_nl == std::string_view::npos) {
      // Single partial line: still inspect if it contains an error anchor.
      const std::optional<std::size_t> err_pos =
          FindFirstErrorByteInSpan(omitted);
      if (!err_pos.has_value()) return std::nullopt;
      DiagnosticExcerpt ex;
      ex.total_error_lines = 1U;
      ex.clusters.push_back(SliceSingleOversizedErrorLine(
          omitted, omitted_start_line, kSpillDiagnosticMaxBytes));
      return ex;
    }
    min_start = first_nl + 1U;
    ++scan_line;
  }
  std::size_t max_end = omitted.size();
  if (!end_is_line_aligned) {
    const std::size_t last_nl = omitted.rfind('\n');
    if (last_nl != std::string_view::npos) {
      max_end = last_nl + 1U;
    }
  }
  if (min_start >= max_end) return std::nullopt;

  struct AnchorHit {
    std::uint64_t line_no{0};
    std::size_t line_start{0};
    std::size_t line_end{0};
  };
  std::vector<AnchorHit> anchors;
  anchors.reserve(kMaxDiagnosticClusters);
  std::uint64_t total_error_lines = 0U;

  std::size_t pos = min_start;
  std::uint64_t cur_line = scan_line;
  while (pos < max_end) {
    const std::size_t nl = omitted.find('\n', pos);
    const std::size_t line_end =
        (nl == std::string_view::npos || nl >= max_end) ? max_end : (nl + 1U);
    const std::string_view line_sv = omitted.substr(pos, line_end - pos);
    if (LooksLikeErrorAnchorLine(line_sv)) {
      ++total_error_lines;
      if (anchors.size() < kMaxDiagnosticClusters &&
          (anchors.empty() || cur_line >= anchors.back().line_no +
                                              kDiagnosticClusterMinGapLines)) {
        anchors.push_back({cur_line, pos, line_end});
      }
    }
    pos = line_end;
    ++cur_line;
  }
  if (anchors.empty()) return std::nullopt;

  const std::size_t cluster_cap = anchors.size() == 1U
                                      ? kSpillDiagnosticMaxBytes
                                      : kDiagnosticMultiClusterMaxBytes;
  const std::size_t pre_lines_cap =
      anchors.size() == 1U ? kDiagnosticContextLinesBefore : 1U;

  DiagnosticExcerpt excerpt;
  excerpt.total_error_lines = total_error_lines;
  excerpt.clusters.reserve(anchors.size());
  std::size_t prev_cluster_end = min_start;

  for (std::size_t k = 0U; k < anchors.size(); ++k) {
    const AnchorHit& hit = anchors[k];
    const std::size_t err_line_len = hit.line_end - hit.line_start;
    if (err_line_len > cluster_cap) {
      excerpt.clusters.push_back(SliceSingleOversizedErrorLine(
          omitted.substr(hit.line_start, err_line_len), hit.line_no,
          cluster_cap));
      prev_cluster_end = hit.line_end;
      continue;
    }

    const std::size_t lower_bound = std::max(min_start, prev_cluster_end);
    std::size_t excerpt_start = hit.line_start;
    const std::size_t max_before = std::min<std::size_t>(
        kDiagnosticContextBeforeMaxBytes, cluster_cap - err_line_len);
    for (std::size_t lines_back = 0U;
         lines_back < pre_lines_cap && excerpt_start > lower_bound;
         ++lines_back) {
      const std::size_t prev_end = excerpt_start - 1U;
      const std::size_t prev_line_nl = prev_end == 0U
                                           ? std::string_view::npos
                                           : omitted.rfind('\n', prev_end - 1U);
      const std::size_t candidate_start =
          prev_line_nl == std::string_view::npos ? 0U : (prev_line_nl + 1U);
      if (candidate_start < lower_bound) break;
      if (hit.line_start - candidate_start > max_before) break;
      excerpt_start = candidate_start;
    }

    const std::size_t upper_bound =
        (k + 1U < anchors.size()) ? anchors[k + 1U].line_start : max_end;
    std::size_t excerpt_end = hit.line_end;
    while (excerpt_end < upper_bound) {
      const std::size_t nl = omitted.find('\n', excerpt_end);
      const std::size_t candidate_end =
          (nl == std::string_view::npos || nl >= upper_bound) ? upper_bound
                                                              : (nl + 1U);
      if (candidate_end <= excerpt_end) break;
      if (candidate_end - excerpt_start > cluster_cap) break;
      excerpt_end = candidate_end;
    }

    const std::string_view text =
        omitted.substr(excerpt_start, excerpt_end - excerpt_start);
    const std::uint64_t first_line =
        omitted_start_line +
        CountNewlinesFast(omitted.substr(0U, excerpt_start));
    std::string_view trimmed = text;
    if (!trimmed.empty() && trimmed.back() == '\n') {
      trimmed.remove_suffix(1U);
    }
    const std::uint64_t last_line = first_line + CountNewlinesFast(trimmed);
    excerpt.clusters.push_back(DiagnosticCluster{
        .first_line = first_line,
        .last_line = last_line,
        .text = std::string{text},
    });
    prev_cluster_end = excerpt_end;
  }
  return excerpt;
}

struct StreamingClusterCollector {
  struct ClusterState {
    std::uint64_t anchor_line{0};
    std::uint64_t first_line{0};
    std::uint64_t last_line{0};
    std::vector<std::pair<std::uint64_t, std::string>> lines{};
    std::size_t bytes{0};
    std::size_t max_bytes{0};
    bool full{false};
  };

  std::uint64_t first_omitted{1};
  std::uint64_t last_omitted{0};
  std::uint64_t cur_line{1};
  std::uint64_t total_error_lines{0};
  std::deque<std::pair<std::uint64_t, std::string>> pre_ring{};
  std::vector<ClusterState> clusters{};
  std::string line_buf{};
  bool line_oversized{false};
  bool done{false};

  void CommitLine(std::string_view line_with_nl) {
    if (cur_line < first_omitted) {
      return;
    }
    if (cur_line > last_omitted) {
      done = true;
      return;
    }

    const bool is_error = LooksLikeErrorAnchorLine(line_with_nl);
    if (is_error) {
      ++total_error_lines;
    }

    const bool start_new_cluster =
        is_error && clusters.size() < kMaxDiagnosticClusters &&
        (clusters.empty() || cur_line >= clusters.back().anchor_line +
                                             kDiagnosticClusterMinGapLines);

    if (start_new_cluster) {
      if (!clusters.empty()) {
        clusters.back().full = true;
      }
      const std::size_t cap = clusters.empty()
                                  ? kSpillDiagnosticMaxBytes
                                  : kDiagnosticMultiClusterMaxBytes;
      const std::size_t pre_limit =
          clusters.empty() ? kDiagnosticContextLinesBefore : 1U;
      const std::uint64_t min_pre_line =
          clusters.empty() ? first_omitted : (clusters.back().last_line + 1U);

      ClusterState cs{};
      cs.anchor_line = cur_line;
      cs.max_bytes = cap;

      if (line_with_nl.size() > cap) {
        std::string anchor_text =
            SliceSingleOversizedErrorLine(line_with_nl, cur_line, cap).text;
        cs.first_line = cur_line;
        cs.last_line = cur_line;
        cs.bytes = anchor_text.size();
        cs.lines.emplace_back(cur_line, std::move(anchor_text));
        cs.full = true;
      } else {
        std::string anchor_text{line_with_nl};
        const std::size_t max_pre_bytes =
            anchor_text.size() < cap
                ? std::min<std::size_t>(kDiagnosticContextBeforeMaxBytes,
                                        cap - anchor_text.size())
                : 0U;
        std::vector<std::pair<std::uint64_t, std::string>> chosen_pre;
        std::size_t pre_bytes = 0U;
        for (auto it = pre_ring.rbegin();
             it != pre_ring.rend() && chosen_pre.size() < pre_limit; ++it) {
          if (it->first < min_pre_line) break;
          if (pre_bytes + it->second.size() > max_pre_bytes) break;
          chosen_pre.push_back(*it);
          pre_bytes += it->second.size();
        }
        std::reverse(chosen_pre.begin(), chosen_pre.end());
        for (auto& p : chosen_pre) {
          if (cs.lines.empty()) cs.first_line = p.first;
          cs.last_line = p.first;
          cs.bytes += p.second.size();
          cs.lines.push_back(std::move(p));
        }
        if (cs.lines.empty()) cs.first_line = cur_line;
        cs.last_line = cur_line;
        cs.bytes += anchor_text.size();
        cs.lines.emplace_back(cur_line, std::move(anchor_text));
      }
      clusters.push_back(std::move(cs));
    } else if (!clusters.empty() && !clusters.back().full) {
      ClusterState& cur = clusters.back();
      if (cur.bytes + line_with_nl.size() <= cur.max_bytes) {
        cur.last_line = cur_line;
        cur.bytes += line_with_nl.size();
        cur.lines.emplace_back(cur_line, std::string{line_with_nl});
      } else {
        cur.full = true;
      }
    }

    if (line_with_nl.size() <= kDiagnosticContextBeforeMaxBytes) {
      pre_ring.emplace_back(cur_line, std::string{line_with_nl});
      while (pre_ring.size() > kDiagnosticContextLinesBefore) {
        pre_ring.pop_front();
      }
    } else {
      pre_ring.clear();
    }
  }

  void FeedChunk(std::string_view chunk) {
    std::size_t pos = 0U;
    while (pos < chunk.size() && !done) {
      if (cur_line < first_omitted) {
        const std::size_t nl = chunk.find('\n', pos);
        if (nl == std::string_view::npos) return;
        ++cur_line;
        pos = nl + 1U;
        continue;
      }
      if (cur_line > last_omitted) {
        done = true;
        return;
      }
      const std::size_t nl = chunk.find('\n', pos);
      const std::size_t seg_end =
          nl == std::string_view::npos ? chunk.size() : (nl + 1U);
      const std::string_view seg = chunk.substr(pos, seg_end - pos);
      if (line_buf.size() < kDiagnosticSingleLineReadCapBytes) {
        const std::size_t room =
            kDiagnosticSingleLineReadCapBytes - line_buf.size();
        const std::size_t take = std::min(seg.size(), room);
        line_buf.append(seg.substr(0U, take));
        if (take < seg.size()) line_oversized = true;
      } else {
        line_oversized = true;
      }
      pos = seg_end;
      if (nl != std::string_view::npos) {
        CommitLine(line_buf);
        line_buf.clear();
        line_oversized = false;
        ++cur_line;
      }
    }
  }

  void FinishEof() {
    if (!done && !line_buf.empty() && cur_line >= first_omitted &&
        cur_line <= last_omitted) {
      CommitLine(line_buf);
      line_buf.clear();
    }
  }

  [[nodiscard]] std::optional<DiagnosticExcerpt> Build() {
    if (clusters.empty()) return std::nullopt;
    // If multiple clusters were found, trim cluster 0 down to the multi-cluster
    // cap so total combined bytes stay <= kSpillDiagnosticMaxBytes (2048 B).
    if (clusters.size() > 1U &&
        clusters[0].bytes > kDiagnosticMultiClusterMaxBytes) {
      ClusterState& c0 = clusters[0];
      std::vector<std::pair<std::uint64_t, std::string>> trimmed;
      std::size_t used = 0U;
      std::size_t anchor_idx = 0U;
      for (std::size_t i = 0U; i < c0.lines.size(); ++i) {
        if (c0.lines[i].first == c0.anchor_line) {
          anchor_idx = i;
          break;
        }
      }
      // Keep at most 1 pre-context line before anchor when trimming.
      if (anchor_idx > 0U) {
        const auto& pre = c0.lines[anchor_idx - 1U];
        const auto& anc = c0.lines[anchor_idx];
        if (pre.second.size() + anc.second.size() <=
            kDiagnosticMultiClusterMaxBytes) {
          trimmed.push_back(pre);
          used += pre.second.size();
        }
      }
      for (std::size_t i = anchor_idx; i < c0.lines.size(); ++i) {
        const auto& item = c0.lines[i];
        if (trimmed.empty() &&
            item.second.size() > kDiagnosticMultiClusterMaxBytes) {
          auto sliced = SliceSingleOversizedErrorLine(
              item.second, item.first, kDiagnosticMultiClusterMaxBytes);
          // `trimmed` is empty here. Assigning rather than appending also keeps
          // GCC 13 from reporting a false -Wnull-dereference.
          trimmed.assign(1U, {item.first, std::move(sliced.text)});
          break;
        }
        if (used + item.second.size() > kDiagnosticMultiClusterMaxBytes) break;
        trimmed.push_back(item);
        used += item.second.size();
      }
      c0.lines = std::move(trimmed);
      if (!c0.lines.empty()) {
        c0.first_line = c0.lines.front().first;
        c0.last_line = c0.lines.back().first;
      }
    }

    DiagnosticExcerpt out;
    out.total_error_lines = total_error_lines;
    out.clusters.reserve(clusters.size());
    for (const ClusterState& cs : clusters) {
      if (cs.lines.empty()) continue;
      std::string text;
      for (const auto& [ln, s] : cs.lines) {
        (void)ln;
        text.append(s);
      }
      out.clusters.push_back(DiagnosticCluster{
          .first_line = cs.first_line,
          .last_line = cs.last_line,
          .text = std::move(text),
      });
    }
    return out.clusters.empty()
               ? std::nullopt
               : std::optional<DiagnosticExcerpt>{std::move(out)};
  }
};

// Streams `spill_path` across [first_omitted, last_omitted] in O(1) RAM and
// extracts up to 3 non-overlapping error clusters (<=
// kSpillDiagnosticMaxBytes).
[[nodiscard]] std::optional<DiagnosticExcerpt> ReadOmittedDiagnosticExcerpt(
    const std::string& spill_path, std::uint64_t first_omitted,
    std::uint64_t last_omitted, std::uint64_t err_line) {
  if (err_line < first_omitted || err_line > last_omitted) {
    return std::nullopt;
  }
  const pike::UniqueFd fd{::open(spill_path.c_str(), O_RDONLY | O_CLOEXEC)};
  if (!fd) return std::nullopt;

  StreamingClusterCollector collector{
      .first_omitted = first_omitted,
      .last_omitted = last_omitted,
  };

  std::array<char, kDiagnosticReadChunkBytes> buf{};
  while (!collector.done) {
    const ssize_t n = ::read(fd.Get(), buf.data(), buf.size());
    if (n == 0) break;
    if (n < 0) {
      if (errno == EINTR) continue;
      return std::nullopt;
    }
    collector.FeedChunk(
        std::string_view{buf.data(), static_cast<std::size_t>(n)});
  }
  collector.FinishEof();
  return collector.Build();
}

void AppendDiagnosticExcerpt(std::string& out, const DiagnosticExcerpt& excerpt,
                             std::string_view spill_path) {
  if (excerpt.clusters.empty()) return;
  if (excerpt.clusters.size() == 1U) {
    const DiagnosticCluster& c = excerpt.clusters.front();
    if (c.text.empty()) return;
    out += "[Diagnostic excerpt from omitted middle, lines " +
           std::to_string(c.first_line) + "-" + std::to_string(c.last_line) +
           " of " + std::string{spill_path} + "]\n";
    out.append(c.text);
    if (!out.empty() && out.back() != '\n') {
      out.push_back('\n');
    }
    out += "[... end diagnostic excerpt ...]\n";
    return;
  }

  out += "[Diagnostic excerpt from omitted middle, lines ";
  for (std::size_t i = 0U; i < excerpt.clusters.size(); ++i) {
    if (i > 0U) out += ", ";
    out += std::to_string(excerpt.clusters[i].first_line) + "-" +
           std::to_string(excerpt.clusters[i].last_line);
  }
  out += " (" + std::to_string(excerpt.clusters.size()) + " of " +
         std::to_string(excerpt.total_error_lines) + " error lines shown) of " +
         std::string{spill_path} + "]\n";
  for (std::size_t i = 0U; i < excerpt.clusters.size(); ++i) {
    if (i > 0U) {
      if (!out.empty() && out.back() != '\n') out.push_back('\n');
      out += "-- lines " + std::to_string(excerpt.clusters[i].first_line) +
             "-" + std::to_string(excerpt.clusters[i].last_line) + " --\n";
    }
    out.append(excerpt.clusters[i].text);
  }
  if (!out.empty() && out.back() != '\n') {
    out.push_back('\n');
  }
  out += "[... end diagnostic excerpt ...]\n";
}

std::string FormatTruncationHint(
    std::uint64_t kept_lines, std::uint64_t total_lines,
    std::uint64_t total_bytes, std::uint64_t hint_offset,
    std::uint64_t hint_limit, const std::optional<std::string>& spill_path,
    std::uint64_t spill_elided_bytes, bool include_read_hint) {
  std::string note =
      total_lines == 1U
          ? ("[Output truncated: 1 line (" + FormatByteSize(total_bytes) + ").")
          : ("[Output truncated: showing " + std::to_string(kept_lines) +
             " of " + std::to_string(total_lines) + " lines (" +
             FormatByteSize(total_bytes) + ").");
  if (spill_path.has_value() && !spill_path->empty()) {
    if (include_read_hint) {
      note += " Full output: " + *spill_path + " " + std::string{kSpillEmDash} +
              " use read(path=\"" + *spill_path +
              "\", offset=" + std::to_string(hint_offset) +
              ", limit=" + std::to_string(hint_limit) + ") to inspect.]";
    } else {
      note += " Full output: " + *spill_path + ".]";
    }
    if (spill_elided_bytes > 0U) {
      note += " [Spill file compacted: " + FormatByteSize(spill_elided_bytes) +
              " elided from middle.]";
    }
  } else {
    note += "]";
  }
  return note;
}

}  // namespace

// ---- OutputShaper::Sanitizer -----------------------------------------------

void OutputShaper::Sanitizer::Feed(std::string_view raw_chunk,
                                   std::string& emitted,
                                   std::string* live_delta) {
  emitted.clear();
  total_bytes += raw_chunk.size();
  if (raw_chunk.empty() || binary) {
    return;
  }
  if (std::memchr(raw_chunk.data(), '\0', raw_chunk.size()) != nullptr) {
    binary = true;
    current_line.clear();
    live_emitted_len = 0U;
    pending_cr = false;
    return;
  }

  emitted.reserve(raw_chunk.size());

  // Fast path: bulk-emit clean printable ASCII/tab/LF spans without
  // intermediate UTF-8 decode or byte-by-byte line buffering.
  std::size_t fast_end = 0U;
  if (esc_state == EscapeState::kGround && !pending_cr &&
      decode_state.utf8_expected == 0U) {
    fast_end = CleanAsciiGroundPrefixLen(raw_chunk.data(), raw_chunk.size());
    if (fast_end > 0U) {
      decode_state.started = true;
      const std::string_view clean = raw_chunk.substr(0U, fast_end);
      const std::size_t last_nl = clean.rfind('\n');
      std::string_view tail = clean;
      if (last_nl != std::string_view::npos) {
        if (!current_line.empty()) {
          FlushPendingLine(emitted, live_delta);
        }
        AppendEmittedAndLive(emitted, live_delta,
                             clean.substr(0U, last_nl + 1U));
        tail = clean.substr(last_nl + 1U);
      } else if (current_line.size() + tail.size() >=
                 kMaxSanitizerPendingLineBytes) {
        FlushPendingLine(emitted, live_delta);
      }
      if (tail.size() >= kMaxSanitizerPendingLineBytes) {
        AppendEmittedAndLive(emitted, live_delta, tail);
      } else {
        current_line.append(tail);
      }
    }
  }

  if (fast_end < raw_chunk.size()) {
    const std::string_view rem = raw_chunk.substr(fast_end);
    std::string decoded;
    read_kernel::DecodeChunk(
        std::span<const std::byte>{
            reinterpret_cast<const std::byte*>(rem.data()), rem.size()},
        /*is_eof=*/false, decode_state, decoded);
    ProcessDecodedUtf8(decoded, emitted, live_delta);
  }

  if (live_delta != nullptr && !pending_cr &&
      live_emitted_len < current_line.size()) {
    live_delta->append(current_line.data() + live_emitted_len,
                       current_line.size() - live_emitted_len);
    live_emitted_len = current_line.size();
  }
}

void OutputShaper::Sanitizer::Flush(std::string& emitted,
                                    std::string* live_delta) {
  emitted.clear();
  if (binary) {
    return;
  }
  std::string decoded;
  read_kernel::DecodeChunk(std::span<const std::byte>{}, /*is_eof=*/true,
                           decode_state, decoded);
  ProcessDecodedUtf8(decoded, emitted, live_delta);
  pending_cr = false;
  FlushPendingLine(emitted, live_delta);
}

void OutputShaper::Sanitizer::FlushPendingLine(std::string& emitted,
                                               std::string* live_delta) {
  if (!current_line.empty()) {
    if (live_delta != nullptr && live_emitted_len < current_line.size()) {
      live_delta->append(current_line.data() + live_emitted_len,
                         current_line.size() - live_emitted_len);
    }
    emitted.append(current_line);
    current_line.clear();
  }
  live_emitted_len = 0U;
}

void OutputShaper::Sanitizer::ProcessDecodedUtf8(std::string_view utf8,
                                                 std::string& emitted,
                                                 std::string* live_delta) {
  for (const char ch : utf8) {
    const auto byte = static_cast<unsigned char>(ch);
    if (esc_state == EscapeState::kGround) {
      ProcessGroundByte(byte, emitted, live_delta);
    } else {
      ProcessEscByte(byte, emitted, live_delta);
    }
  }
}

void OutputShaper::Sanitizer::ProcessGroundByte(unsigned char byte,
                                                std::string& emitted,
                                                std::string* live_delta) {
  if (byte == 0x1BU) {
    esc_state = EscapeState::kEsc;
    esc_len = 0U;
    return;
  }
  if (byte == '\r') {
    pending_cr = true;
    return;
  }
  if (byte == '\n') {
    pending_cr = false;
    current_line.push_back('\n');
    FlushPendingLine(emitted, live_delta);
    return;
  }
  if (IsStrippedControl(byte)) {
    return;
  }
  if (pending_cr) {
    current_line.clear();
    live_emitted_len = 0U;
    pending_cr = false;
  }
  if (!pike::utf8::IsContinuationByte(byte) &&
      current_line.size() >= kMaxSanitizerPendingLineBytes) {
    FlushPendingLine(emitted, live_delta);
  }
  current_line.push_back(static_cast<char>(byte));
}

void OutputShaper::Sanitizer::ProcessEscByte(unsigned char byte,
                                             std::string& emitted,
                                             std::string* live_delta) {
  switch (esc_state) {
    case EscapeState::kGround:
      ProcessGroundByte(byte, emitted, live_delta);
      return;
    case EscapeState::kEsc:
      if (byte == '[' || byte == ']') {
        esc_state = byte == '[' ? EscapeState::kCsi : EscapeState::kOsc;
        esc_len = 0U;
      } else if (byte >= 0x20U && byte <= 0x2FU) {
        esc_state = EscapeState::kEscIntermediate;
        esc_len = 1U;
      } else if (byte >= 0x30U && byte <= 0x7EU) {
        esc_state = EscapeState::kGround;
      } else if (byte != 0x1BU) {
        esc_state = EscapeState::kGround;
        ProcessGroundByte(byte, emitted, live_delta);
      }
      return;
    case EscapeState::kEscIntermediate:
      if (byte >= 0x20U && byte <= 0x2FU && esc_len < kMaxCsiBytes) {
        ++esc_len;
        return;
      }
      esc_state = EscapeState::kGround;
      if (!(byte >= 0x30U && byte <= 0x7EU)) {
        ProcessGroundByte(byte, emitted, live_delta);
      }
      return;
    case EscapeState::kCsi:
      if (byte >= 0x20U && byte <= 0x3FU && esc_len < kMaxCsiBytes) {
        ++esc_len;
        return;
      }
      esc_state = EscapeState::kGround;
      if (!(byte >= 0x40U && byte <= 0x7EU)) {
        ProcessGroundByte(byte, emitted, live_delta);
      }
      return;
    case EscapeState::kOsc:
      if (byte == 0x1BU) {
        esc_state = EscapeState::kOscEsc;
      } else if (byte == 0x07U || ++esc_len >= kMaxOscBytes) {
        esc_state = EscapeState::kGround;
      }
      return;
    case EscapeState::kOscEsc:
      if (byte == '\\') {
        esc_state = EscapeState::kGround;
      } else if (byte != 0x1BU) {
        esc_state = EscapeState::kEsc;
        ProcessEscByte(byte, emitted, live_delta);
      }
      return;
  }
}

// ---- OutputShaper::RollingSpillSink ----------------------------------------

OutputShaper::RollingSpillSink::RollingSpillSink(RollingSpillConfig cfg)
    : config(std::move(cfg)) {}

bool OutputShaper::RollingSpillSink::FailErrno(std::string_view prefix,
                                               int err_no) {
  spill_error = std::string{prefix} + std::strerror(err_no);
  return false;
}

bool OutputShaper::RollingSpillSink::WriteAllToFd(int raw_fd,
                                                  std::string_view data) {
  int err_no = 0;
  return WriteAllRawFd(raw_fd, data, err_no) ||
         FailErrno("failed writing spill file: ", err_no);
}

bool OutputShaper::RollingSpillSink::FlushBuffer() {
  if (write_buf.empty()) return true;
  if (!fd.Valid()) {
    write_buf.clear();
    return false;
  }
  const bool ok = WriteAllToFd(fd.Get(), write_buf);
  write_buf.clear();
  return ok;
}

bool OutputShaper::RollingSpillSink::Materialize(
    std::string_view initial_content) {
  if (binary || spill_error.has_value()) return false;
  if (materialized) return true;

  std::error_code ec;
  fs::path dir_path = config.spill_dir;
  if (dir_path.empty()) {
    dir_path = fs::temp_directory_path(ec);
    if (ec || dir_path.empty()) {
      spill_error = "unable to resolve temp spill directory";
      return false;
    }
  }
  (void)fs::create_directories(dir_path, ec);
  if (ec) {
    spill_error = "failed to create spill directory: " + ec.message();
    return false;
  }

  const std::string path_str =
      (dir_path / (SanitizeSpillSegment(config.file_stem, "call") + ".log"))
          .generic_string();
  const int raw_fd =
      ::open(path_str.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (raw_fd < 0) {
    return FailErrno("failed to open spill file: ", errno);
  }

  fd.Reset(raw_fd);
  spill_path = path_str;
  materialized = true;
  file_size = 0U;
  if (!initial_content.empty()) {
    Append(initial_content);
  }
  return !spill_error.has_value();
}

void OutputShaper::RollingSpillSink::Append(std::string_view data) {
  if (!materialized || binary || spill_error.has_value() || data.empty()) {
    return;
  }
  if (!write_buf.empty() &&
      write_buf.size() + data.size() >= kSpillWriteBufferBytes) {
    if (!FlushBuffer()) {
      (void)fd.Close();
      materialized = false;
      return;
    }
  }
  if (data.size() >= kSpillWriteBufferBytes) {
    if (!WriteAllToFd(fd.Get(), data)) {
      (void)fd.Close();
      materialized = false;
      return;
    }
  } else {
    if (write_buf.capacity() < kSpillWriteBufferBytes) {
      write_buf.reserve(kSpillWriteBufferBytes);
    }
    write_buf.append(data);
  }
  file_size += data.size();
  if (config.compact_watermark_bytes > 0U &&
      file_size >= config.compact_watermark_bytes && !Compact()) {
    write_buf.clear();
    (void)fd.Close();
    materialized = false;
  }
}

void OutputShaper::RollingSpillSink::MarkBinary() noexcept {
  binary = true;
  write_buf.clear();
  (void)fd.Close();
  if (spill_path.has_value() && !spill_path->empty()) {
    std::error_code ec;
    (void)fs::remove(*spill_path, ec);
  }
  spill_path.reset();
  materialized = false;
  file_size = 0U;
}

void OutputShaper::RollingSpillSink::Finish() noexcept {
  if (materialized && !binary && !spill_error.has_value() &&
      !write_buf.empty()) {
    if (!FlushBuffer()) {
      materialized = false;
    }
  }
  write_buf.clear();
  write_buf.shrink_to_fit();
  (void)fd.Close();
}

bool OutputShaper::RollingSpillSink::Compact() {
  if (!fd || !spill_path.has_value()) return false;
  const std::string target_path = *spill_path;
  if (!FlushBuffer()) return false;
  const std::uint64_t head_end =
      preserved_head_end > 0U
          ? std::min(preserved_head_end, file_size)
          : AlignHeadEnd(fd.Get(), config.head_bytes, file_size);
  const std::uint64_t raw_tail = file_size > config.tail_bytes
                                     ? (file_size - config.tail_bytes)
                                     : head_end;
  const std::uint64_t tail_start =
      AlignTailStart(fd.Get(), std::max(head_end, raw_tail), file_size);
  if (tail_start <= head_end) return true;

  const std::uint64_t gap = tail_start - head_end;
  const std::uint64_t new_elided =
      spill_elided_bytes +
      (gap > prev_marker_bytes ? (gap - prev_marker_bytes) : 0U);
  const std::string marker =
      "[Output file truncated: " + std::to_string(new_elided) +
      " bytes elided from middle]\n";
  const std::uint64_t tail_len = file_size - tail_start;

  std::string tmp_template = target_path + ".compact.XXXXXX";
  const int raw_tmp = ::mkostemp(tmp_template.data(), O_CLOEXEC);
  if (raw_tmp < 0) {
    return FailErrno("failed creating compaction temp file: ", errno);
  }
  pike::UniqueFd tmp_fd{raw_tmp};
  struct ScopedUnlink {
    std::string path{};
    bool active{true};
    ScopedUnlink(std::string p, bool a) : path(std::move(p)), active(a) {}
    ScopedUnlink(const ScopedUnlink&) = delete;
    ScopedUnlink& operator=(const ScopedUnlink&) = delete;
    ScopedUnlink(ScopedUnlink&&) = delete;
    ScopedUnlink& operator=(ScopedUnlink&&) = delete;
    ~ScopedUnlink() noexcept {
      if (active && !path.empty()) {
        std::error_code ec;
        (void)fs::remove(path, ec);
      }
    }
  } cleanup{tmp_template, true};

  int copy_errno = 0;
  if (!CopyRangeBetweenFds(fd.Get(), 0U, tmp_fd.Get(), head_end,
                           config.force_copy_fallback, copy_errno)) {
    return FailErrno("failed compacting spill head: ", copy_errno);
  }
  if (!WriteAllToFd(tmp_fd.Get(), marker)) {
    return false;
  }
  if (!CopyRangeBetweenFds(fd.Get(), tail_start, tmp_fd.Get(), tail_len,
                           config.force_copy_fallback, copy_errno)) {
    return FailErrno("failed compacting spill tail: ", copy_errno);
  }
  if (::rename(tmp_template.c_str(), target_path.c_str()) != 0) {
    return FailErrno("failed swapping compacted spill file: ", errno);
  }

  cleanup.active = false;
  fd = std::move(tmp_fd);
  file_size = head_end + marker.size() + tail_len;
  spill_elided_bytes = new_elided;
  preserved_head_end = head_end;
  prev_marker_bytes = marker.size();
  return true;
}

// ---- OutputShaper::LineWindow ----------------------------------------------

void OutputShaper::LineWindow::Push(ShapedLine line) {
  chars += line.chars;
  quarters += line.token_quarters;
  lines.push_back(std::move(line));
}

OutputShaper::ShapedLine OutputShaper::LineWindow::PopFront() {
  ShapedLine front = std::move(lines.front());
  lines.pop_front();
  chars -= front.chars;
  quarters -= front.token_quarters;
  return front;
}

void OutputShaper::LineWindow::Clear() noexcept {
  lines.clear();
  chars = 0U;
  quarters = 0U;
}

// ---- OutputShaper ----------------------------------------------------------

OutputShaper::OutputShaper(BashBudget budget, RollingSpillConfig spill_config)
    : budget_(budget), spill_(std::move(spill_config)) {
  budget_.max_lines = std::max<std::uint64_t>(1U, budget_.max_lines);
  budget_.max_chars = std::max<std::uint64_t>(1U, budget_.max_chars);
  budget_.max_est_tokens = std::max<std::uint64_t>(1U, budget_.max_est_tokens);
  budget_.per_line_cap = std::max<std::uint64_t>(1U, budget_.per_line_cap);

  max_token_quarters_ = budget_.max_est_tokens * 4U;
  head_max_lines_ =
      budget_.max_lines > 1U
          ? std::max<std::uint64_t>(1U, budget_.max_lines / kHeadBudgetDivisor)
          : 0U;
  tail_max_lines_ = budget_.max_lines - head_max_lines_;
  head_max_chars_ =
      budget_.max_chars > 1U
          ? std::max<std::uint64_t>(1U, budget_.max_chars / kHeadBudgetDivisor)
          : 0U;
  tail_max_chars_ = budget_.max_chars - head_max_chars_;
  head_max_quarters_ = max_token_quarters_ > 4U
                           ? std::max<std::uint64_t>(
                                 4U, max_token_quarters_ / kHeadBudgetDivisor)
                           : 0U;
  tail_max_quarters_ = max_token_quarters_ - head_max_quarters_;
}

OutputShaper::~OutputShaper() noexcept = default;

void OutputShaper::ResetMegaLine() const noexcept {
  first_line_was_mega_ = false;
  first_line_mega_head_.clear();
  mega_line_tail_.clear();
  mega_line_tail_chars_ = 0U;
  mega_line_tail_quarters_ = 0U;
}

BashOutputSummary OutputShaper::MakeBinarySummary() const {
  return BashOutputSummary{
      .body = "[binary output suppressed: " +
              FormatByteSize(sanitizer_.total_bytes) + "]",
      .truncated = false,
      .binary = true,
      .lossy = sanitizer_.decode_state.lossy,
      .total_bytes = sanitizer_.total_bytes,
      .total_lines = 0U,
  };
}

std::string OutputShaper::FeedRaw(std::string_view raw_chunk,
                                  bool capture_live) {
  if (finished_) return {};
  std::string live_delta;
  sanitizer_.Feed(raw_chunk, sanitize_buf_,
                  capture_live ? &live_delta : nullptr);
  if (sanitizer_.binary) {
    spill_.MarkBinary();
    in_memory_raw_.clear();
    deferred_tail_.clear();
    deferred_tail_in_mega_ = false;
    head_.Clear();
    tail_.Clear();
    cur_line_head_.clear();
    recycled_line_buf_.clear();
    ResetMegaLine();
    return {};
  }
  if (!sanitize_buf_.empty()) {
    ConsumeSanitized(sanitize_buf_);
  }
  return live_delta;
}

std::string OutputShaper::FlushLive(bool capture_live) {
  if (flushed_) return {};
  flushed_ = true;
  std::string live_delta;
  sanitizer_.Flush(sanitize_buf_, capture_live ? &live_delta : nullptr);
  if (sanitizer_.binary) {
    spill_.MarkBinary();
    deferred_tail_.clear();
    deferred_tail_in_mega_ = false;
    return {};
  }
  if (!sanitize_buf_.empty()) {
    ConsumeSanitized(sanitize_buf_);
  }
  return live_delta;
}

void OutputShaper::EnsureSpillMaterialized() const {
  if (sanitizer_.binary || spill_.materialized) return;
  (void)spill_.Materialize(in_memory_raw_);
  in_memory_raw_.clear();
  in_memory_raw_.shrink_to_fit();
}

void OutputShaper::MaterializeSpill() { EnsureSpillMaterialized(); }

void OutputShaper::ConsumeSanitized(std::string_view sanitized) {
  if (spill_.materialized) {
    spill_.Append(sanitized);
  } else if (!overflowed_) {
    in_memory_raw_.append(sanitized);
  }

  // Once the head window is full on a multi-line overflow, stage subsequent
  // sanitized bytes in a bounded tail buffer instead of shaping/evicting every
  // intermediate line.
  if (overflowed_ && head_full_ && total_lines_ >= 2U &&
      !first_line_was_mega_) {
    if (!cur_line_active_) {
      AppendDeferredTail(sanitized);
      return;
    }
    const std::size_t nl = sanitized.find('\n');
    if (nl == std::string_view::npos) {
      AppendToCurrentLine(sanitized);
      return;
    }
    AppendToCurrentLine(sanitized.substr(0U, nl));
    CommitCurrentLine(/*had_newline=*/true);
    const std::string_view rem = sanitized.substr(nl + 1U);
    if (!rem.empty()) AppendDeferredTail(rem);
    return;
  }

  ConsumeSanitizedLines(sanitized);
}

void OutputShaper::ConsumeSanitizedLines(std::string_view sanitized) const {
  std::size_t pos = 0U;
  while (pos < sanitized.size()) {
    const std::size_t nl = sanitized.find('\n', pos);
    if (nl == std::string_view::npos) {
      AppendToCurrentLine(sanitized.substr(pos));
      break;
    }
    AppendToCurrentLine(sanitized.substr(pos, nl - pos));
    CommitCurrentLine(/*had_newline=*/true);
    pos = nl + 1U;
  }
}

void OutputShaper::AppendDeferredTail(std::string_view data) {
  const std::size_t safe_line_keep =
      static_cast<std::size_t>(std::min<std::uint64_t>(
          budget_.per_line_cap * 4U + 64U, 64ULL * 1024ULL));
  while (!data.empty()) {
    if (deferred_tail_in_mega_) {
      const void* nl = std::memchr(data.data(), '\n', data.size());
      if (nl == nullptr) return;
      const auto nl_pos =
          static_cast<std::size_t>(static_cast<const char*>(nl) - data.data());
      deferred_tail_.push_back('\n');
      deferred_tail_in_mega_ = false;
      data.remove_prefix(nl_pos + 1U);
      if (deferred_tail_.size() >= kDeferredTailCompactBytes) {
        CompactDeferredTail();
      }
      continue;
    }
    deferred_tail_.append(data);
    data = {};
    if (deferred_tail_.size() >= kDeferredTailCompactBytes) {
      CompactDeferredTail();
    }
    if (deferred_tail_.size() >= kDeferredTailCompactBytes) {
      // A single unterminated line exceeds the compaction threshold. Keep only
      // enough prefix bytes to exceed per_line_cap codepoints and discard until
      // the next newline.
      const void* last_nl =
          ::memrchr(deferred_tail_.data(), '\n', deferred_tail_.size());
      const std::size_t line_start =
          last_nl == nullptr
              ? 0U
              : (static_cast<std::size_t>(static_cast<const char*>(last_nl) -
                                          deferred_tail_.data()) +
                 1U);
      if (deferred_tail_.size() - line_start > safe_line_keep) {
        deferred_tail_.resize(line_start + safe_line_keep);
        deferred_tail_in_mega_ = true;
      }
    }
  }
}

void OutputShaper::CompactDeferredTail() const {
  if (deferred_tail_.empty()) return;
  // Walk backward from the end of deferred_tail_ to find the latest newline
  // after which the suffix alone provably fills the entire tail budget (either
  // > tail_max_lines_ lines or > tail_max_chars_ codepoints under worst-case
  // 4-byte UTF-8). Everything before that newline is guaranteed evicted.
  std::size_t end = deferred_tail_.size();
  const char* base = deferred_tail_.data();
  std::uint64_t kept_lines = 0U;
  std::uint64_t kept_min_chars = 0U;
  std::size_t cut_pos = 0U;
  // Ignore any incomplete trailing line (bytes after the last newline).
  const void* last_nl = ::memrchr(base, '\n', end);
  if (last_nl == nullptr) return;
  end = static_cast<std::size_t>(static_cast<const char*>(last_nl) - base);
  while (end > 0U) {
    const void* prev_nl = ::memrchr(base, '\n', end);
    const std::size_t line_start =
        prev_nl == nullptr ? 0U
                           : (static_cast<std::size_t>(
                                  static_cast<const char*>(prev_nl) - base) +
                              1U);
    const std::size_t line_bytes = end - line_start;
    ++kept_lines;
    kept_min_chars += std::min<std::uint64_t>(
        static_cast<std::uint64_t>(line_bytes) / 4U, budget_.per_line_cap);
    if (kept_lines > tail_max_lines_ || kept_min_chars > tail_max_chars_) {
      cut_pos = line_start;
      break;
    }
    if (prev_nl == nullptr) break;
    end = line_start - 1U;
  }
  if (cut_pos == 0U) return;
  if (!first_error_line_.has_value()) {
    first_error_line_ = FindFirstErrorLineInSpan(
        std::string_view{base, cut_pos}, total_lines_ + 1U);
  }
  const std::uint64_t dropped_lines =
      CountNewlinesFast(std::string_view{base, cut_pos});
  tail_.Clear();
  total_lines_ += dropped_lines;
  deferred_tail_.erase(0U, cut_pos);
}

void OutputShaper::FlushDeferredTail() const {
  if (deferred_tail_.empty() && !deferred_tail_in_mega_) return;
  CompactDeferredTail();
  const std::string buffered = std::move(deferred_tail_);
  deferred_tail_.clear();
  deferred_tail_in_mega_ = false;
  if (!buffered.empty()) {
    ConsumeSanitizedLines(buffered);
  }
}

void OutputShaper::AppendToCurrentLine(std::string_view seg) const {
  if (total_lines_ >= 1U && first_line_was_mega_) {
    ResetMegaLine();
  }
  cur_line_active_ = true;
  if (seg.empty()) return;

  const read_kernel::CodepointSlice seg_m =
      read_kernel::MeasureUtf8Segment(seg);
  cur_line_total_chars_ += seg_m.codepoints;
  cur_line_total_quarters_ += seg_m.token_quarters;

  if (cur_line_head_chars_ < budget_.per_line_cap) {
    const std::uint64_t room = budget_.per_line_cap - cur_line_head_chars_;
    const read_kernel::CodepointSlice keep =
        seg_m.codepoints <= room ? seg_m
                                 : read_kernel::SkipUtf8Codepoints(seg, room);
    cur_line_head_.append(seg.substr(0U, keep.byte_len));
    cur_line_head_chars_ += keep.codepoints;
    cur_line_head_quarters_ += keep.token_quarters;
  }

  if (total_lines_ == 0U) {
    const std::uint64_t mega_cap =
        std::min(budget_.max_chars, budget_.per_line_cap);
    const auto max_tail_bytes =
        static_cast<std::size_t>(std::min<std::uint64_t>(
            mega_cap * 4U + 16U,
            static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max() /
                                       2U)));
    std::string_view tail_in = seg;
    if (tail_in.size() > max_tail_bytes) {
      std::size_t start = tail_in.size() - max_tail_bytes;
      while (start < tail_in.size() &&
             pike::utf8::IsContinuationByte(
                 static_cast<unsigned char>(tail_in[start]))) {
        ++start;
      }
      tail_in = tail_in.substr(start);
      mega_line_tail_.clear();
      mega_line_tail_chars_ = 0U;
      mega_line_tail_quarters_ = 0U;
    }
    const read_kernel::CodepointSlice in_m =
        tail_in.size() == seg.size() ? seg_m
                                     : read_kernel::MeasureUtf8Segment(tail_in);
    mega_line_tail_.append(tail_in);
    mega_line_tail_chars_ += in_m.codepoints;
    mega_line_tail_quarters_ += in_m.token_quarters;
    if (mega_line_tail_chars_ > mega_cap ||
        mega_line_tail_quarters_ > max_token_quarters_) {
      std::size_t cut = 0U;
      const read_kernel::CodepointSlice trimmed = SliceUtf8SuffixToBudget(
          mega_line_tail_, mega_cap, max_token_quarters_, cut);
      if (cut > 0U) {
        mega_line_tail_.erase(0U, cut);
      }
      mega_line_tail_chars_ = trimmed.codepoints;
      mega_line_tail_quarters_ = trimmed.token_quarters;
    }
  }

  if (!overflowed_ &&
      (cur_line_total_chars_ > budget_.per_line_cap ||
       head_.chars + cur_line_total_chars_ > budget_.max_chars ||
       head_.quarters + cur_line_total_quarters_ > max_token_quarters_)) {
    TriggerOverflow();
  }
}

void OutputShaper::CommitCurrentLine(bool had_newline) const {
  ++total_lines_;
  if (!first_error_line_.has_value() &&
      LooksLikeErrorAnchorLine(cur_line_head_)) {
    first_error_line_ = total_lines_;
  }
  const bool capped = cur_line_total_chars_ > budget_.per_line_cap;
  if (total_lines_ == 1U &&
      (capped || cur_line_total_chars_ > budget_.max_chars ||
       cur_line_total_quarters_ > max_token_quarters_)) {
    first_line_was_mega_ = true;
    first_line_mega_head_ = cur_line_head_;
    first_line_total_chars_ = cur_line_total_chars_;
    first_line_had_newline_ = had_newline;
  } else if (total_lines_ >= 2U) {
    ResetMegaLine();
  }

  ShapedLine line{
      .line_number = total_lines_,
      .text = std::move(cur_line_head_),
      .chars = cur_line_head_chars_,
      .token_quarters = cur_line_head_quarters_,
      .had_newline = had_newline,
  };
  if (capped) line.text.append("... [line truncated]");
  if (had_newline) line.text.push_back('\n');

  cur_line_head_.clear();
  if (recycled_line_buf_.capacity() > cur_line_head_.capacity()) {
    cur_line_head_ = std::move(recycled_line_buf_);
    cur_line_head_.clear();
  }
  cur_line_head_chars_ = 0U;
  cur_line_head_quarters_ = 0U;
  cur_line_total_chars_ = 0U;
  cur_line_total_quarters_ = 0U;
  cur_line_active_ = false;

  if (!overflowed_ &&
      (capped || total_lines_ > budget_.max_lines ||
       head_.chars + line.chars > budget_.max_chars ||
       head_.quarters + line.token_quarters > max_token_quarters_)) {
    TriggerOverflow();
  }
  if (!overflowed_) {
    head_.Push(std::move(line));
  } else {
    PushOverflowLine(std::move(line));
  }
}

void OutputShaper::TriggerOverflow() const {
  if (overflowed_) return;
  overflowed_ = true;
  EnsureSpillMaterialized();
  std::deque<ShapedLine> existing = std::move(head_.lines);
  head_.Clear();
  for (ShapedLine& line : existing) {
    PushOverflowLine(std::move(line));
  }
}

void OutputShaper::PushOverflowLine(ShapedLine line) const {
  if (!head_full_) {
    if (head_.lines.size() + 1U <= head_max_lines_ &&
        head_.chars + line.chars <= head_max_chars_ &&
        head_.quarters + line.token_quarters <= head_max_quarters_) {
      head_.Push(std::move(line));
      return;
    }
    head_full_ = true;
  }
  tail_.Push(std::move(line));
  while (tail_.lines.size() > 1U && (tail_.lines.size() > tail_max_lines_ ||
                                     tail_.chars > tail_max_chars_ ||
                                     tail_.quarters > tail_max_quarters_)) {
    ShapedLine evicted = tail_.PopFront();
    if (evicted.text.capacity() <= kMaxRecycledLineCapacity &&
        evicted.text.capacity() > recycled_line_buf_.capacity()) {
      recycled_line_buf_ = std::move(evicted.text);
      recycled_line_buf_.clear();
    }
  }
  if (tail_.lines.size() == 1U &&
      (tail_.chars > tail_max_chars_ || tail_.quarters > tail_max_quarters_)) {
    ShapedLine& only = tail_.lines.front();
    std::string_view payload = only.text;
    const bool had_nl = only.had_newline && payload.ends_with('\n');
    if (had_nl) payload.remove_suffix(1U);
    const read_kernel::CodepointSlice slice = read_kernel::SliceUtf8ToBudget(
        payload, tail_max_chars_, tail_max_quarters_);
    std::string trimmed{payload.substr(0U, slice.byte_len)};
    if (slice.byte_len < payload.size()) trimmed += "... [line truncated]";
    if (had_nl) trimmed.push_back('\n');
    only.text = std::move(trimmed);
    only.chars = slice.codepoints;
    only.token_quarters = slice.token_quarters;
    tail_.chars = only.chars;
    tail_.quarters = only.token_quarters;
  }
}

BashOutputSummary OutputShaper::Snapshot() const {
  FlushDeferredTail();
  return BuildSummary(/*include_live_pending=*/true);
}

BashOutputSummary OutputShaper::Finish() {
  if (!flushed_) (void)FlushLive(/*capture_live=*/false);
  finished_ = true;
  if (sanitizer_.binary) {
    spill_.MarkBinary();
    deferred_tail_.clear();
    deferred_tail_in_mega_ = false;
    return MakeBinarySummary();
  }
  FlushDeferredTail();
  if (cur_line_active_) CommitCurrentLine(/*had_newline=*/false);
  spill_.Finish();
  return BuildSummary(/*include_live_pending=*/false);
}

bool OutputShaper::IsBinary() const noexcept { return sanitizer_.binary; }

const std::optional<std::string>& OutputShaper::CurrentSpillPath()
    const noexcept {
  return spill_.spill_path;
}

BashOutputSummary OutputShaper::BuildSummary(bool include_live_pending) const {
  if (sanitizer_.binary) return MakeBinarySummary();

  BashOutputSummary summary{
      .truncated = overflowed_,
      .binary = false,
      .lossy = sanitizer_.decode_state.lossy,
      .total_bytes = sanitizer_.total_bytes,
      .total_lines = total_lines_,
      .spill_elided_bytes = spill_.spill_elided_bytes,
      .spill_path = spill_.spill_path,
      .spill_error = spill_.spill_error,
  };

  if (!overflowed_) {
    for (const ShapedLine& line : head_.lines) summary.body.append(line.text);
    std::uint64_t used_lines = total_lines_;
    std::uint64_t used_chars = head_.chars;
    std::uint64_t used_quarters = head_.quarters;
    if (include_live_pending) {
      const std::string_view pending =
          (cur_line_active_ && !cur_line_head_.empty())
              ? std::string_view{cur_line_head_}
              : std::string_view{sanitizer_.current_line};
      if (!pending.empty()) {
        const read_kernel::CodepointSlice slice =
            read_kernel::SliceUtf8ToBudget(pending, budget_.per_line_cap,
                                           max_token_quarters_);
        summary.body.append(pending.substr(0U, slice.byte_len));
        ++used_lines;
        used_chars += slice.codepoints;
        used_quarters += slice.token_quarters;
      }
    }
    summary.budget_used = BudgetUsage{
        .lines = used_lines,
        .chars = used_chars,
        .est_tokens = CeilingTokens(used_quarters),
    };
    return summary;
  }

  // Single mega-line fallback: codepoint-safe 1/8 Head + 7/8 Tail slicing.
  if (total_lines_ == 1U && first_line_was_mega_) {
    const std::uint64_t eff_chars =
        std::min(budget_.max_chars, budget_.per_line_cap);
    const std::uint64_t h_chars =
        std::max<std::uint64_t>(1U, eff_chars / kHeadBudgetDivisor);
    const std::uint64_t h_q =
        std::max<std::uint64_t>(4U, max_token_quarters_ / kHeadBudgetDivisor);
    const read_kernel::CodepointSlice head_slice =
        read_kernel::SliceUtf8ToBudget(first_line_mega_head_, h_chars, h_q);
    std::size_t tail_start = mega_line_tail_.size();
    const read_kernel::CodepointSlice tail_slice = SliceUtf8SuffixToBudget(
        mega_line_tail_, eff_chars > h_chars ? eff_chars - h_chars : 0U,
        max_token_quarters_ > h_q ? max_token_quarters_ - h_q : 0U, tail_start);

    const std::uint64_t kept_chars =
        head_slice.codepoints + tail_slice.codepoints;
    const std::uint64_t omitted_chars =
        first_line_total_chars_ > kept_chars
            ? (first_line_total_chars_ - kept_chars)
            : 0U;
    summary.body.append(first_line_mega_head_.substr(0U, head_slice.byte_len));
    summary.body.append("\n[... " + std::to_string(omitted_chars) +
                        " chars omitted from line 1 ...]\n");
    summary.body.append(mega_line_tail_.substr(tail_start));
    if (first_line_had_newline_) summary.body.push_back('\n');
    summary.budget_used = BudgetUsage{
        .lines = 1U,
        .chars = kept_chars,
        .est_tokens = CeilingTokens(head_slice.token_quarters +
                                    tail_slice.token_quarters),
    };
    summary.truncation_note = FormatTruncationHint(
        1U, 1U, summary.total_bytes, 1U, 1U, summary.spill_path,
        summary.spill_elided_bytes, budget_.include_read_hint);
    return summary;
  }

  for (const ShapedLine& line : head_.lines) summary.body.append(line.text);
  const std::uint64_t first_omitted =
      head_.lines.empty() ? 1U : (head_.lines.back().line_number + 1U);
  const std::uint64_t last_omitted =
      tail_.lines.empty() ? total_lines_
                          : (tail_.lines.front().line_number - 1U);
  std::uint64_t omitted_lines = 0U;
  if (last_omitted >= first_omitted) {
    omitted_lines = last_omitted - first_omitted + 1U;
    if (!summary.body.empty() && summary.body.back() != '\n') {
      summary.body.push_back('\n');
    }
    summary.body += "[... " + std::to_string(omitted_lines) +
                    (omitted_lines == 1U ? " line omitted (line "
                                         : " lines omitted (lines ") +
                    std::to_string(first_omitted);
    if (omitted_lines > 1U) {
      summary.body += "-" + std::to_string(last_omitted);
    }
    summary.body += " of " + std::to_string(total_lines_) + ") ...]\n";
    if (!include_live_pending && summary.spill_elided_bytes == 0U &&
        first_error_line_.has_value() && *first_error_line_ >= first_omitted &&
        *first_error_line_ <= last_omitted && summary.spill_path.has_value() &&
        !summary.spill_path->empty()) {
      if (const auto excerpt =
              ReadOmittedDiagnosticExcerpt(*summary.spill_path, first_omitted,
                                           last_omitted, *first_error_line_);
          excerpt.has_value()) {
        AppendDiagnosticExcerpt(summary.body, *excerpt, *summary.spill_path);
      }
    }
  }
  for (const ShapedLine& line : tail_.lines) summary.body.append(line.text);

  const std::uint64_t kept_lines = head_.lines.size() + tail_.lines.size();
  summary.budget_used = BudgetUsage{
      .lines = kept_lines,
      .chars = head_.chars + tail_.chars,
      .est_tokens = CeilingTokens(head_.quarters + tail_.quarters),
  };
  const std::uint64_t hint_offset = omitted_lines > 0U ? first_omitted : 1U;
  const std::uint64_t hint_limit = std::min<std::uint64_t>(
      omitted_lines > 0U ? omitted_lines
                         : std::max<std::uint64_t>(1U, total_lines_),
      kDefaultMaxLines);
  summary.truncation_note = FormatTruncationHint(
      kept_lines, total_lines_, summary.total_bytes, hint_offset, hint_limit,
      summary.spill_path, summary.spill_elided_bytes,
      budget_.include_read_hint);
  if (omitted_lines > 0U && summary.spill_elided_bytes == 0U &&
      first_error_line_.has_value() && *first_error_line_ >= first_omitted &&
      *first_error_line_ <= last_omitted) {
    const std::uint64_t err_line = *first_error_line_;
    if (budget_.include_read_hint && summary.spill_path.has_value() &&
        !summary.spill_path->empty()) {
      const std::uint64_t err_offset = err_line > 5U ? (err_line - 5U) : 1U;
      summary.truncation_note +=
          "\n[First error match at line " + std::to_string(err_line) + " " +
          std::string{kSpillEmDash} + " use read(path=\"" +
          *summary.spill_path + "\", offset=" + std::to_string(err_offset) +
          ", limit=80)]";
    } else {
      summary.truncation_note +=
          "\n[First error match at line " + std::to_string(err_line) + "]";
    }
  }
  return summary;
}

std::string SanitizeSpillSegment(std::string_view raw,
                                 std::string_view fallback) {
  std::string out;
  out.reserve(raw.size());
  for (const char ch : raw) {
    const auto uc = static_cast<unsigned char>(ch);
    out.push_back((std::isalnum(uc) != 0 || ch == '-' || ch == '_' || ch == '.')
                      ? ch
                      : '_');
  }
  return (out.empty() || out == "." || out == "..") ? std::string{fallback}
                                                    : out;
}

std::string ResolveSessionSpillDir(std::string_view artifacts_dir,
                                   std::string_view workspace_root,
                                   std::string_view session_id,
                                   std::string_view fallback_prefix,
                                   std::string& fallback_spill_dir) {
  const std::string artifacts_root =
      ResolveNormalizedArtifactsDir(artifacts_dir, workspace_root);
  if (!artifacts_root.empty()) {
    return (fs::path{artifacts_root} /
            SanitizeSpillSegment(session_id, "default"))
        .generic_string();
  }
  if (!fallback_spill_dir.empty()) return fallback_spill_dir;

  std::error_code ec;
  fs::path tmp_base = fs::temp_directory_path(ec);
  if (ec || tmp_base.empty()) tmp_base = "/tmp";
  std::string tmpl =
      (tmp_base / (std::string{fallback_prefix} + "-XXXXXX")).generic_string();
  if (char* made = ::mkdtemp(tmpl.data()); made != nullptr) {
    fallback_spill_dir = made;
    return fallback_spill_dir;
  }
  return {};
}

void MaybeSpillToolOutput(ToolOutcome& outcome, std::string_view raw_output,
                          const ToolPipeline::Config& config,
                          std::string_view session_id) {
  const std::string_view source =
      raw_output.empty() ? std::string_view{outcome.content} : raw_output;
  outcome.raw_byte_size = source.size();
  if (config.artifacts_dir.empty() || config.spillover_threshold_bytes == 0U ||
      source.size() <= config.spillover_threshold_bytes) {
    return;
  }

  std::error_code ec;
  const fs::path session_dir = fs::path{config.artifacts_dir} /
                               SanitizeSpillSegment(session_id, "default");
  (void)fs::create_directories(session_dir, ec);
  if (ec) return;

  const fs::path log_file =
      session_dir /
      (SanitizeSpillSegment(outcome.tool_call_id, "call") + ".log");
  pike::UniqueFd fd{
      ::open(log_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)};
  if (!fd || !pike::WriteAllFd(fd.Get(), source, "spillover log").has_value() ||
      fd.Close() != 0) {
    return;
  }

  const std::size_t side_budget = std::min<std::size_t>(
      kSpillHeadTailBudgetBytes,
      source.size() > 2U ? (source.size() - 1U) / 2U : 0U);
  const std::size_t head_end = pike::utf8::SafeCutHead(source, side_budget);
  const std::size_t tail_start =
      std::max(head_end, pike::utf8::SafeCutTail(source, side_budget));
  const std::string_view head = source.substr(0U, head_end);
  const std::string_view omitted =
      source.substr(head_end, tail_start - head_end);
  const std::string_view tail = source.substr(tail_start);
  const auto omitted_lines = static_cast<std::size_t>(
      std::count(omitted.begin(), omitted.end(), '\n'));

  const std::uint64_t omitted_start_line = 1U + CountNewlinesFast(head);
  const bool start_aligned = head_end == 0U || source[head_end - 1U] == '\n';
  const bool end_aligned =
      tail_start == source.size() || source[tail_start - 1U] == '\n';
  const std::optional<DiagnosticExcerpt> excerpt = ExtractDiagnosticExcerpt(
      omitted, omitted_start_line, start_aligned, end_aligned);

  const std::string log_path_str = log_file.generic_string();
  std::string formatted;
  formatted.reserve(
      head.size() + tail.size() + log_path_str.size() +
      (excerpt.has_value() ? kSpillDiagnosticMaxBytes + 256U : 128U));
  formatted.append(head);
  if (!formatted.empty() && formatted.back() != '\n') formatted.push_back('\n');
  formatted += "[... " + std::to_string(omitted.size()) + " bytes / " +
               std::to_string(omitted_lines) +
               " lines omitted — full output saved at " + log_path_str +
               " ...]\n";
  if (excerpt.has_value()) {
    AppendDiagnosticExcerpt(formatted, *excerpt, log_path_str);
  }
  formatted.append(tail);

  outcome.spilled_output_path = log_path_str;
  outcome.raw_byte_size = source.size();
  outcome.content = std::move(formatted);
}

}  // namespace pike::tools::bash_kernel
