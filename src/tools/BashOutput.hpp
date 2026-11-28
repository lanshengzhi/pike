#pragma once

#include "pike/support/ProcDriver.hpp"
#include "pike/support/UniqueFd.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace pike::tools::detail {

inline constexpr std::size_t kDefaultBashMaxLines = 2000;
inline constexpr std::size_t kDefaultBashMaxLineBytes = 500;
inline constexpr std::size_t kDefaultBashDrainLimitBytes = std::size_t{16}
                                                           << 20;
inline constexpr std::size_t kBashHeadBudgetDivisor = 8;

struct BashOutputLimits {
  std::size_t max_bytes{std::size_t{1} << 20};
  std::size_t max_lines{kDefaultBashMaxLines};
  std::size_t max_line_bytes{kDefaultBashMaxLineBytes};
  std::size_t hard_drain_limit_bytes{kDefaultBashDrainLimitBytes};
};

struct BashOutputResult {
  // Model-facing body (without the leading `exit_code=...` line): sanitized,
  // line-width capped, and either full in-memory output, head+notice+tail
  // sliced from a spill file, or binary suppression notice.
  std::string body{};
  // Combined sanitized output for `structured_json["output"]`.
  std::string combined_output{};
  bool truncated{false};
  bool binary{false};
  bool drain_limit_reached{false};
  std::optional<std::string> spill_path{};
  std::size_t total_bytes{0};
};

// RFC 3629 UTF-8 sanitizer: preserves valid UTF-8 (excluding NUL) and replaces
// embedded NUL bytes and invalid byte sequences with U+FFFD ("\xEF\xBF\xBD").
[[nodiscard]] std::string SanitizeUtf8(std::string_view input);

// Caps individual lines beyond `max_line_bytes` (without splitting valid
// multi-byte UTF-8 codepoints) and appends `... [line truncated]` while
// preserving `\n` structure.
[[nodiscard]] std::string CapLineLengths(
    std::string_view input,
    std::size_t max_line_bytes = kDefaultBashMaxLineBytes);

// Applies RFC 3629 UTF-8 sanitization followed by line-width capping so output
// is always valid UTF-8, strictly bounded per line, and safe for downstream
// JSON serialization.
[[nodiscard]] std::string SanitizeBashText(
    std::string_view input,
    std::size_t max_line_bytes = kDefaultBashMaxLineBytes);

// Formats a byte count into a compact human-readable string (e.g. 512B, 1.5K,
// 12K, 2.3M, 16M).
[[nodiscard]] std::string FormatByteSize(std::size_t bytes);

// Creates a unique temporary file under `/tmp/<prefix>-XXXXXX<extension>` with
// `FD_CLOEXEC`, registers it for process-exit cleanup, and returns the open
// file descriptor (or -1 with `errno` set on failure).
[[nodiscard]] int CreateTrackedTempFile(std::string_view prefix,
                                        std::string_view extension,
                                        std::string& path_out);

// Removes a tracked spill file from disk and untracks it from process-exit
// cleanup (primarily useful in unit tests or write-failure rollback).
void RemoveTrackedSpillFile(std::string_view path);

// Memory-first output accumulator for `bash` tool invocations:
// - Keeps small output entirely in memory with stdout/stderr separation and
//   zero temp files created.
// - Transparently spills to a tracked temp file (`/tmp/pike-bash-XXXXXX.log`)
//   when total bytes or lines exceed configured limits.
// - Detects NUL bytes as binary output, suppressing raw bytes and unlinking
//   any spill file.
// - Enforces a hard drain limit so runaway producers are stopped cleanly.
class BashOutputAccumulator {
 public:
  explicit BashOutputAccumulator(BashOutputLimits limits = {});
  ~BashOutputAccumulator() noexcept;

  BashOutputAccumulator(const BashOutputAccumulator&) = delete;
  BashOutputAccumulator& operator=(const BashOutputAccumulator&) = delete;
  BashOutputAccumulator(BashOutputAccumulator&&) = delete;
  BashOutputAccumulator& operator=(BashOutputAccumulator&&) = delete;

  // Feeds one output chunk from ProcDriver.
  void Append(pike::ProcDriver::Stream stream, std::string_view data);

  [[nodiscard]] bool IsBinary() const noexcept { return binary_; }
  [[nodiscard]] bool HasSpilled() const noexcept { return spilled_; }
  [[nodiscard]] bool DrainLimitReached() const noexcept {
    return drain_limit_reached_;
  }
  [[nodiscard]] std::size_t TotalBytes() const noexcept { return total_bytes_; }

  // Finalizes accumulation, closes any open spill fd (leaving the spill file on
  // disk when non-binary so the model can inspect it with `read`), and builds
  // the governed model-facing result.
  [[nodiscard]] BashOutputResult Finish();

 private:
  void SpillToDisk();
  void WriteAllToSpill(std::string_view data);
  void UnlinkAndCloseSpill() noexcept;
  void CloseSpillFd() noexcept;

  [[nodiscard]] std::string BuildSpilledBody(std::optional<std::string>& path);
  [[nodiscard]] std::size_t MemoryLineCount() const noexcept;

  BashOutputLimits limits_{};
  std::size_t memory_cap_bytes_{0};
  std::string stdout_memory_{};
  std::string stderr_memory_{};
  std::size_t stdout_newlines_{0};
  bool stdout_has_partial_line_{false};
  std::size_t stderr_newlines_{0};
  bool stderr_has_partial_line_{false};

  bool spilled_{false};
  pike::UniqueFd spill_fd_{};
  std::string spill_path_{};
  bool spill_write_failed_{false};
  std::size_t spill_written_bytes_{0};
  std::size_t spill_newlines_{0};
  bool spill_has_partial_line_{false};

  bool binary_{false};
  bool drain_limit_reached_{false};
  bool finished_{false};
  std::size_t total_bytes_{0};
};

}  // namespace pike::tools::detail
