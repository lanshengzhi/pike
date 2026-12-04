#include <doctest/doctest.h>

#include "pike/support/SseParser.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::SseParser;

struct Ev {
  std::string name{};
  std::string data{};
  bool operator==(const Ev&) const = default;
};

std::vector<Ev> FeedChunks(std::string_view input, std::size_t step) {
  std::vector<Ev> out;
  SseParser p{
      [&](const SseParser::Event& e) { out.push_back({e.name, e.data}); }};
  for (std::size_t i = 0; i < input.size(); i += step) {
    p.Feed(input.substr(i, step));
  }
  p.Complete();
  return out;
}

void CheckSplitInvariant(std::string_view doc,
                         const std::vector<Ev>& expected) {
  for (std::size_t step :
       {std::size_t{1}, std::size_t{2}, std::size_t{7}, doc.size() + 1}) {
    CAPTURE(step);
    CHECK(FeedChunks(doc, step) == expected);
  }
}

}  // namespace

TEST_CASE(
    "SseParser: chunk-boundary invariance, CRLF/LF/CR, UTF-8, and field "
    "syntax") {
  SUBCASE("joins multiline UTF-8 data and resets event names") {
    CheckSplitInvariant(
        ": keepalive\r\n\r\nevent: custom\r\ndata: h\xc3\xa9llo\r\ndata: "
        "\xf0\x9f\x8e\x89\r\n\r\n"
        "data: next\r\n\r\n",
        {{"custom", "h\xc3\xa9llo\n\xf0\x9f\x8e\x89"}, {"message", "next"}});
  }

  SUBCASE("accepts LF and CR line endings") {
    CheckSplitInvariant("data: one\n\ndata: two\n\n",
                        {{"message", "one"}, {"message", "two"}});
    CheckSplitInvariant("data: one\r\rdata: two\r\r",
                        {{"message", "one"}, {"message", "two"}});
  }

  SUBCASE("flushes trailing events without duplicating them") {
    CheckSplitInvariant("data: first\r\n\r\nevent: tail\r\ndata: a\r\ndata: b",
                        {{"message", "first"}, {"tail", "a\nb"}});
    CheckSplitInvariant("data: a\r\rdata: b\r",
                        {{"message", "a"}, {"message", "b"}});
    {
      std::vector<Ev> out;
      auto cb = [&](const SseParser::Event& e) {
        out.push_back({e.name, e.data});
      };
      SseParser p1{cb};
      p1.Feed(": comment\r\nevent: x\r\n");
      p1.Complete();
      CHECK(out.empty());
      SseParser p2{cb};
      p2.Feed("data: ok");
      p2.Complete();
      p2.Complete();
      CHECK(out == std::vector<Ev>{{"message", "ok"}});
    }
  }

  SUBCASE("recognizes fields and strips one leading space from each value") {
    CheckSplitInvariant("data\n\nretry\ndata:x\n\ndata:  x\n\ndata: x \n\n",
                        {{"message", ""},
                         {"message", "x"},
                         {"message", " x"},
                         {"message", "x "}});
    CheckSplitInvariant(
        "Data: no\ndatax: no\nid: 7\n:ping\nevent:\ndata: kept\n\n"
        "event: dropped\n\ndata: def\n\n",
        {{"message", "kept"}, {"message", "def"}});
  }

  SUBCASE(
      "forwards malformed payloads and error events without dropping later "
      "events") {
    CheckSplitInvariant(
        "data: {broken\n\nevent: error\ndata: {\"err\":1}\n\ndata: after\n\n",
        {{"message", "{broken"},
         {"error", "{\"err\":1}"},
         {"message", "after"}});
  }
}

TEST_CASE(
    "SseParser enforces max buffer cap on unterminated and multi-line "
    "events") {
  SUBCASE(
      "single unterminated line and multi-line flood latch kProtocolError") {
    std::vector<Ev> ev1;
    SseParser p1{
        [&](const SseParser::Event& e) { ev1.push_back({e.name, e.data}); },
        32};
    CHECK_FALSE(p1.Feed("data: " + std::string(128, 'x')));
    CHECK(p1.overflowed());
    CHECK(p1.status().error().code == pike::ErrorCode::kProtocolError);
    CHECK_FALSE(p1.Feed("\n\ndata: after\n\n"));
    CHECK_FALSE(p1.Complete());
    CHECK(ev1.empty());

    std::vector<Ev> ev2;
    SseParser p2{
        [&](const SseParser::Event& e) { ev2.push_back({e.name, e.data}); },
        48};
    for (int i = 0; i < 10; ++i) {
      CAPTURE(i);
      REQUIRE(p2.Feed("data: small\n\n"));
    }
    CHECK(ev2.size() == 10);
    REQUIRE(p2.Feed("data: 0123456789abcdef\n"));
    REQUIRE(p2.Feed("data: 0123456789abcdef\n"));
    CHECK_FALSE(p2.Feed("data: 0123456789abcdef\n"));
    CHECK(p2.overflowed());
  }
}
