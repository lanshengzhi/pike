#pragma once

#include "pike/support/Result.hpp"

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace pike {

// Incremental, byte-safe Server-Sent Events parser with bounded buffering.
//
// Feed() accepts arbitrary byte chunks (which may split CRLF delimiters or
// multi-byte UTF-8 sequences) and dispatches complete SSE events through the
// callback provided at construction. SSE structural bytes are strictly ASCII,
// so framing never depends on chunk boundaries. Call Complete() at end-of-
// stream to flush a trailing event that lacks a final blank line.
// When provided, `on_comment` is called once per complete SSE comment line
// (a `:`-prefixed line terminated by LF, CRLF or CR); partial comment lines
// and non-comment field lines never trigger it.
//
// In-flight buffered bytes across `pending_line_`, `data_buffer_`, and custom
// `event:` names are capped at `max_buffer_bytes` (default 16 MiB); breaching
// the cap clears internal buffers, latches `overflowed()`, returns `false` from
// `Feed()`/`Complete()`, and exposes `ErrorCode::kProtocolError` via
// `status()`.
class SseParser {
 public:
  static constexpr std::size_t kDefaultMaxBufferBytes =
      std::size_t{16} * 1024U * 1024U;

  struct Event {
    std::string name;
    std::string data;

    bool operator==(const Event&) const = default;
  };

  using EventCallback = std::function<void(const Event&)>;
  using CommentCallback = std::function<void()>;

  explicit SseParser(EventCallback on_event,
                     std::size_t max_buffer_bytes = kDefaultMaxBufferBytes,
                     CommentCallback on_comment = {});

  bool Feed(std::string_view bytes);
  bool Complete();

  [[nodiscard]] std::size_t max_buffer_bytes() const noexcept {
    return max_buffer_bytes_;
  }
  [[nodiscard]] bool overflowed() const noexcept {
    return overflow_error_.has_value();
  }
  [[nodiscard]] const std::optional<Error>& error() const noexcept {
    return overflow_error_;
  }
  [[nodiscard]] Status status() const {
    if (overflow_error_.has_value()) {
      return std::unexpected(*overflow_error_);
    }
    return Ok();
  }

 private:
  bool DispatchLine();
  void EmitEvent();
  bool FailOverflow();
  [[nodiscard]] std::size_t BufferedBytes() const noexcept;

  EventCallback on_event_;
  CommentCallback on_comment_;
  std::size_t max_buffer_bytes_{kDefaultMaxBufferBytes};
  std::optional<Error> overflow_error_{};
  std::string pending_line_;
  std::string data_buffer_;
  std::string event_name_{"message"};
  bool has_custom_event_{false};
  bool last_was_cr_{false};
};

}  // namespace pike
