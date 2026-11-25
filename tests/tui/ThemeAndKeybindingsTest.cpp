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
    "Keybindings: defaults, custom JSON overrides, conflict detection, and "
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

  // Custom keybindings.json action IDs & conflict reporting.
  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "$schema": "https://pike.dev/schemas/keybindings.schema.json",
        "app.tools.expand": "ctrl+e",
        "app.thinking.toggle": ["ctrl+e", "ctrl+n"],
        "app.model.select": []
      })json",
      &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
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

TEST_CASE(
    "Keybindings: Wire decoding, unknown-key warnings, and error isolation") {
  KeybindingsManager kb;

  // 1. Valid snake_case keybinding IDs load cleanly without warnings.
  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "$schema": "https://pike.dev/schemas/keybindings.schema.json",
        "app.interrupt": "ctrl+q",
        "app.suspend": "ctrl+z",
        "tui.alt_screen.search": ["ctrl+f", "/"],
        "app.session.rename": "ctrl+r"
      })json",
      &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.interrupt") == std::vector<std::string>{"ctrl+q"});

  // 2. Unknown keys (typos or non-snake_case names) emit warnings without
  //    aborting valid overrides.
  err.clear();
  kb.LoadFromJsonString(
      R"json({
        "app.tools.expand": "Control+Shift+O",
        "app.model.cycleForward": "ctrl+e",
        "app.interupt": "ctrl+x",
        "app.suspend": "ctrl+z"
      })json",
      &err);
  CHECK(kb.KeysFor("app.tools.expand") ==
        std::vector<std::string>{"shift+ctrl+o"});
  REQUIRE(kb.Warnings().size() == 2);
  CHECK(kb.Warnings()[0].find("app.interupt") != std::string::npos);
  CHECK(kb.Warnings()[1].find("app.model.cycleForward") != std::string::npos);
  CHECK(err.find("app.interupt") != std::string::npos);
  CHECK(err.find("app.model.cycleForward") != std::string::npos);

  // 3. Per-key value error isolation: bad value warns while valid keys apply.
  err.clear();
  kb.LoadFromJsonString(
      R"json({
        "app.interrupt": 123,
        "app.clear": ["ctrl+c", 42],
        "app.thinking.toggle": "alt+t"
      })json",
      &err);
  CHECK(kb.KeysFor("app.thinking.toggle") == std::vector<std::string>{"alt+t"});
  // Failed overrides fall back to built-in defaults.
  CHECK(kb.KeysFor("app.interrupt") == std::vector<std::string>{"escape"});
  CHECK(kb.KeysFor("app.clear") == std::vector<std::string>{"ctrl+c"});
  REQUIRE(kb.Warnings().size() == 2);
  CHECK(kb.Warnings()[0].find("app.clear") != std::string::npos);
  CHECK(kb.Warnings()[1].find("app.interrupt") != std::string::npos);

  // 4. Non-object or malformed JSON restores defaults and reports an error.
  for (const std::string_view bad : {"[]", "null", "\"str\"", "{bad"}) {
    err.clear();
    kb.LoadFromJsonString(bad, &err);
    CHECK(err == "invalid keybindings.json: expected JSON object");
    CHECK(kb.KeysFor("app.thinking.toggle") ==
          std::vector<std::string>{"ctrl+t"});
  }
}

TEST_CASE(
    "Theme: Wire Struct decoding, unknown-key warnings, and error isolation") {
  // 1. Valid snake_case theme with $schema, vars (hex, okhsl, oklch, ANSI-256,
  //    chained vars, empty default), and optional token fallbacks loads with
  //    zero warnings.
  std::vector<std::string> warnings;
  auto loaded = Theme::LoadFromJsonString(
      R"json({
        "$schema": "https://pike.dev/schemas/theme.schema.json",
        "name": "custom-nord",
        "appearance": "dark",
        "vars": {
          "brand": "#88c0d0",
          "brand_alias": "brand",
          "ansi_blue": 75,
          "soft": "oklch(0.75 0.12 240)"
        },
        "colors": {
          "accent": "brand_alias",
          "border": "ansi_blue",
          "muted": "#4c566a",
          "text": "",
          "thinking_xhigh": "soft"
        }
      })json",
      "custom-nord.json", /*true_color=*/true, &warnings);
  REQUIRE(loaded.has_value());
  CHECK(warnings.empty());
  CHECK(loaded->name() == "custom-nord");
  CHECK(loaded->appearance() == ThemeAppearance::kDark);
  CHECK(loaded->Entry(ThemeToken::kAccent).kind ==
        pike::tui::ThemeColorEntry::Kind::kRgb);
  CHECK(loaded->Entry(ThemeToken::kAccent).rgb == RgbColor{0x88, 0xC0, 0xD0});
  CHECK(loaded->Entry(ThemeToken::kBorder).kind ==
        pike::tui::ThemeColorEntry::Kind::kAnsi256);
  CHECK(loaded->Entry(ThemeToken::kBorder).index == 75);
  CHECK(loaded->Entry(ThemeToken::kText).kind ==
        pike::tui::ThemeColorEntry::Kind::kDefault);
  // Fallback: scrollbar_track -> muted, thinking_max -> thinking_xhigh.
  CHECK(loaded->Entry(ThemeToken::kScrollbarTrack) ==
        loaded->Entry(ThemeToken::kMuted));
  CHECK(loaded->Entry(ThemeToken::kThinkingMax) ==
        loaded->Entry(ThemeToken::kThinkingXhigh));

  // 2. Unknown top-level key and unknown colors token emit warnings without
  //    aborting load.
  warnings.clear();
  auto with_unknowns = Theme::LoadFromJsonString(
      R"json({
        "name": "triage-theme",
        "appearance": "light",
        "export": {"page_bg": "#ffffff"},
        "colors": {
          "accent": "#112233",
          "acccent": "#445566"
        }
      })json",
      "triage.json", /*true_color=*/true, &warnings);
  REQUIRE(with_unknowns.has_value());
  CHECK(with_unknowns->appearance() == ThemeAppearance::kLight);
  CHECK(with_unknowns->Entry(ThemeToken::kAccent).rgb ==
        RgbColor{0x11, 0x22, 0x33});
  REQUIRE(warnings.size() == 2);
  CHECK(warnings[0].find("export") != std::string::npos);
  CHECK(warnings[1].find("acccent") != std::string::npos);

  // 3. Per-field isolation on invalid optional top-level fields (`appearance`
  //    wrong type or invalid enum, bad `vars` entry) still loads valid colors.
  warnings.clear();
  auto isolated = Theme::LoadFromJsonString(
      R"json({
        "name": "isolated-theme",
        "appearance": 42,
        "vars": {
          "good": "#00ff00",
          "bad": {"nested": true}
        },
        "colors": {
          "accent": "good"
        }
      })json",
      "isolated.json", /*true_color=*/true, &warnings);
  REQUIRE(isolated.has_value());
  CHECK(isolated->Entry(ThemeToken::kAccent).rgb == RgbColor{0x00, 0xFF, 0x00});
  REQUIRE(warnings.size() == 2);
  CHECK(warnings[0].find("appearance") != std::string::npos);
  CHECK(warnings[1].find("bad") != std::string::npos);

  warnings.clear();
  auto bad_enum = Theme::LoadFromJsonString(
      R"json({"name": "bad-enum", "appearance": "sepia", "colors": {"accent": "#123456"}})json",
      "bad-enum.json", /*true_color=*/true, &warnings);
  REQUIRE(bad_enum.has_value());
  CHECK(bad_enum->appearance() == ThemeAppearance::kDark);
  REQUIRE(warnings.size() == 1);
  CHECK(warnings[0].find("sepia") != std::string::npos);

  // 4. Invalid supported color values (wrong type, out-of-range ANSI index,
  //    non-integer ANSI index, cyclic var ref, bad syntax) fail with exact
  //    token name.
  for (
      const std::string_view bad_theme : {
          R"json({"name": "bad", "colors": {"accent": true}})json",
          R"json({"name": "bad", "colors": {"accent": 300}})json",
          R"json({"name": "bad", "colors": {"accent": 12.5}})json",
          R"json({"name": "bad", "colors": {"accent": "notacolor"}})json",
          R"json({"name": "bad", "vars": {"a": "b", "b": "a"}, "colors": {"accent": "a"}})json",
      }) {
    const auto fail = Theme::LoadFromJsonString(bad_theme, "bad.json");
    REQUIRE(!fail.has_value());
    CHECK(fail.error().message.find("accent") != std::string::npos);
  }

  // 5. Invalid theme name ('/') and missing/non-object colors fail cleanly.
  CHECK(!Theme::LoadFromJsonString(
             R"json({"name": "a/b", "colors": {"accent": "#fff"}})json", "x")
             .has_value());
  CHECK(!Theme::LoadFromJsonString(R"json({"name": "no-colors"})json", "x")
             .has_value());
  CHECK(!Theme::LoadFromJsonString(R"json([1, 2, 3])json", "x").has_value());

  // 6. `super+` modifier in keybindings.json is preserved (never stripped).
  CHECK(pike::tui::NormalizeKeyId("super+k") == "super+k");
  CHECK(pike::tui::NormalizeKeyId("Super+Ctrl+Enter") == "ctrl+super+enter");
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

TEST_CASE("Keybindings and Capabilities: app.suspend and PIKE_PROGRAM_STATUS") {
  KeybindingsManager kb;
  CHECK(kb.KeysFor("app.suspend") == std::vector<std::string>{"ctrl+z"});

  TerminalInputParser parser;
  const auto ctrl_z = parser.Feed("\x1a");
  REQUIRE(ctrl_z.size() == 1);
  CHECK(kb.Matches(ctrl_z[0], "app.suspend"));

  std::string err;
  kb.LoadFromJsonString(R"({"app.suspend": "alt+z"})", &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.suspend") == std::vector<std::string>{"alt+z"});

  Settings settings;
  auto lookup_on = [](std::string_view key) -> std::optional<std::string> {
    if (key == "PIKE_PROGRAM_STATUS") return std::string{"1"};
    return std::nullopt;
  };
  CHECK(
      DetectTerminalCapabilities(settings, lookup_on).program_status_override ==
      pike::tui::ProgramStatusOverride::kForceEnable);
  auto lookup_off = [](std::string_view key) -> std::optional<std::string> {
    if (key == "PIKE_PROGRAM_STATUS") return std::string{"0"};
    return std::nullopt;
  };
  CHECK(DetectTerminalCapabilities(settings, lookup_off)
            .program_status_override ==
        pike::tui::ProgramStatusOverride::kForceDisable);
}

TEST_CASE("Keybindings: editor/input actions, 3-key defaults, and overrides") {
  KeybindingsManager kb;
  TerminalInputParser parser;

  CHECK(kb.Definitions().size() == 90);

  CHECK(kb.KeysFor("tui.editor.cursor_word_left") ==
        std::vector<std::string>{"alt+left", "ctrl+left", "alt+b"});
  CHECK(kb.KeysFor("tui.editor.cursor_word_right") ==
        std::vector<std::string>{"alt+right", "ctrl+right", "alt+f"});
  CHECK(kb.KeysFor("tui.editor.delete_word_forward") ==
        std::vector<std::string>{"alt+d", "alt+delete"});
  CHECK(kb.KeysFor("tui.editor.history_next").empty());
  CHECK(kb.KeysFor("tui.editor.history_previous").empty());
  CHECK(kb.KeysFor("tui.editor.jump_backward") ==
        std::vector<std::string>{"ctrl+alt+]"});
  CHECK(kb.KeysFor("tui.editor.jump_forward") ==
        std::vector<std::string>{"ctrl+]"});
  CHECK(kb.KeysFor("tui.editor.page_down") ==
        std::vector<std::string>{"page_down", "ctrl+page_down"});
  CHECK(kb.KeysFor("tui.editor.page_up") ==
        std::vector<std::string>{"page_up", "ctrl+page_up"});
  CHECK(kb.KeysFor("tui.editor.undo") == std::vector<std::string>{"ctrl+-"});
  CHECK(kb.KeysFor("tui.editor.yank") == std::vector<std::string>{"ctrl+y"});
  CHECK(kb.KeysFor("tui.editor.yank_pop") == std::vector<std::string>{"alt+y"});
  CHECK(kb.KeysFor("tui.input.copy") == std::vector<std::string>{"ctrl+c"});

  const auto check_match = [&](std::string_view bytes,
                               std::string_view action) {
    const auto evs = parser.Feed(bytes);
    REQUIRE(evs.size() == 1);
    CHECK(kb.Matches(evs[0], action));
  };
  check_match("\x1b[1;3D", "tui.editor.cursor_word_left");
  check_match("\x1b[1;5D", "tui.editor.cursor_word_left");
  check_match(
      "\x1b"
      "b",
      "tui.editor.cursor_word_left");
  check_match("\x1b[1;3C", "tui.editor.cursor_word_right");
  check_match("\x1b[1;5C", "tui.editor.cursor_word_right");
  check_match(
      "\x1b"
      "f",
      "tui.editor.cursor_word_right");
  check_match(
      "\x1b"
      "d",
      "tui.editor.delete_word_forward");
  check_match("\x1b[3;3~", "tui.editor.delete_word_forward");
  check_match("\x1d", "tui.editor.jump_forward");
  check_match("\x1b\x1d", "tui.editor.jump_backward");
  check_match("\x1b[5~", "tui.editor.page_up");
  check_match("\x1b[5;5~", "tui.editor.page_up");
  check_match("\x1b[6~", "tui.editor.page_down");
  check_match("\x1b[6;5~", "tui.editor.page_down");
  check_match("\x1f", "tui.editor.undo");
  check_match("\x19", "tui.editor.yank");
  check_match("\x1by", "tui.editor.yank_pop");
  check_match("\x03", "tui.input.copy");

  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "tui.editor.history_previous": "ctrl+p",
        "tui.editor.history_next": "ctrl+n",
        "tui.input.copy": ["ctrl+c", "alt+c"]
      })json",
      &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("tui.editor.history_previous") ==
        std::vector<std::string>{"ctrl+p"});
  CHECK(kb.KeysFor("tui.editor.history_next") ==
        std::vector<std::string>{"ctrl+n"});
  CHECK(kb.KeysFor("tui.input.copy") ==
        std::vector<std::string>{"ctrl+c", "alt+c"});
}

TEST_CASE(
    "Keybindings: tui.alt_screen.* defaults, parsing, and JSON overrides") {
  KeybindingsManager kb;
  TerminalInputParser parser;

  // 1. Default bindings.
  CHECK(kb.KeysFor("tui.alt_screen.half_page_up").empty());
  CHECK(kb.KeysFor("tui.alt_screen.half_page_down").empty());
  CHECK(kb.KeysFor("tui.alt_screen.line_up").empty());
  CHECK(kb.KeysFor("tui.alt_screen.line_down").empty());
  CHECK(kb.KeysFor("tui.alt_screen.previous_prompt") ==
        std::vector<std::string>{"shift+ctrl+up", "ctrl+up"});
  CHECK(kb.KeysFor("tui.alt_screen.next_prompt") ==
        std::vector<std::string>{"shift+ctrl+down", "ctrl+down"});
  CHECK(kb.KeysFor("tui.alt_screen.search") ==
        std::vector<std::string>{"shift+ctrl+f"});
  CHECK(kb.KeysFor("tui.alt_screen.search_next") ==
        std::vector<std::string>{"enter", "ctrl+g"});
  CHECK(kb.KeysFor("tui.alt_screen.search_previous") ==
        std::vector<std::string>{"shift+enter", "shift+ctrl+g"});
  CHECK(kb.KeysFor("tui.alt_screen.search_close") ==
        std::vector<std::string>{"escape"});

  // 2. TerminalInputParser events match default bindings.
  const auto ctrl_shift_f = parser.Feed("\x1b[102;6u");
  REQUIRE(ctrl_shift_f.size() == 1);
  CHECK(kb.Matches(ctrl_shift_f[0], "tui.alt_screen.search"));

  const auto ctrl_g = parser.Feed("\x07");
  REQUIRE(ctrl_g.size() == 1);
  CHECK(kb.Matches(ctrl_g[0], "tui.alt_screen.search_next"));

  const auto enter = parser.Feed("\r");
  REQUIRE(enter.size() == 1);
  CHECK(kb.Matches(enter[0], "tui.alt_screen.search_next"));

  const auto shift_enter = parser.Feed("\x1b[13;2u");
  REQUIRE(shift_enter.size() == 1);
  CHECK(kb.Matches(shift_enter[0], "tui.alt_screen.search_previous"));

  const auto ctrl_shift_g = parser.Feed("\x1b[103;6u");
  REQUIRE(ctrl_shift_g.size() == 1);
  CHECK(kb.Matches(ctrl_shift_g[0], "tui.alt_screen.search_previous"));

  const auto esc = parser.Feed("\x1b");
  REQUIRE(esc.size() == 1);
  CHECK(kb.Matches(esc[0], "tui.alt_screen.search_close"));

  const auto ctrl_up = parser.Feed("\x1b[1;5A");
  REQUIRE(ctrl_up.size() == 1);
  CHECK(kb.Matches(ctrl_up[0], "tui.alt_screen.previous_prompt"));

  const auto ctrl_shift_up = parser.Feed("\x1b[1;6A");
  REQUIRE(ctrl_shift_up.size() == 1);
  CHECK(kb.Matches(ctrl_shift_up[0], "tui.alt_screen.previous_prompt"));

  const auto ctrl_down = parser.Feed("\x1b[1;5B");
  REQUIRE(ctrl_down.size() == 1);
  CHECK(kb.Matches(ctrl_down[0], "tui.alt_screen.next_prompt"));

  const auto ctrl_shift_down = parser.Feed("\x1b[1;6B");
  REQUIRE(ctrl_shift_down.size() == 1);
  CHECK(kb.Matches(ctrl_shift_down[0], "tui.alt_screen.next_prompt"));

  // 3. Unbound scroll actions accept user overrides with zero warnings.
  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "tui.alt_screen.half_page_up": "ctrl+u",
        "tui.alt_screen.half_page_down": "ctrl+d",
        "tui.alt_screen.line_up": "alt+k",
        "tui.alt_screen.line_down": "alt+j"
      })json",
      &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("tui.alt_screen.half_page_up") ==
        std::vector<std::string>{"ctrl+u"});
  CHECK(kb.KeysFor("tui.alt_screen.half_page_down") ==
        std::vector<std::string>{"ctrl+d"});
  CHECK(kb.KeysFor("tui.alt_screen.line_up") ==
        std::vector<std::string>{"alt+k"});
  CHECK(kb.KeysFor("tui.alt_screen.line_down") ==
        std::vector<std::string>{"alt+j"});
}

TEST_CASE(
    "Keybindings: app.clipboard.paste_image default, parsing, and JSON "
    "override") {
  KeybindingsManager kb;
  TerminalInputParser parser;

  CHECK(kb.Definitions().size() == 90);
  CHECK(kb.KeysFor("app.clipboard.paste_image") ==
        std::vector<std::string>{"ctrl+v"});

  const auto ctrl_v = parser.Feed("\x16");
  REQUIRE(ctrl_v.size() == 1);
  CHECK(kb.Matches(ctrl_v[0], "app.clipboard.paste_image"));

  const auto kitty_ctrl_v = parser.Feed("\x1b[118;5u");
  REQUIRE(kitty_ctrl_v.size() == 1);
  CHECK(kb.Matches(kitty_ctrl_v[0], "app.clipboard.paste_image"));

  std::string err;
  kb.LoadFromJsonString(R"({"app.clipboard.paste_image": "alt+v"})", &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.clipboard.paste_image") ==
        std::vector<std::string>{"alt+v"});

  err.clear();
  kb.LoadFromJsonString(R"({"app.clipboard.paste_image": ["ctrl+v", "alt+v"]})",
                        &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.clipboard.paste_image") ==
        std::vector<std::string>{"ctrl+v", "alt+v"});

  err.clear();
  kb.LoadFromJsonString(R"({"app.clipboard.paste_image": []})", &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.clipboard.paste_image").empty());
}

TEST_CASE("Keybindings: app.tree.* defaults, parsing, and JSON overrides") {
  KeybindingsManager kb;
  TerminalInputParser parser;

  CHECK(kb.Definitions().size() == 90);

  // 1. Default bindings.
  CHECK(kb.KeysFor("app.tree.fold_or_up") ==
        std::vector<std::string>{"ctrl+left", "alt+left"});
  CHECK(kb.KeysFor("app.tree.unfold_or_down") ==
        std::vector<std::string>{"ctrl+right", "alt+right"});
  CHECK(kb.KeysFor("app.tree.toggle_label_timestamp") ==
        std::vector<std::string>{"shift+t"});
  CHECK(kb.KeysFor("app.tree.filter.default") ==
        std::vector<std::string>{"ctrl+d"});
  CHECK(kb.KeysFor("app.tree.filter.no_tools") ==
        std::vector<std::string>{"ctrl+t"});
  CHECK(kb.KeysFor("app.tree.filter.user_only") ==
        std::vector<std::string>{"ctrl+u"});
  CHECK(kb.KeysFor("app.tree.filter.labeled_only") ==
        std::vector<std::string>{"ctrl+l"});
  CHECK(kb.KeysFor("app.tree.filter.all") ==
        std::vector<std::string>{"ctrl+a"});
  CHECK(kb.KeysFor("app.tree.filter.cycle_forward") ==
        std::vector<std::string>{"ctrl+o"});
  CHECK(kb.KeysFor("app.tree.filter.cycle_backward") ==
        std::vector<std::string>{"shift+ctrl+o"});

  // 2. TerminalInputParser events match default bindings.
  const auto check_match = [&](std::string_view bytes,
                               std::string_view action) {
    const auto evs = parser.Feed(bytes);
    REQUIRE(evs.size() == 1);
    CHECK(kb.Matches(evs[0], action));
  };
  check_match("\x1b[1;5D", "app.tree.fold_or_up");
  check_match("\x1b[1;3D", "app.tree.fold_or_up");
  check_match("\x1b[1;5C", "app.tree.unfold_or_down");
  check_match("\x1b[1;3C", "app.tree.unfold_or_down");
  check_match("T", "app.tree.toggle_label_timestamp");
  check_match("\x1b[116;2u", "app.tree.toggle_label_timestamp");
  check_match("\x04", "app.tree.filter.default");
  check_match("\x14", "app.tree.filter.no_tools");
  check_match("\x15", "app.tree.filter.user_only");
  check_match("\x0c", "app.tree.filter.labeled_only");
  check_match("\x01", "app.tree.filter.all");
  check_match("\x0f", "app.tree.filter.cycle_forward");
  check_match("\x1b[111;6u", "app.tree.filter.cycle_backward");

  // 3. Custom overrides via keybindings.json apply with zero warnings.
  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "app.tree.fold_or_up": "alt+h",
        "app.tree.unfold_or_down": "alt+l",
        "app.tree.toggle_label_timestamp": "alt+t",
        "app.tree.filter.default": "ctrl+0",
        "app.tree.filter.no_tools": "ctrl+1",
        "app.tree.filter.user_only": "ctrl+2",
        "app.tree.filter.labeled_only": "ctrl+3",
        "app.tree.filter.all": "ctrl+4",
        "app.tree.filter.cycle_forward": "tab",
        "app.tree.filter.cycle_backward": "shift+tab"
      })json",
      &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.tree.fold_or_up") == std::vector<std::string>{"alt+h"});
  CHECK(kb.KeysFor("app.tree.unfold_or_down") ==
        std::vector<std::string>{"alt+l"});
  CHECK(kb.KeysFor("app.tree.toggle_label_timestamp") ==
        std::vector<std::string>{"alt+t"});
  CHECK(kb.KeysFor("app.tree.filter.default") ==
        std::vector<std::string>{"ctrl+0"});
  CHECK(kb.KeysFor("app.tree.filter.no_tools") ==
        std::vector<std::string>{"ctrl+1"});
  CHECK(kb.KeysFor("app.tree.filter.user_only") ==
        std::vector<std::string>{"ctrl+2"});
  CHECK(kb.KeysFor("app.tree.filter.labeled_only") ==
        std::vector<std::string>{"ctrl+3"});
  CHECK(kb.KeysFor("app.tree.filter.all") ==
        std::vector<std::string>{"ctrl+4"});
  CHECK(kb.KeysFor("app.tree.filter.cycle_forward") ==
        std::vector<std::string>{"tab"});
  CHECK(kb.KeysFor("app.tree.filter.cycle_backward") ==
        std::vector<std::string>{"shift+tab"});
}

TEST_CASE("Keybindings: app.session.* defaults, parsing, and JSON overrides") {
  KeybindingsManager kb;
  TerminalInputParser parser;

  CHECK(kb.KeysFor("app.session.toggle_path") ==
        std::vector<std::string>{"ctrl+p"});
  CHECK(kb.KeysFor("app.session.toggle_sort") ==
        std::vector<std::string>{"ctrl+s"});
  CHECK(kb.KeysFor("app.session.toggle_named_filter") ==
        std::vector<std::string>{"ctrl+n"});
  CHECK(kb.KeysFor("app.session.rename") == std::vector<std::string>{"ctrl+r"});
  CHECK(kb.KeysFor("app.session.delete_noninvasive") ==
        std::vector<std::string>{"ctrl+backspace"});

  const auto check_match = [&](std::string_view bytes,
                               std::string_view action) {
    const auto evs = parser.Feed(bytes);
    REQUIRE(evs.size() == 1);
    CHECK(kb.Matches(evs[0], action));
  };
  check_match("\x10", "app.session.toggle_path");
  check_match("\x13", "app.session.toggle_sort");
  check_match("\x0e", "app.session.toggle_named_filter");
  check_match("\x12", "app.session.rename");
  check_match("\x1b[127;5u", "app.session.delete_noninvasive");
  check_match("\x1b[27;5;127~", "app.session.delete_noninvasive");

  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "app.session.toggle_path": "alt+p",
        "app.session.toggle_sort": "alt+s",
        "app.session.toggle_named_filter": "alt+n",
        "app.session.rename": ["f2", "ctrl+r"],
        "app.session.delete_noninvasive": []
      })json",
      &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.session.toggle_path") ==
        std::vector<std::string>{"alt+p"});
  CHECK(kb.KeysFor("app.session.toggle_sort") ==
        std::vector<std::string>{"alt+s"});
  CHECK(kb.KeysFor("app.session.toggle_named_filter") ==
        std::vector<std::string>{"alt+n"});
  CHECK(kb.KeysFor("app.session.rename") ==
        std::vector<std::string>{"f2", "ctrl+r"});
  CHECK(kb.KeysFor("app.session.delete_noninvasive").empty());
}

TEST_CASE("Keybindings: app.models.* defaults, parsing, and JSON overrides") {
  KeybindingsManager kb;
  TerminalInputParser parser;

  CHECK(kb.Definitions().size() == 90);
  CHECK(kb.KeysFor("app.models.reorder_up") ==
        std::vector<std::string>{"alt+up"});
  CHECK(kb.KeysFor("app.models.reorder_down") ==
        std::vector<std::string>{"alt+down"});
  CHECK(kb.KeysFor("app.models.toggle_provider") ==
        std::vector<std::string>{"ctrl+p"});
  CHECK(kb.KeysFor("app.thinking.save") == std::vector<std::string>{"ctrl+s"});

  const auto check_match = [&](std::string_view bytes,
                               std::string_view action) {
    const auto evs = parser.Feed(bytes);
    REQUIRE(evs.size() == 1);
    CHECK(kb.Matches(evs[0], action));
  };
  check_match("\x1b[1;3A", "app.models.reorder_up");
  check_match("\x1b[1;3:1A", "app.models.reorder_up");
  check_match("\x1b[1;3B", "app.models.reorder_down");
  check_match("\x1b[1;3:1B", "app.models.reorder_down");
  check_match("\x10", "app.models.toggle_provider");
  check_match("\x1b[112;5u", "app.models.toggle_provider");
  check_match("\x13", "app.thinking.save");
  check_match("\x1b[115;5u", "app.thinking.save");

  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "app.models.reorder_up": "alt+k",
        "app.models.reorder_down": ["alt+j", "ctrl+down"],
        "app.models.toggle_provider": "alt+p",
        "app.thinking.save": []
      })json",
      &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.models.reorder_up") ==
        std::vector<std::string>{"alt+k"});
  CHECK(kb.KeysFor("app.models.reorder_down") ==
        std::vector<std::string>{"alt+j", "ctrl+down"});
  CHECK(kb.KeysFor("app.models.toggle_provider") ==
        std::vector<std::string>{"alt+p"});
  CHECK(kb.KeysFor("app.thinking.save").empty());
}
