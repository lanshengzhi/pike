#include "pike/ai/SseParser.hpp"

#include <utility>

namespace pike::ai {

SseParser::SseParser(EventCallback on_event) : on_event_(std::move(on_event)) {}

void SseParser::Feed(std::string_view bytes) {
  for (const char c : bytes) {
    if (last_was_cr_) {
      // A '\n' completing a CRLF pair was already handled when '\r' arrived.
      last_was_cr_ = false;
      if (c == '\n') {
        continue;
      }
    }
    if (c == '\r') {
      DispatchLine();
      last_was_cr_ = true;
    } else if (c == '\n') {
      DispatchLine();
    } else {
      pending_line_.push_back(c);
    }
  }
}

void SseParser::Complete() {
  if (!pending_line_.empty()) {
    DispatchLine();
  }
  if (!data_buffer_.empty()) {
    EmitEvent();
  }
}

void SseParser::DispatchLine() {
  const std::string line = std::move(pending_line_);
  pending_line_.clear();

  if (line.empty()) {
    // Blank line terminates a dispatch; only emit when data was accumulated.
    if (!data_buffer_.empty()) {
      EmitEvent();
    }
    event_name_ = "message";
    data_buffer_.clear();
    return;
  }

  if (line.front() == ':') {
    return;  // Comment / keepalive.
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
    data_buffer_.append(value.data(), value.size());
    data_buffer_.push_back('\n');
  } else if (field == "event") {
    event_name_.assign(value.data(), value.size());
  }
  // Other fields (id, retry, ...) are accepted and ignored.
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
  data_buffer_.clear();
  on_event_(event);
}

}  // namespace pike::ai
