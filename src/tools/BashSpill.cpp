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

namespace pike::tools::bash_kernel {

namespace {

namespace fs = std::filesystem;

constexpr std::uint64_t kKiB = 1024ULL;
constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;
constexpr std::uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
constexpr std::size_t kCopyBufferBytes = std::size_t{64} * 1024U;
constexpr std::uint64_t kLineAlignScanBytes = 64ULL * 1024U;
constexpr std::size_t kSpillHeadTailBudgetBytes = std::size_t{6} * 1024U;
constexpr std::size_t kMaxRecycledLineCapacity = std::size_t{4} * 1024U;
constexpr std::size_t kMaxSanitizerPendingLineBytes = std::size_t{16} * 1024U;
constexpr std::size_t kMaxCsiBytes = 256U;
constexpr std::size_t kMaxOscBytes = 8192U;
constexpr std::string_view kSpillEmDash = "\xE2\x80\x94";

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

constexpr bool IsCleanAsciiGround(unsigned char b) noexcept {
  return (b >= 0x20U && b < 0x7FU) || b == '\t' || b == '\n';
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

std::string FormatTruncationHint(std::uint64_t kept_lines,
                                 std::uint64_t total_lines,
                                 std::uint64_t total_bytes,
                                 std::uint64_t hint_offset,
                                 std::uint64_t hint_limit,
                                 const std::optional<std::string>& spill_path,
                                 std::uint64_t spill_elided_bytes) {
  std::string note =
      total_lines == 1U
          ? ("[Output truncated: 1 line (" + FormatByteSize(total_bytes) + ").")
          : ("[Output truncated: showing " + std::to_string(kept_lines) +
             " of " + std::to_string(total_lines) + " lines (" +
             FormatByteSize(total_bytes) + ").");
  if (spill_path.has_value() && !spill_path->empty()) {
    note += " Full output: " + *spill_path + " " + std::string{kSpillEmDash} +
            " use read(path=\"" + *spill_path +
            "\", offset=" + std::to_string(hint_offset) +
            ", limit=" + std::to_string(hint_limit) + ") to inspect.]";
    if (spill_elided_bytes > 0U) {
      note += " [Spill file compacted: " + FormatByteSize(spill_elided_bytes) +
              " elided from middle.]";
    }
  } else {
    note += "]";
  }
  return note;
}

// Streaming UTF-8/ANSI/CR/NUL sanitizer with bulk ASCII fast path.
struct BashSanitizer {
  enum class EscapeState : std::uint8_t {
    kGround = 0,
    kEsc,
    kEscIntermediate,
    kCsi,
    kOsc,
    kOscEsc,
  };

  std::string Feed(std::string_view raw_chunk,
                   std::string* live_delta = nullptr) {
    total_bytes += raw_chunk.size();
    if (raw_chunk.empty() || binary) {
      return {};
    }
    if (raw_chunk.find('\0') != std::string_view::npos) {
      binary = true;
      current_line.clear();
      live_emitted_len = 0U;
      pending_cr = false;
      return {};
    }

    std::string emitted;
    emitted.reserve(raw_chunk.size());

    // Fast path: bulk-emit clean printable ASCII/tab/LF spans without
    // intermediate UTF-8 decode or byte-by-byte line buffering.
    std::size_t fast_end = 0U;
    if (esc_state == EscapeState::kGround && !pending_cr &&
        decode_state.utf8_expected == 0U) {
      while (
          fast_end < raw_chunk.size() &&
          IsCleanAsciiGround(static_cast<unsigned char>(raw_chunk[fast_end]))) {
        ++fast_end;
      }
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
    return emitted;
  }

  std::string Flush(std::string* live_delta = nullptr) {
    if (binary) {
      return {};
    }
    std::string decoded;
    read_kernel::DecodeChunk(std::span<const std::byte>{}, /*is_eof=*/true,
                             decode_state, decoded);
    std::string emitted;
    ProcessDecodedUtf8(decoded, emitted, live_delta);
    pending_cr = false;
    FlushPendingLine(emitted, live_delta);
    return emitted;
  }

  void FlushPendingLine(std::string& emitted, std::string* live_delta) {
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

  void ProcessDecodedUtf8(std::string_view utf8, std::string& emitted,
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

  void ProcessGroundByte(unsigned char byte, std::string& emitted,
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

  void ProcessEscByte(unsigned char byte, std::string& emitted,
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

  read_kernel::DecodeState decode_state{
      .encoding = read_kernel::TextEncoding::kUtf8,
      .strip_leading_bom = false,
  };
  EscapeState esc_state{EscapeState::kGround};
  std::size_t esc_len{0};
  std::string current_line{};
  std::size_t live_emitted_len{0};
  bool pending_cr{false};
  bool binary{false};
  std::uint64_t total_bytes{0};
};

// Bounded rolling spill file sink with head+tail atomic compaction.
struct RollingSpillSink {
  explicit RollingSpillSink(RollingSpillConfig cfg) : config(std::move(cfg)) {}

  bool FailErrno(std::string_view prefix, int err_no) {
    spill_error = std::string{prefix} + std::strerror(err_no);
    return false;
  }

  bool WriteAllToFd(int raw_fd, std::string_view data) {
    int err_no = 0;
    return WriteAllRawFd(raw_fd, data, err_no) ||
           FailErrno("failed writing spill file: ", err_no);
  }

  bool Materialize(std::string_view initial_content) {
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

  void Append(std::string_view data) {
    if (!materialized || binary || spill_error.has_value() || data.empty()) {
      return;
    }
    if (!WriteAllToFd(fd.Get(), data)) {
      (void)fd.Close();
      materialized = false;
      return;
    }
    file_size += data.size();
    if (config.compact_watermark_bytes > 0U &&
        file_size >= config.compact_watermark_bytes && !Compact()) {
      (void)fd.Close();
      materialized = false;
    }
  }

  void MarkBinary() noexcept {
    binary = true;
    (void)fd.Close();
    if (spill_path.has_value() && !spill_path->empty()) {
      std::error_code ec;
      (void)fs::remove(*spill_path, ec);
    }
    spill_path.reset();
    materialized = false;
    file_size = 0U;
  }

  void Finish() noexcept { (void)fd.Close(); }

  bool Compact() {
    if (!fd || !spill_path.has_value()) return false;
    const std::string& target_path = *spill_path;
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

  RollingSpillConfig config{};
  pike::UniqueFd fd{};
  std::optional<std::string> spill_path{};
  std::optional<std::string> spill_error{};
  bool materialized{false};
  bool binary{false};
  std::uint64_t file_size{0};
  std::uint64_t spill_elided_bytes{0};
  std::uint64_t preserved_head_end{0};
  std::uint64_t prev_marker_bytes{0};
};

struct ShapedLine {
  std::uint64_t line_number{0};
  std::string text{};
  std::uint64_t chars{0};
  std::uint64_t token_quarters{0};
  bool had_newline{false};
};

struct LineWindow {
  std::deque<ShapedLine> lines{};
  std::uint64_t chars{0};
  std::uint64_t quarters{0};

  void Push(ShapedLine line) {
    chars += line.chars;
    quarters += line.token_quarters;
    lines.push_back(std::move(line));
  }

  ShapedLine PopFront() {
    ShapedLine front = std::move(lines.front());
    lines.pop_front();
    chars -= front.chars;
    quarters -= front.token_quarters;
    return front;
  }

  void Clear() noexcept {
    lines.clear();
    chars = 0U;
    quarters = 0U;
  }
};

}  // namespace

struct OutputShaper::Impl {
  Impl(BashBudget b, RollingSpillConfig spill_cfg)
      : budget(b), spill(std::move(spill_cfg)) {
    budget.max_lines = std::max<std::uint64_t>(1U, budget.max_lines);
    budget.max_chars = std::max<std::uint64_t>(1U, budget.max_chars);
    budget.max_est_tokens = std::max<std::uint64_t>(1U, budget.max_est_tokens);
    budget.per_line_cap = std::max<std::uint64_t>(1U, budget.per_line_cap);

    max_token_quarters = budget.max_est_tokens * 4U;
    head_max_lines =
        budget.max_lines > 1U
            ? std::max<std::uint64_t>(1U, budget.max_lines / kHeadBudgetDivisor)
            : 0U;
    tail_max_lines = budget.max_lines - head_max_lines;
    head_max_chars =
        budget.max_chars > 1U
            ? std::max<std::uint64_t>(1U, budget.max_chars / kHeadBudgetDivisor)
            : 0U;
    tail_max_chars = budget.max_chars - head_max_chars;
    head_max_quarters = max_token_quarters > 4U
                            ? std::max<std::uint64_t>(
                                  4U, max_token_quarters / kHeadBudgetDivisor)
                            : 0U;
    tail_max_quarters = max_token_quarters - head_max_quarters;
  }

  void ResetMegaLine() noexcept {
    first_line_was_mega = false;
    first_line_mega_head.clear();
    mega_line_tail.clear();
    mega_line_tail_chars = 0U;
    mega_line_tail_quarters = 0U;
  }

  BashOutputSummary MakeBinarySummary() const {
    return BashOutputSummary{
        .body = "[binary output suppressed: " +
                FormatByteSize(sanitizer.total_bytes) + "]",
        .truncated = false,
        .binary = true,
        .lossy = sanitizer.decode_state.lossy,
        .total_bytes = sanitizer.total_bytes,
        .total_lines = 0U,
    };
  }

  std::string FeedRaw(std::string_view raw_chunk, bool capture_live) {
    if (finished) return {};
    std::string live_delta;
    const std::string sanitized =
        sanitizer.Feed(raw_chunk, capture_live ? &live_delta : nullptr);
    if (sanitizer.binary) {
      spill.MarkBinary();
      in_memory_raw.clear();
      head.Clear();
      tail.Clear();
      cur_line_head.clear();
      recycled_line_buf.clear();
      ResetMegaLine();
      return {};
    }
    if (!sanitized.empty()) {
      ConsumeSanitized(sanitized);
    }
    return live_delta;
  }

  std::string FlushLive(bool capture_live) {
    if (flushed) return {};
    flushed = true;
    std::string live_delta;
    const std::string sanitized =
        sanitizer.Flush(capture_live ? &live_delta : nullptr);
    if (sanitizer.binary) {
      spill.MarkBinary();
      return {};
    }
    if (!sanitized.empty()) {
      ConsumeSanitized(sanitized);
    }
    return live_delta;
  }

  void MaterializeSpill() {
    if (sanitizer.binary || spill.materialized) return;
    (void)spill.Materialize(in_memory_raw);
    in_memory_raw.clear();
    in_memory_raw.shrink_to_fit();
  }

  void ConsumeSanitized(std::string_view sanitized) {
    if (spill.materialized) {
      spill.Append(sanitized);
    } else if (!overflowed) {
      in_memory_raw.append(sanitized);
    }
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

  void AppendToCurrentLine(std::string_view seg) {
    if (total_lines >= 1U && first_line_was_mega) {
      ResetMegaLine();
    }
    cur_line_active = true;
    if (seg.empty()) return;

    const read_kernel::CodepointSlice seg_m =
        read_kernel::MeasureUtf8Segment(seg);
    cur_line_total_chars += seg_m.codepoints;
    cur_line_total_quarters += seg_m.token_quarters;

    if (cur_line_head_chars < budget.per_line_cap) {
      const std::uint64_t room = budget.per_line_cap - cur_line_head_chars;
      const read_kernel::CodepointSlice keep =
          seg_m.codepoints <= room ? seg_m
                                   : read_kernel::SkipUtf8Codepoints(seg, room);
      cur_line_head.append(seg.substr(0U, keep.byte_len));
      cur_line_head_chars += keep.codepoints;
      cur_line_head_quarters += keep.token_quarters;
    }

    if (total_lines == 0U) {
      const std::uint64_t mega_cap =
          std::min(budget.max_chars, budget.per_line_cap);
      const auto max_tail_bytes =
          static_cast<std::size_t>(std::min<std::uint64_t>(
              mega_cap * 4U + 16U,
              static_cast<std::uint64_t>(
                  std::numeric_limits<std::size_t>::max() / 2U)));
      std::string_view tail_in = seg;
      if (tail_in.size() > max_tail_bytes) {
        std::size_t start = tail_in.size() - max_tail_bytes;
        while (start < tail_in.size() &&
               pike::utf8::IsContinuationByte(
                   static_cast<unsigned char>(tail_in[start]))) {
          ++start;
        }
        tail_in = tail_in.substr(start);
        mega_line_tail.clear();
        mega_line_tail_chars = 0U;
        mega_line_tail_quarters = 0U;
      }
      const read_kernel::CodepointSlice in_m =
          tail_in.size() == seg.size()
              ? seg_m
              : read_kernel::MeasureUtf8Segment(tail_in);
      mega_line_tail.append(tail_in);
      mega_line_tail_chars += in_m.codepoints;
      mega_line_tail_quarters += in_m.token_quarters;
      if (mega_line_tail_chars > mega_cap ||
          mega_line_tail_quarters > max_token_quarters) {
        std::size_t cut = 0U;
        const read_kernel::CodepointSlice trimmed = SliceUtf8SuffixToBudget(
            mega_line_tail, mega_cap, max_token_quarters, cut);
        if (cut > 0U) {
          mega_line_tail.erase(0U, cut);
        }
        mega_line_tail_chars = trimmed.codepoints;
        mega_line_tail_quarters = trimmed.token_quarters;
      }
    }

    if (!overflowed &&
        (cur_line_total_chars > budget.per_line_cap ||
         head.chars + cur_line_total_chars > budget.max_chars ||
         head.quarters + cur_line_total_quarters > max_token_quarters)) {
      TriggerOverflow();
    }
  }

  void CommitCurrentLine(bool had_newline) {
    ++total_lines;
    const bool capped = cur_line_total_chars > budget.per_line_cap;
    if (total_lines == 1U &&
        (capped || cur_line_total_chars > budget.max_chars ||
         cur_line_total_quarters > max_token_quarters)) {
      first_line_was_mega = true;
      first_line_mega_head = cur_line_head;
      first_line_total_chars = cur_line_total_chars;
      first_line_had_newline = had_newline;
    } else if (total_lines >= 2U) {
      ResetMegaLine();
    }

    ShapedLine line{
        .line_number = total_lines,
        .text = std::move(cur_line_head),
        .chars = cur_line_head_chars,
        .token_quarters = cur_line_head_quarters,
        .had_newline = had_newline,
    };
    if (capped) line.text.append("... [line truncated]");
    if (had_newline) line.text.push_back('\n');

    cur_line_head.clear();
    if (recycled_line_buf.capacity() > cur_line_head.capacity()) {
      cur_line_head = std::move(recycled_line_buf);
      cur_line_head.clear();
    }
    cur_line_head_chars = 0U;
    cur_line_head_quarters = 0U;
    cur_line_total_chars = 0U;
    cur_line_total_quarters = 0U;
    cur_line_active = false;

    if (!overflowed &&
        (capped || total_lines > budget.max_lines ||
         head.chars + line.chars > budget.max_chars ||
         head.quarters + line.token_quarters > max_token_quarters)) {
      TriggerOverflow();
    }
    if (!overflowed) {
      head.Push(std::move(line));
    } else {
      PushOverflowLine(std::move(line));
    }
  }

  void TriggerOverflow() {
    if (overflowed) return;
    overflowed = true;
    MaterializeSpill();
    std::deque<ShapedLine> existing = std::move(head.lines);
    head.Clear();
    for (ShapedLine& line : existing) {
      PushOverflowLine(std::move(line));
    }
  }

  void PushOverflowLine(ShapedLine line) {
    if (!head_full) {
      if (head.lines.size() + 1U <= head_max_lines &&
          head.chars + line.chars <= head_max_chars &&
          head.quarters + line.token_quarters <= head_max_quarters) {
        head.Push(std::move(line));
        return;
      }
      head_full = true;
    }
    tail.Push(std::move(line));
    while (tail.lines.size() > 1U &&
           (tail.lines.size() > tail_max_lines || tail.chars > tail_max_chars ||
            tail.quarters > tail_max_quarters)) {
      ShapedLine evicted = tail.PopFront();
      if (evicted.text.capacity() <= kMaxRecycledLineCapacity &&
          evicted.text.capacity() > recycled_line_buf.capacity()) {
        recycled_line_buf = std::move(evicted.text);
        recycled_line_buf.clear();
      }
    }
    if (tail.lines.size() == 1U &&
        (tail.chars > tail_max_chars || tail.quarters > tail_max_quarters)) {
      ShapedLine& only = tail.lines.front();
      std::string_view payload = only.text;
      const bool had_nl = only.had_newline && payload.ends_with('\n');
      if (had_nl) payload.remove_suffix(1U);
      const read_kernel::CodepointSlice slice = read_kernel::SliceUtf8ToBudget(
          payload, tail_max_chars, tail_max_quarters);
      std::string trimmed{payload.substr(0U, slice.byte_len)};
      if (slice.byte_len < payload.size()) trimmed += "... [line truncated]";
      if (had_nl) trimmed.push_back('\n');
      only.text = std::move(trimmed);
      only.chars = slice.codepoints;
      only.token_quarters = slice.token_quarters;
      tail.chars = only.chars;
      tail.quarters = only.token_quarters;
    }
  }

  BashOutputSummary Finish() {
    if (!flushed) (void)FlushLive(/*capture_live=*/false);
    finished = true;
    if (sanitizer.binary) {
      spill.MarkBinary();
      return MakeBinarySummary();
    }
    if (cur_line_active) CommitCurrentLine(/*had_newline=*/false);
    spill.Finish();
    return BuildSummary(/*include_live_pending=*/false);
  }

  BashOutputSummary BuildSummary(bool include_live_pending) const {
    if (sanitizer.binary) return MakeBinarySummary();

    BashOutputSummary summary{
        .truncated = overflowed,
        .binary = false,
        .lossy = sanitizer.decode_state.lossy,
        .total_bytes = sanitizer.total_bytes,
        .total_lines = total_lines,
        .spill_elided_bytes = spill.spill_elided_bytes,
        .spill_path = spill.spill_path,
        .spill_error = spill.spill_error,
    };

    if (!overflowed) {
      for (const ShapedLine& line : head.lines) summary.body.append(line.text);
      std::uint64_t used_lines = total_lines;
      std::uint64_t used_chars = head.chars;
      std::uint64_t used_quarters = head.quarters;
      if (include_live_pending) {
        const std::string_view pending =
            (cur_line_active && !cur_line_head.empty())
                ? std::string_view{cur_line_head}
                : std::string_view{sanitizer.current_line};
        if (!pending.empty()) {
          const read_kernel::CodepointSlice slice =
              read_kernel::SliceUtf8ToBudget(pending, budget.per_line_cap,
                                             max_token_quarters);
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
    if (total_lines == 1U && first_line_was_mega) {
      const std::uint64_t eff_chars =
          std::min(budget.max_chars, budget.per_line_cap);
      const std::uint64_t h_chars =
          std::max<std::uint64_t>(1U, eff_chars / kHeadBudgetDivisor);
      const std::uint64_t h_q =
          std::max<std::uint64_t>(4U, max_token_quarters / kHeadBudgetDivisor);
      const read_kernel::CodepointSlice head_slice =
          read_kernel::SliceUtf8ToBudget(first_line_mega_head, h_chars, h_q);
      std::size_t tail_start = mega_line_tail.size();
      const read_kernel::CodepointSlice tail_slice = SliceUtf8SuffixToBudget(
          mega_line_tail, eff_chars > h_chars ? eff_chars - h_chars : 0U,
          max_token_quarters > h_q ? max_token_quarters - h_q : 0U, tail_start);

      const std::uint64_t kept_chars =
          head_slice.codepoints + tail_slice.codepoints;
      const std::uint64_t omitted_chars =
          first_line_total_chars > kept_chars
              ? (first_line_total_chars - kept_chars)
              : 0U;
      summary.body.append(first_line_mega_head.substr(0U, head_slice.byte_len));
      summary.body.append("\n[... " + std::to_string(omitted_chars) +
                          " chars omitted from line 1 ...]\n");
      summary.body.append(mega_line_tail.substr(tail_start));
      if (first_line_had_newline) summary.body.push_back('\n');
      summary.budget_used = BudgetUsage{
          .lines = 1U,
          .chars = kept_chars,
          .est_tokens = CeilingTokens(head_slice.token_quarters +
                                      tail_slice.token_quarters),
      };
      summary.truncation_note =
          FormatTruncationHint(1U, 1U, summary.total_bytes, 1U, 1U,
                               summary.spill_path, summary.spill_elided_bytes);
      return summary;
    }

    for (const ShapedLine& line : head.lines) summary.body.append(line.text);
    const std::uint64_t first_omitted =
        head.lines.empty() ? 1U : (head.lines.back().line_number + 1U);
    const std::uint64_t last_omitted =
        tail.lines.empty() ? total_lines
                           : (tail.lines.front().line_number - 1U);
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
      summary.body += " of " + std::to_string(total_lines) + ") ...]\n";
    }
    for (const ShapedLine& line : tail.lines) summary.body.append(line.text);

    const std::uint64_t kept_lines = head.lines.size() + tail.lines.size();
    summary.budget_used = BudgetUsage{
        .lines = kept_lines,
        .chars = head.chars + tail.chars,
        .est_tokens = CeilingTokens(head.quarters + tail.quarters),
    };
    const std::uint64_t hint_offset = omitted_lines > 0U ? first_omitted : 1U;
    const std::uint64_t hint_limit = std::min<std::uint64_t>(
        omitted_lines > 0U ? omitted_lines
                           : std::max<std::uint64_t>(1U, total_lines),
        kDefaultMaxLines);
    summary.truncation_note = FormatTruncationHint(
        kept_lines, total_lines, summary.total_bytes, hint_offset, hint_limit,
        summary.spill_path, summary.spill_elided_bytes);
    return summary;
  }

  BashBudget budget{};
  std::uint64_t max_token_quarters{0};
  std::uint64_t head_max_lines{0};
  std::uint64_t tail_max_lines{0};
  std::uint64_t head_max_chars{0};
  std::uint64_t tail_max_chars{0};
  std::uint64_t head_max_quarters{0};
  std::uint64_t tail_max_quarters{0};
  BashSanitizer sanitizer{};
  RollingSpillSink spill;
  std::string in_memory_raw{};
  LineWindow head{};
  LineWindow tail{};
  bool overflowed{false};
  bool head_full{false};
  bool flushed{false};
  bool finished{false};
  std::uint64_t total_lines{0};
  bool cur_line_active{false};
  std::string cur_line_head{};
  std::string recycled_line_buf{};
  std::uint64_t cur_line_head_chars{0};
  std::uint64_t cur_line_head_quarters{0};
  std::uint64_t cur_line_total_chars{0};
  std::uint64_t cur_line_total_quarters{0};
  bool first_line_was_mega{false};
  bool first_line_had_newline{false};
  std::string first_line_mega_head{};
  std::uint64_t first_line_total_chars{0};
  std::string mega_line_tail{};
  std::uint64_t mega_line_tail_chars{0};
  std::uint64_t mega_line_tail_quarters{0};
};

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

  const std::string log_path_str = log_file.generic_string();
  std::string formatted;
  formatted.reserve(head.size() + tail.size() + log_path_str.size() + 128U);
  formatted.append(head);
  if (!formatted.empty() && formatted.back() != '\n') formatted.push_back('\n');
  formatted += "[... " + std::to_string(omitted.size()) + " bytes / " +
               std::to_string(omitted_lines) +
               " lines omitted — full output saved at " + log_path_str +
               " ...]\n";
  formatted.append(tail);

  outcome.spilled_output_path = log_path_str;
  outcome.raw_byte_size = source.size();
  outcome.content = std::move(formatted);
}

OutputShaper::OutputShaper(BashBudget budget, RollingSpillConfig spill_config)
    : impl_(std::make_unique<Impl>(budget, std::move(spill_config))) {}

OutputShaper::~OutputShaper() noexcept = default;

std::string OutputShaper::FeedRaw(std::string_view raw_chunk,
                                  bool capture_live) {
  return impl_->FeedRaw(raw_chunk, capture_live);
}

std::string OutputShaper::FlushLive(bool capture_live) {
  return impl_->FlushLive(capture_live);
}

void OutputShaper::MaterializeSpill() { impl_->MaterializeSpill(); }

BashOutputSummary OutputShaper::Snapshot() const {
  return impl_->BuildSummary(/*include_live_pending=*/true);
}

BashOutputSummary OutputShaper::Finish() { return impl_->Finish(); }

bool OutputShaper::IsBinary() const noexcept { return impl_->sanitizer.binary; }

const std::optional<std::string>& OutputShaper::CurrentSpillPath()
    const noexcept {
  return impl_->spill.spill_path;
}

}  // namespace pike::tools::bash_kernel
