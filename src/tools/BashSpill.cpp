#include "BashSpill.hpp"

#include "ReadInternal.hpp"
#include "pike/support/FileUtils.hpp"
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
#include <filesystem>
#include <limits>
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

std::string FormatScaledSize(std::uint64_t bytes, std::uint64_t unit,
                             char suffix) {
  const std::uint64_t tenths = (bytes * 10U + unit / 2U) / unit;
  const std::uint64_t whole = tenths / 10U;
  const std::uint64_t frac = tenths % 10U;
  if (frac == 0U || whole >= 10U) {
    const std::uint64_t rounded = (bytes + unit / 2U) / unit;
    return std::to_string(rounded) + suffix;
  }
  return std::to_string(whole) + "." + std::to_string(frac) + suffix;
}

constexpr std::size_t kCopyBufferBytes = std::size_t{64} * 1024U;
constexpr std::uint64_t kLineAlignScanBytes = 64ULL * 1024U;
constexpr std::size_t kSpillHeadTailBudgetBytes = std::size_t{6} * 1024U;
constexpr std::size_t kMaxRecycledLineCapacity = std::size_t{4} * 1024U;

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
      continue;
    }
    if (n == 0) {
      return true;
    }
    if (errno == EINTR) {
      continue;
    }
    out_errno = errno;
    return false;
  }
  return true;
}

// Finds a line-aligned (or UTF-8-codepoint-safe) head boundary <= `target`.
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
  // Mega-line without newline: step back at most 3 bytes if `capped` lands in
  // the middle of a multi-byte UTF-8 sequence.
  std::array<char, 1> next_byte{};
  std::size_t next_got = 0U;
  if (PreadAll(fd, capped, next_byte, next_got, err_no) && next_got == 1U &&
      pike::utf8::IsContinuationByte(
          static_cast<unsigned char>(next_byte[0]))) {
    std::size_t cut = got;
    std::size_t backed = 0U;
    while (cut > 0U && backed < 3U &&
           pike::utf8::IsContinuationByte(
               static_cast<unsigned char>(window[cut - 1U]))) {
      --cut;
      ++backed;
    }
    if (cut > 0U) {
      --cut;
    }
    return scan_start + cut;
  }
  return capped;
}

// Finds a line-aligned (or UTF-8-codepoint-safe) tail start >= `desired`.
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
  // Mega-line without newline: skip at most 3 UTF-8 continuation bytes.
  std::size_t skip = 0U;
  while (skip < got && skip < 3U &&
         pike::utf8::IsContinuationByte(
             static_cast<unsigned char>(window[skip]))) {
    ++skip;
  }
  return desired + skip;
}

bool CopyRangeFallback(int src_fd, std::uint64_t src_off, int dst_fd,
                       std::uint64_t length, int& out_errno) noexcept {
  std::array<char, kCopyBufferBytes> buf{};
  std::uint64_t remaining = length;
  std::uint64_t cur_off = src_off;
  while (remaining > 0U) {
    const std::size_t want = static_cast<std::size_t>(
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

bool CopyRangeBetweenFds(int src_fd, std::uint64_t src_off, int dst_fd,
                         std::uint64_t length, bool force_fallback,
                         int& out_errno) noexcept {
  if (length == 0U) {
    return true;
  }
  if (force_fallback) {
    return CopyRangeFallback(src_fd, src_off, dst_fd, length, out_errno);
  }
  std::uint64_t remaining = length;
  std::uint64_t cur_off = src_off;
  while (remaining > 0U) {
    if (cur_off >
        static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
      out_errno = EINVAL;
      return false;
    }
    auto off_in = static_cast<off_t>(cur_off);
    const std::size_t chunk = static_cast<std::size_t>(std::min<std::uint64_t>(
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
    if (errno == EINTR) {
      continue;
    }
    if (errno == EXDEV || errno == ENOSYS || errno == EINVAL ||
        errno == EOPNOTSUPP) {
      return CopyRangeFallback(src_fd, cur_off, dst_fd, remaining, out_errno);
    }
    out_errno = errno;
    return false;
  }
  return true;
}

}  // namespace

std::string SanitizeSpillSegment(std::string_view raw,
                                 std::string_view fallback) {
  std::string out;
  out.reserve(raw.size());
  for (const char ch : raw) {
    const auto uc = static_cast<unsigned char>(ch);
    if (std::isalnum(uc) != 0 || ch == '-' || ch == '_' || ch == '.') {
      out.push_back(ch);
    } else {
      out.push_back('_');
    }
  }
  if (out.empty() || out == "." || out == "..") {
    return std::string{fallback};
  }
  return out;
}

std::string ResolveNormalizedArtifactsDir(std::string_view artifacts_dir,
                                          std::string_view workspace_root) {
  if (artifacts_dir.empty()) {
    return {};
  }
  fs::path base{artifacts_dir};
  if (base.is_relative()) {
    if (!workspace_root.empty()) {
      base = fs::path{workspace_root} / base;
    } else {
      std::error_code ec;
      const fs::path abs = fs::absolute(base, ec);
      if (!ec && !abs.empty()) {
        base = abs;
      }
    }
  }
  base = base.lexically_normal();
  if (base.is_relative()) {
    std::error_code ec;
    const fs::path abs = fs::absolute(base, ec);
    if (!ec && !abs.empty()) {
      base = abs.lexically_normal();
    }
  }
  return base.generic_string();
}

std::string ResolveSessionSpillDir(std::string_view artifacts_dir,
                                   std::string_view workspace_root,
                                   std::string_view session_id,
                                   std::string_view fallback_prefix,
                                   std::string& fallback_spill_dir) {
  const std::string artifacts_root =
      ResolveNormalizedArtifactsDir(artifacts_dir, workspace_root);
  if (!artifacts_root.empty()) {
    const fs::path session_dir =
        fs::path{artifacts_root} / SanitizeSpillSegment(session_id, "default");
    return session_dir.generic_string();
  }
  if (!fallback_spill_dir.empty()) {
    return fallback_spill_dir;
  }
  std::error_code ec;
  fs::path tmp_base = fs::temp_directory_path(ec);
  if (ec || tmp_base.empty()) {
    tmp_base = "/tmp";
  }
  std::string tmpl =
      (tmp_base / (std::string{fallback_prefix} + "-XXXXXX")).generic_string();
  if (char* made = ::mkdtemp(tmpl.data()); made != nullptr) {
    fallback_spill_dir = made;
    return fallback_spill_dir;
  }
  return {};
}

std::string FormatByteSize(std::uint64_t bytes) {
  if (bytes < kKiB) {
    return std::to_string(bytes) + "B";
  }
  if (bytes < kMiB) {
    return FormatScaledSize(bytes, kKiB, 'K');
  }
  if (bytes < kGiB) {
    return FormatScaledSize(bytes, kMiB, 'M');
  }
  return FormatScaledSize(bytes, kGiB, 'G');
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
  if (ec) {
    return;
  }

  const fs::path log_file =
      session_dir /
      (SanitizeSpillSegment(outcome.tool_call_id, "call") + ".log");
  pike::UniqueFd fd{
      ::open(log_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)};
  if (!fd || !pike::WriteAllFd(fd.Get(), source, "spillover log").has_value() ||
      fd.Close() != 0) {
    return;
  }

  const std::size_t half_cap =
      source.size() > 2U ? (source.size() - 1U) / 2U : 0U;
  const std::size_t side_budget =
      std::min<std::size_t>(kSpillHeadTailBudgetBytes, half_cap);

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
  if (!formatted.empty() && formatted.back() != '\n') {
    formatted.push_back('\n');
  }
  formatted.append("[... ");
  formatted.append(std::to_string(omitted.size()));
  formatted.append(" bytes / ");
  formatted.append(std::to_string(omitted_lines));
  formatted.append(" lines omitted — full output saved at ");
  formatted.append(log_path_str);
  formatted.append(" ...]\n");
  formatted.append(tail);

  outcome.spilled_output_path = log_path_str;
  outcome.raw_byte_size = source.size();
  outcome.content = std::move(formatted);
}

RollingSpillSink::RollingSpillSink(RollingSpillConfig config)
    : config_(std::move(config)) {}

RollingSpillSink::~RollingSpillSink() noexcept = default;

bool RollingSpillSink::Materialize(std::string_view initial_content) {
  if (binary_ || spill_error_.has_value()) {
    return false;
  }
  if (materialized_) {
    return true;
  }

  std::error_code ec;
  fs::path dir_path = config_.spill_dir;
  if (dir_path.empty()) {
    dir_path = fs::temp_directory_path(ec);
    if (ec || dir_path.empty()) {
      spill_error_ = "unable to resolve temp spill directory";
      return false;
    }
  }
  (void)fs::create_directories(dir_path, ec);
  if (ec) {
    spill_error_ = "failed to create spill directory: " + ec.message();
    return false;
  }

  const std::string stem = SanitizeSpillSegment(config_.file_stem, "call");
  const fs::path full_path = dir_path / (stem + ".log");
  const std::string path_str = full_path.generic_string();

  const int raw_fd =
      ::open(path_str.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (raw_fd < 0) {
    spill_error_ =
        std::string{"failed to open spill file: "} + std::strerror(errno);
    return false;
  }

  fd_.Reset(raw_fd);
  spill_path_ = path_str;
  materialized_ = true;
  file_size_ = 0U;

  if (!initial_content.empty()) {
    Append(initial_content);
  }
  return !spill_error_.has_value();
}

void RollingSpillSink::Append(std::string_view data) {
  if (!materialized_ || binary_ || spill_error_.has_value() || data.empty()) {
    return;
  }
  if (!WriteAllToFd(fd_.Get(), data)) {
    (void)fd_.Close();
    materialized_ = false;
    return;
  }
  file_size_ += data.size();
  if (config_.compact_watermark_bytes > 0U &&
      file_size_ >= config_.compact_watermark_bytes) {
    if (!Compact()) {
      (void)fd_.Close();
      materialized_ = false;
    }
  }
}

void RollingSpillSink::MarkBinary() noexcept {
  binary_ = true;
  (void)fd_.Close();
  if (spill_path_.has_value() && !spill_path_->empty()) {
    std::error_code ec;
    (void)fs::remove(*spill_path_, ec);
  }
  spill_path_.reset();
  materialized_ = false;
  file_size_ = 0U;
}

void RollingSpillSink::Finish() noexcept { (void)fd_.Close(); }

bool RollingSpillSink::WriteAllToFd(int fd, std::string_view data) {
  int err_no = 0;
  if (!WriteAllRawFd(fd, data, err_no)) {
    spill_error_ =
        std::string{"failed writing spill file: "} + std::strerror(err_no);
    return false;
  }
  return true;
}

bool RollingSpillSink::Compact() {
  if (!fd_ || !spill_path_.has_value()) {
    return false;
  }
  const std::string target_path = *spill_path_;
  const std::uint64_t head_end =
      preserved_head_end_ > 0U
          ? std::min(preserved_head_end_, file_size_)
          : AlignHeadEnd(fd_.Get(), config_.head_bytes, file_size_);
  const std::uint64_t raw_tail_start = file_size_ > config_.tail_bytes
                                           ? (file_size_ - config_.tail_bytes)
                                           : head_end;
  const std::uint64_t tail_start =
      AlignTailStart(fd_.Get(), std::max(head_end, raw_tail_start), file_size_);
  if (tail_start <= head_end) {
    return true;
  }

  const std::uint64_t gap_bytes = tail_start - head_end;
  const std::uint64_t elided_content_now =
      gap_bytes > prev_marker_bytes_ ? (gap_bytes - prev_marker_bytes_) : 0U;
  const std::uint64_t new_total_elided =
      spill_elided_bytes_ + elided_content_now;
  const std::string marker =
      "[Output file truncated: " + std::to_string(new_total_elided) +
      " bytes elided from middle]\n";
  const std::uint64_t tail_len = file_size_ - tail_start;

  std::string tmp_template = target_path + ".compact.XXXXXX";
  const int raw_tmp = ::mkostemp(tmp_template.data(), O_CLOEXEC);
  if (raw_tmp < 0) {
    spill_error_ = std::string{"failed creating compaction temp file: "} +
                   std::strerror(errno);
    return false;
  }
  pike::UniqueFd tmp_fd{raw_tmp};
  struct TempCleanupGuard {
    explicit TempCleanupGuard(std::string p) : path(std::move(p)) {}
    ~TempCleanupGuard() noexcept {
      if (active && !path.empty()) {
        std::error_code ec;
        (void)fs::remove(path, ec);
      }
    }
    TempCleanupGuard(const TempCleanupGuard&) = delete;
    TempCleanupGuard& operator=(const TempCleanupGuard&) = delete;
    TempCleanupGuard(TempCleanupGuard&&) = delete;
    TempCleanupGuard& operator=(TempCleanupGuard&&) = delete;
    std::string path{};
    bool active{true};
  } cleanup{tmp_template};

  int copy_errno = 0;
  if (!CopyRangeBetweenFds(fd_.Get(), 0U, tmp_fd.Get(), head_end,
                           config_.force_copy_fallback, copy_errno)) {
    spill_error_ = std::string{"failed compacting spill head: "} +
                   std::strerror(copy_errno);
    return false;
  }
  if (!WriteAllToFd(tmp_fd.Get(), marker)) {
    return false;
  }
  if (!CopyRangeBetweenFds(fd_.Get(), tail_start, tmp_fd.Get(), tail_len,
                           config_.force_copy_fallback, copy_errno)) {
    spill_error_ = std::string{"failed compacting spill tail: "} +
                   std::strerror(copy_errno);
    return false;
  }

  if (::rename(tmp_template.c_str(), target_path.c_str()) != 0) {
    spill_error_ = std::string{"failed swapping compacted spill file: "} +
                   std::strerror(errno);
    return false;
  }

  cleanup.active = false;
  fd_ = std::move(tmp_fd);
  file_size_ = head_end + marker.size() + tail_len;
  spill_elided_bytes_ = new_total_elided;
  preserved_head_end_ = head_end;
  prev_marker_bytes_ = marker.size();
  return true;
}

namespace {

constexpr std::string_view kSpillEmDash = "\xE2\x80\x94";

std::uint64_t CeilingTokens(std::uint64_t token_quarters) noexcept {
  return (token_quarters + 3U) / 4U;
}

// Single-pass reverse UTF-8 tail slicing: returns the suffix of `text` whose
// codepoints <= `max_chars` and token_quarters <= `max_quarters`, aligned
// cleanly to a UTF-8 codepoint boundary without scanning the dropped prefix.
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
    std::size_t back = 0U;
    while (cp_start > 0U && back < 3U &&
           pike::utf8::IsContinuationByte(
               static_cast<unsigned char>(text[cp_start]))) {
      --cp_start;
      ++back;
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
  std::string note;
  if (total_lines == 1U) {
    note = "[Output truncated: 1 line (" + FormatByteSize(total_bytes) + ").";
  } else {
    note = "[Output truncated: showing " + std::to_string(kept_lines) + " of " +
           std::to_string(total_lines) + " lines (" +
           FormatByteSize(total_bytes) + ").";
  }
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

}  // namespace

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

std::string OutputShaper::FeedRaw(std::string_view raw_chunk,
                                  bool capture_live) {
  if (finished_) {
    return {};
  }
  std::string live_delta;
  const std::string sanitized =
      sanitizer_.Feed(raw_chunk, capture_live ? &live_delta : nullptr);
  if (sanitizer_.IsBinary()) {
    spill_.MarkBinary();
    in_memory_raw_.clear();
    head_.Clear();
    tail_.Clear();
    cur_line_head_.clear();
    recycled_line_buf_.clear();
    first_line_mega_head_.clear();
    mega_line_tail_.clear();
    return {};
  }
  if (!sanitized.empty()) {
    ConsumeSanitized(sanitized);
  }
  return live_delta;
}

std::string OutputShaper::FlushLive(bool capture_live) {
  if (flushed_) {
    return {};
  }
  flushed_ = true;
  std::string live_delta;
  const std::string sanitized =
      sanitizer_.Flush(capture_live ? &live_delta : nullptr);
  if (sanitizer_.IsBinary()) {
    spill_.MarkBinary();
    return {};
  }
  if (!sanitized.empty()) {
    ConsumeSanitized(sanitized);
  }
  return live_delta;
}

void OutputShaper::MaterializeSpill() {
  if (sanitizer_.IsBinary() || spill_.IsMaterialized()) {
    return;
  }
  (void)spill_.Materialize(in_memory_raw_);
  in_memory_raw_.clear();
  in_memory_raw_.shrink_to_fit();
}

void OutputShaper::ConsumeSanitized(std::string_view sanitized) {
  if (spill_.IsMaterialized()) {
    spill_.Append(sanitized);
  } else if (!overflowed_) {
    in_memory_raw_.append(sanitized);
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

void OutputShaper::AppendToCurrentLine(std::string_view seg) {
  if (total_lines_ >= 1U && first_line_was_mega_) {
    first_line_was_mega_ = false;
    first_line_mega_head_.clear();
    mega_line_tail_.clear();
    mega_line_tail_chars_ = 0U;
    mega_line_tail_quarters_ = 0U;
  }

  cur_line_active_ = true;
  if (seg.empty()) {
    return;
  }

  const read_kernel::CodepointSlice seg_m =
      read_kernel::MeasureUtf8Segment(seg);
  cur_line_total_chars_ += seg_m.codepoints;
  cur_line_total_quarters_ += seg_m.token_quarters;

  if (cur_line_head_chars_ < budget_.per_line_cap) {
    const std::uint64_t room = budget_.per_line_cap - cur_line_head_chars_;
    if (seg_m.codepoints <= room) {
      cur_line_head_.append(seg);
      cur_line_head_chars_ += seg_m.codepoints;
      cur_line_head_quarters_ += seg_m.token_quarters;
    } else {
      const read_kernel::CodepointSlice keep =
          read_kernel::SkipUtf8Codepoints(seg, room);
      cur_line_head_.append(seg.substr(0U, keep.byte_len));
      cur_line_head_chars_ += keep.codepoints;
      cur_line_head_quarters_ += keep.token_quarters;
    }
  }

  // Maintain rolling tail ONLY while still on line 1 (single mega-line case).
  if (total_lines_ == 0U) {
    const std::uint64_t mega_cap =
        std::min(budget_.max_chars, budget_.per_line_cap);
    const std::size_t max_tail_bytes =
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

void OutputShaper::CommitCurrentLine(bool had_newline) {
  ++total_lines_;
  const bool capped = cur_line_total_chars_ > budget_.per_line_cap;
  if (capped) {
    any_line_capped_ = true;
  }

  if (total_lines_ == 1U &&
      (capped || cur_line_total_chars_ > budget_.max_chars ||
       cur_line_total_quarters_ > max_token_quarters_)) {
    first_line_was_mega_ = true;
    first_line_mega_head_ = cur_line_head_;
    first_line_total_chars_ = cur_line_total_chars_;
    first_line_had_newline_ = had_newline;
  } else if (total_lines_ >= 2U) {
    first_line_was_mega_ = false;
    first_line_mega_head_.clear();
    mega_line_tail_.clear();
    mega_line_tail_chars_ = 0U;
    mega_line_tail_quarters_ = 0U;
  }

  ShapedLine line{
      .line_number = total_lines_,
      .text = std::move(cur_line_head_),
      .chars = cur_line_head_chars_,
      .token_quarters = cur_line_head_quarters_,
      .had_newline = had_newline,
      .line_capped = capped,
  };
  if (capped) {
    line.text.append("... [line truncated]");
  }
  if (had_newline) {
    line.text.push_back('\n');
  }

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

void OutputShaper::TriggerOverflow() {
  if (overflowed_) {
    return;
  }
  overflowed_ = true;
  if (!spill_.IsMaterialized() && !sanitizer_.IsBinary()) {
    (void)spill_.Materialize(in_memory_raw_);
  }
  in_memory_raw_.clear();
  in_memory_raw_.shrink_to_fit();

  std::deque<ShapedLine> existing = std::move(head_.lines);
  head_.Clear();
  for (ShapedLine& line : existing) {
    PushOverflowLine(std::move(line));
  }
}

void OutputShaper::PushOverflowLine(ShapedLine line) {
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
  TrimTailBudget();
}

void OutputShaper::TrimTailBudget() {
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
    if (had_nl) {
      payload.remove_suffix(1U);
    }
    const read_kernel::CodepointSlice slice = read_kernel::SliceUtf8ToBudget(
        payload, tail_max_chars_, tail_max_quarters_);
    std::string trimmed{payload.substr(0U, slice.byte_len)};
    if (slice.byte_len < payload.size()) {
      trimmed += "... [line truncated]";
      only.line_capped = true;
      any_line_capped_ = true;
    }
    if (had_nl) {
      trimmed.push_back('\n');
    }
    only.text = std::move(trimmed);
    only.chars = slice.codepoints;
    only.token_quarters = slice.token_quarters;
    tail_.chars = only.chars;
    tail_.quarters = only.token_quarters;
  }
}

BashOutputSummary OutputShaper::Snapshot() const {
  return BuildSummary(/*include_live_pending=*/true);
}

BashOutputSummary OutputShaper::Finish() {
  if (!flushed_) {
    (void)FlushLive();
  }
  finished_ = true;

  if (sanitizer_.IsBinary()) {
    spill_.MarkBinary();
    return BashOutputSummary{
        .body = "[binary output suppressed: " +
                FormatByteSize(sanitizer_.TotalBytes()) + "]",
        .truncated = false,
        .binary = true,
        .lossy = sanitizer_.IsLossy(),
        .total_bytes = sanitizer_.TotalBytes(),
        .total_lines = 0U,
    };
  }

  if (cur_line_active_) {
    CommitCurrentLine(/*had_newline=*/false);
  }
  spill_.Finish();
  return BuildSummary(/*include_live_pending=*/false);
}

BashOutputSummary OutputShaper::BuildSummary(bool include_live_pending) const {
  if (sanitizer_.IsBinary()) {
    return BashOutputSummary{
        .body = "[binary output suppressed: " +
                FormatByteSize(sanitizer_.TotalBytes()) + "]",
        .truncated = false,
        .binary = true,
        .lossy = sanitizer_.IsLossy(),
        .total_bytes = sanitizer_.TotalBytes(),
        .total_lines = 0U,
    };
  }

  BashOutputSummary summary{
      .truncated = overflowed_,
      .binary = false,
      .lossy = sanitizer_.IsLossy(),
      .total_bytes = sanitizer_.TotalBytes(),
      .total_lines = total_lines_,
      .spill_elided_bytes = spill_.SpillElidedBytes(),
      .spill_path = spill_.SpillPath(),
      .spill_error = spill_.SpillError(),
  };

  if (!overflowed_) {
    for (const ShapedLine& line : head_.lines) {
      summary.body.append(line.text);
    }
    std::uint64_t used_lines = total_lines_;
    std::uint64_t used_chars = head_.chars;
    std::uint64_t used_quarters = head_.quarters;
    if (include_live_pending) {
      std::string_view pending;
      if (cur_line_active_ && !cur_line_head_.empty()) {
        pending = cur_line_head_;
      } else if (!sanitizer_.PendingLine().empty()) {
        pending = sanitizer_.PendingLine();
      }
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
    const std::uint64_t eff_q = max_token_quarters_;
    const std::uint64_t h_chars =
        std::max<std::uint64_t>(1U, eff_chars / kHeadBudgetDivisor);
    const std::uint64_t h_q =
        std::max<std::uint64_t>(4U, eff_q / kHeadBudgetDivisor);
    const std::uint64_t t_chars =
        eff_chars > h_chars ? (eff_chars - h_chars) : 0U;
    const std::uint64_t t_q = eff_q > h_q ? (eff_q - h_q) : 0U;

    const read_kernel::CodepointSlice head_slice =
        read_kernel::SliceUtf8ToBudget(first_line_mega_head_, h_chars, h_q);
    std::size_t tail_start = mega_line_tail_.size();
    const read_kernel::CodepointSlice tail_slice =
        SliceUtf8SuffixToBudget(mega_line_tail_, t_chars, t_q, tail_start);

    const std::uint64_t kept_chars =
        head_slice.codepoints + tail_slice.codepoints;
    const std::uint64_t omitted_chars =
        first_line_total_chars_ > kept_chars
            ? (first_line_total_chars_ - kept_chars)
            : 0U;

    summary.body.append(first_line_mega_head_.substr(0U, head_slice.byte_len));
    summary.body.append("\n[... ");
    summary.body.append(std::to_string(omitted_chars));
    summary.body.append(" chars omitted from line 1 ...]\n");
    summary.body.append(mega_line_tail_.substr(tail_start));
    if (first_line_had_newline_) {
      summary.body.push_back('\n');
    }
    summary.budget_used = BudgetUsage{
        .lines = 1U,
        .chars = kept_chars,
        .est_tokens = CeilingTokens(head_slice.token_quarters +
                                    tail_slice.token_quarters),
    };
    summary.truncation_note = FormatTruncationHint(
        /*kept_lines=*/1U, /*total_lines=*/1U, summary.total_bytes,
        /*hint_offset=*/1U, /*hint_limit=*/1U, summary.spill_path,
        summary.spill_elided_bytes);
    return summary;
  }

  for (const ShapedLine& line : head_.lines) {
    summary.body.append(line.text);
  }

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
    summary.body.append("[... ");
    summary.body.append(std::to_string(omitted_lines));
    summary.body.append(omitted_lines == 1U ? " line omitted (line "
                                            : " lines omitted (lines ");
    summary.body.append(std::to_string(first_omitted));
    if (omitted_lines > 1U) {
      summary.body.push_back('-');
      summary.body.append(std::to_string(last_omitted));
    }
    summary.body.append(" of ");
    summary.body.append(std::to_string(total_lines_));
    summary.body.append(") ...]\n");
  }

  for (const ShapedLine& line : tail_.lines) {
    summary.body.append(line.text);
  }

  const std::uint64_t kept_lines = head_.lines.size() + tail_.lines.size();
  summary.budget_used = BudgetUsage{
      .lines = kept_lines,
      .chars = head_.chars + tail_.chars,
      .est_tokens = CeilingTokens(head_.quarters + tail_.quarters),
  };
  const std::uint64_t hint_offset = omitted_lines > 0U ? first_omitted : 1U;
  const std::uint64_t hint_limit =
      omitted_lines > 0U
          ? std::min<std::uint64_t>(omitted_lines, kDefaultMaxLines)
          : std::min<std::uint64_t>(std::max<std::uint64_t>(1U, total_lines_),
                                    kDefaultMaxLines);
  summary.truncation_note = FormatTruncationHint(
      kept_lines, total_lines_, summary.total_bytes, hint_offset, hint_limit,
      summary.spill_path, summary.spill_elided_bytes);
  return summary;
}

}  // namespace pike::tools::bash_kernel
