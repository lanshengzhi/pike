#include <doctest/doctest.h>

#include "Keybindings.hpp"
#include "TerminalCapabilities.hpp"
#include "TerminalInput.hpp"
#include "Theme.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace {

using pike::config::Settings;
using pike::tui::CanonicalKeyId;
using pike::tui::DetectTerminalCapabilities;
using pike::tui::FormatOsc52Clipboard;
using pike::tui::ImageProtocol;
using pike::tui::InputEvent;
using pike::tui::Key;
using pike::tui::KeybindingsManager;
using pike::tui::MouseEventKind;
using pike::tui::OkhslToRgb;
using pike::tui::ParseColorString;
using pike::tui::ParseOscColorResponse;
using pike::tui::RgbColor;
using pike::tui::TerminalCapabilities;
using pike::tui::TerminalColorQuerySequence;
using pike::tui::TerminalColors;
using pike::tui::TerminalInputParser;
using pike::tui::Theme;
using pike::tui::ThemeAppearance;
using pike::tui::ThemeToken;

}  // namespace

TEST_CASE("Theme: built-in dark, light, system OSC 10/11/4, and custom JSON") {
  const Theme dark = Theme::Dark(true);
  CHECK(dark.name() == "dark");
  CHECK(dark.appearance() == ThemeAppearance::kDark);
  CHECK(dark.FgSgr(ThemeToken::kAccent).starts_with("\x1b[38;2;"));

  const Theme dark256 = Theme::Dark(false);
  CHECK(dark256.FgSgr(ThemeToken::kAccent).starts_with("\x1b[38;5;"));

  const Theme light = Theme::Light(true);
  CHECK(light.name() == "light");
  CHECK(light.appearance() == ThemeAppearance::kLight);

  // OKHSL and hex color parsing.
  const auto hex3 = ParseColorString("#f0a");
  REQUIRE(hex3.has_value());
  CHECK(*hex3 == RgbColor{255, 0, 170});
  const auto okhsl = ParseColorString("okhsl(295 50% 67%)");
  REQUIRE(okhsl.has_value());
  CHECK(*okhsl == OkhslToRgb(295.0, 0.5, 0.67));

  // OSC 10/11/4 query & response parsing.
  const std::string query = TerminalColorQuerySequence();
  CHECK(query.find("\x1b]10;?\x07") != std::string::npos);
  CHECK(query.find("\x1b]11;?\x07") != std::string::npos);
  CHECK(query.find("\x1b]4;15;?\x07") != std::string::npos);

  const auto fg_reply = ParseOscColorResponse("\x1b]10;rgb:ffff/ffff/ffff\x07");
  REQUIRE(fg_reply.has_value());
  CHECK(fg_reply->target == -1);
  REQUIRE(fg_reply->rgb.has_value());
  CHECK(*fg_reply->rgb == RgbColor{255, 255, 255});

  const auto bg_reply =
      ParseOscColorResponse("\x1b]11;rgb:1010/1010/1818\x1b\\");
  REQUIRE(bg_reply.has_value());
  CHECK(bg_reply->target == -2);
  REQUIRE(bg_reply->rgb.has_value());
  CHECK(bg_reply->rgb->r == 16);

  const auto pal_reply = ParseOscColorResponse("\x1b]4;5;#aa66ff\x07");
  REQUIRE(pal_reply.has_value());
  CHECK(pal_reply->target == 5);
  REQUIRE(pal_reply->rgb.has_value());
  CHECK(*pal_reply->rgb == RgbColor{0xAA, 0x66, 0xFF});

  // System theme Tier 3 (no terminal colors reported -> ANSI 0..15 / dim).
  const Theme sys_fallback = Theme::System(TerminalColors{}, true);
  CHECK(sys_fallback.name() == "system");
  CHECK(sys_fallback.FgSgr(ThemeToken::kAccent).starts_with("\x1b[38;5;"));
  CHECK(sys_fallback.FgSgr(ThemeToken::kMuted) == "\x1b[2m");

  // System theme Tier 1 (dark background reported -> dark appearance RGB).
  TerminalColors reported;
  reported.background = RgbColor{20, 22, 28};
  reported.foreground = RgbColor{235, 235, 240};
  const Theme sys_dark = Theme::System(reported, true);
  CHECK(sys_dark.appearance() == ThemeAppearance::kDark);
  CHECK(sys_dark.FgSgr(ThemeToken::kAccent).starts_with("\x1b[38;2;"));

  // System theme with light background -> light appearance.
  reported.background = RgbColor{250, 250, 248};
  reported.foreground = RgbColor{25, 25, 30};
  const Theme sys_light = Theme::System(reported, true);
  CHECK(sys_light.appearance() == ThemeAppearance::kLight);

  // Dual theme resolution ("light/dark") follows detected background.
  const Theme dual = Theme::Resolve("light/dark", {}, reported, true);
  CHECK(dual.name() == "light");
}

TEST_CASE("TerminalCapabilities: PIKE_* env overrides and OSC 52 clipboard") {
  Settings settings;
  std::map<std::string, std::string> env = {
      {"TERM", "xterm-256color"},    {"PIKE_IMAGE_PROTOCOL", "kitty"},
      {"PIKE_TRUE_COLOR", "1"},      {"PIKE_HYPERLINKS", "1"},
      {"PIKE_CLIPBOARD_OSC52", "1"}, {"PIKE_HARDWARE_CURSOR", "1"},
      {"PIKE_CLEAR_ON_SHRINK", "1"}, {"PIKE_TUI_ESC_TIMEOUT", "42"},
  };
  auto lookup = [&env](std::string_view key) -> std::optional<std::string> {
    if (const auto it = env.find(std::string{key}); it != env.end()) {
      return it->second;
    }
    return std::nullopt;
  };

  const TerminalCapabilities caps =
      DetectTerminalCapabilities(settings, lookup);
  CHECK(caps.images == ImageProtocol::kKitty);
  CHECK(caps.true_color);
  CHECK(caps.hyperlinks);
  CHECK(caps.clipboard_osc52);
  CHECK(caps.hardware_cursor);
  CHECK(caps.clear_on_shrink);
  CHECK(caps.escape_timeout_ms == 42);

  env["PIKE_IMAGE_PROTOCOL"] = "iterm2";
  env["PIKE_TRUE_COLOR"] = "0";
  env["PIKE_HYPERLINKS"] = "0";
  const TerminalCapabilities caps2 =
      DetectTerminalCapabilities(settings, lookup);
  CHECK(caps2.images == ImageProtocol::kITerm2);
  CHECK_FALSE(caps2.true_color);
  CHECK_FALSE(caps2.hyperlinks);

  const auto osc52 = FormatOsc52Clipboard("hello");
  REQUIRE(osc52.has_value());
  CHECK(*osc52 == "\x1b]52;c;aGVsbG8=\x07");
}

TEST_CASE(
    "Keybindings: defaults, custom JSON overrides, legacy migration, and "
    "/hotkeys") {
  KeybindingsManager kb;
  TerminalInputParser parser;

  // Defaults: Shift+Tab cycles thinking, Alt+Up dequeues, Ctrl+O expands tools,
  // Ctrl+T toggles thinking.
  const auto shift_tab = parser.Feed("\x1b[Z");
  REQUIRE(shift_tab.size() == 1);
  CHECK(kb.Matches(shift_tab[0], "app.thinking.cycle"));

  const auto alt_up = parser.Feed("\x1b[1;3A");
  REQUIRE(alt_up.size() == 1);
  CHECK(kb.Matches(alt_up[0], "app.message.dequeue"));

  const auto ctrl_o = parser.Feed("\x0f");
  REQUIRE(ctrl_o.size() == 1);
  CHECK(kb.Matches(ctrl_o[0], "app.tools.expand"));

  const auto ctrl_t = parser.Feed("\x14");
  REQUIRE(ctrl_t.size() == 1);
  CHECK(kb.Matches(ctrl_t[0], "app.thinking.toggle"));

  // Custom keybindings.json with legacy name migration & conflict detection.
  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "expandTools": "ctrl+e",
        "app.thinking.toggle": ["ctrl+e", "ctrl+n"],
        "app.model.select": []
      })json",
      &err);
  CHECK(err.empty());
  CHECK(kb.KeysFor("app.tools.expand") == std::vector<std::string>{"ctrl+e"});
  CHECK(kb.KeysFor("app.model.select").empty());
  REQUIRE(kb.Conflicts().size() == 1);
  CHECK(kb.Conflicts()[0].key == "ctrl+e");

  const auto hotkeys = kb.FormatHotkeysLines();
  REQUIRE(!hotkeys.empty());
  bool saw_conflict_header = false;
  for (const auto& line : hotkeys) {
    if (line.find("Conflicts") != std::string::npos) saw_conflict_header = true;
  }
  CHECK(saw_conflict_header);
}

TEST_CASE("TerminalInput: SGR mouse, OSC color replies, and escape timeout") {
  TerminalInputParser parser;

  // Wheel up & left press/release SGR mouse events.
  const auto wheel = parser.Feed("\x1b[<64;10;5M");
  REQUIRE(wheel.size() == 1);
  CHECK(wheel[0].key == Key::kMouse);
  CHECK(wheel[0].mouse.kind == MouseEventKind::kWheel);
  CHECK(wheel[0].mouse.wheel_delta == -1);
  CHECK(wheel[0].mouse.x == 9);
  CHECK(wheel[0].mouse.y == 4);

  const auto press = parser.Feed("\x1b[<0;3;2M");
  REQUIRE(press.size() == 1);
  CHECK(press[0].mouse.kind == MouseEventKind::kPress);
  CHECK(press[0].mouse.button == 0);

  // OSC 11 color reply + DA1 sentinel are parsed cleanly without leaking text.
  const auto osc = parser.Feed("\x1b]11;rgb:0000/0000/0000\x07\x1b[?62;c");
  REQUIRE(osc.size() == 2);
  CHECK(osc[0].key == Key::kTerminalColorReply);
  CHECK(osc[1].key == Key::kTerminalDeviceAttributes);

  // Hold trailing ESC until timeout flush or continuation byte.
  CHECK(parser.Feed("\x1b", /*hold_trailing_esc=*/true).empty());
  CHECK(parser.HasPendingEscape());
  const auto flushed = parser.FlushPendingEscape();
  REQUIRE(flushed.size() == 1);
  CHECK(flushed[0].key == Key::kEscape);
}
