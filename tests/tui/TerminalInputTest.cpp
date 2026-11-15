#include <doctest/doctest.h>

#include "TerminalInput.hpp"

#include <string>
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
  CHECK(Keys(parser.Feed("\x1b[27;3;13~")) ==
        std::vector<Key>{Key::kAltEnter});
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
