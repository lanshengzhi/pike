#include "BashOutput.hpp"

#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools::detail {

namespace {

constexpr std::string_view kUtf8Replacement = "\xEF\xBF\xBD";
constexpr std::string_view kLineTruncatedMarker = "... [line truncated]";
constexpr std::size_t kSpillMarginBytes = std::size_t{64} * 1024;
constexpr std::size_t kReadChunkSize = 8192;

bool IsContinuationByte(unsigned char byte) noexcept {
  return (byte & 0xC0u) == 0x80u;
}

std::size_t Utf8SequenceLength(unsigned char lead) noexcept {
  if (lead < 0x80u) {
    return 1;
  }
  if (lead >= 0xC2u && lead <= 0xDFu) {
    return 2;
  }
  if (lead >= 0xE0u && lead <= 0xEFu) {
    return 3;
  }
  if (lead >= 0xF0u && lead <= 0xF4u) {
    return 4;
  }
  return 1;
}

bool IsValidUtf8Sequence(const unsigned char* bytes,
                         std::size_t length) noexcept {
  if (length < 1 || length > 4 || Utf8SequenceLength(bytes[0]) != length) {
    return false;
  }
  if (length == 1) {
    return bytes[0] > 0 && bytes[0] < 0x80u;
  }
  std::uint32_t codepoint = 0;
  if (length == 2) {
    codepoint = static_cast<std::uint32_t>(bytes[0] & 0x1Fu);
  } else if (length == 3) {
    codepoint = static_cast<std::uint32_t>(bytes[0] & 0x0Fu);
  } else {
    codepoint = static_cast<std::uint32_t>(bytes[0] & 0x07u);
  }
  for (std::size_t i = 1; i < length; ++i) {
    if (!IsContinuationByte(bytes[i])) {
      return false;
    }
    codepoint =
        (codepoint << 6u) | static_cast<std::uint32_t>(bytes[i] & 0x3Fu);
  }
  constexpr std::array<std::uint32_t, 5> kMinimumCodepoint = {0, 0, 0x80u,
                                                              0x800u, 0x10000u};
  if (codepoint < kMinimumCodepoint[length]) {
    return false;
  }
  if ((codepoint >= 0xD800u && codepoint <= 0xDFFFu) || codepoint > 0x10FFFFu) {
    return false;
  }
  return true;
}

void AppendReplacements(std::string& out, std::size_t count) {
  for (std::size_t i = 0; i < count; ++i) {
    out.append(kUtf8Replacement);
  }
}

std::size_t FindUtf8SafeCut(std::string_view line, std::size_t max_bytes) {
  if (line.size() <= max_bytes || max_bytes == 0) {
    return std::min(line.size(), max_bytes);
  }
  // If the first dropped byte is a UTF-8 continuation byte, step back to its
  // lead byte so we never split a valid multi-byte codepoint.
  const auto next_byte = static_cast<unsigned char>(line[max_bytes]);
  if (!IsContinuationByte(next_byte)) {
    return max_bytes;
  }
  std::size_t lead = max_bytes - 1;
  std::size_t walked = 0;
  while (lead > 0 && walked < 3 &&
         IsContinuationByte(static_cast<unsigned char>(line[lead]))) {
    --lead;
    ++walked;
  }
  const auto lead_byte = static_cast<unsigned char>(line[lead]);
  const std::size_t seq_len = Utf8SequenceLength(lead_byte);
  if (seq_len > 1 && lead + seq_len > max_bytes &&
      lead + seq_len <= line.size()) {
    std::array<unsigned char, 4> seq{};
    for (std::size_t i = 0; i < seq_len; ++i) {
      seq[i] = static_cast<unsigned char>(line[lead + i]);
    }
    if (IsValidUtf8Sequence(seq.data(), seq_len)) {
      return lead;
    }
  }
  return max_bytes;
}

std::size_t CountNewlines(std::string_view data) noexcept {
  std::size_t count = 0;
  std::size_t pos = 0;
  while ((pos = data.find('\n', pos)) != std::string_view::npos) {
    ++count;
    ++pos;
  }
  return count;
}

std::size_t LineCountOf(std::size_t newlines, bool has_partial_line) noexcept {
  return newlines + (has_partial_line ? 1u : 0u);
}

// Single-threaded RAII process-exit registry for spill files so they stay
// readable for `read` during the session and are unlinked on normal exit.
struct SpillFileRegistry {
  std::vector<std::string> files{};

  SpillFileRegistry() = default;
  SpillFileRegistry(const SpillFileRegistry&) = delete;
  SpillFileRegistry& operator=(const SpillFileRegistry&) = delete;
  SpillFileRegistry(SpillFileRegistry&&) = delete;
  SpillFileRegistry& operator=(SpillFileRegistry&&) = delete;

  ~SpillFileRegistry() noexcept {
    for (const std::string& path : files) {
      if (!path.empty()) {
        (void)::unlink(path.c_str());
      }
    }
    files.clear();
  }
};

std::vector<std::string>& TrackedSpillFiles() {
  static SpillFileRegistry registry{};
  return registry.files;
}

void RegisterSpillFile(const std::string& path) {
  TrackedSpillFiles().push_back(path);
}

void UntrackSpillFile(std::string_view path) noexcept {
  std::vector<std::string>& files = TrackedSpillFiles();
  for (std::size_t i = 0; i < files.size(); ++i) {
    if (files[i] == path) {
      files[i] = std::move(files.back());
      files.pop_back();
      return;
    }
  }
}

}  // namespace

int CreateTrackedTempFile(std::string_view prefix, std::string_view extension,
                          std::string& path_out) {
  std::string tmpl = "/tmp/";
  tmpl.append(prefix);
  tmpl += "-XXXXXX";
  tmpl.append(extension);
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  const int suffix_len = static_cast<int>(extension.size());
  const int fd = ::mkstemps(buf.data(), suffix_len);
  if (fd < 0) {
    return -1;
  }
  (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
  path_out = buf.data();
  RegisterSpillFile(path_out);
  return fd;
}

namespace {

bool WriteAllFd(int fd, std::string_view data) noexcept {
  std::size_t offset = 0;
  while (offset < data.size()) {
    const ssize_t n = ::write(fd, data.data() + offset, data.size() - offset);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    offset += static_cast<std::size_t>(n);
  }
  return true;
}

bool PreadRange(int fd, off_t start, std::size_t bytes_to_read,
                std::string& out) {
  out.clear();
  out.reserve(bytes_to_read);
  std::array<char, kReadChunkSize> chunk{};
  while (out.size() < bytes_to_read) {
    const std::size_t remaining = bytes_to_read - out.size();
    const std::size_t want = std::min(remaining, chunk.size());
    const ssize_t n =
        ::pread(fd, chunk.data(), want, start + static_cast<off_t>(out.size()));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (n == 0) {
      break;
    }
    out.append(chunk.data(), static_cast<std::size_t>(n));
  }
  return true;
}

struct SliceResult {
  std::string data{};
  std::size_t kept_bytes{0};
  std::size_t kept_lines{0};
};

std::optional<SliceResult> ReadHeadSlice(int fd, std::size_t cap_bytes,
                                         std::size_t cap_lines,
                                         std::size_t limit_offset) {
  SliceResult res;
  const std::size_t bytes_to_read = std::min(cap_bytes, limit_offset);
  if (bytes_to_read == 0 || cap_lines == 0) {
    return res;
  }
  if (!PreadRange(fd, 0, bytes_to_read, res.data)) {
    return std::nullopt;
  }

  std::size_t last_newline = res.data.size();
  while (last_newline > 0 && res.data[last_newline - 1] != '\n') {
    --last_newline;
  }
  if (last_newline == 0) {
    res.data.clear();
    return res;
  }
  res.data.resize(last_newline);

  std::size_t lines = CountNewlines(res.data);
  if (lines > cap_lines) {
    std::size_t lines_seen = 0;
    std::size_t offset = 0;
    while (offset < res.data.size() && lines_seen < cap_lines) {
      if (res.data[offset] == '\n') {
        ++lines_seen;
      }
      ++offset;
    }
    res.data.resize(offset);
    lines = cap_lines;
  }
  res.kept_bytes = res.data.size();
  res.kept_lines = lines;
  return res;
}

std::optional<SliceResult> ReadTailSlice(int fd, std::size_t total_file_bytes,
                                         std::size_t cap_bytes,
                                         std::size_t cap_lines) {
  SliceResult res;
  if (total_file_bytes == 0 || cap_bytes == 0 || cap_lines == 0) {
    return res;
  }
  const std::size_t bytes_to_read = std::min(total_file_bytes, cap_bytes);
  const auto start = static_cast<off_t>(total_file_bytes - bytes_to_read);

  bool needs_alignment = false;
  if (start > 0) {
    char prev_byte = '\0';
    ssize_t n = -1;
    do {
      n = ::pread(fd, &prev_byte, 1, start - 1);
    } while (n < 0 && errno == EINTR);
    needs_alignment = (n != 1) || (prev_byte != '\n');
  }

  if (!PreadRange(fd, start, bytes_to_read, res.data)) {
    return std::nullopt;
  }

  if (needs_alignment && !res.data.empty()) {
    const std::size_t nl = res.data.find('\n');
    if (nl != std::string::npos && nl + 1 < res.data.size()) {
      res.data.erase(0, nl + 1);
    } else {
      // Mid-line slice on a single giant line: advance past up to 3 leading
      // UTF-8 continuation bytes so we start on a clean codepoint boundary.
      std::size_t skip = 0;
      while (skip < res.data.size() && skip < 3u &&
             IsContinuationByte(static_cast<unsigned char>(res.data[skip]))) {
        ++skip;
      }
      if (skip > 0 && skip < res.data.size()) {
        res.data.erase(0, skip);
      }
    }
  }

  const std::size_t newlines = CountNewlines(res.data);
  std::size_t line_count =
      newlines + (!res.data.empty() && res.data.back() != '\n' ? 1u : 0u);
  if (line_count > cap_lines) {
    std::size_t lines_to_skip = line_count - cap_lines;
    std::size_t offset = 0;
    while (lines_to_skip > 0 && offset < res.data.size()) {
      if (res.data[offset] == '\n') {
        --lines_to_skip;
      }
      ++offset;
    }
    res.data.erase(0, offset);
    line_count = cap_lines;
  }

  res.kept_bytes = res.data.size();
  res.kept_lines = line_count;
  return res;
}

}  // namespace

std::string SanitizeUtf8(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  std::array<unsigned char, 4> pending{};
  std::size_t pending_len = 0;

  for (const char ch : input) {
    const auto byte = static_cast<unsigned char>(ch);
    if (pending_len > 0) {
      if (IsContinuationByte(byte)) {
        pending[pending_len++] = byte;
        const std::size_t seq_len = Utf8SequenceLength(pending[0]);
        if (pending_len < seq_len) {
          continue;
        }
        if (IsValidUtf8Sequence(pending.data(), seq_len)) {
          out.append(reinterpret_cast<const char*>(pending.data()), seq_len);
        } else {
          AppendReplacements(out, pending_len);
        }
        pending_len = 0;
        continue;
      }
      AppendReplacements(out, pending_len);
      pending_len = 0;
    }

    if (byte == 0) {
      AppendReplacements(out, 1);
      continue;
    }
    if (byte < 0x80u) {
      out.push_back(static_cast<char>(byte));
      continue;
    }
    const std::size_t seq_len = Utf8SequenceLength(byte);
    if (seq_len == 1) {
      AppendReplacements(out, 1);
      continue;
    }
    pending[0] = byte;
    pending_len = 1;
  }

  if (pending_len > 0) {
    AppendReplacements(out, pending_len);
  }
  return out;
}

std::string CapLineLengths(std::string_view input, std::size_t max_line_bytes) {
  if (max_line_bytes == 0) {
    return std::string{input};
  }
  std::string out;
  out.reserve(input.size());
  std::size_t offset = 0;
  while (offset < input.size()) {
    const std::size_t nl = input.find('\n', offset);
    const std::size_t line_end =
        nl == std::string_view::npos ? input.size() : nl;
    const std::string_view line = input.substr(offset, line_end - offset);
    if (line.size() > max_line_bytes) {
      const std::size_t cut = FindUtf8SafeCut(line, max_line_bytes);
      out.append(line.substr(0, cut));
      out.append(kLineTruncatedMarker);
    } else {
      out.append(line);
    }
    if (nl != std::string_view::npos) {
      out.push_back('\n');
      offset = nl + 1;
    } else {
      offset = input.size();
    }
  }
  return out;
}

std::string SanitizeBashText(std::string_view input,
                             std::size_t max_line_bytes) {
  return CapLineLengths(SanitizeUtf8(input), max_line_bytes);
}

std::string FormatByteSize(std::size_t bytes) {
  if (bytes < 1024u) {
    return std::to_string(bytes) + "B";
  }
  if (bytes < std::size_t{10} * 1024u) {
    return std::format("{:.1f}K", static_cast<double>(bytes) / 1024.0);
  }
  if (bytes < std::size_t{1024} * 1024u) {
    return std::to_string((bytes + 512u) / 1024u) + "K";
  }
  if (bytes < std::size_t{10} * 1024u * 1024u) {
    return std::format("{:.1f}M",
                       static_cast<double>(bytes) / (1024.0 * 1024.0));
  }
  return std::to_string((bytes + (std::size_t{512} * 1024u)) /
                        (std::size_t{1024} * 1024u)) +
         "M";
}

void RemoveTrackedSpillFile(std::string_view path) {
  if (path.empty()) {
    return;
  }
  const std::string copy{path};
  (void)::unlink(copy.c_str());
  UntrackSpillFile(copy);
}

BashOutputAccumulator::BashOutputAccumulator(BashOutputLimits limits)
    : limits_(limits) {
  if (limits_.hard_drain_limit_bytes == 0) {
    limits_.hard_drain_limit_bytes = kDefaultBashDrainLimitBytes;
  }
  if (limits_.max_lines == 0) {
    limits_.max_lines = kDefaultBashMaxLines;
  }
  // Spill must precede the hard drain limit so runaway producers are always
  // spilled and reported as truncated.
  const std::size_t max_mem_cap =
      limits_.hard_drain_limit_bytes > kSpillMarginBytes
          ? limits_.hard_drain_limit_bytes - kSpillMarginBytes
          : limits_.hard_drain_limit_bytes;
  memory_cap_bytes_ = std::min(limits_.max_bytes, max_mem_cap);
}

BashOutputAccumulator::~BashOutputAccumulator() noexcept {
  if (!finished_) {
    UnlinkAndCloseSpill();
  } else {
    CloseSpillFd();
  }
}

void BashOutputAccumulator::CloseSpillFd() noexcept { (void)spill_fd_.Close(); }

void BashOutputAccumulator::UnlinkAndCloseSpill() noexcept {
  if (!spill_path_.empty()) {
    (void)::unlink(spill_path_.c_str());
    UntrackSpillFile(spill_path_);
    spill_path_.clear();
  }
  CloseSpillFd();
}

void BashOutputAccumulator::WriteAllToSpill(std::string_view data) {
  if (data.empty() || spill_write_failed_ || !spill_fd_) {
    return;
  }
  if (!WriteAllFd(spill_fd_.Get(), data)) {
    spill_write_failed_ = true;
    return;
  }
  spill_written_bytes_ += data.size();
  spill_newlines_ += CountNewlines(data);
  spill_has_partial_line_ = (data.back() != '\n');
}

std::size_t BashOutputAccumulator::MemoryLineCount() const noexcept {
  return LineCountOf(stdout_newlines_, stdout_has_partial_line_) +
         LineCountOf(stderr_newlines_, stderr_has_partial_line_);
}

void BashOutputAccumulator::SpillToDisk() {
  // Mark the attempt before opening so a failure is not retried on every chunk.
  spilled_ = true;
  spill_fd_.Reset(CreateTrackedTempFile("pike-bash", ".log", spill_path_));
  if (!spill_fd_) {
    spill_write_failed_ = true;
    return;
  }
  if (!stdout_memory_.empty()) {
    WriteAllToSpill(stdout_memory_);
    if (!stderr_memory_.empty() && stdout_memory_.back() != '\n') {
      WriteAllToSpill("\n");
    }
  }
  if (!stderr_memory_.empty()) {
    WriteAllToSpill(stderr_memory_);
  }
  stdout_memory_.clear();
  stdout_memory_.shrink_to_fit();
  stderr_memory_.clear();
  stderr_memory_.shrink_to_fit();
}

void BashOutputAccumulator::Append(pike::ProcDriver::Stream stream,
                                   std::string_view data) {
  if (data.empty()) {
    return;
  }
  if (!binary_ && data.find('\0') != std::string_view::npos) {
    binary_ = true;
    UnlinkAndCloseSpill();
    stdout_memory_.clear();
    stdout_memory_.shrink_to_fit();
    stderr_memory_.clear();
    stderr_memory_.shrink_to_fit();
  }

  const std::size_t prev_total = total_bytes_;
  total_bytes_ += data.size();
  if (total_bytes_ >= limits_.hard_drain_limit_bytes) {
    drain_limit_reached_ = true;
  }

  if (binary_) {
    return;
  }

  // Cap bytes written to disk/memory at hard_drain_limit_bytes so runaway
  // producers cannot fill /tmp while their process group is being killed.
  std::size_t accept = data.size();
  if (prev_total >= limits_.hard_drain_limit_bytes) {
    accept = 0;
  } else if (prev_total + accept > limits_.hard_drain_limit_bytes) {
    accept = limits_.hard_drain_limit_bytes - prev_total;
  }
  const std::string_view accepted = data.substr(0, accept);
  if (accepted.empty()) {
    return;
  }

  if (spilled_) {
    WriteAllToSpill(accepted);
    return;
  }

  const std::size_t next_bytes =
      stdout_memory_.size() + stderr_memory_.size() + accepted.size();
  const std::size_t chunk_newlines = CountNewlines(accepted);
  const bool chunk_partial = (accepted.back() != '\n');
  const std::size_t next_stdout_nl = stream == pike::ProcDriver::Stream::kStdout
                                         ? stdout_newlines_ + chunk_newlines
                                         : stdout_newlines_;
  const bool next_stdout_partial = stream == pike::ProcDriver::Stream::kStdout
                                       ? chunk_partial
                                       : stdout_has_partial_line_;
  const std::size_t next_stderr_nl = stream == pike::ProcDriver::Stream::kStderr
                                         ? stderr_newlines_ + chunk_newlines
                                         : stderr_newlines_;
  const bool next_stderr_partial = stream == pike::ProcDriver::Stream::kStderr
                                       ? chunk_partial
                                       : stderr_has_partial_line_;
  const std::size_t next_lines =
      LineCountOf(next_stdout_nl, next_stdout_partial) +
      LineCountOf(next_stderr_nl, next_stderr_partial);

  if (next_bytes <= memory_cap_bytes_ && next_lines <= limits_.max_lines) {
    if (stream == pike::ProcDriver::Stream::kStdout) {
      stdout_memory_.append(accepted.data(), accepted.size());
      stdout_newlines_ = next_stdout_nl;
      stdout_has_partial_line_ = next_stdout_partial;
    } else {
      stderr_memory_.append(accepted.data(), accepted.size());
      stderr_newlines_ = next_stderr_nl;
      stderr_has_partial_line_ = next_stderr_partial;
    }
    return;
  }

  SpillToDisk();
  if (!spill_write_failed_) {
    WriteAllToSpill(accepted);
  }
}

std::string BashOutputAccumulator::BuildSpilledBody(
    std::optional<std::string>& path_out) {
  std::string body;
  const std::size_t total_lines =
      spill_fd_.Valid() && !spill_write_failed_
          ? LineCountOf(spill_newlines_, spill_has_partial_line_)
          : MemoryLineCount();

  if (!spill_fd_ || spill_write_failed_) {
    std::size_t kept_bytes = 0;
    std::size_t kept_lines = 0;
    std::string prefix = stdout_memory_;
    if (!stderr_memory_.empty()) {
      if (!prefix.empty() && prefix.back() != '\n') {
        prefix.push_back('\n');
      }
      prefix += stderr_memory_;
    }
    if (!prefix.empty()) {
      body += SanitizeBashText(prefix, limits_.max_line_bytes);
      kept_bytes = prefix.size();
      kept_lines = LineCountOf(CountNewlines(prefix), prefix.back() != '\n');
    }
    body += SanitizeUtf8(std::format(
        "\n[output truncated: last {} of {} lines, {} of {}; full output "
        "unavailable (temp file write failed)]",
        kept_lines, total_lines, FormatByteSize(kept_bytes),
        FormatByteSize(total_bytes_)));
    UnlinkAndCloseSpill();
    return body;
  }

  const std::size_t total_cap = memory_cap_bytes_;
  const std::size_t head_cap_bytes = total_cap / kBashHeadBudgetDivisor;
  const std::size_t tail_cap_bytes = total_cap - head_cap_bytes;
  const std::size_t head_cap_lines =
      limits_.max_lines >= 2
          ? std::max<std::size_t>(1u,
                                  limits_.max_lines / kBashHeadBudgetDivisor)
          : 0u;
  const std::size_t tail_cap_lines = limits_.max_lines - head_cap_lines;

  const auto tail = ReadTailSlice(spill_fd_.Get(), spill_written_bytes_,
                                  tail_cap_bytes, tail_cap_lines);
  if (!tail.has_value()) {
    body += SanitizeUtf8(std::format(
        "\n[output truncated: {} lines, full output unavailable (spill read "
        "failed)]",
        total_lines));
    UnlinkAndCloseSpill();
    return body;
  }

  const std::size_t tail_offset = spill_written_bytes_ - tail->kept_bytes;
  const auto head = ReadHeadSlice(spill_fd_.Get(), head_cap_bytes,
                                  head_cap_lines, tail_offset);
  const std::size_t head_bytes = head.has_value() ? head->kept_bytes : 0u;
  const std::size_t head_lines = head.has_value() ? head->kept_lines : 0u;
  const std::size_t gap_bytes = tail_offset - head_bytes;
  const std::size_t omitted_lines =
      total_lines > head_lines + tail->kept_lines
          ? total_lines - head_lines - tail->kept_lines
          : 0u;

  if (head.has_value() && head_lines > 0 && gap_bytes > 0) {
    body += SanitizeBashText(head->data, limits_.max_line_bytes);
    if (omitted_lines > 0) {
      body += SanitizeUtf8(std::format(
          "... [output truncated: omitted {} of {} lines (kept first {}, last "
          "{}); full output saved to {}] ...\n",
          omitted_lines, total_lines, head_lines, tail->kept_lines,
          spill_path_));
    } else {
      body += SanitizeUtf8(std::format(
          "... [output truncated: omitted {} mid-line; full output saved to "
          "{}] ...\n",
          FormatByteSize(gap_bytes), spill_path_));
    }
    body += SanitizeBashText(tail->data, limits_.max_line_bytes);
    path_out = spill_path_;
  } else {
    // Tail-only fallback reclaims the budget initially reserved for the head.
    const auto full_tail = ReadTailSlice(spill_fd_.Get(), spill_written_bytes_,
                                         total_cap, limits_.max_lines);
    if (!full_tail.has_value()) {
      body += SanitizeUtf8(std::format(
          "\n[output truncated: {} lines, full output unavailable (spill read "
          "failed)]",
          total_lines));
      UnlinkAndCloseSpill();
      return body;
    }
    if (full_tail->kept_lines == 1 && limits_.max_line_bytes > 0) {
      // Single giant line: preserve the actual trailing bytes rather than the
      // leading prefix of the tail slice.
      const std::string clean = SanitizeUtf8(full_tail->data);
      const bool has_nl = !clean.empty() && clean.back() == '\n';
      const std::string_view line =
          has_nl ? std::string_view{clean}.substr(0, clean.size() - 1)
                 : std::string_view{clean};
      if (line.size() > limits_.max_line_bytes) {
        std::size_t start = line.size() - limits_.max_line_bytes;
        while (start < line.size() &&
               IsContinuationByte(static_cast<unsigned char>(line[start]))) {
          ++start;
        }
        body += "... [line truncated] ";
        body.append(line.substr(start));
        if (has_nl) {
          body.push_back('\n');
        }
      } else {
        body += clean;
      }
    } else {
      body += SanitizeBashText(full_tail->data, limits_.max_line_bytes);
    }
    body += SanitizeUtf8(std::format(
        "\n[output truncated: last {} of {} lines, {} of {}; full output saved "
        "to {}]",
        full_tail->kept_lines, total_lines,
        FormatByteSize(full_tail->kept_bytes), FormatByteSize(total_bytes_),
        spill_path_));
    path_out = spill_path_;
  }

  if (drain_limit_reached_) {
    body += SanitizeUtf8(std::format(
        "\n[output truncated: exceeded {} drain limit; process terminated]",
        FormatByteSize(limits_.hard_drain_limit_bytes)));
  }

  CloseSpillFd();
  return body;
}

BashOutputResult BashOutputAccumulator::Finish() {
  finished_ = true;
  BashOutputResult result;
  result.total_bytes = total_bytes_;
  result.binary = binary_;
  result.drain_limit_reached = drain_limit_reached_;

  if (binary_) {
    UnlinkAndCloseSpill();
    result.body = std::format("[binary output suppressed: {}]",
                              FormatByteSize(total_bytes_));
    if (drain_limit_reached_) {
      result.body += std::format(
          "\n[output truncated: exceeded {} drain limit; process terminated]",
          FormatByteSize(limits_.hard_drain_limit_bytes));
    }
    result.combined_output = result.body;
    result.truncated = drain_limit_reached_;
    return result;
  }

  if (!spilled_) {
    UnlinkAndCloseSpill();
    const std::string clean_out =
        SanitizeBashText(stdout_memory_, limits_.max_line_bytes);
    const std::string clean_err =
        SanitizeBashText(stderr_memory_, limits_.max_line_bytes);

    result.body = clean_out;
    if (!clean_err.empty()) {
      if (clean_out.empty() || clean_out.back() != '\n') {
        result.body.push_back('\n');
      }
      result.body += "[stderr]\n";
      result.body += clean_err;
    }

    result.combined_output = clean_out;
    if (!clean_err.empty()) {
      if (!result.combined_output.empty() &&
          result.combined_output.back() != '\n') {
        result.combined_output.push_back('\n');
      }
      result.combined_output += clean_err;
    }
    result.truncated = false;
    return result;
  }

  result.truncated = true;
  result.body = BuildSpilledBody(result.spill_path);
  result.combined_output = result.body;
  return result;
}

}  // namespace pike::tools::detail
