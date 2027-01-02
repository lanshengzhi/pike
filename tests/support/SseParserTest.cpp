#include <doctest/doctest.h>

#include "pike/support/SseParser.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::SseParser;
struct Ev {
  std::string name{}, data{};
  bool operator==(const Ev&) const = default;
};

std::vector<Ev> Feed(std::string_view in, std::size_t step) {
  std::vector<Ev> out;
  SseParser p{[&](const auto& e) { out.push_back({e.name, e.data}); }};
  for (std::size_t i = 0; i < in.size(); i += step) p.Feed(in.substr(i, step));
  p.Complete();
  return out;
}

}  // namespace

TEST_CASE("SseParser: framing invariance, syntax, trailing flush, buffer cap") {
  struct Case {
    std::string_view label, doc;
    std::vector<Ev> expected;
  };
  for (const auto& tc : std::vector<Case>{
           {"utf8+reset",
            ": keepalive\r\n\r\nevent: custom\r\ndata: h\xc3\xa9llo\r\ndata: "
            "\xf0\x9f\x8e\x89\r\n\r\ndata: next\r\n\r\n",
            {{"custom", "h\xc3\xa9llo\n\xf0\x9f\x8e\x89"},
             {"message", "next"}}},
           {"lf",
            "data: one\n\ndata: two\n\n",
            {{"message", "one"}, {"message", "two"}}},
           {"cr",
            "data: one\r\rdata: two\r\r",
            {{"message", "one"}, {"message", "two"}}},
           {"trailing",
            "data: first\r\n\r\nevent: tail\r\ndata: a\r\ndata: b",
            {{"message", "first"}, {"tail", "a\nb"}}},
           {"trailing_cr",
            "data: a\r\rdata: b\r",
            {{"message", "a"}, {"message", "b"}}},
           {"space_strip",
            "data\n\nretry\ndata:x\n\ndata:  x\n\ndata: x \n\n",
            {{"message", ""},
             {"message", "x"},
             {"message", " x"},
             {"message", "x "}}},
           {"ignored_fields",
            "Data: no\ndatax: no\nid: 7\n:ping\nevent:\ndata: kept\n\n"
            "event: dropped\n\ndata: def\n\n",
            {{"message", "kept"}, {"message", "def"}}},
           {"malformed+error",
            "data: {broken\n\nevent: error\ndata: {\"err\":1}\n\ndata: "
            "after\n\n",
            {{"message", "{broken"},
             {"error", "{\"err\":1}"},
             {"message", "after"}}}}) {
    CAPTURE(tc.label);
    for (std::size_t step :
         {std::size_t{1}, std::size_t{2}, std::size_t{7}, tc.doc.size() + 1}) {
      CAPTURE(step);
      CHECK(Feed(tc.doc, step) == tc.expected);
    }
  }

  std::vector<Ev> out;
  auto cb = [&](const SseParser::Event& e) { out.push_back({e.name, e.data}); };
  SseParser p0{cb};
  p0.Feed(": comment\r\nevent: x\r\n");
  p0.Complete();
  CHECK(out.empty());
  SseParser p1{cb};
  p1.Feed("data: ok");
  p1.Complete();
  p1.Complete();
  CHECK(out == std::vector<Ev>{{"message", "ok"}});

  std::vector<Ev> ev1;
  SseParser cap1{[&](const auto& e) { ev1.push_back({e.name, e.data}); }, 32};
  CHECK_FALSE(cap1.Feed("data: " + std::string(128, 'x')));
  CHECK(cap1.overflowed());
  CHECK(cap1.status().error().code == pike::ErrorCode::kProtocolError);
  CHECK_FALSE(cap1.Feed("\n\ndata: after\n\n"));
  CHECK_FALSE(cap1.Complete());
  CHECK(ev1.empty());

  std::vector<Ev> ev2;
  SseParser cap2{[&](const auto& e) { ev2.push_back({e.name, e.data}); }, 48};
  for (int i = 0; i < 10; ++i) {
    CAPTURE(i);
    REQUIRE(cap2.Feed("data: small\n\n"));
  }
  CHECK(ev2.size() == 10);
  REQUIRE(cap2.Feed("data: 0123456789abcdef\n"));
  REQUIRE(cap2.Feed("data: 0123456789abcdef\n"));
  CHECK_FALSE(cap2.Feed("data: 0123456789abcdef\n"));
  CHECK(cap2.overflowed());
}

TEST_CASE("SseParser: reports only complete comment lines to on_comment") {
  const std::string doc =
      ": one\r\n:two\n:three\rdata: x\n\nevent: ping\n:id-only\r\n:tail";
  for (const std::size_t step :
       {std::size_t{1}, std::size_t{2}, std::size_t{3}, doc.size()}) {
    CAPTURE(step);
    int comments = 0;
    std::vector<Ev> events;
    SseParser p{
        [&](const SseParser::Event& e) { events.push_back({e.name, e.data}); },
        SseParser::kDefaultMaxBufferBytes, [&] { ++comments; }};
    for (std::size_t i = 0; i < doc.size(); i += step) {
      REQUIRE(p.Feed(doc.substr(i, step)));
    }
    // ":tail" has no line ending yet, so only four complete comments fired.
    CHECK(comments == 4);
    CHECK(events == std::vector<Ev>{{"message", "x"}});
  }

  int comments = 0;
  SseParser overflow_p{[](const SseParser::Event&) {}, 8, [&] { ++comments; }};
  CHECK_FALSE(overflow_p.Feed(": toolongcommentline\n"));
  CHECK_FALSE(overflow_p.Feed(": next\n"));
  CHECK(comments == 0);
}
