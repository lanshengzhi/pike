#pragma once

#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"

#include <concepts>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace pike {

// Configuration bounds for `PipeFramer`. Zero byte caps fall back to defaults.
struct PipeFramerLimits {
  static constexpr std::size_t kDefaultMaxInboundLineBytes = std::size_t{4}
                                                             << 20;
  static constexpr std::size_t kDefaultMaxOutboundBytes = std::size_t{4} << 20;

  std::size_t max_inbound_line_bytes{kDefaultMaxInboundLineBytes};
  std::size_t max_outbound_bytes{kDefaultMaxOutboundBytes};
  bool skip_empty_lines{true};
};

// Bounded newline-framed pipe transport helper combining:
// - zero-copy-fast-path inbound line framing (`\n` / `\r\n`, split-chunk safe)
//   with strict per-line byte caps; and
// - bounded non-blocking outbound write buffering with O(1) cursor advance and
//   either generic writer callbacks (e.g. `ProcDriver::WriteStdin`) or POSIX
//   non-blocking file descriptors (`FlushToFd`).
class PipeFramer {
 public:
  using LineHandler = std::move_only_function<Status(std::string_view)>;

  explicit PipeFramer(PipeFramerLimits limits = {}) noexcept;

  // Feeds raw inbound bytes and invokes `on_line` for each complete line
  // (excluding trailing `\n` or `\r\n`). Returns `ErrorCode::kProtocolError`
  // and clears buffered inbound bytes if a line exceeds
  // `max_inbound_line_bytes`, or stops immediately and propagates the first
  // non-Ok `Status` returned by `on_line`.
  [[nodiscard]] Status Feed(std::string_view chunk, LineHandler on_line);

  template <typename OnLineFn>
    requires std::invocable<OnLineFn&, std::string_view> &&
             std::is_void_v<std::invoke_result_t<OnLineFn&, std::string_view>>
  [[nodiscard]] Status Feed(std::string_view chunk, OnLineFn&& on_line) {
    return Feed(chunk,
                [fn = std::forward<OnLineFn>(on_line)](
                    std::string_view line) mutable -> Status {
                  fn(line);
                  return Ok();
                });
  }

  // Enqueues one newline-terminated outbound frame. Rejects lines containing an
  // embedded `\n` (`ErrorCode::kInvalidArgument`) or exceeding the remaining
  // outbound buffer capacity (`ErrorCode::kIoError`) without mutating queued
  // bytes.
  [[nodiscard]] Status EnqueueLine(std::string_view line);

  // Flushes buffered outbound bytes through `write_fn(std::string_view) ->
  // Result<std::size_t>`. Returns `true` when fully drained, `false` when
  // `write_fn` returns `0` (would-block), or propagates writer errors.
  template <typename WriteFn>
  [[nodiscard]] Result<bool> Flush(WriteFn write_fn) {
    while (HasPendingWrite()) {
      Result<std::size_t> written = write_fn(PendingWriteView());
      if (!written.has_value()) {
        return std::unexpected(std::move(written.error()));
      }
      if (*written == 0U) {
        return false;
      }
      ConsumeOutbound(*written);
    }
    return true;
  }

  // Flushes buffered outbound bytes to a non-blocking POSIX file descriptor.
  // Returns `true` when drained, `false` on `EAGAIN`/`EWOULDBLOCK`,
  // `ErrorCode::kInvalidArgument` for `fd < 0`, or `ErrorCode::kIoError` with
  // `errno` recorded in `sys_or_http_code`.
  [[nodiscard]] Result<bool> FlushToFd(int fd);

  [[nodiscard]] std::size_t MaxInboundLineBytes() const noexcept {
    return max_inbound_line_bytes_;
  }
  [[nodiscard]] std::size_t MaxOutboundBytes() const noexcept {
    return max_outbound_bytes_;
  }

  [[nodiscard]] std::size_t PendingInboundBytes() const noexcept {
    return inbound_.size();
  }
  [[nodiscard]] std::string_view PendingInboundView() const noexcept
      PIKE_LIFETIMEBOUND {
    return inbound_;
  }

  [[nodiscard]] std::size_t PendingWriteBytes() const noexcept {
    return outbound_.size() - outbound_offset_;
  }
  [[nodiscard]] bool HasPendingWrite() const noexcept {
    return PendingWriteBytes() > 0U;
  }
  [[nodiscard]] std::string_view PendingWriteView() const noexcept
      PIKE_LIFETIMEBOUND {
    return std::string_view{outbound_}.substr(outbound_offset_);
  }

  void ClearInbound() noexcept { inbound_.clear(); }
  void ClearOutbound() noexcept {
    outbound_.clear();
    outbound_offset_ = 0U;
  }
  void Reset() noexcept {
    ClearInbound();
    ClearOutbound();
  }

 private:
  void ConsumeOutbound(std::size_t bytes) noexcept;

  std::size_t max_inbound_line_bytes_{
      PipeFramerLimits::kDefaultMaxInboundLineBytes};
  std::size_t max_outbound_bytes_{PipeFramerLimits::kDefaultMaxOutboundBytes};
  bool skip_empty_lines_{true};
  std::string inbound_{};
  std::string outbound_{};
  std::size_t outbound_offset_{0U};
};

}  // namespace pike
