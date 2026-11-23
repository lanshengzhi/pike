#include <doctest/doctest.h>

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "Theme.hpp"
#include "TranscriptView.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::session::ConversationRecord;
using pike::session::ReadModelBase;
using pike::session::ReadRecord;
using pike::session::ToolExecutionRecord;
using pike::session::UserBashRecord;
using pike::tui::CtrlStrip;
using pike::tui::FlattenForDisplay;
using pike::tui::SanitizeForDisplay;
using pike::tui::SanitizeUntrustedOneLine;
using pike::tui::SanitizeUntrustedOutput;
using pike::tui::StripAnsi;
using pike::tui::StripTerminalControls;
using pike::tui::StripTerminalControlsOneLine;
using pike::tui::Theme;
using pike::tui::ThemeToken;
using pike::tui::TranscriptRenderOptions;
using pike::tui::TranscriptView;

std::string FeedByteByByte(std::string_view input) {
  CtrlStrip strip;
  std::string out;
  for (std::size_t i = 0; i < input.size(); ++i) {
    strip.Feed(input.substr(i, 1), out);
  }
  return out;
}

std::string JoinLines(const std::vector<std::string>& lines) {
  std::string out;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) {
      out.push_back('\n');
    }
    out += lines[i];
  }
  return out;
}

}  // namespace

TEST_CASE("CtrlStrip: strips CSI, OSC, DCS/APC/PM/SOS, C0/DEL across chunks") {
  // CSI SGR, cursor moves, and private mode sequences.
  const std::string csi =
      "\x1b[31mred\x1b[0m \x1b[2J\x1b[H\x1b[?25lhello\t\nworld";
  CHECK(StripTerminalControls(csi) == "red hello\t\nworld");
  CHECK(FeedByteByByte(csi) == "red hello\t\nworld");

  // OSC terminated by BEL and by ST (ESC \).
  const std::string osc_bel =
      "a\x1b]0;window title\x07"
      "b";
  const std::string osc_st = "c\x1b]52;c;cHdu\x1b\\d";
  CHECK(StripTerminalControls(osc_bel) == "ab");
  CHECK(FeedByteByByte(osc_bel) == "ab");
  CHECK(StripTerminalControls(osc_st) == "cd");
  CHECK(FeedByteByByte(osc_st) == "cd");

  // Embedded non-backslash ESC inside OSC stays in OSC until ST or BEL.
  const std::string osc_inner_esc =
      "x\x1b]0;foo\x1b"
      "bar\x1b\\y";
  CHECK(StripTerminalControls(osc_inner_esc) == "xy");
  CHECK(FeedByteByByte(osc_inner_esc) == "xy");

  // Control strings: DCS (ESC P), APC (ESC _), PM (ESC ^), SOS (ESC X).
  const std::string strings =
      "1\x1bPtmux;\x1b\x1b]0;hi\x07\x1b\\"
      "2\x1b_Ga=T;data\x1b\\"
      "3\x1b^private\x1b\\"
      "4\x1bXsos\x1b\\5";
  CHECK(StripTerminalControls(strings) == "12345");
  CHECK(FeedByteByByte(strings) == "12345");

  // 2-byte ESC and intermediate ESC sequences.
  const std::string esc_short =
      "a\x1b"
      "7b\x1b"
      "8c\x1b(Bd\x1b#8e";
  CHECK(StripTerminalControls(esc_short) == "abcde");
  CHECK(FeedByteByByte(esc_short) == "abcde");

  // C0 controls other than HT/LF and DEL (0x7F) are stripped; UTF-8 preserved.
  const std::string raw_ctrl = std::string{"ok"} + '\0' + '\x01' + '\x07' +
                               '\x08' + '\r' + '\x1f' + '\x7f' + "\t\n日本語🚀";
  CHECK(StripTerminalControls(raw_ctrl) == "ok\t\n日本語🚀");
  CHECK(FeedByteByByte(raw_ctrl) == "ok\t\n日本語🚀");

  // LF, CAN (0x18), and SUB (0x1A) cancel incomplete sequences.
  CHECK(StripTerminalControls("a\x1b[31\nb") == "a\nb");
  CHECK(FeedByteByByte("a\x1b[31\nb") == "a\nb");
  CHECK(StripTerminalControls("a\x1b]0;unterminated\x18"
                              "b") == "ab");
  CHECK(StripTerminalControls("a\x1bPunder\x1a"
                              "b") == "ab");
  CHECK(StripTerminalControls("a\x1b(\nb") == "a\nb");

  // Single-line helper converts HT and LF to spaces.
  CHECK(StripTerminalControlsOneLine("\x1b[32mhi\tthere\nnext\x1b[0m") ==
        "hi there next");

  // Reset clears partial escape state.
  CtrlStrip strip;
  CHECK(strip.Feed("a\x1b[31") == "a");
  strip.Reset();
  CHECK(strip.Feed("bc") == "bc");
}

TEST_CASE("SanitizeForDisplay and FlattenForDisplay: BiDi, C1, UTF-8, Zalgo") {
  // Preserves valid ASCII, UTF-8, HT, and LF in multi-line mode.
  CHECK(SanitizeForDisplay("hello\t日本語\nworld") == "hello\t日本語\nworld");

  // Replaces BiDi overrides (U+202A..U+202E), isolates (U+2066..U+2069),
  // LRM/RLM (U+200E/F), ALM (U+061C), and BOM (U+FEFF) with '?'.
  const std::string bidi = std::string{"a"} + "\xE2\x80\xAE"  // U+202E RLO
                           + "\xE2\x81\xA6"                   // U+2066 LRI
                           + "\xE2\x81\xA9"                   // U+2069 PDI
                           + "\xE2\x80\x8E"                   // U+200E LRM
                           + "\xE2\x80\x8F"                   // U+200F RLM
                           + "\xD8\x9C"                       // U+061C ALM
                           + "\xEF\xBB\xBF"                   // U+FEFF BOM
                           + "b";
  CHECK(SanitizeForDisplay(bidi) == "a???????b");
  CHECK(FlattenForDisplay(bidi) == "a???????b");

  // Replaces C1 controls (U+0080..U+009F, including 8-bit CSI U+009B).
  const std::string c1 =
      std::string{"x"} + "\xC2\x80" + "\xC2\x9B" + "31m" + "\xC2\x9F" + "y";
  CHECK(SanitizeForDisplay(c1) == "x??31m?y");
  CHECK(FlattenForDisplay(c1) == "x??31m?y");

  // Replaces malformed UTF-8 (invalid lead, lone continuation, overlong,
  // truncated sequence, surrogate) with '?'.
  const std::string bad_utf8 = std::string{"["} + "\xFF" + "\x80" + "\xC0\xAF" +
                               "\xE2\x82" + "\xED\xA0\x80" + "]";
  const std::string sanitized_bad = SanitizeForDisplay(bad_utf8);
  CHECK(sanitized_bad.front() == '[');
  CHECK(sanitized_bad.back() == ']');
  CHECK(sanitized_bad.find('\xFF') == std::string::npos);
  CHECK(sanitized_bad.find('\x80') == std::string::npos);
  CHECK(sanitized_bad.find('?') != std::string::npos);

  // Caps consecutive zero-width combining marks at 8 per base character.
  std::string zalgo = "a";
  for (int i = 0; i < 20; ++i) {
    zalgo += "\xCC\x81";  // U+0301 COMBINING ACUTE ACCENT
  }
  zalgo += "b";
  for (int i = 0; i < 12; ++i) {
    zalgo += "\xCC\x81";
  }

  std::string expected = "a";
  for (int i = 0; i < 8; ++i) {
    expected += "\xCC\x81";
  }
  expected += "b";
  for (int i = 0; i < 8; ++i) {
    expected += "\xCC\x81";
  }
  CHECK(SanitizeForDisplay(zalgo) == expected);
  CHECK(FlattenForDisplay(zalgo) == expected);

  // FlattenForDisplay collapses ASCII whitespace/controls and trims edges.
  CHECK(FlattenForDisplay("  \t hello \r\n\x01  world \x7f ") == "hello world");
  // Space after a leading combining mark is preserved (not dropped as leading).
  CHECK(FlattenForDisplay("\xCC\x81  world") == "\xCC\x81 world");
  // Nested ESC inside CSI or escape-intermediate restarts a fresh sequence.
  CHECK(StripTerminalControls("\x1b[31\x1b]0;pwn\x07ok") == "ok");
  CHECK(StripTerminalControls("\x1b(\x1b]0;pwn\x07ok") == "ok");
  CHECK(SanitizeUntrustedOneLine("  \x1b[31mfoo\x1b[0m\n\tbar  ") == "foo bar");
  CHECK(SanitizeUntrustedOutput("\x1b[31mfoo\x1b[0m\n\xE2\x80\xAE"
                                "bar") == "foo\n?bar");
}

TEST_CASE(
    "TranscriptView: sanitizes untrusted tool and shell output while keeping "
    "Pike theme styling") {
  const Theme theme = Theme::Dark(/*true_color=*/true);
  TranscriptRenderOptions options;
  options.expand_tools = true;

  ReadModelBase base;
  // ToolExecutionRecord for `edit` containing injected OSC/CSI/BiDi payloads
  // alongside real `+`/`-` diff lines.
  ToolExecutionRecord tool_rec;
  tool_rec.tool_call_id = "call-1";
  tool_rec.tool_name = "edit";
  tool_rec.arguments_json = "{\"path\":\"a.txt\x1b]0;pwn\x07\xE2\x80\xAE\"}";
  tool_rec.content =
      "-old \x1b[2J\x1b]52;c;ZXZpbA==\x07line\n"
      "+new \xE2\x80\xAEline";
  tool_rec.success = true;
  base.records.push_back(
      ReadRecord{.id = "r1", .record = ConversationRecord{tool_rec}});
  base.lineage.push_back("r1");

  // UserBashRecord containing injected ESC and BiDi in command and output.
  UserBashRecord bash_rec;
  bash_rec.command = "echo \x1b[31mhi\x1b[0m\xE2\x80\xAE";
  bash_rec.output =
      "\x1b[2J\x1b]0;shell-pwn\x07safe-out\xC2\x9B"
      "31m";
  bash_rec.exit_code = 0;
  bash_rec.success = true;
  base.records.push_back(
      ReadRecord{.id = "r2", .record = ConversationRecord{bash_rec}});
  base.lineage.push_back("r2");

  TranscriptView view;
  const std::vector<std::string> lines =
      view.Render(base, /*width=*/100, theme, options);
  const std::string joined = JoinLines(lines);
  const std::string plain = StripAnsi(joined);

  // Injected escape payloads must never survive into the rendered frame.
  CHECK(joined.find("\x1b[2J") == std::string::npos);
  CHECK(joined.find("\x1b]52;") == std::string::npos);
  CHECK(joined.find("\x1b]0;") == std::string::npos);
  CHECK(joined.find("\xE2\x80\xAE") == std::string::npos);
  CHECK(joined.find("\xC2\x9B") == std::string::npos);

  // Visible text content is preserved with BiDi/C1 replaced by '?'.
  CHECK(plain.find("-old line") != std::string::npos);
  CHECK(plain.find("+new ?line") != std::string::npos);
  CHECK(plain.find("safe-out?31m") != std::string::npos);
  CHECK(plain.find("echo hi?") != std::string::npos);

  // Pike's own theme styling for edit diff lines still works!
  const std::string added_sgr = theme.FgSgr(ThemeToken::kToolDiffAdded);
  const std::string removed_sgr = theme.FgSgr(ThemeToken::kToolDiffRemoved);
  CHECK(!added_sgr.empty());
  CHECK(!removed_sgr.empty());
  CHECK(joined.find(added_sgr + "+new ?line") != std::string::npos);
  CHECK(joined.find(removed_sgr + "-old line") != std::string::npos);
}
