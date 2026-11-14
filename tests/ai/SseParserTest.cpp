#include <doctest/doctest.h>

#include "pike/ai/SseParser.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::ai::SseParser;

struct CapturedEvent {
  std::string name;
  std::string data;
};

bool operator==(const CapturedEvent& lhs, const CapturedEvent& rhs) {
  return lhs.name == rhs.name && lhs.data == rhs.data;
}

std::vector<CapturedEvent> FeedInChunks(std::string_view input, std::size_t chunk_size) {
  std::vector<CapturedEvent> events;
  SseParser parser{[&events](const SseParser::Event& ev) {
    events.push_back(CapturedEvent{.name = ev.name, .data = ev.data});
  }};

  while (!input.empty()) {
    const std::size_t n = std::min(chunk_size, input.size());
    parser.Feed(input.substr(0, n));
    input.remove_prefix(n);
  }
  parser.Complete();
  return events;
}

}  // namespace

TEST_CASE("SseParser: incremental feeds produce chunk-boundary-invariant events") {
  // Recorded-style stream exercising: comments, explicit event names, multi-line
  // data buffers, CRLF framing, and multi-byte UTF-8 payloads (héllo 🎉).
  const std::string doc =
      ": keepalive ignored\r\n"
      "\r\n"
      "event: message\r\n"
      "data: {\"text\":\"h\xc3\xa9llo\"}\r\n"
      "data: {\"text\":\" \xf0\x9f\x8e\x89\"}\r\n"
      "\r\n"
      "data: {\"done\":true}\r\n"
      "\r\n";

  const std::vector<CapturedEvent> expected{
      {.name = "message", .data = "{\"text\":\"h\xc3\xa9llo\"}\n{\"text\":\" \xf0\x9f\x8e\x89\"}"},
      {.name = "message", .data = "{\"done\":true}"},
  };

  SUBCASE("whole-buffer feed yields the canonical event sequence") {
    CHECK(FeedInChunks(doc, doc.size()) == expected);
  }

  SUBCASE("1-byte, 2-byte, 3-byte, 7-byte, and 13-byte feeds are identical") {
    for (const std::size_t chunk : {std::size_t{1}, std::size_t{2}, std::size_t{3},
                                    std::size_t{7}, std::size_t{13}}) {
      CAPTURE(chunk);
      CHECK(FeedInChunks(doc, chunk) == expected);
    }
  }
}

TEST_CASE("SseParser: framing edge cases") {
  SUBCASE("CRLF split across chunk boundary dispatches exactly one event") {
    const std::string first = "data: a\r";
    const std::string second = "\ndata: b\r\n\r\n";
    std::vector<CapturedEvent> events;
    SseParser parser{[&events](const SseParser::Event& ev) {
      events.push_back(CapturedEvent{.name = ev.name, .data = ev.data});
    }};
    parser.Feed(first);
    parser.Feed(second);
    parser.Complete();
    CHECK(events == std::vector<CapturedEvent>{{.name = "message", .data = "a\nb"}});
  }

  SUBCASE("LF-only and CR-only line endings are accepted") {
    const std::string lf_only = "data: one\n\ndata: two\n\n";
    const std::vector<CapturedEvent> expected{
        {.name = "message", .data = "one"},
        {.name = "message", .data = "two"},
    };
    CHECK(FeedInChunks(lf_only, 1) == expected);
    CHECK(FeedInChunks(lf_only, lf_only.size()) == expected);

    const std::string cr_only = "data: one\r\rdata: two\r\r";
    CHECK(FeedInChunks(cr_only, 1) == expected);
    CHECK(FeedInChunks(cr_only, cr_only.size()) == expected);
  }

  SUBCASE("comment lines inside a dispatch are ignored") {
    const std::string doc = "data: a\n: ping\n: pong\ndata: b\n\n";
    const std::vector<CapturedEvent> expected{
        {.name = "message", .data = "a\nb"},
    };
    CHECK(FeedInChunks(doc, 1) == expected);
  }

  SUBCASE("event name is honored and resets to message after dispatch") {
    const std::string doc =
        "event: custom\n"
        "data: x\n"
        "\n"
        "data: y\n"
        "\n";
    const std::vector<CapturedEvent> expected{
        {.name = "custom", .data = "x"},
        {.name = "message", .data = "y"},
    };
    CHECK(FeedInChunks(doc, 3) == expected);
  }

  SUBCASE("field name without colon is ignored and does not corrupt data") {
    const std::string doc = "data: a\nretry: 3000\ndata: b\n\n";
    const std::vector<CapturedEvent> expected{
        {.name = "message", .data = "a\nb"},
    };
    CHECK(FeedInChunks(doc, 2) == expected);
  }

  SUBCASE("Complete flushes a trailing event without a final blank line") {
    const std::string doc = "data: tail";
    std::vector<CapturedEvent> events;
    SseParser parser{[&events](const SseParser::Event& ev) {
      events.push_back(CapturedEvent{.name = ev.name, .data = ev.data});
    }};
    parser.Feed(doc);
    parser.Complete();
    CHECK(events == std::vector<CapturedEvent>{{.name = "message", .data = "tail"}});
  }

  SUBCASE("multi-byte UTF-8 split across 1-byte feeds survives intact") {
    const std::string doc = "data: \xf0\x9f\x8e\x89\xc3\xa9\r\n\r\n";
    const std::vector<CapturedEvent> expected{
        {.name = "message", .data = "\xf0\x9f\x8e\x89\xc3\xa9"},
    };
    CHECK(FeedInChunks(doc, 1) == expected);
  }
}
