#include "TuiTestHarness.hpp"

#include <doctest/doctest.h>

#include "Keybindings.hpp"
#include "OverlayController.hpp"
#include "Theme.hpp"
#include "pike/config/Settings.hpp"

#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::test::JoinLines;
using pike::test::MockProviderEnvironment;
using pike::test::OverlayDriver;
using pike::test::PressKey;
using pike::test::ReadFileOrEmpty;
using pike::test::TempDir;
using pike::test::TryWriteFileWithParents;
using pike::test::TuiTestSession;
using pike::test::TypeText;
using pike::tui::CompletionItem;
using pike::tui::CompletionRequest;
using pike::tui::InputEvent;
using pike::tui::Key;
using pike::tui::KeybindingsManager;
using pike::tui::StripAnsi;
using pike::tui::Theme;
using pike::tui::ThemeToken;
using pike::tui::TuiOptions;
using pike::tui::detail::OverlayController;
using pike::tui::detail::OverlayKind;
using pike::tui::detail::SelectorItem;
using pike::tui::detail::SettingsSubmenuKind;

class RecordingHost final : public pike::test::RecordingOverlayHost {
 public:
  std::vector<std::string> mcp_cmds{};
  void OnMcpSubcommand(const std::string& arg) override {
    mcp_cmds.push_back(arg);
  }
};

std::string RenderRaw(OverlayController& ov,
                      const pike::session::ReadModelBase& base,
                      const Theme& theme, const KeybindingsManager& kb,
                      int w = 90, int h = 24) {
  const auto spec = ov.BuildModalOverlay(base, theme, w, h, &kb);
  return spec.has_value() ? JoinLines(spec->lines) : std::string{};
}

constexpr const char* kThreeModels = R"([
  {"id":"claude-sonnet-4-5","name":"Claude Sonnet 4.5","provider":"anthropic","context_window":200000,"max_output_tokens":16384,"reasoning_levels":["low","medium","high"],"input_modalities":["text","image"]},
  {"id":"gpt-4o-mini","name":"GPT-4o mini","provider":"openai","context_window":128000,"max_output_tokens":16384,"input_modalities":["text"]},
  {"id":"grok-3-alias","name":"Grok 3 Reasoning Beta","provider":"xai","context_window":131072,"max_output_tokens":8192,"reasoning_levels":["minimal","low","high"],"input_modalities":["text"]}
])";

constexpr const char* kNordThemeJson =
    R"({"name":"nord","vars":{"c":"#88c0d0","s":"#434c5e"},"colors":{"accent":"c","border":"c","border_accent":"c","border_muted":"c","success":"c","error":"c","warning":"c","muted":"c","dim":"c","text":"c","thinking_text":"c","selected_bg":"s","user_message_bg":"s","user_message_text":"c","custom_message_bg":"s","custom_message_text":"c","custom_message_label":"c","tool_pending_bg":"s","tool_success_bg":"s","tool_error_bg":"s","tool_title":"c","tool_output":"c","md_heading":"c","md_link":"c","md_link_url":"c","md_code":"c","md_code_block":"c","md_code_block_border":"c","md_quote":"c","md_quote_border":"c","md_hr":"c","md_list_bullet":"c","tool_diff_added":"c","tool_diff_removed":"c","tool_diff_context":"c","syntax_comment":"c","syntax_keyword":"c","syntax_function":"c","syntax_variable":"c","syntax_string":"c","syntax_number":"c","syntax_type":"c","syntax_operator":"c","syntax_punctuation":"c","thinking_off":"c","thinking_minimal":"c","thinking_low":"c","thinking_medium":"c","thinking_high":"c","thinking_xhigh":"c","bash_mode":"c"}})";

}  // namespace

TEST_CASE(
    "Settings: UserSettingsPatch round-trip, unknown-key preservation, and "
    "corrupt fail-closed") {
  TempDir dir{"/tmp/pike-settings-patch-XXXXXX"};
  const std::string agent = dir.Path() + "/agent";
  const std::string proj = dir.Path() + "/work";
  std::error_code ec;
  std::filesystem::create_directories(agent, ec);
  std::filesystem::create_directories(proj, ec);
  REQUIRE(TryWriteFileWithParents(
      agent + "/config.json",
      R"({"customExtra":{"keep":true},"tui":{"theme":"dark"}})"));

  pike::config::UserSettingsPatch patch;
  patch.default_provider = "anthropic";
  patch.default_model = "claude-sonnet-4-5";
  patch.default_thinking = "medium";
  patch.model_thinking_levels.emplace("anthropic/claude-sonnet-4-5", "high");
  patch.model_thinking_levels.emplace("xai/grok-3-alias", "low");
  patch.http_idle_timeout_ms = 0;
  patch.quiet_startup = "header";
  patch.double_escape_action = "fork";
  patch.tree_filter_mode = "user_only";
  patch.block_images = true;
  patch.fullscreen_scrollbar = "hidden";
  patch.fullscreen_wheel_scroll_lines = "5";
  patch.enabled_models =
      std::vector<std::string>{"anthropic/claude-sonnet-4-5"};
  REQUIRE(pike::config::UpdateUserSettings(agent, patch).has_value());

  const std::string raw = ReadFileOrEmpty(agent + "/config.json");
  CHECK(raw.find("customExtra") != std::string::npos);
  CHECK(raw.find("\"disabled\"") != std::string::npos);

  const auto loaded = pike::config::LoadSettings(proj, agent, false);
  CHECK(loaded.merged.tui.default_provider ==
        std::optional<std::string>{"anthropic"});
  CHECK(loaded.merged.http_idle_timeout_ms == std::optional<std::uint64_t>{0});
  CHECK(loaded.merged.tui.quiet_startup == "header");
  CHECK(loaded.merged.tui.images.block_images);
  CHECK(loaded.merged.tui.fullscreen_scrollbar == "hidden");
  CHECK(loaded.merged.tui.model_thinking_levels.at(
            "anthropic/claude-sonnet-4-5") == "high");

  pike::config::UserSettingsPatch clear;
  clear.model_thinking_levels.emplace("xai/grok-3-alias", std::nullopt);
  clear.clear_enabled_models = true;
  clear.fullscreen_wheel_scroll_lines = "auto";
  REQUIRE(pike::config::UpdateUserSettings(agent, clear).has_value());
  const auto reloaded = pike::config::LoadSettings(proj, agent, false);
  CHECK_FALSE(
      reloaded.merged.tui.model_thinking_levels.contains("xai/grok-3-alias"));
  CHECK(reloaded.merged.enabled_models.empty());

  // Corrupt JSON fails closed without clobbering disk.
  REQUIRE(TryWriteFileWithParents(agent + "/config.json", "{corrupt\n"));
  pike::config::UserSettingsPatch fail;
  fail.theme = "light";
  const auto st = pike::config::UpdateUserSettings(agent, fail);
  CHECK_FALSE(st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kParseError);
  CHECK(ReadFileOrEmpty(agent + "/config.json") == "{corrupt\n");
}

TEST_CASE(
    "TUI Selectors: /settings, /model, /scoped-models, /thinking, and /mcp") {
  SUBCASE(
      "/settings live search, Theme preview/automatic, and Per-Model "
      "Thinking") {
    TempDir dir{"/tmp/pike-tui-settings-XXXXXX"};
    const std::string agent = dir.Path() + "/agent";
    REQUIRE(
        TryWriteFileWithParents(agent + "/themes/nord.json", kNordThemeJson));
    MockProviderEnvironment env{
        dir.Path(), agent, {.models = std::string{kThreeModels}}};
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";
    TuiTestSession s{opts};
    auto& ctrl = s.controller;
    ctrl.Start();

    TypeText(ctrl, "/settings");
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "scrollbar");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.StatusMessage() == "fullscreen_scrollbar=always");
    PressKey(ctrl, Key::kEscape);  // clears filter
    CHECK(ctrl.Overlays().IsOpen());

    // Theme preview reverts on Esc; Enter persists custom "nord"; automatic
    // dual theme reacts to scheme events.
    PressKey(ctrl, Key::kEnter);  // Theme submenu
    CHECK(ctrl.Overlays().SettingsSubmenu() ==
          SettingsSubmenuKind::kThemeSingle);
    TypeText(ctrl, "light");
    CHECK(ctrl.ActiveTheme().name() == "light");
    PressKey(ctrl, Key::kEscape);
    CHECK(ctrl.ActiveTheme().name() == "dark");

    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "nord");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.StatusMessage() == "theme=nord");

    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "automatic");
    PressKey(ctrl, Key::kEnter);
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "light");
    PressKey(ctrl, Key::kEnter);
    PressKey(ctrl, Key::kDown);
    PressKey(ctrl, Key::kDown);
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.StatusMessage() == "theme=light/nord");
    ctrl.HandleInputEvent({.key = Key::kTerminalColorScheme, .text = "light"});
    CHECK(ctrl.ActiveTheme().name() == "light");
    ctrl.HandleInputEvent({.key = Key::kTerminalColorScheme, .text = "dark"});
    CHECK(ctrl.ActiveTheme().name() == "nord");

    // Per-model thinking set & clear.
    TypeText(ctrl, "per model");
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "claude");
    PressKey(ctrl, Key::kEnter);
    PressKey(ctrl, Key::kDown);
    PressKey(ctrl, Key::kDown);
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.State().thinking_level == "medium");
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "claude");
    PressKey(ctrl, Key::kEnter);
    PressKey(ctrl, Key::kDown);
    PressKey(ctrl, Key::kDown);
    PressKey(ctrl, Key::kEnter);
    CHECK_FALSE(pike::config::LoadSettings(dir.Path(), agent, false)
                    .merged.tui.model_thinking_levels.contains(
                        "anthropic/claude-sonnet-4-5"));
    ctrl.Stop();
  }

  SUBCASE(
      "/model scope/default/Ctrl+S/refresh, /scoped-models actions, and "
      "/thinking Ctrl+S") {
    TempDir dir{"/tmp/pike-tui-sel-XXXXXX"};
    const std::string agent = dir.Path() + "/agent";
    REQUIRE(TryWriteFileWithParents(
        agent + "/config.json",
        R"({"tui":{"default_provider":"xai"},"default_model":"grok-3-alias","enabled_models":["openai/gpt-4o-mini","anthropic/claude-sonnet-4-5"]})"));
    MockProviderEnvironment env{
        dir.Path(), agent, {.models = std::string{kThreeModels}}};
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    TuiTestSession s{opts};
    auto& ctrl = s.controller;
    ctrl.Start();

    TypeText(ctrl, "/model");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.Overlays().ModelScopeIsScoped());
    PressKey(ctrl, Key::kTab);
    CHECK_FALSE(ctrl.Overlays().ModelScopeIsScoped());
    TypeText(ctrl, "def");
    CHECK(ctrl.Overlays()
              .ModelState()
              .all_models[ctrl.Overlays().ModelState().visible_indices[0]]
              .id == "grok-3-alias");
    PressKey(ctrl, Key::kCtrlC, false, true);
    TypeText(ctrl, "gpt");
    PressKey(ctrl, Key::kCtrlS);
    CHECK(ctrl.State().model == "gpt-4o-mini");

    // RefreshModelOverlay preserves highlighted selection across reorder.
    OverlayController ov;
    KeybindingsManager kb;
    RecordingHost host;
    pike::session::ReadModelBase base;
    auto models = s.runtime->AvailableModels();
    ov.OpenModelOverlay({.all_models = models,
                         .current_provider = "anthropic",
                         .current_model_id = "claude-sonnet-4-5",
                         .default_provider = "xai",
                         .default_model_id = "grok-3-alias"});
    ov.HandleKey({.key = Key::kDown}, kb, base, host);
    ov.RefreshModelOverlay({models[2], models[1], models[0]}, {}, "Refreshed",
                           true, "");
    CHECK(ov.ModelState().all_models[ov.SelectorIndex()].id == "grok-3-alias");

    // /scoped-models clear, toggle, reorder, save; /thinking Ctrl+S save.
    TypeText(ctrl, "/scoped-models");
    PressKey(ctrl, Key::kEnter);
    PressKey(ctrl, Key::kCtrlX);
    CHECK(ctrl.Overlays().ScopedModelsEnabledIds()->empty());
    PressKey(ctrl, Key::kEnter);
    PressKey(ctrl, Key::kDown);
    ctrl.HandleInputEvent({.key = Key::kText, .text = " "});
    const std::string a = (*ctrl.Overlays().ScopedModelsEnabledIds())[0];
    const std::string b = (*ctrl.Overlays().ScopedModelsEnabledIds())[1];
    PressKey(ctrl, Key::kUp, false, false, true);
    CHECK((*ctrl.Overlays().ScopedModelsEnabledIds())[0] == b);
    PressKey(ctrl, Key::kDown, false, false, true);
    PressKey(ctrl, Key::kCtrlS);
    CHECK(pike::config::LoadSettings(dir.Path(), agent, false)
              .merged.enabled_models == std::vector<std::string>{a, b});
    PressKey(ctrl, Key::kEscape);

    // Switch back to claude-sonnet-4-5 (supports reasoning levels), then
    // /thinking Ctrl+S save.
    TypeText(ctrl, "/model");
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "claude");
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "/thinking");
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "16k");
    PressKey(ctrl, Key::kCtrlS);
    CHECK(ctrl.State().thinking_level == "high");
    CHECK(pike::config::LoadSettings(dir.Path(), agent, false)
              .merged.default_thinking == std::optional<std::string>{"high"});
    ctrl.Stop();
  }

  SUBCASE("/mcp search/commands and zero ANSI inverse across all overlays") {
    const Theme dark = Theme::Dark(true);
    const KeybindingsManager kb;
    pike::session::ReadModelBase base;
    base.cwd = "/tmp/pike-test";
    std::vector<pike::session::ReadMcpServer> servers;
    const std::array<std::string, 4> states{"connected", "needs-auth", "failed",
                                            "disabled"};
    for (int i = 0; i < 14; ++i) {
      servers.push_back({.name = "srv-" + std::to_string(i),
                         .transport = "stdio",
                         .enabled = (i % 4 != 3),
                         .exposure = "deferred",
                         .state = states[static_cast<std::size_t>(i % 4)],
                         .tool_count = static_cast<std::size_t>(i)});
    }
    OverlayController ov;
    RecordingHost host;
    ov.OpenMcpOverlay(servers);
    CHECK(RenderRaw(ov, base, dark, kb, 90, 20).find("\x1b[7m") ==
          std::string::npos);
    ov.HandleKey({.key = Key::kPageDown}, kb, base, host);
    CHECK(ov.SelectorIndex() == 10);
    ov.HandleKey({.key = Key::kText, .text = "r"}, kb, base, host);
    ov.HandleKey({.key = Key::kText, .text = "e"}, kb, base, host);
    ov.HandleKey({.key = Key::kEnter}, kb, base, host);
    CHECK(host.mcp_cmds.size() == 3);

    // Zero \x1b[7m across settings, model, scoped, thinking, fork, trust,
    // session, completion.
    ov.OpenSettingsOverlay(
        {.items = {{"theme", "Theme", "dark", "desc", true}}});
    CHECK(RenderRaw(ov, base, dark, kb).find("\x1b[7m") == std::string::npos);
    ov.OpenModelOverlay(
        {.all_models = {{.id = "m", .name = "M", .provider = "openai"}}});
    CHECK(RenderRaw(ov, base, dark, kb).find("\x1b[7m") == std::string::npos);
    ov.OpenScopedModelsOverlay(
        {.all_models = {{.id = "m", .name = "M", .provider = "openai"}}});
    CHECK(RenderRaw(ov, base, dark, kb).find("\x1b[7m") == std::string::npos);
    ov.OpenThinkingOverlay({.levels = {pike::ai::ThinkingLevel::kOff,
                                       pike::ai::ThinkingLevel::kHigh},
                            .current_level = "off"});
    CHECK(RenderRaw(ov, base, dark, kb).find("\x1b[7m") == std::string::npos);
    ov.OpenSelector(OverlayKind::kFork,
                    {SelectorItem{.label = "m1", .value = "1"}}, 0);
    CHECK(RenderRaw(ov, base, dark, kb).find("\x1b[7m") == std::string::npos);
    ov.OpenSelector(OverlayKind::kTrust,
                    {SelectorItem{.label = "Trust", .value = "trust"}}, 0);
    CHECK(RenderRaw(ov, base, dark, kb).find("\x1b[7m") == std::string::npos);
    ov.OpenCompletion(
        {.kind = CompletionRequest::Kind::kSlashCommand, .token = "/"},
        {CompletionItem{.label = "/model", .insert = "/model"}});
    std::vector<std::string> dock;
    ov.AppendCompletionDock(dock, dark, 80, 24, 1);
    CHECK(JoinLines(dock).find("\x1b[7m") == std::string::npos);
  }
}
