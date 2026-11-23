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

  // Custom keybindings.json using canonical pi v1.6.0 action IDs & conflicts.
  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "$schema": "https://pi.dev/schemas/keybindings.schema.json",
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
    "Keybindings: Wire decoding, three-state key triage, zero legacy debt, "
    "and error isolation") {
  KeybindingsManager kb;

  // 1. Valid pi v1.6.0 deferred keys load silently without warnings.
  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "$schema": "https://pi.dev/schemas/keybindings.schema.json",
        "app.interrupt": "ctrl+q",
        "app.suspend": "ctrl+z",
        "tui.altScreen.search": ["ctrl+f", "/"],
        "app.session.rename": "ctrl+r"
      })json",
      &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.interrupt") == std::vector<std::string>{"ctrl+q"});

  // 2. Truly unknown keys (typos) and retired legacy aliases emit warnings
  //    without aborting valid overrides (ADR-0013 zero legacy debt).
  err.clear();
  kb.LoadFromJsonString(
      R"json({
        "app.tools.expand": "Control+Shift+O",
        "expandTools": "ctrl+e",
        "app.interupt": "ctrl+x",
        "app.suspend": "ctrl+z"
      })json",
      &err);
  CHECK(kb.KeysFor("app.tools.expand") ==
        std::vector<std::string>{"shift+ctrl+o"});
  REQUIRE(kb.Warnings().size() == 2);
  CHECK(kb.Warnings()[0].find("app.interupt") != std::string::npos);
  CHECK(kb.Warnings()[1].find("expandTools") != std::string::npos);
  CHECK(err.find("app.interupt") != std::string::npos);
  CHECK(err.find("expandTools") != std::string::npos);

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
    "Theme: Wire Struct decoding, three-state key triage, and error "
    "isolation") {
  // 1. Valid pi v1.6.0 theme with $schema, vars (hex, okhsl, oklch, ANSI-256,
  //    chained vars, empty default), optional token fallbacks, and deferred
  //    `export` section loads with zero warnings.
  std::vector<std::string> warnings;
  auto loaded = Theme::LoadFromJsonString(
      R"json({
        "$schema": "https://pi.dev/schemas/theme.schema.json",
        "name": "custom-nord",
        "appearance": "dark",
        "vars": {
          "brand": "#88c0d0",
          "brandAlias": "brand",
          "ansiBlue": 75,
          "soft": "oklch(0.75 0.12 240)"
        },
        "colors": {
          "accent": "brandAlias",
          "border": "ansiBlue",
          "muted": "#4c566a",
          "text": "",
          "thinkingXhigh": "soft"
        },
        "export": {
          "pageBg": "#2e3440",
          "cardBg": "#3b4252",
          "infoBg": "#434c5e"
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
  // Fallback: scrollbarTrack -> muted, thinkingMax -> thinkingXhigh.
  CHECK(loaded->Entry(ThemeToken::kScrollbarTrack) ==
        loaded->Entry(ThemeToken::kMuted));
  CHECK(loaded->Entry(ThemeToken::kThinkingMax) ==
        loaded->Entry(ThemeToken::kThinkingXhigh));
  CHECK(loaded->ExportHtmlColors().page_bg == "#2e3440");
  CHECK(loaded->ExportHtmlColors().card_bg == "#3b4252");
  CHECK(loaded->ExportHtmlColors().info_bg == "#434c5e");

  // 2. Three-state key triage: unknown top-level key and unknown colors token
  //    emit warnings without aborting load; valid deferred `export` stays
  //    silent.
  warnings.clear();
  auto with_unknowns = Theme::LoadFromJsonString(
      R"json({
        "name": "triage-theme",
        "appearance": "light",
        "exprot": {"pageBg": "#ffffff"},
        "export": {"pageBg": "#ffffff"},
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
  CHECK(with_unknowns->ExportHtmlColors().page_bg == "#ffffff");
  REQUIRE(warnings.size() == 2);
  CHECK(warnings[0].find("exprot") != std::string::npos);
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

TEST_CASE(
    "Theme: export colors defaults, var resolution, and error isolation") {
  // 1. Built-in dark, light, and system themes populate #rrggbb export colors.
  const Theme dark = Theme::Dark(true);
  const Theme light = Theme::Light(true);
  CHECK(dark.ExportHtmlColors().page_bg.size() == 7);
  CHECK(dark.ExportHtmlColors().page_bg.front() == '#');
  CHECK(light.ExportHtmlColors().page_bg.size() == 7);
  CHECK(light.ExportHtmlColors().page_bg.front() == '#');
  CHECK(dark.ExportHtmlColors() != light.ExportHtmlColors());

  const Theme sys_tier3 = Theme::System(TerminalColors{}, true);
  CHECK(sys_tier3.ExportHtmlColors().page_bg.size() == 7);
  CHECK(sys_tier3.ExportHtmlColors().card_bg.size() == 7);
  CHECK(sys_tier3.ExportHtmlColors().info_bg.size() == 7);

  TerminalColors reported;
  reported.background = RgbColor{24, 24, 30};
  reported.foreground = RgbColor{230, 230, 235};
  const Theme sys_tier2 = Theme::System(reported, true);
  CHECK(sys_tier2.ExportHtmlColors().page_bg.front() == '#');
  CHECK(sys_tier2.ExportHtmlColors().card_bg.front() == '#');
  CHECK(sys_tier2.ExportHtmlColors().info_bg.front() == '#');

  // 2. Variable references (bare and $var), oklch/okhsl, and ANSI-256
  //    resolution in `export`, plus empty "" deriving from userMessageBg.
  std::vector<std::string> warnings;
  auto resolved = Theme::LoadFromJsonString(
      R"json({
        "name": "export-vars",
        "appearance": "dark",
        "vars": {
          "bg": "#102030",
          "card": "okhsl(240 20% 20%)",
          "cardAlias": "$card"
        },
        "colors": {
          "accent": "#88c0d0",
          "userMessageBg": "#202020"
        },
        "export": {
          "pageBg": "bg",
          "cardBg": "$cardAlias",
          "infoBg": 235
        }
      })json",
      "export-vars.json", /*true_color=*/true, &warnings);
  REQUIRE(resolved.has_value());
  CHECK(warnings.empty());
  CHECK(resolved->ExportHtmlColors().page_bg == "#102030");
  CHECK(resolved->ExportHtmlColors().card_bg.size() == 7);
  CHECK(resolved->ExportHtmlColors().card_bg.front() == '#');
  CHECK(resolved->ExportHtmlColors().info_bg == "#262626");

  // Omitted `export` and empty `""` derive from `userMessageBg`.
  warnings.clear();
  auto derived = Theme::LoadFromJsonString(
      R"json({
        "name": "export-derived",
        "appearance": "dark",
        "colors": {
          "accent": "#88c0d0",
          "userMessageBg": "#202030"
        },
        "export": {
          "pageBg": ""
        }
      })json",
      "export-derived.json", /*true_color=*/true, &warnings);
  REQUIRE(derived.has_value());
  CHECK(warnings.empty());
  // 0x20*0.7=22 (0x16), 0x20*0.7=22 (0x16), 0x30*0.7=34 (0x22)
  CHECK(derived->ExportHtmlColors().page_bg == "#161622");
  CHECK(derived->ExportHtmlColors().card_bg == "#1b1b29");
  CHECK(derived->ExportHtmlColors().info_bg == "#342f30");

  // 3. Unknown export key, wrong-type export field, and invalid export color
  //    emit warnings without aborting load and fall back to derived defaults.
  warnings.clear();
  auto bad_export_fields = Theme::LoadFromJsonString(
      R"json({
        "name": "export-bad-fields",
        "colors": {
          "accent": "#112233",
          "userMessageBg": "#202030"
        },
        "export": {
          "pageBg": "#123456",
          "cardBg": true,
          "infoBg": "notacolor",
          "extraBg": "#abcdef"
        }
      })json",
      "export-bad.json", /*true_color=*/true, &warnings);
  REQUIRE(bad_export_fields.has_value());
  CHECK(bad_export_fields->ExportHtmlColors().page_bg == "#123456");
  CHECK(bad_export_fields->ExportHtmlColors().card_bg == "#1b1b29");
  CHECK(bad_export_fields->ExportHtmlColors().info_bg == "#342f30");
  CHECK(warnings.size() == 3);

  warnings.clear();
  auto non_object_export = Theme::LoadFromJsonString(
      R"json({
        "name": "export-non-object",
        "colors": {
          "accent": "#112233",
          "userMessageBg": "#202030"
        },
        "export": 42
      })json",
      "export-non-obj.json", /*true_color=*/true, &warnings);
  REQUIRE(non_object_export.has_value());
  CHECK(non_object_export->ExportHtmlColors().page_bg == "#161622");
  REQUIRE(warnings.size() == 1);
  CHECK(warnings[0].find("export") != std::string::npos);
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

TEST_CASE(
    "Keybindings: Slice 8 promoted editor/input actions, 3-key defaults, and "
    "overrides") {
  KeybindingsManager kb;
  TerminalInputParser parser;

  CHECK(kb.Definitions().size() == 90);

  CHECK(kb.KeysFor("tui.editor.cursorWordLeft") ==
        std::vector<std::string>{"alt+left", "ctrl+left", "alt+b"});
  CHECK(kb.KeysFor("tui.editor.cursorWordRight") ==
        std::vector<std::string>{"alt+right", "ctrl+right", "alt+f"});
  CHECK(kb.KeysFor("tui.editor.deleteWordForward") ==
        std::vector<std::string>{"alt+d", "alt+delete"});
  CHECK(kb.KeysFor("tui.editor.historyNext").empty());
  CHECK(kb.KeysFor("tui.editor.historyPrevious").empty());
  CHECK(kb.KeysFor("tui.editor.jumpBackward") ==
        std::vector<std::string>{"ctrl+alt+]"});
  CHECK(kb.KeysFor("tui.editor.jumpForward") ==
        std::vector<std::string>{"ctrl+]"});
  CHECK(kb.KeysFor("tui.editor.pageDown") ==
        std::vector<std::string>{"pageDown", "ctrl+pageDown"});
  CHECK(kb.KeysFor("tui.editor.pageUp") ==
        std::vector<std::string>{"pageUp", "ctrl+pageUp"});
  CHECK(kb.KeysFor("tui.editor.undo") == std::vector<std::string>{"ctrl+-"});
  CHECK(kb.KeysFor("tui.editor.yank") == std::vector<std::string>{"ctrl+y"});
  CHECK(kb.KeysFor("tui.editor.yankPop") == std::vector<std::string>{"alt+y"});
  CHECK(kb.KeysFor("tui.input.copy") == std::vector<std::string>{"ctrl+c"});

  const auto check_match = [&](std::string_view bytes,
                               std::string_view action) {
    const auto evs = parser.Feed(bytes);
    REQUIRE(evs.size() == 1);
    CHECK(kb.Matches(evs[0], action));
  };
  check_match("\x1b[1;3D", "tui.editor.cursorWordLeft");
  check_match("\x1b[1;5D", "tui.editor.cursorWordLeft");
  check_match(
      "\x1b"
      "b",
      "tui.editor.cursorWordLeft");
  check_match("\x1b[1;3C", "tui.editor.cursorWordRight");
  check_match("\x1b[1;5C", "tui.editor.cursorWordRight");
  check_match(
      "\x1b"
      "f",
      "tui.editor.cursorWordRight");
  check_match(
      "\x1b"
      "d",
      "tui.editor.deleteWordForward");
  check_match("\x1b[3;3~", "tui.editor.deleteWordForward");
  check_match("\x1d", "tui.editor.jumpForward");
  check_match("\x1b\x1d", "tui.editor.jumpBackward");
  check_match("\x1b[5~", "tui.editor.pageUp");
  check_match("\x1b[5;5~", "tui.editor.pageUp");
  check_match("\x1b[6~", "tui.editor.pageDown");
  check_match("\x1b[6;5~", "tui.editor.pageDown");
  check_match("\x1f", "tui.editor.undo");
  check_match("\x19", "tui.editor.yank");
  check_match("\x1by", "tui.editor.yankPop");
  check_match("\x03", "tui.input.copy");

  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "tui.editor.historyPrevious": "ctrl+p",
        "tui.editor.historyNext": "ctrl+n",
        "tui.input.copy": ["ctrl+c", "alt+c"]
      })json",
      &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("tui.editor.historyPrevious") ==
        std::vector<std::string>{"ctrl+p"});
  CHECK(kb.KeysFor("tui.editor.historyNext") ==
        std::vector<std::string>{"ctrl+n"});
  CHECK(kb.KeysFor("tui.input.copy") ==
        std::vector<std::string>{"ctrl+c", "alt+c"});
}

TEST_CASE(
    "Keybindings: 10 promoted tui.altScreen.* defaults, parsing, and JSON "
    "overrides") {
  KeybindingsManager kb;
  TerminalInputParser parser;

  // 1. Default bindings match pi v1.6.0.
  CHECK(kb.KeysFor("tui.altScreen.halfPageUp").empty());
  CHECK(kb.KeysFor("tui.altScreen.halfPageDown").empty());
  CHECK(kb.KeysFor("tui.altScreen.lineUp").empty());
  CHECK(kb.KeysFor("tui.altScreen.lineDown").empty());
  CHECK(kb.KeysFor("tui.altScreen.previousPrompt") ==
        std::vector<std::string>{"shift+ctrl+up", "ctrl+up"});
  CHECK(kb.KeysFor("tui.altScreen.nextPrompt") ==
        std::vector<std::string>{"shift+ctrl+down", "ctrl+down"});
  CHECK(kb.KeysFor("tui.altScreen.search") ==
        std::vector<std::string>{"shift+ctrl+f"});
  CHECK(kb.KeysFor("tui.altScreen.searchNext") ==
        std::vector<std::string>{"enter", "ctrl+g"});
  CHECK(kb.KeysFor("tui.altScreen.searchPrevious") ==
        std::vector<std::string>{"shift+enter", "shift+ctrl+g"});
  CHECK(kb.KeysFor("tui.altScreen.searchClose") ==
        std::vector<std::string>{"escape"});

  // 2. TerminalInputParser events match default bindings.
  const auto ctrl_shift_f = parser.Feed("\x1b[102;6u");
  REQUIRE(ctrl_shift_f.size() == 1);
  CHECK(kb.Matches(ctrl_shift_f[0], "tui.altScreen.search"));

  const auto ctrl_g = parser.Feed("\x07");
  REQUIRE(ctrl_g.size() == 1);
  CHECK(kb.Matches(ctrl_g[0], "tui.altScreen.searchNext"));

  const auto enter = parser.Feed("\r");
  REQUIRE(enter.size() == 1);
  CHECK(kb.Matches(enter[0], "tui.altScreen.searchNext"));

  const auto shift_enter = parser.Feed("\x1b[13;2u");
  REQUIRE(shift_enter.size() == 1);
  CHECK(kb.Matches(shift_enter[0], "tui.altScreen.searchPrevious"));

  const auto ctrl_shift_g = parser.Feed("\x1b[103;6u");
  REQUIRE(ctrl_shift_g.size() == 1);
  CHECK(kb.Matches(ctrl_shift_g[0], "tui.altScreen.searchPrevious"));

  const auto esc = parser.Feed("\x1b");
  REQUIRE(esc.size() == 1);
  CHECK(kb.Matches(esc[0], "tui.altScreen.searchClose"));

  const auto ctrl_up = parser.Feed("\x1b[1;5A");
  REQUIRE(ctrl_up.size() == 1);
  CHECK(kb.Matches(ctrl_up[0], "tui.altScreen.previousPrompt"));

  const auto ctrl_shift_up = parser.Feed("\x1b[1;6A");
  REQUIRE(ctrl_shift_up.size() == 1);
  CHECK(kb.Matches(ctrl_shift_up[0], "tui.altScreen.previousPrompt"));

  const auto ctrl_down = parser.Feed("\x1b[1;5B");
  REQUIRE(ctrl_down.size() == 1);
  CHECK(kb.Matches(ctrl_down[0], "tui.altScreen.nextPrompt"));

  const auto ctrl_shift_down = parser.Feed("\x1b[1;6B");
  REQUIRE(ctrl_shift_down.size() == 1);
  CHECK(kb.Matches(ctrl_shift_down[0], "tui.altScreen.nextPrompt"));

  // 3. Unbound scroll actions accept user overrides with zero warnings.
  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "tui.altScreen.halfPageUp": "ctrl+u",
        "tui.altScreen.halfPageDown": "ctrl+d",
        "tui.altScreen.lineUp": "alt+k",
        "tui.altScreen.lineDown": "alt+j"
      })json",
      &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("tui.altScreen.halfPageUp") ==
        std::vector<std::string>{"ctrl+u"});
  CHECK(kb.KeysFor("tui.altScreen.halfPageDown") ==
        std::vector<std::string>{"ctrl+d"});
  CHECK(kb.KeysFor("tui.altScreen.lineUp") ==
        std::vector<std::string>{"alt+k"});
  CHECK(kb.KeysFor("tui.altScreen.lineDown") ==
        std::vector<std::string>{"alt+j"});
}

TEST_CASE(
    "Keybindings: Slice 9 app.clipboard.pasteImage default, parsing, and JSON "
    "override") {
  KeybindingsManager kb;
  TerminalInputParser parser;

  CHECK(kb.Definitions().size() == 90);
  CHECK(kb.KeysFor("app.clipboard.pasteImage") ==
        std::vector<std::string>{"ctrl+v"});

  const auto ctrl_v = parser.Feed("\x16");
  REQUIRE(ctrl_v.size() == 1);
  CHECK(kb.Matches(ctrl_v[0], "app.clipboard.pasteImage"));

  const auto kitty_ctrl_v = parser.Feed("\x1b[118;5u");
  REQUIRE(kitty_ctrl_v.size() == 1);
  CHECK(kb.Matches(kitty_ctrl_v[0], "app.clipboard.pasteImage"));

  std::string err;
  kb.LoadFromJsonString(R"({"app.clipboard.pasteImage": "alt+v"})", &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.clipboard.pasteImage") ==
        std::vector<std::string>{"alt+v"});

  err.clear();
  kb.LoadFromJsonString(R"({"app.clipboard.pasteImage": ["ctrl+v", "alt+v"]})",
                        &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.clipboard.pasteImage") ==
        std::vector<std::string>{"ctrl+v", "alt+v"});

  err.clear();
  kb.LoadFromJsonString(R"({"app.clipboard.pasteImage": []})", &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.clipboard.pasteImage").empty());
}

TEST_CASE(
    "Keybindings: 10 promoted app.tree.* defaults, parsing, and JSON "
    "overrides") {
  KeybindingsManager kb;
  TerminalInputParser parser;

  CHECK(kb.Definitions().size() == 90);

  // 1. Default bindings match pi v1.6.0.
  CHECK(kb.KeysFor("app.tree.foldOrUp") ==
        std::vector<std::string>{"ctrl+left", "alt+left"});
  CHECK(kb.KeysFor("app.tree.unfoldOrDown") ==
        std::vector<std::string>{"ctrl+right", "alt+right"});
  CHECK(kb.KeysFor("app.tree.toggleLabelTimestamp") ==
        std::vector<std::string>{"shift+t"});
  CHECK(kb.KeysFor("app.tree.filter.default") ==
        std::vector<std::string>{"ctrl+d"});
  CHECK(kb.KeysFor("app.tree.filter.noTools") ==
        std::vector<std::string>{"ctrl+t"});
  CHECK(kb.KeysFor("app.tree.filter.userOnly") ==
        std::vector<std::string>{"ctrl+u"});
  CHECK(kb.KeysFor("app.tree.filter.labeledOnly") ==
        std::vector<std::string>{"ctrl+l"});
  CHECK(kb.KeysFor("app.tree.filter.all") ==
        std::vector<std::string>{"ctrl+a"});
  CHECK(kb.KeysFor("app.tree.filter.cycleForward") ==
        std::vector<std::string>{"ctrl+o"});
  CHECK(kb.KeysFor("app.tree.filter.cycleBackward") ==
        std::vector<std::string>{"shift+ctrl+o"});

  // 2. TerminalInputParser events match default bindings.
  const auto check_match = [&](std::string_view bytes,
                               std::string_view action) {
    const auto evs = parser.Feed(bytes);
    REQUIRE(evs.size() == 1);
    CHECK(kb.Matches(evs[0], action));
  };
  check_match("\x1b[1;5D", "app.tree.foldOrUp");
  check_match("\x1b[1;3D", "app.tree.foldOrUp");
  check_match("\x1b[1;5C", "app.tree.unfoldOrDown");
  check_match("\x1b[1;3C", "app.tree.unfoldOrDown");
  check_match("T", "app.tree.toggleLabelTimestamp");
  check_match("\x1b[116;2u", "app.tree.toggleLabelTimestamp");
  check_match("\x04", "app.tree.filter.default");
  check_match("\x14", "app.tree.filter.noTools");
  check_match("\x15", "app.tree.filter.userOnly");
  check_match("\x0c", "app.tree.filter.labeledOnly");
  check_match("\x01", "app.tree.filter.all");
  check_match("\x0f", "app.tree.filter.cycleForward");
  check_match("\x1b[111;6u", "app.tree.filter.cycleBackward");

  // 3. Custom overrides via keybindings.json apply with zero warnings.
  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "app.tree.foldOrUp": "alt+h",
        "app.tree.unfoldOrDown": "alt+l",
        "app.tree.toggleLabelTimestamp": "alt+t",
        "app.tree.filter.default": "ctrl+0",
        "app.tree.filter.noTools": "ctrl+1",
        "app.tree.filter.userOnly": "ctrl+2",
        "app.tree.filter.labeledOnly": "ctrl+3",
        "app.tree.filter.all": "ctrl+4",
        "app.tree.filter.cycleForward": "tab",
        "app.tree.filter.cycleBackward": "shift+tab"
      })json",
      &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.tree.foldOrUp") == std::vector<std::string>{"alt+h"});
  CHECK(kb.KeysFor("app.tree.unfoldOrDown") ==
        std::vector<std::string>{"alt+l"});
  CHECK(kb.KeysFor("app.tree.toggleLabelTimestamp") ==
        std::vector<std::string>{"alt+t"});
  CHECK(kb.KeysFor("app.tree.filter.default") ==
        std::vector<std::string>{"ctrl+0"});
  CHECK(kb.KeysFor("app.tree.filter.noTools") ==
        std::vector<std::string>{"ctrl+1"});
  CHECK(kb.KeysFor("app.tree.filter.userOnly") ==
        std::vector<std::string>{"ctrl+2"});
  CHECK(kb.KeysFor("app.tree.filter.labeledOnly") ==
        std::vector<std::string>{"ctrl+3"});
  CHECK(kb.KeysFor("app.tree.filter.all") ==
        std::vector<std::string>{"ctrl+4"});
  CHECK(kb.KeysFor("app.tree.filter.cycleForward") ==
        std::vector<std::string>{"tab"});
  CHECK(kb.KeysFor("app.tree.filter.cycleBackward") ==
        std::vector<std::string>{"shift+tab"});
}

TEST_CASE(
    "Keybindings: 5 promoted app.session.* defaults, parsing, and JSON "
    "overrides") {
  KeybindingsManager kb;
  TerminalInputParser parser;

  CHECK(kb.KeysFor("app.session.togglePath") ==
        std::vector<std::string>{"ctrl+p"});
  CHECK(kb.KeysFor("app.session.toggleSort") ==
        std::vector<std::string>{"ctrl+s"});
  CHECK(kb.KeysFor("app.session.toggleNamedFilter") ==
        std::vector<std::string>{"ctrl+n"});
  CHECK(kb.KeysFor("app.session.rename") == std::vector<std::string>{"ctrl+r"});
  CHECK(kb.KeysFor("app.session.deleteNoninvasive") ==
        std::vector<std::string>{"ctrl+backspace"});

  const auto check_match = [&](std::string_view bytes,
                               std::string_view action) {
    const auto evs = parser.Feed(bytes);
    REQUIRE(evs.size() == 1);
    CHECK(kb.Matches(evs[0], action));
  };
  check_match("\x10", "app.session.togglePath");
  check_match("\x13", "app.session.toggleSort");
  check_match("\x0e", "app.session.toggleNamedFilter");
  check_match("\x12", "app.session.rename");
  check_match("\x1b[127;5u", "app.session.deleteNoninvasive");
  check_match("\x1b[27;5;127~", "app.session.deleteNoninvasive");

  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "app.session.togglePath": "alt+p",
        "app.session.toggleSort": "alt+s",
        "app.session.toggleNamedFilter": "alt+n",
        "app.session.rename": ["f2", "ctrl+r"],
        "app.session.deleteNoninvasive": []
      })json",
      &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.session.togglePath") ==
        std::vector<std::string>{"alt+p"});
  CHECK(kb.KeysFor("app.session.toggleSort") ==
        std::vector<std::string>{"alt+s"});
  CHECK(kb.KeysFor("app.session.toggleNamedFilter") ==
        std::vector<std::string>{"alt+n"});
  CHECK(kb.KeysFor("app.session.rename") ==
        std::vector<std::string>{"f2", "ctrl+r"});
  CHECK(kb.KeysFor("app.session.deleteNoninvasive").empty());
}

TEST_CASE(
    "Keybindings: 4 promoted Slice 13 defaults, parsing, and JSON overrides") {
  KeybindingsManager kb;
  TerminalInputParser parser;

  CHECK(kb.Definitions().size() == 90);
  CHECK(kb.KeysFor("app.models.reorderUp") ==
        std::vector<std::string>{"alt+up"});
  CHECK(kb.KeysFor("app.models.reorderDown") ==
        std::vector<std::string>{"alt+down"});
  CHECK(kb.KeysFor("app.models.toggleProvider") ==
        std::vector<std::string>{"ctrl+p"});
  CHECK(kb.KeysFor("app.thinking.save") == std::vector<std::string>{"ctrl+s"});

  const auto check_match = [&](std::string_view bytes,
                               std::string_view action) {
    const auto evs = parser.Feed(bytes);
    REQUIRE(evs.size() == 1);
    CHECK(kb.Matches(evs[0], action));
  };
  check_match("\x1b[1;3A", "app.models.reorderUp");
  check_match("\x1b[1;3:1A", "app.models.reorderUp");
  check_match("\x1b[1;3B", "app.models.reorderDown");
  check_match("\x1b[1;3:1B", "app.models.reorderDown");
  check_match("\x10", "app.models.toggleProvider");
  check_match("\x1b[112;5u", "app.models.toggleProvider");
  check_match("\x13", "app.thinking.save");
  check_match("\x1b[115;5u", "app.thinking.save");

  std::string err;
  kb.LoadFromJsonString(
      R"json({
        "app.models.reorderUp": "alt+k",
        "app.models.reorderDown": ["alt+j", "ctrl+down"],
        "app.models.toggleProvider": "alt+p",
        "app.thinking.save": []
      })json",
      &err);
  CHECK(err.empty());
  CHECK(kb.Warnings().empty());
  CHECK(kb.KeysFor("app.models.reorderUp") ==
        std::vector<std::string>{"alt+k"});
  CHECK(kb.KeysFor("app.models.reorderDown") ==
        std::vector<std::string>{"alt+j", "ctrl+down"});
  CHECK(kb.KeysFor("app.models.toggleProvider") ==
        std::vector<std::string>{"alt+p"});
  CHECK(kb.KeysFor("app.thinking.save").empty());
}
