#include <doctest/doctest.h>

#include "TerminalInput.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using pike::tui::InputEvent;
using pike::tui::Key;
using pike::tui::TerminalInputParser;

std::vector<Key> Keys(const std::vector<InputEvent>& events) {
  std::vector<Key> keys;
  keys.reserve(events.size());
  for (const InputEvent& event : events) {
    keys.push_back(event.key);
  }
  return keys;
}

// Chunk-independent projection of an event stream: `key` plus text, with
// adjacent text events merged. A bytewise feed emits one text event per code
// point while a one-shot feed emits one per contiguous run, and both describe
// the same input.
using CanonicalEvents = std::vector<std::pair<Key, std::string>>;

CanonicalEvents Canonical(const std::vector<InputEvent>& events) {
  CanonicalEvents merged;
  merged.reserve(events.size());
  for (const InputEvent& event : events) {
    if (event.key == Key::kText && !merged.empty() &&
        merged.back().first == Key::kText) {
      merged.back().second += event.text;
      continue;
    }
    merged.push_back({event.key, event.text});
  }
  return merged;
}

std::string TextOf(const std::vector<InputEvent>& events) {
  std::string text;
  for (const InputEvent& event : events) {
    if (event.key == Key::kText) {
      text += event.text;
    }
  }
  return text;
}

// Feeds `input` in fixed-size chunks through one parser and returns the merged
// event stream, so any chunk size can be compared with the one-shot parse.
CanonicalEvents FeedInChunks(std::string_view input, std::size_t chunk) {
  TerminalInputParser parser;
  std::vector<InputEvent> events;
  for (std::size_t offset = 0; offset < input.size(); offset += chunk) {
    const std::size_t size = std::min(chunk, input.size() - offset);
    for (InputEvent& event : parser.Feed(input.substr(offset, size))) {
      events.push_back(std::move(event));
    }
  }
  return Canonical(events);
}

// Feeds `input` as two reads at `split` and returns the merged event stream.
CanonicalEvents FeedInTwoParts(std::string_view input, std::size_t split) {
  TerminalInputParser parser;
  std::vector<InputEvent> events;
  for (InputEvent& event : parser.Feed(input.substr(0, split))) {
    events.push_back(std::move(event));
  }
  for (InputEvent& event : parser.Feed(input.substr(split))) {
    events.push_back(std::move(event));
  }
  return Canonical(events);
}

// Empty when every chunk size and every two-part split produces `expected`.
std::string FirstSplitMismatch(std::string_view input,
                               const CanonicalEvents& expected) {
  for (std::size_t chunk = 1; chunk <= input.size(); ++chunk) {
    if (FeedInChunks(input, chunk) != expected) {
      return "chunk size " + std::to_string(chunk);
    }
  }
  for (std::size_t split = 1; split < input.size(); ++split) {
    if (FeedInTwoParts(input, split) != expected) {
      return "two-part split at byte " + std::to_string(split);
    }
  }
  return {};
}

void CheckSplitInvariant(std::string_view input,
                         const CanonicalEvents& expected) {
  const std::string mismatch = FirstSplitMismatch(input, expected);
  CHECK_MESSAGE(mismatch.empty(), mismatch);
}

}  // namespace

TEST_CASE("TerminalInput: contiguous text becomes one text event") {
  TerminalInputParser parser;
  const std::vector<InputEvent> events = parser.Feed("hello world");
  REQUIRE(events.size() == 1);
  CHECK(events[0].key == Key::kText);
  CHECK(events[0].text == "hello world");
}

TEST_CASE("TerminalInput: Enter submits while newline keys insert") {
  TerminalInputParser parser;
  CHECK(Keys(parser.Feed("\r")) == std::vector<Key>{Key::kEnter});
  // Ctrl+J is 0x0A; Shift+Enter arrives as LF on Ghostty-style terminals.
  CHECK(Keys(parser.Feed("\n")) == std::vector<Key>{Key::kNewline});
  // Kitty's "map shift+enter send_text all \e\r".
  CHECK(Keys(parser.Feed("\x1b\r")) == std::vector<Key>{Key::kNewline});
  // Kitty CSI-u shift+enter, including the event-type sub-parameter.
  CHECK(Keys(parser.Feed("\x1b[13;2u")) == std::vector<Key>{Key::kNewline});
  CHECK(Keys(parser.Feed("\x1b[13;2:1u")) == std::vector<Key>{Key::kNewline});
  // xterm modifyOtherKeys shift+enter.
  CHECK(Keys(parser.Feed("\x1b[27;2;13~")) == std::vector<Key>{Key::kNewline});
}

TEST_CASE("TerminalInput: Alt+Enter is a distinct key for follow-up queuing") {
  TerminalInputParser parser;
  CHECK(Keys(parser.Feed("\x1b[13;3u")) == std::vector<Key>{Key::kAltEnter});
  CHECK(Keys(parser.Feed("\x1b[27;3;13~")) == std::vector<Key>{Key::kAltEnter});
}

TEST_CASE("TerminalInput: text, newline and submit in one chunk stay ordered") {
  TerminalInputParser parser;
  const std::vector<InputEvent> events = parser.Feed("one\ntwo\r");
  REQUIRE(events.size() == 4);
  CHECK(events[0].key == Key::kText);
  CHECK(events[0].text == "one");
  CHECK(events[1].key == Key::kNewline);
  CHECK(events[2].key == Key::kText);
  CHECK(events[2].text == "two");
  CHECK(events[3].key == Key::kEnter);
}

TEST_CASE("TerminalInput: UTF-8 split across reads is reassembled") {
  TerminalInputParser parser;
  CHECK(parser.Feed("\xE4\xB8").empty());
  const std::vector<InputEvent> events = parser.Feed("\x96");
  REQUIRE(events.size() == 1);
  CHECK(events[0].text == "\xE4\xB8\x96");  // 世

  // A 4-byte code point delivered one byte at a time.
  const std::string emoji = "\xF0\x9F\x99\x82";
  for (std::size_t i = 0; i + 1 < emoji.size(); ++i) {
    CHECK(parser.Feed(std::string_view{emoji}.substr(i, 1)).empty());
  }
  const std::vector<InputEvent> tail =
      parser.Feed(std::string_view{emoji}.substr(emoji.size() - 1));
  REQUIRE(tail.size() == 1);
  CHECK(tail[0].text == emoji);
}

TEST_CASE("TerminalInput: malformed UTF-8 cannot stall the parser") {
  TerminalInputParser parser;
  const std::vector<InputEvent> events = parser.Feed("\xC3(");
  REQUIRE(events.size() == 1);
  CHECK(events[0].key == Key::kText);
  CHECK(events[0].text.find('(') != std::string::npos);
  // A stray continuation byte is forwarded rather than dropped forever.
  const std::vector<InputEvent> stray = parser.Feed("\x80");
  REQUIRE(stray.size() == 1);
  CHECK(stray[0].key == Key::kText);
}

TEST_CASE("TerminalInput: arrows, Home, End and Delete") {
  TerminalInputParser parser;
  CHECK(Keys(parser.Feed("\x1b[A")) == std::vector<Key>{Key::kUp});
  CHECK(Keys(parser.Feed("\x1b[B")) == std::vector<Key>{Key::kDown});
  CHECK(Keys(parser.Feed("\x1b[C")) == std::vector<Key>{Key::kRight});
  CHECK(Keys(parser.Feed("\x1b[D")) == std::vector<Key>{Key::kLeft});
  CHECK(Keys(parser.Feed("\x1b[H")) == std::vector<Key>{Key::kHome});
  CHECK(Keys(parser.Feed("\x1b[F")) == std::vector<Key>{Key::kEnd});
  CHECK(Keys(parser.Feed("\x1b[1~")) == std::vector<Key>{Key::kHome});
  CHECK(Keys(parser.Feed("\x1b[4~")) == std::vector<Key>{Key::kEnd});
  CHECK(Keys(parser.Feed("\x1b[3~")) == std::vector<Key>{Key::kDelete});
  CHECK(Keys(parser.Feed("\x1bOH")) == std::vector<Key>{Key::kHome});
  CHECK(Keys(parser.Feed("\x1bOF")) == std::vector<Key>{Key::kEnd});
}

TEST_CASE("TerminalInput: control keys") {
  TerminalInputParser parser;
  CHECK(Keys(parser.Feed("\x03")) == std::vector<Key>{Key::kCtrlC});
  CHECK(Keys(parser.Feed("\x04")) == std::vector<Key>{Key::kCtrlD});
  CHECK(Keys(parser.Feed("\x0c")) == std::vector<Key>{Key::kCtrlL});
  CHECK(Keys(parser.Feed("\x15")) == std::vector<Key>{Key::kCtrlU});
  CHECK(Keys(parser.Feed("\x17")) == std::vector<Key>{Key::kCtrlW});
  CHECK(Keys(parser.Feed("\x7f")) == std::vector<Key>{Key::kBackspace});
  CHECK(Keys(parser.Feed("\x08")) == std::vector<Key>{Key::kBackspace});
  CHECK(Keys(parser.Feed("\t")) == std::vector<Key>{Key::kTab});
}

TEST_CASE("TerminalInput: an incomplete escape sequence waits for more bytes") {
  TerminalInputParser parser;
  CHECK(parser.Feed("\x1b[").empty());
  CHECK(Keys(parser.Feed("D")) == std::vector<Key>{Key::kLeft});

  CHECK(parser.Feed("\x1b[13;").empty());
  CHECK(Keys(parser.Feed("2u")) == std::vector<Key>{Key::kNewline});
}

TEST_CASE("TerminalInput: a lone Escape is reported immediately") {
  TerminalInputParser parser;
  CHECK(Keys(parser.Feed("\x1b")) == std::vector<Key>{Key::kEscape});
  // And an unknown CSI sequence keeps the parser in sync without emitting a
  // bogus key.
  CHECK(parser.Feed("\x1b[200~").empty());
  CHECK(Keys(parser.Feed("x")) == std::vector<Key>{Key::kText});
}

TEST_CASE("TerminalInput: text and line keys are invariant under every split") {
  // One deterministic document mixing ASCII, 2/3/4-byte UTF-8, CR and LF.
  // Every chunk size and every two-part split must describe the same input,
  // including a boundary in the middle of a multi-byte code point.
  const std::string doc =
      "ab\xC3\xA9\xF0\x9F\x8E\x89"  // "abé🎉"
      "\r"
      "cd"
      "\n";
  const CanonicalEvents expected{
      {Key::kText, "ab\xC3\xA9\xF0\x9F\x8E\x89"},
      {Key::kEnter, ""},
      {Key::kText, "cd"},
      {Key::kNewline, ""},
  };
  CheckSplitInvariant(doc, expected);
  CHECK(FeedInChunks(doc, 1) == expected);
  CHECK(FeedInChunks(doc, doc.size()) == expected);
}

TEST_CASE(
    "TerminalInput: a chunk boundary right after ESC degrades to Escape") {
  // Documented trade-off: a lone ESC at the end of a read is reported
  // immediately so Escape cancels overlays without waiting for a timeout.
  // Consequence: an escape sequence is only recognized when at least the byte
  // after ESC arrived in the same read. This pins that actual semantics.
  TerminalInputParser parser;
  CHECK(Keys(parser.Feed("\x1b")) == std::vector<Key>{Key::kEscape});
  const std::vector<InputEvent> rest = parser.Feed("[A");
  REQUIRE(rest.size() == 1);
  CHECK(rest[0].key == Key::kText);
  CHECK(rest[0].text == "[A");

  // Bytewise feeding therefore cannot produce arrows: ESC is always alone.
  const std::string arrow = "\x1b[A";
  std::vector<InputEvent> bytewise;
  TerminalInputParser bytewise_parser;
  for (const char byte : arrow) {
    for (InputEvent& event : bytewise_parser.Feed(std::string_view{&byte, 1})) {
      bytewise.push_back(std::move(event));
    }
  }
  CHECK(Keys(bytewise).front() == Key::kEscape);
  CHECK(TextOf(bytewise) == "[A");
}

TEST_CASE("TerminalInput: UTF-8 code points are held until complete") {
  const std::vector<std::string> code_points{
      "a",                 // 1 byte
      "\xC3\xA9",          // 2 bytes, é
      "\xE4\xB8\x96",      // 3 bytes, 世
      "\xF0\x9F\x8E\x89",  // 4 bytes, 🎉
  };
  for (const std::string& code_point : code_points) {
    CAPTURE(code_point.size());
    TerminalInputParser parser;
    for (std::size_t i = 0; i + 1 < code_point.size(); ++i) {
      CHECK(parser.Feed(std::string_view{code_point}.substr(i, 1)).empty());
    }
    const std::vector<InputEvent> tail =
        parser.Feed(std::string_view{code_point}.substr(code_point.size() - 1));
    REQUIRE(tail.size() == 1);
    CHECK(tail[0].key == Key::kText);
    CHECK(tail[0].text == code_point);
  }

  // The same code points in one bytewise stream concatenate back exactly.
  std::string mixed;
  for (const std::string& code_point : code_points) {
    mixed += code_point;
  }
  // FeedInChunks already returns the canonical projection, so read text off it.
  std::string reassembled;
  for (const auto& [key, text] : FeedInChunks(mixed, 1)) {
    if (key == Key::kText) {
      reassembled += text;
    }
  }
  CHECK(reassembled == mixed);
}

TEST_CASE("TerminalInput: malformed UTF-8 is forwarded and never stalls") {
  SUBCASE("an invalid lead byte is forwarded as text") {
    TerminalInputParser parser;
    const std::vector<InputEvent> events = parser.Feed("\xFF");
    REQUIRE(events.size() == 1);
    CHECK(events[0].text == "\xFF");
  }

  SUBCASE("an overlong encoding is forwarded byte for byte") {
    // The parser splits framing, it does not validate UTF-8: an overlong
    // sequence still advances one code point (and never swallows the next).
    TerminalInputParser parser;
    const std::vector<InputEvent> events = parser.Feed(
        "\xC0\x80"
        "x");
    CHECK(TextOf(events) ==
          "\xC0\x80"
          "x");
  }

  SUBCASE("a stray continuation byte is forwarded") {
    TerminalInputParser parser;
    const std::vector<InputEvent> events = parser.Feed("\x80");
    REQUIRE(events.size() == 1);
    CHECK(events[0].text == "\x80");
  }

  SUBCASE("a truncated sequence followed by ASCII is forwarded, not dropped") {
    TerminalInputParser parser;
    CHECK(parser.Feed("\xE4\xB8").empty());
    // 'A' is not a continuation byte, so the incomplete lead and the orphaned
    // continuation are emitted rather than buffered forever.
    CHECK(TextOf(parser.Feed("A")) ==
          "\xE4\xB8"
          "A");
  }

  SUBCASE("a lead byte followed by garbage keeps the garbage") {
    TerminalInputParser parser;
    const std::vector<InputEvent> events = parser.Feed("\xC3(");
    CHECK(TextOf(events) == "\xC3(");
  }
}

TEST_CASE("TerminalInput: CSI sequences survive every split point") {
  struct Sequence {
    std::string bytes;
    Key key;
  };
  const std::vector<Sequence> sequences{
      {"\x1b[A", Key::kUp},
      {"\x1b[B", Key::kDown},
      {"\x1b[C", Key::kRight},
      {"\x1b[D", Key::kLeft},
      {"\x1b[H", Key::kHome},
      {"\x1b[F", Key::kEnd},
      {"\x1b[1~", Key::kHome},
      {"\x1b[7~", Key::kHome},
      {"\x1b[4~", Key::kEnd},
      {"\x1b[8~", Key::kEnd},
      {"\x1b[3~", Key::kDelete},
      {"\x1bOH", Key::kHome},
      {"\x1bOF", Key::kEnd},
      {"\x1b[13u", Key::kEnter},
      {"\x1b[13;1u", Key::kEnter},
      {"\x1b[13;2u", Key::kNewline},
      {"\x1b[13;2:1u", Key::kNewline},
      {"\x1b[13;2:3u", Key::kNewline},
      {"\x1b[13;3u", Key::kAltEnter},
      {"\x1b[27;2;13~", Key::kNewline},
      {"\x1b[27;3;13~", Key::kAltEnter},
  };
  for (const Sequence& sequence : sequences) {
    CAPTURE(sequence.bytes);
    // A sequence may straddle any two reads as long as ESC is not the last
    // byte of a read (see the ESC degradation case above), so the sweep starts
    // at split 2.
    for (std::size_t split = 2; split < sequence.bytes.size(); ++split) {
      TerminalInputParser parser;
      CAPTURE(split);
      CHECK(parser.Feed(std::string_view{sequence.bytes}.substr(0, split))
                .empty());
      const std::vector<InputEvent> events =
          parser.Feed(std::string_view{sequence.bytes}.substr(split));
      REQUIRE(events.size() == 1);
      CHECK(events[0].key == sequence.key);
    }
  }
}

TEST_CASE("TerminalInput: Enter, Ctrl+J and CRLF semantics") {
  SUBCASE("carriage return submits and line feed inserts") {
    TerminalInputParser parser;
    CHECK(Keys(parser.Feed("\r")) == std::vector<Key>{Key::kEnter});
    CHECK(Keys(parser.Feed("\x0a")) == std::vector<Key>{Key::kNewline});
  }

  SUBCASE("a CRLF pair inside one read is one Enter") {
    TerminalInputParser parser;
    CHECK(Keys(parser.Feed("\r\n")) == std::vector<Key>{Key::kEnter});
  }

  SUBCASE("other CR/LF combinations keep every keystroke") {
    TerminalInputParser parser;
    CHECK(Keys(parser.Feed("\n\r")) ==
          std::vector<Key>{Key::kNewline, Key::kEnter});
    CHECK(Keys(parser.Feed("\r\r")) ==
          std::vector<Key>{Key::kEnter, Key::kEnter});
  }

  SUBCASE("CRLF split across reads stays Enter then Newline") {
    // The parser deliberately keeps no cross-read CR state: CRLF folding only
    // happens inside one read. A split CRLF therefore stays two keys, which is
    // what keeps a following Ctrl+J / Shift+Enter (a bare LF read) distinct
    // from the Enter that preceded it.
    TerminalInputParser parser;
    CHECK(Keys(parser.Feed("\r")) == std::vector<Key>{Key::kEnter});
    CHECK(Keys(parser.Feed("\n")) == std::vector<Key>{Key::kNewline});
  }

  SUBCASE("text around CRLF keeps its order") {
    TerminalInputParser parser;
    const std::vector<InputEvent> events = parser.Feed("a\r\nb");
    REQUIRE(events.size() == 3);
    CHECK(events[0].text == "a");
    CHECK(events[1].key == Key::kEnter);
    CHECK(events[2].text == "b");
  }
}

TEST_CASE(
    "TerminalInput: the ESC CR shift+enter mapping applies only within one "
    "read") {
  SUBCASE("ESC CR in one read is a line break") {
    // Kitty's "map shift+enter send_text all \e\r" form.
    TerminalInputParser parser;
    CHECK(Keys(parser.Feed("\x1b\r")) == std::vector<Key>{Key::kNewline});
  }

  SUBCASE("ESC CR inside text keeps the order") {
    TerminalInputParser parser;
    const std::vector<InputEvent> events = parser.Feed("a\x1b\rb");
    REQUIRE(events.size() == 3);
    CHECK(events[0].text == "a");
    CHECK(events[1].key == Key::kNewline);
    CHECK(events[2].text == "b");
  }

  SUBCASE("ESC CR LF is two line breaks, not one") {
    // Pinned current semantics: only the CR after ESC is folded. Terminals that
    // implement the Kitty mapping send exactly ESC CR, never ESC CR LF.
    TerminalInputParser parser;
    CHECK(Keys(parser.Feed("\x1b\r\n")) ==
          std::vector<Key>{Key::kNewline, Key::kNewline});
  }

  SUBCASE("a lone ESC read before CR is Escape then Enter") {
    // The mapping needs both bytes in the same read: a user pressing Escape
    // and then Enter (or Alt+Enter sent as two writes) stays Escape+Enter.
    TerminalInputParser parser;
    CHECK(Keys(parser.Feed("\x1b")) == std::vector<Key>{Key::kEscape});
    CHECK(Keys(parser.Feed("\r")) == std::vector<Key>{Key::kEnter});
  }

  SUBCASE("ESC followed by anything else stays a lone Escape") {
    TerminalInputParser parser;
    const std::vector<InputEvent> alt_x = parser.Feed("\x1bx");
    REQUIRE(alt_x.size() == 2);
    CHECK(alt_x[0].key == Key::kEscape);
    CHECK(alt_x[1].text == "x");

    // Escape then a multi-byte code point: the UTF-8 sequence is not consumed
    // by the escape path.
    const std::vector<InputEvent> alt_e_acute = parser.Feed("\x1b\xC3\xA9");
    REQUIRE(alt_e_acute.size() == 2);
    CHECK(alt_e_acute[0].key == Key::kEscape);
    CHECK(alt_e_acute[1].text == "\xC3\xA9");

    TerminalInputParser escapes;
    CHECK(Keys(escapes.Feed("\x1b\x1b")) ==
          std::vector<Key>{Key::kEscape, Key::kEscape});
  }

  SUBCASE("an SS3 sequence split after ESC O still resolves") {
    TerminalInputParser parser;
    CHECK(parser.Feed("\x1bO").empty());
    CHECK(Keys(parser.Feed("H")) == std::vector<Key>{Key::kHome});
  }

  SUBCASE("an unknown CSI sequence is consumed without desync") {
    TerminalInputParser parser;
    CHECK(parser.Feed("\x1b[200~").empty());
    CHECK(Keys(parser.Feed("x")) == std::vector<Key>{Key::kText});
  }
}

TEST_CASE(
    "TerminalInput: unsupported Enter encodings are swallowed, never typed") {
  SUBCASE("CSI-u modifiers other than Shift/Alt produce no event") {
    // Ctrl+Shift+Enter (5) is not bound: it must not fall through as text or
    // as a submit, so a frontend cannot accidentally submit.
    TerminalInputParser parser;
    CHECK(parser.Feed("\x1b[13;5u").empty());
    CHECK(parser.Feed("\x1b[27;5;13~").empty());
    CHECK(parser.Feed("\x1b[13;2u\r").size() == 2);
  }

  SUBCASE("Shift+Enter and Alt+Enter stay distinct keys") {
    TerminalInputParser parser;
    CHECK(Keys(parser.Feed("\x1b[13;2u")) == std::vector<Key>{Key::kNewline});
    CHECK(Keys(parser.Feed("\x1b[13;3u")) == std::vector<Key>{Key::kAltEnter});
    CHECK(Keys(parser.Feed("\x1b[27;2;13~")) ==
          std::vector<Key>{Key::kNewline});
    CHECK(Keys(parser.Feed("\x1b[27;3;13~")) ==
          std::vector<Key>{Key::kAltEnter});
  }
}

TEST_CASE(
    "TerminalInput: NUL and unmapped control bytes are dropped, not typed") {
  SUBCASE("NUL splits surrounding text and is not forwarded") {
    TerminalInputParser parser;
    const std::vector<InputEvent> events =
        parser.Feed(std::string_view{"a\x00"
                                     "b",
                                     3});
    REQUIRE(events.size() == 2);
    CHECK(events[0].text == "a");
    CHECK(events[1].text == "b");
  }

  SUBCASE("an unmapped control byte is dropped") {
    TerminalInputParser parser;
    CHECK(parser.Feed("\x1c").empty());
    CHECK(Keys(parser.Feed("\x03")) == std::vector<Key>{Key::kCtrlC});
  }

  SUBCASE("an unknown tilde sequence is consumed") {
    TerminalInputParser parser;
    CHECK(parser.Feed("\x1b[3;5~").empty());
    CHECK(Keys(parser.Feed("z")) == std::vector<Key>{Key::kText});
  }
}
