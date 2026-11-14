#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace pike::ai {

// Incremental, byte-safe Server-Sent Events parser.
//
// Feed() accepts arbitrary byte chunks (which may split CRLF delimiters or
// multi-byte UTF-8 sequences) and dispatches complete SSE events through the
// callback provided at construction. SSE structural bytes are strictly ASCII,
// so framing never depends on chunk boundaries. Call Complete() at end-of-
// stream to flush a trailing event that lacks a final blank line.
class SseParser {
 public:
  struct Event {
    std::string name;
    std::string data;

    bool operator==(const Event&) const = default;
  };

  using EventCallback = std::function<void(const Event&)>;

  explicit SseParser(EventCallback on_event);

  void Feed(std::string_view bytes);
  void Complete();

 private:
  void DispatchLine();
  void EmitEvent();

  EventCallback on_event_;
  std::string pending_line_;
  std::string data_buffer_;
  std::string event_name_{"message"};
  bool last_was_cr_{false};
};

}  // namespace pike::ai
