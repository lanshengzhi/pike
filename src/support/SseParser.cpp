#include "pike/support/SseParser.hpp"

#include <utility>

namespace pike {

SseParser::SseParser(EventCallback on_event, std::size_t max_buffer_bytes,
                     CommentCallback on_comment)
    : on_event_(std::move(on_event)),
      on_comment_(std::move(on_comment)),
      max_buffer_bytes_(max_buffer_bytes) {}

std::size_t SseParser::BufferedBytes() const noexcept {
  return pending_line_.size() + data_buffer_.size() +
         (has_custom_event_ ? event_name_.size() : 0U);
}

bool SseParser::FailOverflow() {
  if (!overflow_error_.has_value()) {
    std::string{}.swap(pending_line_);
    std::string{}.swap(data_buffer_);
    event_name_ = "message";
    has_custom_event_ = false;
    overflow_error_ =
        MakeError(ErrorCode::kProtocolError,
                  "SSE stream exceeded maximum buffer size of " +
                      std::to_string(max_buffer_bytes_) + " bytes");
  }
  return false;
}

bool SseParser::Feed(std::string_view bytes) {
  if (overflow_error_.has_value()) {
    return false;
  }
  std::size_t pos = 0;
  if (last_was_cr_ && pos < bytes.size()) {
    // A '\n' completing a CRLF pair was already handled when '\r' arrived.
    last_was_cr_ = false;
    if (bytes[pos] == '\n') {
      ++pos;
    }
  }

  while (pos < bytes.size()) {
    const std::size_t eol = bytes.find_first_of("\r\n", pos);
    const std::size_t run_len =
        (eol == std::string_view::npos ? bytes.size() : eol) - pos;
    if (run_len > 0) {
      const std::size_t used = BufferedBytes();
      if (used > max_buffer_bytes_ || run_len > max_buffer_bytes_ - used) {
        return FailOverflow();
      }
      pending_line_.append(bytes.data() + pos, run_len);
      pos += run_len;
    }
    if (eol == std::string_view::npos) {
      break;
    }
    const char delim = bytes[pos++];
    if (!DispatchLine()) {
      return false;
    }
    if (delim == '\r') {
      if (pos < bytes.size()) {
        if (bytes[pos] == '\n') {
          ++pos;
        }
      } else {
        last_was_cr_ = true;
      }
    }
  }
  return true;
}

bool SseParser::Complete() {
  if (overflow_error_.has_value()) {
    return false;
  }
  if (!pending_line_.empty()) {
    if (!DispatchLine()) {
      return false;
    }
  }
  if (!data_buffer_.empty()) {
    EmitEvent();
  }
  return true;
}

bool SseParser::DispatchLine() {
  const std::string line = std::move(pending_line_);
  pending_line_.clear();

  if (line.empty()) {
    // Blank line terminates a dispatch; only emit when data was accumulated.
    if (!data_buffer_.empty()) {
      EmitEvent();
    }
    event_name_ = "message";
    has_custom_event_ = false;
    data_buffer_.clear();
    return true;
  }

  if (line.front() == ':') {
    if (on_comment_) {
      auto cb = on_comment_;
      cb();
    }
    return true;  // Comment / keepalive.
  }

  const auto colon = line.find(':');
  const std::string_view field{
      line.data(), colon == std::string::npos ? line.size() : colon};
  std::string_view value{};
  if (colon != std::string::npos) {
    value = std::string_view{line}.substr(colon + 1);
    if (!value.empty() && value.front() == ' ') {
      value.remove_prefix(1);  // Strip at most one leading space.
    }
  }

  if (field == "data") {
    const std::size_t used =
        data_buffer_.size() + (has_custom_event_ ? event_name_.size() : 0U);
    if (used > max_buffer_bytes_ || value.size() > max_buffer_bytes_ - used) {
      return FailOverflow();
    }
    data_buffer_.append(value.data(), value.size());
    data_buffer_.push_back('\n');
  } else if (field == "event") {
    const std::size_t used = data_buffer_.size();
    if (used > max_buffer_bytes_ || value.size() > max_buffer_bytes_ - used) {
      return FailOverflow();
    }
    event_name_.assign(value.data(), value.size());
    has_custom_event_ = !event_name_.empty();
  }
  // Other fields (id, retry, ...) are accepted and ignored.
  return true;
}

void SseParser::EmitEvent() {
  // The data buffer joins multiple data: lines with '\n'; strip the trailing
  // one.
  if (!data_buffer_.empty() && data_buffer_.back() == '\n') {
    data_buffer_.pop_back();
  }
  if (event_name_.empty()) {
    // An empty `event:` field dispatches as the default event type.
    event_name_ = "message";
  }
  Event event{.name = std::move(event_name_), .data = std::move(data_buffer_)};
  event_name_ = "message";
  has_custom_event_ = false;
  data_buffer_.clear();
  on_event_(event);
}

}  // namespace pike
