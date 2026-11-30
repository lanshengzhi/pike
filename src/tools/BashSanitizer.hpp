#pragma once

#include "ReadInternal.hpp"
#include "pike/support/LifetimeGuard.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace pike::tools::bash_kernel {

// Maximum buffered pending line bytes before flushing to downstream sinks so
// mega-lines without newlines never violate O(inline_budget) RAM.
constexpr std::size_t kMaxSanitizerPendingLineBytes = std::size_t{16} * 1024U;

// Streaming single-stream output sanitizer for `bash` command output:
// - Streaming RFC 3629 UTF-8 DFA (aligned with `read_kernel::DecodeChunk`),
//   replacing malformed byte sequences with U+FFFD and recording `lossy`.
// - Strips ANSI CSI (`ESC [ ...`), OSC (`ESC ] ... BEL/ST`), 2-byte/charset
//   ESC sequences, and non-whitespace C0 controls (retaining `\t` and `\n`).
// - Normalizes `\r\n` -> `\n` and collapses intra-line bare `\r` progress
//   overwrites to the latest visible segment.
// - First NUL byte (`0x00`) triggers binary mode: immediately halts text
//   emission while continuing to accumulate `total_bytes`.
class BashSanitizer {
 public:
  // Consumes a raw byte chunk from the child process, updating `total_bytes`,
  // `binary`, and `lossy` state. Returns newly completed canonical sanitized
  // UTF-8 lines (with `\r` progress overwrites collapsed). When `live_delta`
  // is non-null, appends incremental sanitized UTF-8 suitable for immediate
  // live `OutputObserver` streaming (including partial lines before `\n`,
  // without raw ANSI, invalid UTF-8, or duplicate bytes on later chunks).
  [[nodiscard]] std::string Feed(std::string_view raw_chunk,
                                 std::string* live_delta = nullptr);
  [[nodiscard]] std::string Flush(std::string* live_delta = nullptr);

  [[nodiscard]] bool IsBinary() const noexcept { return binary_; }
  [[nodiscard]] bool IsLossy() const noexcept { return decode_state_.lossy; }
  [[nodiscard]] std::uint64_t TotalBytes() const noexcept {
    return total_bytes_;
  }
  [[nodiscard]] std::string_view PendingLine() const noexcept
      PIKE_LIFETIMEBOUND {
    return current_line_;
  }

 private:
  enum class EscapeState : std::uint8_t {
    kGround = 0,
    kEsc,
    kEscIntermediate,
    kCsi,
    kOsc,
    kOscEsc,
  };

  void ProcessDecodedUtf8(std::string_view utf8, std::string& emitted,
                          std::string* live_delta);
  void ProcessGroundByte(unsigned char byte, std::string& emitted,
                         std::string* live_delta);
  void ProcessEscByte(unsigned char byte, std::string& emitted,
                      std::string* live_delta);
  void FlushPendingLine(std::string& emitted, std::string* live_delta);

  read_kernel::DecodeState decode_state_{
      .encoding = read_kernel::TextEncoding::kUtf8,
      .strip_leading_bom = false,
  };
  EscapeState esc_state_{EscapeState::kGround};
  std::size_t esc_len_{0};
  std::string current_line_{};
  std::size_t live_emitted_len_{0};
  bool pending_cr_{false};
  bool binary_{false};
  std::uint64_t total_bytes_{0};
};

}  // namespace pike::tools::bash_kernel
