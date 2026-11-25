#include <doctest/doctest.h>

#include "Keybindings.hpp"
#include "TerminalInput.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using pike::tui::CanonicalKeyId;
using pike::tui::InputEvent;
using pike::tui::Key;
using pike::tui::NormalizeKeyId;
using pike::tui::ParseKittyKeyboardProtocolReply;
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
  // Kitty's "map shift+enter send_text all \e\r" requires Kitty mode active;
  // when Kitty mode is inactive, legacy \e\r is Alt+Enter (follow-up queue).
  CHECK(Keys(parser.Feed("\x1b\r")) == std::vector<Key>{Key::kAltEnter});
  parser.SetKittyProtocolActive(true);
  CHECK(Keys(parser.Feed("\x1b\r")) == std::vector<Key>{Key::kNewline});
  parser.SetKittyProtocolActive(false);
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
  // An unknown CSI sequence keeps the parser in sync without emitting a
  // bogus key.
  CHECK(parser.Feed("\x1b[999~").empty());
  CHECK(Keys(parser.Feed("x")) == std::vector<Key>{Key::kText});
  // A bracketed paste sequence emits Key::kPaste with its buffered payload.
  const std::vector<InputEvent> pasted = parser.Feed("\x1b[200~abc\x1b[201~");
  REQUIRE(pasted.size() == 1);
  CHECK(pasted[0].key == Key::kPaste);
  CHECK(pasted[0].text == "abc");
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
      {"\x1b[13;2:2u", Key::kNewline},
      {"\x1b[13;3u", Key::kAltEnter},
      {"\x1b[27;2;13~", Key::kNewline},
      {"\x1b[27;3;13~", Key::kAltEnter},
      {"\x1b[2~", Key::kInsert},
      {"\x1b[5~", Key::kPageUp},
      {"\x1b[6~", Key::kPageDown},
      {"\x1b[[5~", Key::kPageUp},
      {"\x1b[[6~", Key::kPageDown},
      {"\x1b[[A", Key::kF1},
      {"\x1bOP", Key::kF1},
      {"\x1b[1;5P", Key::kF1},
      {"\x1b[13~", Key::kF3},
      {"\x1b[24;3~", Key::kF12},
      {"\x1b[?7u", Key::kTerminalKeyboardProtocol},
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
    "TerminalInput: ESC CR maps to Alt+Enter when Kitty is inactive and "
    "Shift+Enter when Kitty is active within one read") {
  SUBCASE("ESC CR in one read honors kitty_protocol_active") {
    TerminalInputParser parser;
    const auto legacy_ev = parser.Feed("\x1b\r");
    REQUIRE(legacy_ev.size() == 1);
    CHECK(legacy_ev[0].key == Key::kAltEnter);
    CHECK(CanonicalKeyId(legacy_ev[0]) == "alt+enter");

    // Kitty's "map shift+enter send_text all \e\r" form.
    parser.SetKittyProtocolActive(true);
    const auto kitty_ev = parser.Feed("\x1b\r");
    REQUIRE(kitty_ev.size() == 1);
    CHECK(kitty_ev[0].key == Key::kNewline);
    CHECK(CanonicalKeyId(kitty_ev[0]) == "shift+enter");
  }

  SUBCASE("ESC CR inside text keeps the order") {
    TerminalInputParser parser;
    const std::vector<InputEvent> legacy_events = parser.Feed("a\x1b\rb");
    REQUIRE(legacy_events.size() == 3);
    CHECK(legacy_events[0].text == "a");
    CHECK(legacy_events[1].key == Key::kAltEnter);
    CHECK(legacy_events[2].text == "b");

    parser.SetKittyProtocolActive(true);
    const std::vector<InputEvent> kitty_events = parser.Feed("a\x1b\rb");
    REQUIRE(kitty_events.size() == 3);
    CHECK(kitty_events[0].text == "a");
    CHECK(kitty_events[1].key == Key::kNewline);
    CHECK(kitty_events[2].text == "b");
  }

  SUBCASE("ESC CR LF keeps distinct events") {
    // Only the CR after ESC is folded. Terminals implementing the Kitty
    // mapping send exactly ESC CR, never ESC CR LF.
    TerminalInputParser parser;
    CHECK(Keys(parser.Feed("\x1b\r\n")) ==
          std::vector<Key>{Key::kAltEnter, Key::kNewline});

    parser.SetKittyProtocolActive(true);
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

  SUBCASE("ESC followed by printable ASCII decodes as Alt+key") {
    TerminalInputParser parser;
    const std::vector<InputEvent> alt_x = parser.Feed("\x1bx");
    REQUIRE(alt_x.size() == 1);
    CHECK(alt_x[0].key == Key::kModifiedChar);
    CHECK(alt_x[0].text == "x");
    CHECK(alt_x[0].alt);
    CHECK_FALSE(alt_x[0].shift);
    CHECK_FALSE(alt_x[0].ctrl);
    CHECK(CanonicalKeyId(alt_x[0]) == "alt+x");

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
    CHECK(parser.Feed("\x1b[999~").empty());
    CHECK(Keys(parser.Feed("x")) == std::vector<Key>{Key::kText});
  }
}

TEST_CASE(
    "TerminalInput: modified Enter encodings preserve modifiers and reject "
    "unsupported masks") {
  SUBCASE("Ctrl+Enter and Super+Enter decode distinctly without plain Enter") {
    TerminalInputParser parser;
    const auto ctrl_u = parser.Feed("\x1b[13;5u");
    REQUIRE(ctrl_u.size() == 1);
    CHECK(ctrl_u[0].key == Key::kEnter);
    CHECK(ctrl_u[0].ctrl);
    CHECK(CanonicalKeyId(ctrl_u[0]) == "ctrl+enter");

    const auto ctrl_mok = parser.Feed("\x1b[27;5;13~");
    REQUIRE(ctrl_mok.size() == 1);
    CHECK(ctrl_mok[0].key == Key::kEnter);
    CHECK(ctrl_mok[0].ctrl);
    CHECK(CanonicalKeyId(ctrl_mok[0]) == "ctrl+enter");

    const auto super_u = parser.Feed("\x1b[13;9u");
    REQUIRE(super_u.size() == 1);
    CHECK(super_u[0].key == Key::kEnter);
    CHECK(super_u[0].super);
    CHECK(CanonicalKeyId(super_u[0]) == "super+enter");

    CHECK(parser.Feed("\x1b[13;17u").empty());
    CHECK(parser.Feed("\x1b[27;17;13~").empty());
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
    "TerminalInput: NUL decodes as ctrl+space and unmapped control bytes are "
    "dropped") {
  SUBCASE("NUL splits surrounding text and decodes as ctrl+space") {
    TerminalInputParser parser;
    const std::vector<InputEvent> events =
        parser.Feed(std::string_view{"a\x00"
                                     "b",
                                     3});
    REQUIRE(events.size() == 3);
    CHECK(events[0].key == Key::kText);
    CHECK(events[0].text == "a");
    CHECK(events[1].key == Key::kModifiedChar);
    CHECK(CanonicalKeyId(events[1]) == "ctrl+space");
    CHECK(events[2].key == Key::kText);
    CHECK(events[2].text == "b");
  }

  SUBCASE("Ctrl+backslash decodes and an unmapped control byte is dropped") {
    TerminalInputParser parser;
    const auto ctrl_backslash = parser.Feed("\x1c");
    REQUIRE(ctrl_backslash.size() == 1);
    CHECK(ctrl_backslash[0].key == Key::kModifiedChar);
    CHECK(CanonicalKeyId(ctrl_backslash[0]) == "ctrl+\\");
    CHECK(parser.Feed("\x1e").empty());
    CHECK(Keys(parser.Feed("\x03")) == std::vector<Key>{Key::kCtrlC});
  }

  SUBCASE("an unknown tilde sequence is consumed") {
    TerminalInputParser parser;
    CHECK(parser.Feed("\x1b[99~").empty());
    CHECK(Keys(parser.Feed("z")) == std::vector<Key>{Key::kText});
  }
}

TEST_CASE("TerminalInput: Kitty keyboard protocol query replies") {
  CHECK(ParseKittyKeyboardProtocolReply("\x1b[?7u") == 7);
  CHECK(ParseKittyKeyboardProtocolReply("\x1b[?0u") == 0);
  CHECK(ParseKittyKeyboardProtocolReply("\x1b[?1u") == 1);
  CHECK_FALSE(ParseKittyKeyboardProtocolReply("\x1b[?u").has_value());
  CHECK_FALSE(ParseKittyKeyboardProtocolReply("\x1b[7u").has_value());

  TerminalInputParser parser;
  const auto reply7 = parser.Feed("\x1b[?7u");
  REQUIRE(reply7.size() == 1);
  CHECK(reply7[0].key == Key::kTerminalKeyboardProtocol);
  CHECK(reply7[0].text == "\x1b[?7u");
  CHECK(CanonicalKeyId(reply7[0]).empty());

  const auto reply0 = parser.Feed("\x1b[?0u");
  REQUIRE(reply0.size() == 1);
  CHECK(reply0[0].key == Key::kTerminalKeyboardProtocol);
  CHECK(reply0[0].text == "\x1b[?0u");
  CHECK(CanonicalKeyId(reply0[0]).empty());

  // Malformed query reply is swallowed cleanly.
  CHECK(parser.Feed("\x1b[?u").empty());

  // Split across reads.
  CHECK(parser.Feed("\x1b[?").empty());
  const auto split = parser.Feed("7u");
  REQUIRE(split.size() == 1);
  CHECK(split[0].key == Key::kTerminalKeyboardProtocol);
  CHECK(split[0].text == "\x1b[?7u");
}

TEST_CASE(
    "TerminalInput: Kitty key-release events are filtered while repeats pass") {
  TerminalInputParser parser;
  // Release events (:3) across CSI-u, CSI-letter, CSI-Fkey, CSI-tilde.
  CHECK(parser.Feed("\x1b[13;2:3u").empty());
  CHECK(parser.Feed("\x1b[13;1:3u").empty());
  CHECK(parser.Feed("\x1b[97;1:3u").empty());
  CHECK(parser.Feed("\x1b[1089::99;5:3u").empty());
  CHECK(parser.Feed("\x1b[1;1:3A").empty());
  CHECK(parser.Feed("\x1b[1;1:3H").empty());
  CHECK(parser.Feed("\x1b[1;1:3P").empty());
  CHECK(parser.Feed("\x1b[3;1:3~").empty());
  CHECK(parser.Feed("\x1b[15;1:3~").empty());

  // Repeat events (:2) pass through identically to presses.
  const auto enter_repeat = parser.Feed("\x1b[13;2:2u");
  REQUIRE(enter_repeat.size() == 1);
  CHECK(enter_repeat[0].key == Key::kNewline);
  CHECK(CanonicalKeyId(enter_repeat[0]) == "shift+enter");

  const auto f5_repeat = parser.Feed("\x1b[15;1:2~");
  REQUIRE(f5_repeat.size() == 1);
  CHECK(f5_repeat[0].key == Key::kF5);
  CHECK(CanonicalKeyId(f5_repeat[0]) == "f5");

  const auto up_repeat = parser.Feed("\x1b[1;3:2A");
  REQUIRE(up_repeat.size() == 1);
  CHECK(up_repeat[0].key == Key::kUp);
  CHECK(up_repeat[0].alt);
  CHECK(CanonicalKeyId(up_repeat[0]) == "alt+up");
}

TEST_CASE(
    "TerminalInput: full xterm/Kitty modifiers, F1-F12, and navigation keys") {
  struct SeqCase {
    std::string_view bytes;
    Key expected_key;
    std::string_view expected_id;
  };
  const std::vector<SeqCase> cases{
      // Function keys F1-F12 (SS3, CSI, CSI-tilde, Linux console)
      {"\x1bOP", Key::kF1, "f1"},
      {"\x1bOQ", Key::kF2, "f2"},
      {"\x1bOR", Key::kF3, "f3"},
      {"\x1bOS", Key::kF4, "f4"},
      {"\x1b[P", Key::kF1, "f1"},
      {"\x1b[Q", Key::kF2, "f2"},
      {"\x1b[S", Key::kF4, "f4"},
      {"\x1b[11~", Key::kF1, "f1"},
      {"\x1b[12~", Key::kF2, "f2"},
      {"\x1b[13~", Key::kF3, "f3"},
      {"\x1b[14~", Key::kF4, "f4"},
      {"\x1b[15~", Key::kF5, "f5"},
      {"\x1b[17~", Key::kF6, "f6"},
      {"\x1b[18~", Key::kF7, "f7"},
      {"\x1b[19~", Key::kF8, "f8"},
      {"\x1b[20~", Key::kF9, "f9"},
      {"\x1b[21~", Key::kF10, "f10"},
      {"\x1b[23~", Key::kF11, "f11"},
      {"\x1b[24~", Key::kF12, "f12"},
      {"\x1b[[A", Key::kF1, "f1"},
      {"\x1b[[B", Key::kF2, "f2"},
      {"\x1b[[C", Key::kF3, "f3"},
      {"\x1b[[D", Key::kF4, "f4"},
      {"\x1b[[E", Key::kF5, "f5"},
      {"\x1b[1;5P", Key::kF1, "ctrl+f1"},
      {"\x1b[1;2S", Key::kF4, "shift+f4"},
      {"\x1b[15;5~", Key::kF5, "ctrl+f5"},
      {"\x1b[21;2~", Key::kF10, "shift+f10"},
      {"\x1b[24;3~", Key::kF12, "alt+f12"},
      // Insert, Clear, Delete, Backspace, Nav with modifiers
      {"\x1b[2~", Key::kInsert, "insert"},
      {"\x1b[2$", Key::kInsert, "shift+insert"},
      {"\x1b[2^", Key::kInsert, "ctrl+insert"},
      {"\x1b[E", Key::kClear, "clear"},
      {"\x1bOE", Key::kClear, "clear"},
      {"\x1b[3;3~", Key::kDelete, "alt+delete"},
      {"\x1b[3;5~", Key::kDelete, "ctrl+delete"},
      {"\x1b[127;5u", Key::kBackspace, "ctrl+backspace"},
      {"\x1b[27;5;127~", Key::kBackspace, "ctrl+backspace"},
      {"\x1b[127;3u", Key::kBackspace, "alt+backspace"},
      {"\x1b[27;3;127~", Key::kBackspace, "alt+backspace"},
      {"\x1b[1;6A", Key::kUp, "shift+ctrl+up"},
      {"\x1b[1;6B", Key::kDown, "shift+ctrl+down"},
      {"\x1b[1;5H", Key::kHome, "ctrl+home"},
      {"\x1b[1;5F", Key::kEnd, "ctrl+end"},
      {"\x1b[5;5~", Key::kPageUp, "ctrl+page_up"},
      {"\x1b[6;5~", Key::kPageDown, "ctrl+page_down"},
      {"\x1b[a", Key::kUp, "shift+up"},
      {"\x1bOa", Key::kUp, "ctrl+up"},
      {"\x1b[[5~", Key::kPageUp, "page_up"},
      {"\x1b[[6~", Key::kPageDown, "page_down"},
      // Ctrl+Shift+letter and Super combos
      {"\x1b[102;6u", Key::kCtrlF, "shift+ctrl+f"},
      {"\x1b[103;6u", Key::kCtrlG, "shift+ctrl+g"},
      {"\x1b[111;6u", Key::kCtrlO, "shift+ctrl+o"},
      {"\x1b[112;6u", Key::kCtrlP, "shift+ctrl+p"},
      {"\x1b[99;6u", Key::kModifiedChar, "shift+ctrl+c"},
      {"\x1b[100;6u", Key::kModifiedChar, "shift+ctrl+d"},
      {"\x1b[27;6;69~", Key::kCtrlE, "shift+ctrl+e"},
      {"\x1b[107;9u", Key::kModifiedChar, "super+k"},
      {"\x1b[107;13u", Key::kModifiedChar, "ctrl+super+k"},
      {"\x1b[107;14u", Key::kModifiedChar, "shift+ctrl+super+k"},
      {"\x1b[49;5u", Key::kModifiedChar, "ctrl+1"},
      {"\x1b[27;5;47~", Key::kModifiedChar, "ctrl+/"},
      {"\x1b[27;7;104~", Key::kModifiedChar, "ctrl+alt+h"},
      {"\x1b[104;7u", Key::kModifiedChar, "ctrl+alt+h"},
      // Lock bits (64=CapsLock, 128=NumLock) are stripped
      {"\x1b[97;133u", Key::kCtrlA, "ctrl+a"},
  };

  for (const SeqCase& item : cases) {
    CAPTURE(item.bytes);
    TerminalInputParser parser;
    const auto events = parser.Feed(item.bytes);
    REQUIRE(events.size() == 1);
    CHECK(events[0].key == item.expected_key);
    CHECK(CanonicalKeyId(events[0]) == item.expected_id);
    CHECK(NormalizeKeyId(CanonicalKeyId(events[0])) == item.expected_id);
  }

  // Cursor Position Report (\x1b[1;5R) must never be misread as F3.
  TerminalInputParser cpr_parser;
  CHECK(cpr_parser.Feed("\x1b[1;5R").empty());

  // Unsupported modifier bits (e.g. 16 -> mod=17) are rejected cleanly.
  TerminalInputParser bad_mod_parser;
  CHECK(bad_mod_parser.Feed("\x1b[99;17u").empty());
}

TEST_CASE("TerminalInput: new control bytes and legacy ESC Alt sequences") {
  struct LegacyCase {
    std::string_view bytes;
    Key expected_key;
    std::string_view expected_id;
  };
  const std::vector<LegacyCase> cases{
      {std::string_view{"\x00", 1}, Key::kModifiedChar, "ctrl+space"},
      {"\x11", Key::kModifiedChar, "ctrl+q"},
      {"\x12", Key::kCtrlR, "ctrl+r"},
      {"\x16", Key::kCtrlV, "ctrl+v"},
      {"\x19", Key::kCtrlY, "ctrl+y"},
      {"\x1a", Key::kCtrlZ, "ctrl+z"},
      {"\x1c", Key::kModifiedChar, "ctrl+\\"},
      {"\x1d", Key::kCtrlRightBracket, "ctrl+]"},
      {"\x1f", Key::kCtrlMinus, "ctrl+-"},
      {"\033b", Key::kModifiedChar, "alt+b"},
      {"\033f", Key::kModifiedChar, "alt+f"},
      {"\033d", Key::kModifiedChar, "alt+d"},
      {"\033y", Key::kModifiedChar, "alt+y"},
      {"\0331", Key::kModifiedChar, "alt+1"},
      {"\x1b ", Key::kModifiedChar, "alt+space"},
      {"\x1b\x1d", Key::kCtrlRightBracket, "ctrl+alt+]"},
      {"\x1b\x1f", Key::kCtrlMinus, "ctrl+alt+-"},
      {"\033B", Key::kModifiedChar, "shift+alt+b"},
      {"\x1b\x7f", Key::kBackspace, "alt+backspace"},
      {"\x1b[47;3u", Key::kModifiedChar, "alt+/"},
      {"\x1b[27;3;47~", Key::kModifiedChar, "alt+/"},
      {"\x1b[99;7u", Key::kModifiedChar, "ctrl+alt+c"},
      {"\x1b[27;7;99~", Key::kModifiedChar, "ctrl+alt+c"},
  };
  for (const LegacyCase& item : cases) {
    CAPTURE(item.bytes);
    TerminalInputParser parser;
    const auto events = parser.Feed(item.bytes);
    REQUIRE(events.size() == 1);
    CHECK(events[0].key == item.expected_key);
    CHECK(CanonicalKeyId(events[0]) == item.expected_id);
  }

  // Rapid Esc followed by Ctrl+D or a slash command must preserve Esc rather
  // than folding into ctrl+alt+d or alt+/.
  {
    TerminalInputParser parser;
    CHECK(Keys(parser.Feed("\x1b\x04")) ==
          std::vector<Key>{Key::kEscape, Key::kCtrlD});

    const auto esc_cmd = parser.Feed("\x1b/settings\r");
    REQUIRE(esc_cmd.size() == 3);
    CHECK(esc_cmd[0].key == Key::kEscape);
    CHECK(esc_cmd[1].key == Key::kText);
    CHECK(esc_cmd[1].text == "/settings");
    CHECK(esc_cmd[2].key == Key::kEnter);
  }
}

TEST_CASE(
    "TerminalInput: Kitty alternate keys, shifted symbols, and keypad PUA") {
  TerminalInputParser parser;

  // Non-Latin layout falls back to base_layout_key (Cyrillic Ctrl+c -> ctrl+c).
  const auto cyr_c = parser.Feed("\x1b[1089::99;5u");
  REQUIRE(cyr_c.size() == 1);
  CHECK(cyr_c[0].key == Key::kCtrlC);
  CHECK(CanonicalKeyId(cyr_c[0]) == "ctrl+c");

  // Cyrillic Ctrl+Shift+c repeat -> shift+ctrl+c (distinct from kCtrlC).
  const auto cyr_shift_c = parser.Feed("\x1b[1089:1057:99;6:2u");
  REQUIRE(cyr_shift_c.size() == 1);
  CHECK(cyr_shift_c[0].key == Key::kModifiedChar);
  CHECK(CanonicalKeyId(cyr_shift_c[0]) == "shift+ctrl+c");

  // Recognized Latin/symbol keys ignore base_layout_key (Dvorak safety).
  const auto dvorak_k = parser.Feed("\x1b[107::118;5u");
  REQUIRE(dvorak_k.size() == 1);
  CHECK(dvorak_k[0].key == Key::kCtrlK);
  CHECK(CanonicalKeyId(dvorak_k[0]) == "ctrl+k");

  const auto dvorak_slash = parser.Feed("\x1b[47::91;5u");
  REQUIRE(dvorak_slash.size() == 1);
  CHECK(dvorak_slash[0].key == Key::kModifiedChar);
  CHECK(CanonicalKeyId(dvorak_slash[0]) == "ctrl+/");

  // Logical shifted symbols (e.g. '+' reported as Shift + '=').
  const auto plus = parser.Feed("\x1b[61:43;2u");
  REQUIRE(plus.size() == 1);
  CHECK(plus[0].key == Key::kText);
  CHECK(plus[0].text == "+");
  CHECK_FALSE(plus[0].shift);
  CHECK(CanonicalKeyId(plus[0]) == "+");

  const auto ctrl_plus = parser.Feed("\x1b[61:43;6u");
  REQUIRE(ctrl_plus.size() == 1);
  CHECK(ctrl_plus[0].key == Key::kModifiedChar);
  CHECK(ctrl_plus[0].text == "+");
  CHECK(ctrl_plus[0].ctrl);
  CHECK_FALSE(ctrl_plus[0].shift);
  CHECK(CanonicalKeyId(ctrl_plus[0]) == "ctrl++");
  CHECK(NormalizeKeyId("Control++") == "ctrl++");
  CHECK(NormalizeKeyId("+") == "+");

  const auto mok_ctrl_plus = parser.Feed("\x1b[27;6;43~");
  REQUIRE(mok_ctrl_plus.size() == 1);
  CHECK(CanonicalKeyId(mok_ctrl_plus[0]) == "ctrl++");

  // Keypad functional PUA normalization.
  const auto kp_0 = parser.Feed("\x1b[57399u");
  REQUIRE(kp_0.size() == 1);
  CHECK(kp_0[0].key == Key::kText);
  CHECK(kp_0[0].text == "0");

  const auto kp_enter_shift = parser.Feed("\x1b[57414;2u");
  REQUIRE(kp_enter_shift.size() == 1);
  CHECK(kp_enter_shift[0].key == Key::kNewline);

  const auto kp_left = parser.Feed("\x1b[57417;5u");
  REQUIRE(kp_left.size() == 1);
  CHECK(kp_left[0].key == Key::kLeft);
  CHECK(kp_left[0].ctrl);
  CHECK(CanonicalKeyId(kp_left[0]) == "ctrl+left");

  // Unmapped Kitty functional PUA (F13-F35, modifier keys) are ignored.
  CHECK(parser.Feed("\x1b[57376u").empty());
  CHECK(parser.Feed("\x1b[57441u").empty());
}

TEST_CASE(
    "TerminalInput: mixed sequences are invariant across every split with "
    "hold_trailing_esc") {
  const std::string stream =
      "\x1b[?7u"
      "\x1b"
      "b"
      "\x1b[107;9u"
      "\x1b[13;2:3u"
      "\x1b[1;6A"
      "\x1b[[A"
      "\x1b\x1d"
      "ok";

  using FullProjection = std::vector<std::tuple<Key, std::string, std::string>>;
  auto project = [](const std::vector<InputEvent>& evs) {
    FullProjection out;
    for (const InputEvent& ev : evs) {
      if (ev.key == Key::kText && !out.empty() &&
          std::get<0>(out.back()) == Key::kText) {
        std::get<1>(out.back()) += ev.text;
        std::get<2>(out.back()) = CanonicalKeyId(
            InputEvent{.key = Key::kText, .text = std::get<1>(out.back())});
        continue;
      }
      out.emplace_back(ev.key, ev.text, CanonicalKeyId(ev));
    }
    return out;
  };

  const FullProjection expected{
      {Key::kTerminalKeyboardProtocol, "\x1b[?7u", ""},
      {Key::kModifiedChar, "b", "alt+b"},
      {Key::kModifiedChar, "k", "super+k"},
      {Key::kUp, "", "shift+ctrl+up"},
      {Key::kF1, "", "f1"},
      {Key::kCtrlRightBracket, "", "ctrl+alt+]"},
      {Key::kText, "ok", ""},
  };

  {
    TerminalInputParser oneshot;
    CHECK(project(oneshot.Feed(stream, /*hold_trailing_esc=*/true)) ==
          expected);
  }
  for (std::size_t chunk = 1; chunk <= stream.size(); ++chunk) {
    TerminalInputParser parser;
    std::vector<InputEvent> events;
    for (std::size_t off = 0; off < stream.size(); off += chunk) {
      const std::size_t len = std::min(chunk, stream.size() - off);
      for (InputEvent& ev :
           parser.Feed(std::string_view{stream}.substr(off, len),
                       /*hold_trailing_esc=*/true)) {
        events.push_back(std::move(ev));
      }
    }
    for (InputEvent& ev : parser.FlushPendingEscape()) {
      events.push_back(std::move(ev));
    }
    CAPTURE(chunk);
    CHECK(project(events) == expected);
  }
  for (std::size_t split = 1; split < stream.size(); ++split) {
    TerminalInputParser parser;
    std::vector<InputEvent> events;
    for (InputEvent& ev : parser.Feed(std::string_view{stream}.substr(0, split),
                                      /*hold_trailing_esc=*/true)) {
      events.push_back(std::move(ev));
    }
    for (InputEvent& ev : parser.Feed(std::string_view{stream}.substr(split),
                                      /*hold_trailing_esc=*/true)) {
      events.push_back(std::move(ev));
    }
    for (InputEvent& ev : parser.FlushPendingEscape()) {
      events.push_back(std::move(ev));
    }
    CAPTURE(split);
    CHECK(project(events) == expected);
  }
}

TEST_CASE(
    "TerminalInput: bracketed paste buffering and chunk-split invariance") {
  SUBCASE("complete, empty, and stray end marker handling") {
    TerminalInputParser parser;
    const auto ev = parser.Feed("\x1b[200~hello world\x1b[201~");
    REQUIRE(ev.size() == 1);
    CHECK(ev[0].key == Key::kPaste);
    CHECK(ev[0].text == "hello world");
    CHECK(CanonicalKeyId(ev[0]).empty());

    const auto empty_paste = parser.Feed("\x1b[200~\x1b[201~");
    REQUIRE(empty_paste.size() == 1);
    CHECK(empty_paste[0].key == Key::kPaste);
    CHECK(empty_paste[0].text.empty());

    // Stray end marker outside paste mode is ignored without desyncing.
    CHECK(parser.Feed("\x1b[201~").empty());
    const auto after = parser.Feed("ok");
    REQUIRE(after.size() == 1);
    CHECK(after[0].key == Key::kText);
    CHECK(after[0].text == "ok");
  }

  SUBCASE("paste preserves inner escapes, CRLF, :3u, NUL, Ctrl, and UTF-8") {
    std::string payload = "line1\r\nline2\rline3\n";
    payload += "\x1b[13;2:3u";
    payload += "\x1b[31mred\x1b[0m";
    payload.push_back('\0');
    payload.push_back('\x03');
    payload += "\xE4\xB8\x96\xF0\x9F\x8E\x89";
    payload += "\x1b[200~nested";

    std::string stream = "pre";
    stream += "\x1b[200~";
    stream += payload;
    stream += "\x1b[201~";
    stream += "post\r";

    TerminalInputParser parser;
    const auto events = parser.Feed(stream);
    REQUIRE(events.size() == 4);
    CHECK(events[0].key == Key::kText);
    CHECK(events[0].text == "pre");
    CHECK(events[1].key == Key::kPaste);
    CHECK(events[1].text == payload);
    CHECK(events[2].key == Key::kText);
    CHECK(events[2].text == "post");
    CHECK(events[3].key == Key::kEnter);
  }

  SUBCASE("trailing ESC inside paste mode does not trigger escape timeout") {
    TerminalInputParser parser;
    CHECK(parser.Feed("\x1b[200~abc\x1b", /*hold_trailing_esc=*/true).empty());
    CHECK_FALSE(parser.HasPendingEscape());
    CHECK(parser.FlushPendingEscape().empty());
    const auto done = parser.Feed("[201~z", /*hold_trailing_esc=*/true);
    REQUIRE(done.size() == 2);
    CHECK(done[0].key == Key::kPaste);
    CHECK(done[0].text == "abc");
    CHECK(done[1].key == Key::kText);
    CHECK(done[1].text == "z");

    // Trailing ESC that is literal payload before a complete end marker.
    CHECK(parser.Feed("\x1b[200~def\x1b", /*hold_trailing_esc=*/true).empty());
    CHECK_FALSE(parser.HasPendingEscape());
    CHECK(parser.FlushPendingEscape().empty());
    const auto literal_esc =
        parser.Feed("\x1b[201~w", /*hold_trailing_esc=*/true);
    REQUIRE(literal_esc.size() == 2);
    CHECK(literal_esc[0].key == Key::kPaste);
    CHECK(literal_esc[0].text == "def\x1b");
    CHECK(literal_esc[1].key == Key::kText);
    CHECK(literal_esc[1].text == "w");
  }

  SUBCASE(
      "arbitrary chunk splits with hold_trailing_esc preserve paste order") {
    const std::string p1 = "a\r\n\x1b[13;2:3u\x1b[31mhi\x1b[0m\x03\xE4\xB8\x96";
    const std::string p2 = "second\npaste";
    std::string stream = "hi";
    stream += "\x1b[200~";
    stream += p1;
    stream += "\x1b[201~";
    stream += "\x1b[D";
    stream += "\x1b[200~";
    stream += p2;
    stream += "\x1b[201~";
    stream += "\r";

    const CanonicalEvents expected{
        {Key::kText, "hi"}, {Key::kPaste, p1}, {Key::kLeft, ""},
        {Key::kPaste, p2},  {Key::kEnter, ""},
    };

    {
      TerminalInputParser oneshot;
      CHECK(Canonical(oneshot.Feed(stream, /*hold_trailing_esc=*/true)) ==
            expected);
    }
    for (std::size_t chunk = 1; chunk <= stream.size(); ++chunk) {
      TerminalInputParser parser;
      std::vector<InputEvent> events;
      for (std::size_t off = 0; off < stream.size(); off += chunk) {
        const std::size_t len = std::min(chunk, stream.size() - off);
        for (InputEvent& ev :
             parser.Feed(std::string_view{stream}.substr(off, len),
                         /*hold_trailing_esc=*/true)) {
          events.push_back(std::move(ev));
        }
      }
      for (InputEvent& ev : parser.FlushPendingEscape()) {
        events.push_back(std::move(ev));
      }
      CAPTURE(chunk);
      CHECK(Canonical(events) == expected);
    }
    for (std::size_t split = 1; split < stream.size(); ++split) {
      TerminalInputParser parser;
      std::vector<InputEvent> events;
      for (InputEvent& ev :
           parser.Feed(std::string_view{stream}.substr(0, split),
                       /*hold_trailing_esc=*/true)) {
        events.push_back(std::move(ev));
      }
      for (InputEvent& ev : parser.Feed(std::string_view{stream}.substr(split),
                                        /*hold_trailing_esc=*/true)) {
        events.push_back(std::move(ev));
      }
      for (InputEvent& ev : parser.FlushPendingEscape()) {
        events.push_back(std::move(ev));
      }
      CAPTURE(split);
      CHECK(Canonical(events) == expected);
    }
  }
}

TEST_CASE(
    "TerminalInput: OSC 7501 program status reply and chunk-split safety") {
  TerminalInputParser parser;

  const auto bel_reply = parser.Feed("\x1b]7501;?\x07");
  REQUIRE(bel_reply.size() == 1);
  CHECK(bel_reply[0].key == Key::kTerminalProgramStatusReply);
  CHECK(bel_reply[0].text == "\x1b]7501;?\x07");
  CHECK(CanonicalKeyId(bel_reply[0]).empty());

  const auto st_reply = parser.Feed("\x1b]7501;?v=1\x1b\\");
  REQUIRE(st_reply.size() == 1);
  CHECK(st_reply[0].key == Key::kTerminalProgramStatusReply);
  CHECK(st_reply[0].text == "\x1b]7501;?v=1\x1b\\");

  // Non-query OSC 7501 is consumed silently without leaking text.
  CHECK(parser.Feed("\x1b]7501;state=idle\x1b\\").empty());

  // Mixed stream across every 1-byte and 2-part split with hold_trailing_esc.
  const std::string stream =
      "\x1b[?7u"
      "\x1b]7501;?\x1b\\"
      "\x1b[?62;c"
      "\x1b]7501;?extra=1\x07"
      "ok";
  const CanonicalEvents expected{
      {Key::kTerminalKeyboardProtocol, "\x1b[?7u"},
      {Key::kTerminalProgramStatusReply, "\x1b]7501;?\x1b\\"},
      {Key::kTerminalDeviceAttributes, "\x1b[?62;c"},
      {Key::kTerminalProgramStatusReply, "\x1b]7501;?extra=1\x07"},
      {Key::kText, "ok"},
  };
  for (std::size_t split = 1; split < stream.size(); ++split) {
    TerminalInputParser split_parser;
    std::vector<InputEvent> events;
    for (InputEvent& ev :
         split_parser.Feed(std::string_view{stream}.substr(0, split),
                           /*hold_trailing_esc=*/true)) {
      events.push_back(std::move(ev));
    }
    for (InputEvent& ev :
         split_parser.Feed(std::string_view{stream}.substr(split),
                           /*hold_trailing_esc=*/true)) {
      events.push_back(std::move(ev));
    }
    for (InputEvent& ev : split_parser.FlushPendingEscape()) {
      events.push_back(std::move(ev));
    }
    CAPTURE(split);
    CHECK(Canonical(events) == expected);
  }
}
