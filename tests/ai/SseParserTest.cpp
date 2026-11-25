#include <doctest/doctest.h>

#include "pike/ai/AnthropicAdapter.hpp"
#include "pike/ai/GeminiAdapter.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/OpenAiCompatAdapter.hpp"
#include "pike/ai/OpenAiResponsesAdapter.hpp"
#include "pike/ai/SseParser.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Task.hpp"

#include "LoopbackHttpServer.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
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

std::string QuoteForDiagnostic(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 2);
  out.push_back('"');
  for (const char c : text) {
    switch (c) {
      case '\\':
        out += "\\\\";
        break;
      case '"':
        out += "\\\"";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  out.push_back('"');
  return out;
}

}  // namespace

namespace doctest {

template <>
struct StringMaker<CapturedEvent> {
  static String convert(const CapturedEvent& ev) {
    const std::string formatted =
        "CapturedEvent{name=" + QuoteForDiagnostic(ev.name) +
        ", data=" + QuoteForDiagnostic(ev.data) + "}";
    return String(formatted.c_str(), static_cast<unsigned>(formatted.size()));
  }
};

}  // namespace doctest

namespace {

std::vector<CapturedEvent> FeedInChunks(std::string_view input,
                                        std::size_t chunk_size) {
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

// Splits the document at one byte offset: every split must frame identically.
std::vector<CapturedEvent> FeedInTwoParts(std::string_view input,
                                          std::size_t split) {
  std::vector<CapturedEvent> events;
  SseParser parser{[&events](const SseParser::Event& ev) {
    events.push_back(CapturedEvent{.name = ev.name, .data = ev.data});
  }};
  parser.Feed(input.substr(0, split));
  parser.Feed(input.substr(split));
  parser.Complete();
  return events;
}

struct FramingMismatch {
  std::string boundary;
  std::vector<CapturedEvent> actual;
};

// Empty when every chunk size and every two-part split reproduces `expected`;
// otherwise the first offending boundary and its decoded events, so the sweep
// stays one assertion with a precise diagnostic instead of thousands of passing
// checks.
std::optional<FramingMismatch> FirstFramingMismatch(
    std::string_view doc, const std::vector<CapturedEvent>& expected) {
  for (std::size_t size = 1; size <= doc.size(); ++size) {
    std::vector<CapturedEvent> actual = FeedInChunks(doc, size);
    if (actual != expected) {
      return FramingMismatch{
          .boundary = "chunk size " + std::to_string(size),
          .actual = std::move(actual),
      };
    }
  }
  for (std::size_t split = 1; split < doc.size(); ++split) {
    std::vector<CapturedEvent> actual = FeedInTwoParts(doc, split);
    if (actual != expected) {
      return FramingMismatch{
          .boundary = "two-part split at byte " + std::to_string(split),
          .actual = std::move(actual),
      };
    }
  }
  return std::nullopt;
}

// Exhaustive, deterministic chunk-boundary sweep: the input set stays fixed
// and every boundary is visited exactly once (no fuzz framework).
void CheckFramingInvariant(std::string_view doc,
                           const std::vector<CapturedEvent>& expected) {
  const std::optional<FramingMismatch> mismatch =
      FirstFramingMismatch(doc, expected);
  if (mismatch.has_value()) {
    const std::string quoted_doc = QuoteForDiagnostic(doc);
    CAPTURE(mismatch->boundary);
    INFO("framing mismatch at ", mismatch->boundary, " for input ", quoted_doc);
    CHECK(mismatch->actual == expected);
    return;
  }
  CHECK_FALSE(mismatch.has_value());
}

// One SSE event as it should appear on the wire. `RenderSse` and `Captured`
// derive both the document and the expected events from the same table, so a
// test states the framing semantics once and the sweep proves byte-safety.
struct WireEvent {
  std::string_view name{"message"};
  std::string_view data{};
};

std::string RenderSse(const std::vector<WireEvent>& events,
                      std::string_view eol = "\n") {
  std::string doc;
  for (const WireEvent& event : events) {
    if (event.name != "message") {
      doc += "event: ";
      doc.append(event.name);
      doc.append(eol);
    }
    // A multi-line data value travels as one data: line per '\n'.
    std::string_view rest = event.data;
    while (true) {
      const std::size_t line_end = rest.find('\n');
      doc += "data: ";
      doc.append(rest.substr(0, line_end));
      doc.append(eol);
      if (line_end == std::string_view::npos) {
        break;
      }
      rest.remove_prefix(line_end + 1);
    }
    doc.append(eol);  // Blank line terminates the dispatch.
  }
  return doc;
}

std::vector<CapturedEvent> Captured(const std::vector<WireEvent>& events) {
  std::vector<CapturedEvent> captured;
  captured.reserve(events.size());
  for (const WireEvent& event : events) {
    captured.push_back(CapturedEvent{.name = std::string{event.name},
                                     .data = std::string{event.data}});
  }
  return captured;
}

// Test-only lens on provider delta payloads: decodes the first JSON string
// value of `key` (with the escapes providers emit in deltas) so a fragment
// reassembly can be asserted without linking a JSON parser into this test.
std::string JsonStringField(std::string_view chunk, std::string_view key) {
  std::string needle = "\"";
  needle.append(key);
  needle += "\":\"";
  const std::size_t start = chunk.find(needle);
  if (start == std::string_view::npos) {
    return {};
  }
  std::string value;
  std::size_t index = start + needle.size();
  while (index < chunk.size()) {
    const char c = chunk[index];
    if (c == '\\' && index + 1 < chunk.size()) {
      const char escaped = chunk[index + 1];
      value.push_back(escaped == 'n' ? '\n' : escaped);
      index += 2;
      continue;
    }
    if (c == '"') {
      break;
    }
    value.push_back(c);
    ++index;
  }
  return value;
}

}  // namespace

TEST_CASE(
    "SseParser: incremental feeds produce chunk-boundary-invariant events") {
  // Recorded-style stream exercising: comments, explicit event names,
  // multi-line data buffers, CRLF framing, and multi-byte UTF-8 payloads (héllo
  // 🎉).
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
      {.name = "message",
       .data = "{\"text\":\"h\xc3\xa9llo\"}\n{\"text\":\" \xf0\x9f\x8e\x89\"}"},
      {.name = "message", .data = "{\"done\":true}"},
  };

  SUBCASE("whole-buffer feed yields the canonical event sequence") {
    CHECK(FeedInChunks(doc, doc.size()) == expected);
  }

  SUBCASE("1-byte, 2-byte, 3-byte, 7-byte, and 13-byte feeds are identical") {
    for (const std::size_t chunk :
         {std::size_t{1}, std::size_t{2}, std::size_t{3}, std::size_t{7},
          std::size_t{13}}) {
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
    CHECK(events ==
          std::vector<CapturedEvent>{{.name = "message", .data = "a\nb"}});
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
    CHECK(events ==
          std::vector<CapturedEvent>{{.name = "message", .data = "tail"}});
  }

  SUBCASE("multi-byte UTF-8 split across 1-byte feeds survives intact") {
    const std::string doc = "data: \xf0\x9f\x8e\x89\xc3\xa9\r\n\r\n";
    const std::vector<CapturedEvent> expected{
        {.name = "message", .data = "\xf0\x9f\x8e\x89\xc3\xa9"},
    };
    CHECK(FeedInChunks(doc, 1) == expected);
  }
}

TEST_CASE(
    "SseParser: provider tool-argument fragments reassemble at every split") {
  // OpenAI chat.completion.chunk stream carrying one tool call whose
  // `arguments` JSON arrives in three fragments. The second fragment starts
  // with a JSON-escaped newline and the third starts right after the closing
  // quote of "command", i.e. exactly where a byte-unsafe parser would corrupt
  // the tool arguments the model produced.
  const std::vector<WireEvent> chunks{
      {.data =
           R"({"choices":[{"delta":{"role":"assistant","content":"Reading "}}]})"},
      {.data =
           R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"call_1","type":"function","function":{"name":"bash","arguments":"{\"command\":\"printf 'a"}}]}}]})"},
      {.data =
           R"({"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"\\nb'\""}}]}}]})"},
      {.data =
           R"({"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":",\"timeout_ms\":1200}"}}]}}]})"},
      {.data = R"({"choices":[{"delta":{},"finish_reason":"tool_calls"}]})"},
      {.data = "[DONE]"},
  };
  const std::vector<CapturedEvent> expected = Captured(chunks);

  SUBCASE("LF framing is chunk-boundary invariant") {
    CheckFramingInvariant(RenderSse(chunks), expected);
  }

  SUBCASE("CRLF framing of the same payload is equivalent") {
    CheckFramingInvariant(RenderSse(chunks, "\r\n"), expected);
  }

  SUBCASE("the fragments decode to the model's original tool arguments") {
    const std::vector<CapturedEvent> events =
        FeedInChunks(RenderSse(chunks), 3);
    REQUIRE(events.size() == chunks.size());
    // The live decoder sees these chunks verbatim: no merge, no reorder.
    for (std::size_t i = 0; i < chunks.size(); ++i) {
      CAPTURE(i);
      CHECK(events[i].name == "message");
      CHECK(events[i].data == chunks[i].data);
    }
    CHECK(JsonStringField(events[0].data, "arguments").empty());
    CHECK(JsonStringField(events[1].data, "arguments") ==
          R"({"command":"printf 'a)");
    CHECK(JsonStringField(events[2].data, "arguments") == "\\nb'\"");
    CHECK(JsonStringField(events[3].data, "arguments") ==
          R"(,"timeout_ms":1200})");
    std::string arguments;
    for (const CapturedEvent& event : events) {
      arguments += JsonStringField(event.data, "arguments");
    }
    CHECK(arguments == R"({"command":"printf 'a\nb'","timeout_ms":1200})");
  }
}

TEST_CASE(
    "SseParser: interleaved thinking and tool-call blocks keep event order") {
  // Anthropic Messages stream: a thinking block, then a tool_use block whose
  // input JSON is fragmented, then the stop delta. Event names and payloads
  // must stay paired and ordered under any split. The thinking text carries
  // raw multi-byte UTF-8, so a split inside a code point is exercised too.
  const std::string thinking_utf8 =
      R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"Let me check )"
      "\xc3\xa9"
      R"( then )"
      "\xf0\x9f\x8e\x89"
      R"(."}})";
  const std::vector<WireEvent> events{
      {.name = "message_start",
       .data =
           R"({"type":"message_start","message":{"id":"msg_1","role":"assistant"}})"},
      {.name = "content_block_start",
       .data =
           R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}})"},
      {.name = "content_block_delta",
       .data =
           R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"Let me check "}})"},
      {.name = "content_block_delta", .data = thinking_utf8},
      {.name = "content_block_delta",
       .data =
           R"({"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"sig-1"}})"},
      {.name = "content_block_stop",
       .data = R"({"type":"content_block_stop","index":0})"},
      {.name = "content_block_start",
       .data =
           R"({"type":"content_block_start","index":1,"content_block":{"type":"tool_use","id":"toolu_1","name":"bash","input":{}}})"},
      {.name = "content_block_delta",
       .data =
           R"({"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"{\"comm"}})"},
      {.name = "content_block_delta",
       .data =
           R"({"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"and\":\"tr"}})"},
      {.name = "content_block_delta",
       .data =
           R"({"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"ue\"}"}})"},
      {.name = "content_block_stop",
       .data = R"({"type":"content_block_stop","index":1})"},
      {.name = "message_delta",
       .data =
           R"({"type":"message_delta","delta":{"stop_reason":"tool_use"}})"},
      {.name = "message_stop", .data = R"({"type":"message_stop"})"},
  };

  CheckFramingInvariant(RenderSse(events), Captured(events));

  const std::vector<CapturedEvent> fed =
      FeedInChunks(RenderSse(events, "\r\n"), 1);
  REQUIRE(fed.size() == events.size());
  const std::vector<std::string> expected_names{
      "message_start",       "content_block_start", "content_block_delta",
      "content_block_delta", "content_block_delta", "content_block_stop",
      "content_block_start", "content_block_delta", "content_block_delta",
      "content_block_delta", "content_block_stop",  "message_delta",
      "message_stop",
  };
  for (std::size_t i = 0; i < fed.size(); ++i) {
    CAPTURE(i);
    CHECK(fed[i].name == expected_names[i]);
  }
  std::string partial_json;
  for (const CapturedEvent& event : fed) {
    partial_json += JsonStringField(event.data, "partial_json");
  }
  CHECK(partial_json == R"({"command":"true"})");
  // Thinking text is only reachable through the thinking block delta events.
  CHECK(JsonStringField(fed[2].data, "thinking") == "Let me check ");
  CHECK(JsonStringField(fed[3].data, "thinking") ==
        "Let me check \xc3\xa9 then \xf0\x9f\x8e\x89.");
  CHECK(JsonStringField(fed[4].data, "signature") == "sig-1");
}

TEST_CASE(
    "SseParser: malformed payloads are forwarded verbatim and never stop "
    "framing") {
  // The parser is a framing layer: it must not validate JSON, drop a broken
  // event, or let one broken event swallow the next one.
  const std::vector<WireEvent> events{
      {.data = R"({"type":"text","text":"unterminated)"},
      {.data = R"({]not json at all[)"},
      {.data = "{\"type\":\"text\",\"text\":\"after\"}"},
      {.data = ""},
  };
  const std::string doc = RenderSse(events);

  CheckFramingInvariant(doc, Captured(events));

  const std::vector<CapturedEvent> fed = FeedInChunks(doc, 1);
  REQUIRE(fed.size() == events.size());
  CHECK(fed[0].data == R"({"type":"text","text":"unterminated)");
  CHECK(fed[1].data == R"({]not json at all[)");
  CHECK(fed[2].data == R"({"type":"text","text":"after"})");
  // An empty data value still dispatches an (empty-data) event.
  CHECK(fed[3].data.empty());

  // Replaying the same recorded bytes is idempotent: no state leaks between
  // parser instances, which is what "replayable" means for recovery tests.
  CHECK(FeedInChunks(doc, 1) == fed);
  CHECK(FeedInChunks(doc, doc.size()) == fed);
}

TEST_CASE("SseParser: a mid-stream error event does not truncate the stream") {
  const std::string doc =
      "data: {\"choices\":[{\"delta\":{\"content\":\"partial\"}}]}\r\n"
      "\r\n"
      "event: error\r\n"
      "data: {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\","
      "\"message\":\"busy\"}}\r\n"
      "\r\n"
      "data: {\"choices\":[{\"delta\":{\"content\":\"after\"}}]}\r\n"
      "\r\n"
      "data: [DONE]\r\n"
      "\r\n";
  const std::vector<CapturedEvent> expected{
      {.name = "message",
       .data = R"({"choices":[{"delta":{"content":"partial"}}]})"},
      {.name = "error",
       .data =
           R"({"type":"error","error":{"type":"overloaded_error","message":"busy"}})"},
      {.name = "message",
       .data = R"({"choices":[{"delta":{"content":"after"}}]})"},
      {.name = "message", .data = "[DONE]"},
  };

  CheckFramingInvariant(doc, expected);

  // A decoder error handler that stops consuming must not require the parser
  // to stop: all earlier events are a prefix of the full replay, so a
  // mid-stream failure stays replayable from the beginning.
  const std::vector<CapturedEvent> full = FeedInChunks(doc, 5);
  REQUIRE(full == expected);
  const std::vector<CapturedEvent> up_to_error(full.begin(), full.begin() + 2);
  CHECK(up_to_error ==
        std::vector<CapturedEvent>(expected.begin(), expected.begin() + 2));
}

TEST_CASE(
    "SseParser: trailing events without a blank line are flushed for every "
    "split") {
  SUBCASE("trailing multi-line event with no final blank line or newline") {
    const std::string doc =
        "data: first\r\n"
        "\r\n"
        "event: custom\r\n"
        "data: tail-a\r\n"
        "data: tail-b";
    const std::vector<CapturedEvent> expected{
        {.name = "message", .data = "first"},
        {.name = "custom", .data = "tail-a\ntail-b"},
    };
    CheckFramingInvariant(doc, expected);
  }

  SUBCASE("trailing CR-terminated event is flushed") {
    const std::string doc = "data: a\r\rdata: b\r";
    const std::vector<CapturedEvent> expected{
        {.name = "message", .data = "a"},
        {.name = "message", .data = "b"},
    };
    CheckFramingInvariant(doc, expected);
  }

  SUBCASE("Complete is idempotent and never re-emits") {
    std::vector<CapturedEvent> events;
    SseParser parser{[&events](const SseParser::Event& ev) {
      events.push_back(CapturedEvent{.name = ev.name, .data = ev.data});
    }};
    parser.Feed("data: tail");
    parser.Complete();
    parser.Complete();
    CHECK(events ==
          std::vector<CapturedEvent>{{.name = "message", .data = "tail"}});
  }

  SUBCASE("Complete with no data never emits") {
    std::vector<CapturedEvent> events;
    SseParser parser{[&events](const SseParser::Event& ev) {
      events.push_back(CapturedEvent{.name = ev.name, .data = ev.data});
    }};
    parser.Feed(": keepalive\r\n");
    parser.Feed("event: custom\r\n");
    parser.Complete();
    CHECK(events.empty());
    // A parser that never received a byte also completes cleanly.
    parser.Complete();
    CHECK(events.empty());
  }
}

TEST_CASE("SseParser: field syntax edge cases") {
  SUBCASE("a field without a colon has an empty value") {
    // "data" alone means data with an empty value, so it dispatches an
    // empty-data event; "retry" is accepted and ignored.
    const std::string doc = "data\n\nretry\ndata\n\n";
    const std::vector<CapturedEvent> expected{
        {.name = "message", .data = ""},
        {.name = "message", .data = ""},
    };
    CheckFramingInvariant(doc, expected);
  }

  SUBCASE("at most one leading space is stripped from a value") {
    const std::string doc = "data:x\n\ndata:  x\n\ndata: x \n\n";
    const std::vector<CapturedEvent> expected{
        {.name = "message", .data = "x"},
        {.name = "message", .data = " x"},
        {.name = "message", .data = "x "},
    };
    CheckFramingInvariant(doc, expected);
  }

  SUBCASE("field names are case sensitive and unknown fields are ignored") {
    const std::string doc =
        "Data: ignored\n"
        "datax: ignored\n"
        "data: kept\n"
        "id: 7\n"
        "retry: 3000\n"
        "\n";
    const std::vector<CapturedEvent> expected{
        {.name = "message", .data = "kept"},
    };
    CheckFramingInvariant(doc, expected);
  }

  SUBCASE("an empty event field dispatches as the default message event") {
    // SSE spec: an empty event type is dispatched as "message".
    const std::string doc = "event:\ndata: x\n\n";
    const std::vector<CapturedEvent> expected{
        {.name = "message", .data = "x"},
    };
    CheckFramingInvariant(doc, expected);
  }

  SUBCASE("comment lines are ignored even without a leading space") {
    const std::string doc = ":ping\ndata: x\n: ping\n\n";
    const std::vector<CapturedEvent> expected{
        {.name = "message", .data = "x"},
    };
    CheckFramingInvariant(doc, expected);
  }

  SUBCASE(
      "a blank line without data does not dispatch or leak the event name") {
    const std::string doc =
        "event: custom\n"
        "\n"
        "data: x\n"
        "\n";
    const std::vector<CapturedEvent> expected{
        {.name = "message", .data = "x"},
    };
    CheckFramingInvariant(doc, expected);
  }
}

TEST_CASE("SseParser: enforces configurable max buffer cap against OOM") {
  SUBCASE("single unterminated line exceeding cap fails with kProtocolError") {
    std::vector<CapturedEvent> events;
    SseParser parser(
        [&events](const SseParser::Event& ev) {
          events.push_back(CapturedEvent{.name = ev.name, .data = ev.data});
        },
        /*max_buffer_bytes=*/32);

    const std::string huge_unterminated(128, 'x');
    CHECK_FALSE(parser.Feed("data: " + huge_unterminated));
    const pike::Status st = parser.status();
    REQUIRE(!st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kProtocolError);
    CHECK(parser.overflowed());
    CHECK(events.empty());

    // Subsequent Feed and Complete calls stay latched in overflow error state.
    CHECK_FALSE(parser.Feed("\n\ndata: after\n\n"));
    CHECK_FALSE(parser.Complete());
    CHECK(events.empty());
  }

  SUBCASE(
      "multi-line data flood without blank line delimiter fails at cap while "
      "many bounded events succeed") {
    std::vector<CapturedEvent> events;
    SseParser parser(
        [&events](const SseParser::Event& ev) {
          events.push_back(CapturedEvent{.name = ev.name, .data = ev.data});
        },
        /*max_buffer_bytes=*/48);

    // Many small dispatched events never trip the cap because each blank line
    // flushes data_buffer_.
    for (int i = 0; i < 20; ++i) {
      REQUIRE(parser.Feed("data: small-payload\n\n"));
    }
    REQUIRE(events.size() == 20);

    // Accumulating data: lines without a blank line trips the cap cleanly.
    REQUIRE(parser.Feed("data: 0123456789abcdef\n"));
    REQUIRE(parser.Feed("data: 0123456789abcdef\n"));
    CHECK_FALSE(parser.Feed("data: 0123456789abcdef\n"));
    const pike::Status third = parser.status();
    REQUIRE(!third.has_value());
    CHECK(third.error().code == pike::ErrorCode::kProtocolError);
    CHECK(parser.overflowed());
    CHECK(events.size() == 20);
  }
}

TEST_CASE(
    "Provider adapters propagate SSE and stream buffer overflow errors "
    "cleanly") {
  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  const std::string oversized_line =
      "data: {\"payload\":\"" + std::string(512, 'A') + "\"}";

  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        if (req.find("/tool-flood/") != std::string_view::npos) {
          return pike::testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "text/event-stream"}},
              .chunks =
                  {"event: content_block_start\n"
                   "data: {\"type\":\"content_block_start\",\"index\":0,"
                   "\"content_block\":{\"type\":\"tool_use\",\"id\":\"tu_1\","
                   "\"name\":\"write\",\"input\":{}}}\n\n",
                   "event: content_block_delta\n"
                   "data: {\"type\":\"content_block_delta\",\"index\":0,"
                   "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":"
                   "\"{\\\"a\\\":\\\"" +
                       std::string(100, 'x') + "\\\"\"}}\n\n",
                   "event: content_block_delta\n"
                   "data: {\"type\":\"content_block_delta\",\"index\":0,"
                   "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":"
                   "\",\\\"b\\\":\\\"" +
                       std::string(100, 'y') + "\\\"\"}}\n\n",
                   "event: content_block_delta\n"
                   "data: {\"type\":\"content_block_delta\",\"index\":0,"
                   "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":"
                   "\",\\\"c\\\":\\\"" +
                       std::string(100, 'z') + "\\\"}\"}}\n\n"},
          };
        }
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks = {oversized_line},
        };
      }};
  REQUIRE(server.ok());

  pike::ai::InferenceRequest req;
  req.model = "test-model";
  req.messages = {pike::ai::ModelMessage{.role = pike::ai::MessageRole::kUser,
                                         .content = "hi"}};

  auto pump_stream = [&](pike::ai::ProviderAdapter& adapter) {
    pike::Status out = pike::Ok();
    auto op =
        pike::StartTask(loop, adapter.Stream(req, {}),
                        [&out](pike::Status res) { out = std::move(res); });
    REQUIRE(
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    return out;
  };

  pike::ai::AnthropicAdapter anthropic{*http,
                                       {.base_url = server.BaseUrl(),
                                        .api_key = "k",
                                        .max_sse_buffer_bytes = 256}};
  const pike::Status ant_st = pump_stream(anthropic);
  REQUIRE(!ant_st.has_value());
  CHECK(ant_st.error().code == pike::ErrorCode::kProtocolError);

  pike::ai::GeminiAdapter gemini{*http,
                                 {.base_url = server.BaseUrl(),
                                  .api_key = "k",
                                  .max_sse_buffer_bytes = 256}};
  const pike::Status gem_st = pump_stream(gemini);
  REQUIRE(!gem_st.has_value());
  CHECK(gem_st.error().code == pike::ErrorCode::kProtocolError);

  pike::ai::OpenAiCompatAdapter compat{*http,
                                       {.provider_name = "vllm",
                                        .base_url = server.BaseUrl() + "/v1",
                                        .max_sse_buffer_bytes = 256}};
  const pike::Status compat_st = pump_stream(compat);
  REQUIRE(!compat_st.has_value());
  CHECK(compat_st.error().code == pike::ErrorCode::kProtocolError);

  pike::ai::OpenAiResponsesAdapter responses{*http,
                                             {.base_url = server.BaseUrl(),
                                              .api_key = "k",
                                              .max_sse_buffer_bytes = 256}};
  const pike::Status resp_st = pump_stream(responses);
  REQUIRE(!resp_st.has_value());
  CHECK(resp_st.error().code == pike::ErrorCode::kProtocolError);

  // Also verify per-stream accumulated tool-argument cap across small SSE
  // events sets partial_output_emitted cleanly.
  pike::ai::AnthropicAdapter anthropic_flood{
      *http,
      {.base_url = server.BaseUrl() + "/tool-flood",
       .api_key = "k",
       .max_sse_buffer_bytes = 260}};
  const pike::Status flood_st = pump_stream(anthropic_flood);
  REQUIRE(!flood_st.has_value());
  if (!flood_st.has_value()) {
    CHECK(flood_st.error().code == pike::ErrorCode::kProtocolError);
    CHECK(flood_st.error().partial_output_emitted);
  }
}
