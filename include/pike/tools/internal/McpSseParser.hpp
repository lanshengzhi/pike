#pragma once

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace pike::tools {

// Incremental bounded SSE parser supporting `event:`, `data:`, `id:`, and
// `retry:` fields for MCP Streamable-HTTP streams.
class McpSseParser {
 public:
  struct Event {
    std::string name{};
    std::string data{};
    std::optional<std::string> id{};
    std::optional<std::chrono::milliseconds> retry{};
  };

  using EventCallback = std::function<void(const Event&)>;
  McpSseParser(EventCallback on_event, std::size_t max_buffer_bytes)
      : on_event_(std::move(on_event)), max_buffer_bytes_(max_buffer_bytes) {}

  bool Feed(std::string_view bytes) {
    if (overflowed_) return false;
    std::size_t pos = 0;
    if (last_was_cr_ && pos < bytes.size()) {
      last_was_cr_ = false;
      if (bytes[pos] == '\n') ++pos;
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
      if (eol == std::string_view::npos) break;
      const char delim = bytes[pos++];
      if (!DispatchLine()) return false;
      if (delim == '\r') {
        if (pos < bytes.size()) {
          if (bytes[pos] == '\n') ++pos;
        } else {
          last_was_cr_ = true;
        }
      }
    }
    return true;
  }

  // EOF never supplies the blank line that commits an event.
  [[nodiscard]] bool Complete() const noexcept {
    return !overflowed_ && pending_line_.empty() && data_buffer_.empty() &&
           !event_id_ && !retry_ && !has_custom_event_;
  }

 private:
  [[nodiscard]] std::size_t BufferedBytes() const noexcept {
    return pending_line_.size() + data_buffer_.size() +
           (has_custom_event_ ? event_name_.size() : 0U) + IdSize();
  }

  [[nodiscard]] std::size_t IdSize() const noexcept {
    return event_id_ ? event_id_->size() : 0U;
  }

  bool FailOverflow() {
    overflowed_ = true;
    std::string{}.swap(pending_line_);
    std::string{}.swap(data_buffer_);
    event_id_.reset();
    event_name_ = "message";
    has_custom_event_ = false;
    return false;
  }

  bool DispatchLine() {
    const std::string line = std::move(pending_line_);
    pending_line_.clear();
    if (line.empty()) {
      if (!data_buffer_.empty()) EmitEvent();
      event_name_ = "message";
      has_custom_event_ = false;
      event_id_.reset();
      retry_.reset();
      data_buffer_.clear();
      return true;
    }
    if (line.front() == ':') return true;

    const std::size_t colon = line.find(':');
    const std::string_view field{
        line.data(), colon == std::string::npos ? line.size() : colon};
    std::string_view value{};
    if (colon != std::string::npos) {
      value = std::string_view{line}.substr(colon + 1U);
      if (!value.empty() && value.front() == ' ') value.remove_prefix(1U);
    }

    if (field == "data") {
      const std::size_t used = data_buffer_.size() +
                               (has_custom_event_ ? event_name_.size() : 0U) +
                               IdSize();
      if (used > max_buffer_bytes_ ||
          value.size() + 1U > max_buffer_bytes_ - used) {
        return FailOverflow();
      }
      data_buffer_.append(value.data(), value.size());
      data_buffer_.push_back('\n');
    } else if (field == "event") {
      const std::size_t used = data_buffer_.size() + IdSize();
      if (used > max_buffer_bytes_ || value.size() > max_buffer_bytes_ - used) {
        return FailOverflow();
      }
      event_name_.assign(value.data(), value.size());
      has_custom_event_ = !event_name_.empty();
    } else if (field == "id") {
      if (value.find('\0') == std::string_view::npos) {
        const std::size_t used =
            data_buffer_.size() + (has_custom_event_ ? event_name_.size() : 0U);
        if (used > max_buffer_bytes_ ||
            value.size() > max_buffer_bytes_ - used) {
          return FailOverflow();
        }
        event_id_.emplace(value);
      }
    } else if (field == "retry" && !value.empty()) {
      std::uint64_t ms = 0;
      const auto [ptr, ec] =
          std::from_chars(value.data(), value.data() + value.size(), ms);
      if (ec == std::errc{} && ptr == value.data() + value.size()) {
        const std::uint64_t clamped = std::min<std::uint64_t>(ms, 300'000U);
        retry_ = std::chrono::milliseconds{static_cast<std::int64_t>(clamped)};
      }
    }
    return true;
  }

  void EmitEvent() {
    if (!data_buffer_.empty() && data_buffer_.back() == '\n') {
      data_buffer_.pop_back();
    }
    if (event_name_.empty()) event_name_ = "message";
    Event ev{.name = std::move(event_name_),
             .data = std::move(data_buffer_),
             .id = std::move(event_id_),
             .retry = retry_};
    if (auto on_event = on_event_) on_event(ev);
  }

  EventCallback on_event_{};
  std::size_t max_buffer_bytes_{0};
  bool overflowed_{false};
  std::string pending_line_{};
  std::string data_buffer_{};
  std::string event_name_{"message"};
  std::optional<std::string> event_id_{};
  std::optional<std::chrono::milliseconds> retry_{};
  bool has_custom_event_{false};
  bool last_was_cr_{false};
};

}  // namespace pike::tools
