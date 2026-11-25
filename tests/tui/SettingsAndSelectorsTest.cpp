#include <doctest/doctest.h>

#include "DifferentialRenderer.hpp"
#include "Keybindings.hpp"
#include "OverlayController.hpp"
#include "TerminalHost.hpp"
#include "TerminalInput.hpp"
#include "TextLayout.hpp"
#include "Theme.hpp"
#include "TuiController.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/tui/TuiApp.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace {

using pike::frontend::FrontendRuntime;
using pike::tui::CompletionItem;
using pike::tui::CompletionRequest;
using pike::tui::DifferentialRenderer;
using pike::tui::InputEvent;
using pike::tui::Key;
using pike::tui::KeybindingsManager;
using pike::tui::OverlaySpec;
using pike::tui::ScrollbarMode;
using pike::tui::StripAnsi;
using pike::tui::TerminalCapabilities;
using pike::tui::Theme;
using pike::tui::ThemeToken;
using pike::tui::TuiMode;
using pike::tui::TuiOptions;
using pike::tui::detail::BranchSwitchRequest;
using pike::tui::detail::OverlayController;
using pike::tui::detail::OverlayHost;
using pike::tui::detail::OverlayKind;
using pike::tui::detail::SelectorItem;
using pike::tui::detail::SettingsSubmenuKind;
using pike::tui::detail::TerminalHost;
using pike::tui::detail::TuiController;

class ScopedEnv {
 public:
  ScopedEnv(std::string name, std::optional<std::string> value)
      : name_(std::move(name)) {
    if (const char* prev = std::getenv(name_.c_str()); prev != nullptr) {
      previous_ = prev;
    }
    if (value.has_value()) {
      ::setenv(name_.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }

  ~ScopedEnv() {
    if (previous_.has_value()) {
      ::setenv(name_.c_str(), previous_->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }

 private:
  std::string name_;
  std::optional<std::string> previous_;
};

class TempDir {
 public:
  explicit TempDir(const char* prefix = "/tmp/pike-sel-XXXXXX") {
    std::string tmpl = prefix;
    if (char* created = ::mkdtemp(tmpl.data()); created != nullptr) {
      path_ = created;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  [[nodiscard]] const std::string& Path() const noexcept { return path_; }

 private:
  std::string path_;
};

std::string HelloFixturePath() {
  return std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse";
}

bool WriteFile(const std::string& path, std::string_view content) {
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path{path}.parent_path(),
                                      ec);
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) {
    return false;
  }
  const std::size_t n = std::fwrite(content.data(), 1, content.size(), f);
  std::fclose(f);
  return n == content.size();
}

std::string ReadFile(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) {
    return {};
  }
  std::string out;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
    out.append(buf, n);
  }
  std::fclose(f);
  return out;
}

class FakeTerminalHost final : public TerminalHost {
 public:
  pike::Status CopyToClipboard(std::string_view /*text*/,
                               const TerminalCapabilities& /*caps*/) override {
    return pike::Ok();
  }
  pike::Result<std::string> EditExternally(
      std::string_view /*editor_cmd*/, std::string_view initial_text) override {
    return std::string{initial_text};
  }
  void SetKeepAwake(bool /*active*/) override {}
  void NotifyTurnComplete() override {}
  void SuspendProcess() override {}
  void RequestExit(int code) override { exit_code = code; }

  std::optional<int> exit_code{};
};

class RecordingOverlayHost final : public OverlayHost {
 public:
  std::vector<std::string> selected_models{};
  std::vector<std::pair<std::string, std::string>> default_models{};
  std::vector<pike::ai::ThinkingLevel> selected_thinking{};
  std::vector<pike::ai::ThinkingLevel> saved_default_thinking{};
  std::vector<std::string> cycled_settings{};
  std::vector<std::string> previewed_themes{};
  std::vector<std::string> applied_themes{};
  std::vector<std::string> mcp_subcommands{};
  int render_requests{0};

  void OnSelectModel(const std::string& model) override {
    selected_models.push_back(model);
  }
  void OnSelectDefaultModel(const std::string& provider,
                            const std::string& model_id) override {
    default_models.emplace_back(provider, model_id);
  }
  void OnSelectThinking(pike::ai::ThinkingLevel level) override {
    selected_thinking.push_back(level);
  }
  void OnSaveDefaultThinking(pike::ai::ThinkingLevel level) override {
    saved_default_thinking.push_back(level);
  }
  void OnApplyScopedModels(
      const std::optional<std::vector<std::string>>& /*enabled*/,
      bool /*persist*/) override {}
  void OnCycleSetting(const std::string& key) override {
    cycled_settings.push_back(key);
  }
  void OnPreviewTheme(const std::string& theme_selector) override {
    previewed_themes.push_back(theme_selector);
  }
  void OnApplyTheme(const std::string& theme_selector) override {
    applied_themes.push_back(theme_selector);
  }
  void OnSetModelThinkingLevel(
      const std::string& /*provider*/, const std::string& /*model_id*/,
      const std::optional<pike::ai::ThinkingLevel>& /*level*/) override {}
  void OnSwitchBranch(const BranchSwitchRequest& /*request*/) override {}
  void OnSetEntryLabel(const std::string& /*target_id*/,
                       const std::optional<std::string>& /*label*/) override {}
  void OnCopyTreeNode(const std::string& /*text*/) override {}
  void OnForkSession(const std::string& /*entry_id*/) override {}
  void OnSetProjectTrust(const std::string& /*action*/) override {}
  void OnMcpSubcommand(const std::string& argument) override {
    mcp_subcommands.push_back(argument);
  }
  void OnSessionSelected(const std::string& /*value*/) override {}
  void OnToggleSessionScope(bool /*all_dirs*/) override {}
  void OnRenameSession(const std::string& /*path*/,
                       const std::string& /*new_name*/,
                       bool /*all_dirs*/) override {}
  void OnDeleteSession(const std::string& /*path*/,
                       bool /*all_dirs*/) override {}
  void OnAcceptCompletion(const CompletionRequest& /*req*/,
                          const CompletionItem& /*item*/,
                          bool /*submit*/) override {}
  void OnRefreshCompletion(bool /*allow_exact*/) override {}
  void OnStatusMessage(std::string /*message*/) override {}
  void OnRequestRender() override { ++render_requests; }
};

void TypeText(TuiController& ctrl, std::string_view text) {
  for (const char c : text) {
    ctrl.HandleInputEvent(
        InputEvent{.key = Key::kText, .text = std::string(1, c)});
  }
}

void PressKey(TuiController& ctrl, Key key, bool shift_mod = false,
              bool ctrl_mod = false, bool alt_mod = false) {
  ctrl.HandleInputEvent(InputEvent{
      .key = key, .shift = shift_mod, .ctrl = ctrl_mod, .alt = alt_mod});
}

void SendTextEvent(OverlayController& overlays,
                   const KeybindingsManager& keybindings,
                   const pike::session::ReadModelBase& base, OverlayHost& host,
                   std::string_view text) {
  for (const char c : text) {
    overlays.HandleKey(InputEvent{.key = Key::kText, .text = std::string(1, c)},
                       keybindings, base, host);
  }
}

std::string JoinLines(const std::vector<std::string>& lines) {
  std::string out;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) out += '\n';
    out += lines[i];
  }
  return out;
}

std::string RenderOverlayRaw(OverlayController& overlays,
                             const pike::session::ReadModelBase& base,
                             const Theme& theme, const KeybindingsManager& kb,
                             int width = 90, int height = 24) {
  const std::optional<OverlaySpec> spec =
      overlays.BuildModalOverlay(base, theme, width, height, &kb);
  if (!spec.has_value()) {
    return {};
  }
  return JoinLines(spec->lines);
}

constexpr const char* kThreeModelCatalogJson = R"([
  {"id":"claude-sonnet-4-5","name":"Claude Sonnet 4.5","provider":"anthropic","context_window":200000,"max_output_tokens":16384,"reasoning_levels":["low","medium","high"],"input_modalities":["text","image"]},
  {"id":"gpt-4o-mini","name":"GPT-4o mini","provider":"openai","context_window":128000,"max_output_tokens":16384,"input_modalities":["text"]},
  {"id":"grok-3-alias","name":"Grok 3 Reasoning Beta","provider":"xai","context_window":131072,"max_output_tokens":8192,"reasoning_levels":["minimal","low","high"],"input_modalities":["text"]}
])";

constexpr const char* kCustomNordThemeJson = R"({
  "name": "nord",
  "vars": {"bg": "#2e3440", "fg": "#eceff4", "frost": "#88c0d0", "green": "#a3be8c", "yellow": "#ebcb8b", "red": "#bf616a", "sel": "#434c5e"},
  "colors": {
    "accent": "frost",
    "border": "#4c566a",
    "border_accent": "frost",
    "border_muted": "#3b4252",
    "success": "green",
    "error": "red",
    "warning": "yellow",
    "muted": "#d8dee9",
    "dim": "#81a1c1",
    "text": "fg",
    "thinking_text": "#81a1c1",
    "selected_bg": "sel",
    "user_message_bg": "#3b4252",
    "user_message_text": "fg",
    "custom_message_bg": "#3b4252",
    "custom_message_text": "fg",
    "custom_message_label": "frost",
    "tool_pending_bg": "#3b4252",
    "tool_success_bg": "#3b4252",
    "tool_error_bg": "#3b4252",
    "tool_title": "fg",
    "tool_output": "#d8dee9",
    "md_heading": "frost",
    "md_link": "frost",
    "md_link_url": "#81a1c1",
    "md_code": "green",
    "md_code_block": "fg",
    "md_code_block_border": "#4c566a",
    "md_quote": "#d8dee9",
    "md_quote_border": "#4c566a",
    "md_hr": "#4c566a",
    "md_list_bullet": "frost",
    "tool_diff_added": "green",
    "tool_diff_removed": "red",
    "tool_diff_context": "#d8dee9",
    "syntax_comment": "#616e88",
    "syntax_keyword": "#81a1c1",
    "syntax_function": "frost",
    "syntax_variable": "fg",
    "syntax_string": "green",
    "syntax_number": "#b48ead",
    "syntax_type": "yellow",
    "syntax_operator": "#81a1c1",
    "syntax_punctuation": "#eceff4",
    "thinking_off": "#4c566a",
    "thinking_minimal": "#81a1c1",
    "thinking_low": "frost",
    "thinking_medium": "green",
    "thinking_high": "yellow",
    "thinking_xhigh": "#b48ead",
    "bash_mode": "yellow"
  }
})";

}  // namespace

TEST_CASE(
    "Settings: UserSettingsPatch persists all user settings fields and "
    "preserves unknown keys") {
  TempDir dir{"/tmp/pike-settings-patch-XXXXXX"};
  REQUIRE(!dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  const std::string project_dir = dir.Path() + "/work";
  std::error_code fs_ec;
  std::filesystem::create_directories(agent_dir, fs_ec);
  std::filesystem::create_directories(project_dir, fs_ec);
  REQUIRE_FALSE(fs_ec);

  REQUIRE(
      WriteFile(agent_dir + "/config.json",
                R"({"customUserExtra":{"keep":true},"tui":{"theme":"dark"}})"));

  pike::config::UserSettingsPatch patch;
  patch.default_provider = "anthropic";
  patch.default_model = "claude-sonnet-4-5";
  patch.default_thinking = "medium";
  patch.model_thinking_levels.emplace("anthropic/claude-sonnet-4-5", "high");
  patch.model_thinking_levels.emplace("xai/grok-3-alias", "low");
  patch.http_idle_timeout_ms = 0;  // serialized as "disabled"
  patch.show_cache_miss_notices = true;
  patch.quiet_startup = "header";
  patch.default_project_trust = pike::config::DefaultProjectTrust::kAlways;
  patch.double_escape_action = "fork";
  patch.tree_filter_mode = "user_only";
  patch.enable_skill_commands = false;
  patch.image_width_cells = 120;
  patch.auto_resize_images = false;
  patch.block_images = true;
  patch.editor_padding_x = 2;
  patch.output_pad = 0;
  patch.autocomplete_max_visible = 15;
  patch.show_terminal_progress = true;
  patch.markdown_mermaid = "final";
  patch.fullscreen_scrollbar = "hidden";
  patch.fullscreen_wheel_scroll_lines = "5";
  patch.enabled_models =
      std::vector<std::string>{"anthropic/claude-sonnet-4-5"};

  REQUIRE(pike::config::UpdateUserSettings(agent_dir, patch).has_value());

  const std::string raw = ReadFile(agent_dir + "/config.json");
  CHECK(raw.find("customUserExtra") != std::string::npos);
  CHECK(raw.find("\"disabled\"") != std::string::npos);
  CHECK(raw.find("\"header\"") != std::string::npos);

  const pike::config::LoadedSettings loaded =
      pike::config::LoadSettings(project_dir, agent_dir, false);
  CHECK(loaded.merged.tui.default_provider ==
        std::optional<std::string>{"anthropic"});
  CHECK(loaded.merged.default_model ==
        std::optional<std::string>{"claude-sonnet-4-5"});
  CHECK(loaded.merged.default_thinking == std::optional<std::string>{"medium"});
  const auto ov1 = loaded.merged.tui.model_thinking_levels.find(
      "anthropic/claude-sonnet-4-5");
  REQUIRE(ov1 != loaded.merged.tui.model_thinking_levels.end());
  CHECK(ov1->second == "high");
  const auto ov2 =
      loaded.merged.tui.model_thinking_levels.find("xai/grok-3-alias");
  REQUIRE(ov2 != loaded.merged.tui.model_thinking_levels.end());
  CHECK(ov2->second == "low");
  CHECK(loaded.merged.http_idle_timeout_ms == std::optional<std::uint64_t>{0});
  CHECK(loaded.merged.tui.show_cache_miss_notices);
  CHECK(loaded.merged.tui.quiet_startup == "header");
  CHECK(loaded.merged.default_project_trust ==
        pike::config::DefaultProjectTrust::kAlways);
  CHECK(loaded.merged.tui.double_escape_action == "fork");
  CHECK(loaded.merged.tui.tree_filter_mode == "user_only");
  CHECK_FALSE(loaded.merged.tui.enable_skill_commands);
  CHECK(loaded.merged.tui.terminal.image_width_cells == 120);
  CHECK_FALSE(loaded.merged.tui.images.auto_resize);
  CHECK(loaded.merged.tui.images.block_images);
  CHECK(loaded.merged.tui.editor_padding_x == 2);
  CHECK(loaded.merged.tui.output_pad == 0);
  CHECK(loaded.merged.tui.autocomplete_max_visible == 15);
  CHECK(loaded.merged.tui.terminal.show_terminal_progress);
  CHECK(loaded.merged.tui.markdown.mermaid == "final");
  CHECK(loaded.merged.tui.fullscreen_scrollbar == "hidden");
  CHECK(loaded.merged.tui.fullscreen_wheel_scroll_lines == "5");
  CHECK(loaded.merged.enabled_models ==
        std::vector<std::string>{"anthropic/claude-sonnet-4-5"});

  // Clear one per-model override, clear enabled_models, switch
  // quiet_startup=true.
  pike::config::UserSettingsPatch patch2;
  patch2.model_thinking_levels.emplace("xai/grok-3-alias", std::nullopt);
  patch2.clear_enabled_models = true;
  patch2.quiet_startup = "true";
  patch2.fullscreen_wheel_scroll_lines = "auto";
  REQUIRE(pike::config::UpdateUserSettings(agent_dir, patch2).has_value());

  const pike::config::LoadedSettings reloaded =
      pike::config::LoadSettings(project_dir, agent_dir, false);
  CHECK(reloaded.merged.tui.model_thinking_levels.contains(
      "anthropic/claude-sonnet-4-5"));
  CHECK_FALSE(
      reloaded.merged.tui.model_thinking_levels.contains("xai/grok-3-alias"));
  CHECK(reloaded.merged.enabled_models.empty());
  CHECK(reloaded.merged.tui.quiet_startup == "true");
  CHECK(reloaded.merged.tui.fullscreen_wheel_scroll_lines == "auto");

  // Corrupt existing config.json must fail closed and leave file intact.
  const std::string corrupt = "{not-valid-json\n";
  REQUIRE(WriteFile(agent_dir + "/config.json", corrupt));
  pike::config::UserSettingsPatch fail_patch;
  fail_patch.theme = "light";
  const auto fail_st = pike::config::UpdateUserSettings(agent_dir, fail_patch);
  CHECK_FALSE(fail_st.has_value());
  CHECK(fail_st.error().code == pike::ErrorCode::kParseError);
  CHECK(ReadFile(agent_dir + "/config.json") == corrupt);
}

TEST_CASE(
    "TUI Selectors: /settings live search, side-effects, Theme & Per-Model "
    "Thinking submenus") {
  TempDir dir{"/tmp/pike-tui-settings-XXXXXX"};
  REQUIRE(!dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  REQUIRE(WriteFile(agent_dir + "/themes/nord.json", kCustomNordThemeJson));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::string{kThreeModelCatalogJson}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent_dir};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";
  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());

  std::vector<std::string> chunks;
  DifferentialRenderer renderer(
      -1, TuiMode::kFullscreen,
      [&chunks](std::string_view chunk) { chunks.emplace_back(chunk); });
  renderer.SetSize(100, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  // Open /settings -> filter "scrollbar" -> Esc clears filter before closing.
  TypeText(ctrl, "/settings");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kSettings);
  TypeText(ctrl, "scrollbar");
  CHECK(ctrl.Overlays().Filter() == "scrollbar");

  const KeybindingsManager kb;
  const std::string raw_filtered = StripAnsi(
      RenderOverlayRaw(ctrl.Overlays(), ctrl.State(), Theme::Dark(true), kb));
  CHECK(raw_filtered.find("Fullscreen scrollbar") != std::string::npos);
  CHECK(raw_filtered.find("Scrollbar behavior") != std::string::npos);

  // Cycle scrollbar: auto -> always -> hidden
  // (ParseScrollbarMode("hidden")==kNever).
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.StatusMessage() == "fullscreen_scrollbar=always");
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.StatusMessage() == "fullscreen_scrollbar=hidden");
  CHECK(pike::tui::detail::ParseScrollbarMode("hidden") ==
        ScrollbarMode::kNever);
  CHECK(ctrl.State().resources.settings.tui.fullscreen_scrollbar == "hidden");

  PressKey(ctrl, Key::kEscape);
  CHECK(ctrl.Overlays().IsOpen());
  CHECK(ctrl.Overlays().Filter().empty());
  PressKey(ctrl, Key::kEscape);
  CHECK_FALSE(ctrl.Overlays().IsOpen());

  // Cycle autocomplete_max_visible -> runtime + persisted update.
  TypeText(ctrl, "/settings");
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, "autocomplete");
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.StatusMessage() == "autocomplete_max_visible=7");
  CHECK(ctrl.Overlays().AutocompleteMaxVisible() == 7);
  PressKey(ctrl, Key::kEscape);
  PressKey(ctrl, Key::kEscape);

  // Live Theme submenu: preview without persisting, Esc reverts, Enter
  // persists.
  TypeText(ctrl, "/settings");
  PressKey(ctrl, Key::kEnter);
  PressKey(ctrl, Key::kEnter);  // index 0 is Theme
  CHECK(ctrl.Overlays().SettingsSubmenu() == SettingsSubmenuKind::kThemeSingle);

  TypeText(ctrl, "light");
  // Wait for preview side effect without persisting to config.json yet.
  CHECK(ctrl.ActiveTheme().name() == "light");
  CHECK(ReadFile(agent_dir + "/config.json").find("\"light\"") ==
        std::string::npos);
  PressKey(ctrl, Key::kEscape);  // Esc reverts theme to "dark"
  CHECK_FALSE(ctrl.Overlays().IsSettingsSubmenuOpen());
  CHECK(ctrl.ActiveTheme().name() == "dark");

  // Pick custom theme "nord" and persist it.
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, "nord");
  CHECK(ctrl.ActiveTheme().name() == "nord");
  PressKey(ctrl, Key::kEnter);
  CHECK_FALSE(ctrl.Overlays().IsSettingsSubmenuOpen());
  CHECK(ctrl.StatusMessage() == "theme=nord");
  CHECK(ReadFile(agent_dir + "/config.json").find("\"nord\"") !=
        std::string::npos);

  // Automatic theme mode: configure Light="light", Dark="nord", Apply.
  PressKey(ctrl, Key::kEnter);  // re-enter Theme
  PressKey(
      ctrl,
      Key::kDown);  // Move to "automatic" if at index 1; or reset filter first
  PressKey(ctrl, Key::kEscape);
  // Enter Theme from dark? Re-open on nord -> select "automatic" by filtering
  // "auto".
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, "automatic");
  PressKey(ctrl, Key::kEnter);  // -> kThemeAutomatic
  CHECK(ctrl.Overlays().SettingsSubmenu() ==
        SettingsSubmenuKind::kThemeAutomatic);
  PressKey(ctrl, Key::kEnter);  // Light theme picker
  CHECK(ctrl.Overlays().SettingsSubmenu() ==
        SettingsSubmenuKind::kThemeAutoLightPick);
  TypeText(ctrl, "light");
  PressKey(ctrl, Key::kEnter);  // confirms light_theme = "light"
  CHECK(ctrl.Overlays().SettingsSubmenu() ==
        SettingsSubmenuKind::kThemeAutomatic);
  PressKey(ctrl, Key::kDown);  // Dark theme
  PressKey(ctrl, Key::kDown);  // Apply
  PressKey(ctrl, Key::kEnter);
  CHECK_FALSE(ctrl.Overlays().IsSettingsSubmenuOpen());
  CHECK(ctrl.StatusMessage() == "theme=light/nord");

  // Terminal color scheme events dynamically switch dual theme light/nord.
  ctrl.HandleInputEvent(
      InputEvent{.key = Key::kTerminalColorScheme, .text = "light"});
  CHECK(ctrl.ActiveTheme().name() == "light");
  ctrl.HandleInputEvent(
      InputEvent{.key = Key::kTerminalColorScheme, .text = "dark"});
  CHECK(ctrl.ActiveTheme().name() == "nord");

  // Per-Model Thinking 2-step submenu: set & clear override for
  // claude-sonnet-4-5.
  TypeText(ctrl, "per model");
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.Overlays().SettingsSubmenu() ==
        SettingsSubmenuKind::kModelThinkingModel);
  TypeText(ctrl, "claude");
  PressKey(ctrl, Key::kEnter);  // -> kModelThinkingLevel
  CHECK(ctrl.Overlays().SettingsSubmenu() ==
        SettingsSubmenuKind::kModelThinkingLevel);
  PressKey(ctrl, Key::kDown);  // low
  PressKey(ctrl, Key::kDown);  // medium (levels: off, low, medium, high)
  PressKey(ctrl, Key::kEnter);
  CHECK_FALSE(ctrl.Overlays().IsSettingsSubmenuOpen());
  CHECK(ctrl.State().thinking_level == "medium");
  const auto after_set =
      pike::config::LoadSettings(dir.Path(), agent_dir, false);
  const auto ov_it = after_set.merged.tui.model_thinking_levels.find(
      "anthropic/claude-sonnet-4-5");
  REQUIRE(ov_it != after_set.merged.tui.model_thinking_levels.end());
  CHECK(ov_it->second == "medium");

  // Clear override (medium at index 2 -> Down -> high(3) -> Down -> clear(4)).
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, "claude");
  PressKey(ctrl, Key::kEnter);
  PressKey(ctrl, Key::kDown);
  PressKey(ctrl, Key::kDown);  // "(clear override)"
  PressKey(ctrl, Key::kEnter);
  const auto after_clear =
      pike::config::LoadSettings(dir.Path(), agent_dir, false);
  CHECK_FALSE(after_clear.merged.tui.model_thinking_levels.contains(
      "anthropic/claude-sonnet-4-5"));
}

TEST_CASE(
    "TUI Selectors: /model Tab scope, sort, default priority, Ctrl+S save, and "
    "async refresh preservation") {
  TempDir dir{"/tmp/pike-tui-model-XXXXXX"};
  REQUIRE(!dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  REQUIRE(WriteFile(
      agent_dir + "/config.json",
      R"({"tui":{"default_provider":"xai"},"default_model":"grok-3-alias","enabled_models":["openai/gpt-4o-mini","anthropic/claude-sonnet-4-5"]})"));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::string{kThreeModelCatalogJson}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent_dir};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());

  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [](std::string_view) {});
  renderer.SetSize(100, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  // Open /model: scoped models exist so initial scope is scoped.
  TypeText(ctrl, "/model");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kModel);
  CHECK(ctrl.Overlays().ModelScopeIsScoped());

  const KeybindingsManager kb;
  const std::string scoped_text = StripAnsi(
      RenderOverlayRaw(ctrl.Overlays(), ctrl.State(), Theme::Dark(true), kb));
  CHECK(scoped_text.find("Scope: all | scoped") != std::string::npos);
  CHECK(scoped_text.find("tab scope (all/scoped)") != std::string::npos);

  // Tab switches to all -> default model grok-3-alias appears, distinct name
  // shown.
  PressKey(ctrl, Key::kTab);
  CHECK_FALSE(ctrl.Overlays().ModelScopeIsScoped());
  const std::string all_text = StripAnsi(
      RenderOverlayRaw(ctrl.Overlays(), ctrl.State(), Theme::Dark(true), kb));
  CHECK(all_text.find("grok-3-alias (Grok 3 Reasoning Beta) [xai]") !=
        std::string::npos);
  CHECK(all_text.find("default") != std::string::npos);
  CHECK(all_text.find("Model Name:") != std::string::npos);

  // Typing "def" surfaces default model (grok-3-alias) first!
  TypeText(ctrl, "def");
  REQUIRE(!ctrl.Overlays().ModelState().visible_indices.empty());
  const std::size_t top_idx = ctrl.Overlays().ModelState().visible_indices[0];
  CHECK(ctrl.Overlays().ModelState().all_models[top_idx].id == "grok-3-alias");

  // Ctrl+C clears search first, then second Ctrl+C closes? Wait test filter
  // clear then pick gpt.
  PressKey(ctrl, Key::kCtrlC, false, true);
  CHECK(ctrl.Overlays().IsOpen());
  CHECK(ctrl.Overlays().Filter().empty());

  // Filter gpt-4o-mini and Ctrl+S (save default).
  TypeText(ctrl, "gpt");
  PressKey(ctrl, Key::kCtrlS);
  CHECK_FALSE(ctrl.Overlays().IsOpen());
  CHECK(ctrl.State().model == "gpt-4o-mini");
  const auto saved = pike::config::LoadSettings(dir.Path(), agent_dir, false);
  CHECK(saved.merged.tui.default_provider ==
        std::optional<std::string>{"openai"});
  CHECK(saved.merged.default_model ==
        std::optional<std::string>{"gpt-4o-mini"});

  // Unit test RefreshModelOverlay preserves highlighted selection across
  // reorder.
  OverlayController overlays;
  std::vector<pike::ai::ModelInfo> models = (*runtime)->AvailableModels();
  pike::tui::detail::ModelOverlayState st;
  st.all_models = models;
  st.current_provider = "anthropic";
  st.current_model_id = "claude-sonnet-4-5";
  st.default_provider = "xai";
  st.default_model_id = "grok-3-alias";
  overlays.OpenModelOverlay(std::move(st));
  // Sorted: [0]=claude-sonnet-4-5, [1]=grok-3-alias, [2]=gpt-4o-mini
  REQUIRE(overlays.ModelState().all_models.size() == 3);
  RecordingOverlayHost rec;
  pike::session::ReadModelBase base;
  overlays.HandleKey(InputEvent{.key = Key::kDown}, kb, base, rec);
  CHECK(overlays.SelectorIndex() == 1);  // grok-3-alias
  std::vector<pike::ai::ModelInfo> rotated{models[2], models[1], models[0]};
  overlays.RefreshModelOverlay(std::move(rotated), {}, "Refreshed", true, "");
  CHECK(overlays.SelectorIndex() == 1);
  CHECK(overlays.ModelState().all_models[overlays.SelectorIndex()].id ==
        "grok-3-alias");
}

TEST_CASE(
    "TUI Selectors: /scoped-models ordered list, all 6 actions, search + "
    "Ctrl+C, and /thinking Ctrl+S") {
  TempDir dir{"/tmp/pike-tui-scoped-XXXXXX"};
  REQUIRE(!dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  std::error_code dir_ec;
  std::filesystem::create_directories(agent_dir, dir_ec);
  REQUIRE_FALSE(dir_ec);

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::string{kThreeModelCatalogJson}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent_dir};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());

  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [](std::string_view) {});
  renderer.SetSize(100, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  const KeybindingsManager kb;
  // Open /scoped-models: initially all enabled.
  TypeText(ctrl, "/scoped-models");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kScopedModels);
  CHECK_FALSE(ctrl.Overlays().ScopedModelsEnabledIds().has_value());

  // Filter + Ctrl+C clears search; Ctrl+C again closes.
  TypeText(ctrl, "grok");
  CHECK(ctrl.Overlays().ScopedModelRows().size() == 1);
  PressKey(ctrl, Key::kCtrlC, false, true);
  CHECK(ctrl.Overlays().IsOpen());
  CHECK(ctrl.Overlays().Filter().empty());
  PressKey(ctrl, Key::kCtrlC, false, true);
  CHECK_FALSE(ctrl.Overlays().IsOpen());

  // Re-open /scoped-models and exercise clearAll, toggle (Enter & Space),
  // toggleProvider (Ctrl+P), Alt+Down/Up reorder, enableAll (Ctrl+A), Ctrl+S
  // save.
  TypeText(ctrl, "/scoped-models");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kScopedModels);

  // Ctrl+X clears all -> 0 enabled, dirty!
  PressKey(ctrl, Key::kCtrlX);
  CHECK(ctrl.Overlays().ScopedModelsDirty());
  REQUIRE(ctrl.Overlays().ScopedModelsEnabledIds().has_value());
  CHECK(ctrl.Overlays().ScopedModelsEnabledIds()->empty());

  const std::string dirty_rendered = StripAnsi(
      RenderOverlayRaw(ctrl.Overlays(), ctrl.State(), Theme::Dark(true), kb));
  CHECK(dirty_rendered.find("(unsaved)") != std::string::npos);

  // Toggle row 0 with Enter, row 1 with Space.
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.Overlays().ScopedModelsEnabledIds()->size() == 1);
  PressKey(ctrl, Key::kDown);
  ctrl.HandleInputEvent(InputEvent{.key = Key::kText, .text = " "});
  REQUIRE(ctrl.Overlays().ScopedModelsEnabledIds()->size() == 2);
  const std::string first_id = (*ctrl.Overlays().ScopedModelsEnabledIds())[0];
  const std::string second_id = (*ctrl.Overlays().ScopedModelsEnabledIds())[1];

  // Reorder: move row 1 (second_id) Alt+Up -> becomes row 0!
  PressKey(ctrl, Key::kUp, false, false, true);
  REQUIRE(ctrl.Overlays().ScopedModelsEnabledIds()->size() == 2);
  CHECK((*ctrl.Overlays().ScopedModelsEnabledIds())[0] == second_id);
  CHECK((*ctrl.Overlays().ScopedModelsEnabledIds())[1] == first_id);

  // Alt+Down moves it back.
  PressKey(ctrl, Key::kDown, false, false, true);
  CHECK((*ctrl.Overlays().ScopedModelsEnabledIds())[0] == first_id);

  // Ctrl+P toggles all models sharing highlighted provider ("toggleProvider").
  const std::size_t before_prov_toggle =
      ctrl.Overlays().ScopedModelsEnabledIds()->size();
  PressKey(ctrl, Key::kCtrlP);
  CHECK(ctrl.Overlays().ScopedModelsEnabledIds()->size() != before_prov_toggle);
  // Toggle provider back.
  PressKey(ctrl, Key::kCtrlP);
  CHECK(ctrl.Overlays().ScopedModelsEnabledIds()->size() == before_prov_toggle);

  // Ctrl+S saves ordered enabledModels and clears (unsaved).
  PressKey(ctrl, Key::kCtrlS);
  CHECK_FALSE(ctrl.Overlays().ScopedModelsDirty());
  const auto saved = pike::config::LoadSettings(dir.Path(), agent_dir, false);
  CHECK(saved.merged.enabled_models ==
        std::vector<std::string>{first_id, second_id});

  // Toggling the final remaining model (row 2, from row 1) normalizes to
  // std::nullopt.
  PressKey(ctrl, Key::kDown);
  PressKey(ctrl, Key::kEnter);
  CHECK_FALSE(ctrl.Overlays().ScopedModelsEnabledIds().has_value());
  PressKey(ctrl, Key::kCtrlS);
  const auto after_all =
      pike::config::LoadSettings(dir.Path(), agent_dir, false);
  CHECK(after_all.merged.enabled_models.empty());
  PressKey(ctrl, Key::kEscape);

  // /thinking: verify descriptions, search, default badge, and Ctrl+S save.
  TypeText(ctrl, "/thinking");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kThinking);
  const std::string thinking_text = StripAnsi(
      RenderOverlayRaw(ctrl.Overlays(), ctrl.State(), Theme::Dark(true), kb));
  CHECK(thinking_text.find("cycles thinking levels in-session") !=
        std::string::npos);
  CHECK(thinking_text.find("Moderate reasoning (~8k tokens)") !=
        std::string::npos);

  TypeText(ctrl, "16k");
  REQUIRE(ctrl.Overlays().ThinkingState().visible_indices.size() == 1);
  PressKey(ctrl, Key::kCtrlS);
  CHECK_FALSE(ctrl.Overlays().IsOpen());
  CHECK(ctrl.State().thinking_level == "high");
  const auto saved_th =
      pike::config::LoadSettings(dir.Path(), agent_dir, false);
  CHECK(saved_th.merged.default_thinking == std::optional<std::string>{"high"});
}

TEST_CASE(
    "TUI Selectors: /mcp polish and ZERO ANSI inverse in all "
    "overlay/completion "
    "selected rows") {
  const Theme dark = Theme::Dark(/*true_color=*/true);
  const KeybindingsManager kb;
  pike::session::ReadModelBase base;
  base.cwd = "/tmp/pike-test";
  base.thinking_level = "medium";

  std::vector<pike::session::ReadMcpServer> servers;
  const std::array<std::string, 4> states = {"connected", "needs-auth",
                                             "failed", "disabled"};
  for (int i = 0; i < 14; ++i) {
    servers.push_back(pike::session::ReadMcpServer{
        .name = "srv-" + std::to_string(i),
        .transport = "stdio",
        .enabled = (i % 4 != 3),
        .exposure = "deferred",
        .state = states[static_cast<std::size_t>(i % 4)],
        .tool_count = static_cast<std::size_t>(i),
    });
  }

  OverlayController overlays;
  RecordingOverlayHost host;
  overlays.OpenMcpOverlay(servers);

  const std::string mcp_raw =
      RenderOverlayRaw(overlays, base, dark, kb, 90, 20);
  CHECK(mcp_raw.find("\x1b[7m") == std::string::npos);
  CHECK(mcp_raw.find(dark.FgSgr(ThemeToken::kSuccess)) != std::string::npos);
  CHECK(mcp_raw.find(dark.FgSgr(ThemeToken::kWarning)) != std::string::npos);
  CHECK(mcp_raw.find(dark.FgSgr(ThemeToken::kError)) != std::string::npos);
  CHECK(StripAnsi(mcp_raw).find("(1/14)") != std::string::npos);

  // PageDown moves cursor cleanly, / enters search, Enter/r/e emit commands.
  overlays.HandleKey(InputEvent{.key = Key::kPageDown}, kb, base, host);
  CHECK(overlays.SelectorIndex() == 10);
  overlays.HandleKey(InputEvent{.key = Key::kText, .text = "/"}, kb, base,
                     host);
  CHECK(overlays.McpSearchActive());
  SendTextEvent(overlays, kb, base, host, "srv-1");
  CHECK(!overlays.McpState().visible_indices.empty());
  overlays.HandleKey(InputEvent{.key = Key::kEscape}, kb, base, host);
  overlays.HandleKey(InputEvent{.key = Key::kEscape}, kb, base, host);
  CHECK_FALSE(overlays.McpSearchActive());
  overlays.HandleKey(InputEvent{.key = Key::kText, .text = "r"}, kb, base,
                     host);
  overlays.HandleKey(InputEvent{.key = Key::kText, .text = "e"}, kb, base,
                     host);
  overlays.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, host);
  CHECK(host.mcp_subcommands.size() == 3);
  CHECK(host.mcp_subcommands[0].starts_with("reconnect "));
  CHECK(host.mcp_subcommands[1].starts_with("exposure "));
  CHECK((host.mcp_subcommands[2].starts_with("disable ") ||
         host.mcp_subcommands[2].starts_with("enable ")));

  // Check zero \x1b[7m across /settings, /model, /scoped-models, /thinking,
  // /fork, /trust, /resume (+ new session), and completion dock.
  overlays.OpenSettingsOverlay(pike::tui::detail::SettingsOverlayState{
      .items = {{"theme", "Theme", "dark", "Color theme for interface", true}},
  });
  const std::string settings_raw = RenderOverlayRaw(overlays, base, dark, kb);
  CHECK(settings_raw.find("\x1b[7m") == std::string::npos);
  CHECK(settings_raw.find(dark.BgSgr(ThemeToken::kSelectedBg)) !=
        std::string::npos);

  overlays.OpenModelOverlay(pike::tui::detail::ModelOverlayState{
      .all_models = {pike::ai::ModelInfo{
          .id = "gpt-4o-mini", .name = "GPT-4o mini", .provider = "openai"}},
  });
  CHECK(RenderOverlayRaw(overlays, base, dark, kb).find("\x1b[7m") ==
        std::string::npos);

  overlays.OpenScopedModelsOverlay(pike::tui::detail::ScopedModelsOverlayState{
      .all_models = {pike::ai::ModelInfo{
          .id = "gpt-4o-mini", .name = "GPT-4o mini", .provider = "openai"}},
  });
  CHECK(RenderOverlayRaw(overlays, base, dark, kb).find("\x1b[7m") ==
        std::string::npos);

  overlays.OpenThinkingOverlay(pike::tui::detail::ThinkingOverlayState{
      .levels = {pike::ai::ThinkingLevel::kOff, pike::ai::ThinkingLevel::kHigh},
      .current_level = "off",
  });
  CHECK(RenderOverlayRaw(overlays, base, dark, kb).find("\x1b[7m") ==
        std::string::npos);

  overlays.OpenSelector(OverlayKind::kFork,
                        {SelectorItem{.label = "msg 1", .value = "id-1"},
                         SelectorItem{.label = "msg 2", .value = "id-2"}},
                        0);
  const std::string fork_raw = RenderOverlayRaw(overlays, base, dark, kb);
  CHECK(fork_raw.find("\x1b[7m") == std::string::npos);
  CHECK(fork_raw.find(dark.BgSgr(ThemeToken::kSelectedBg)) !=
        std::string::npos);

  overlays.OpenSelector(
      OverlayKind::kTrust,
      {SelectorItem{.label = "Trust (save to trust.json)", .value = "trust"}},
      0);
  CHECK(RenderOverlayRaw(overlays, base, dark, kb).find("\x1b[7m") ==
        std::string::npos);

  // Height-constrained /trust overlay stays <= max_h even when (N/M) renders.
  std::vector<SelectorItem> many_trust;
  for (int i = 0; i < 8; ++i) {
    many_trust.push_back(
        SelectorItem{.label = "Opt " + std::to_string(i), .value = "trust"});
  }
  overlays.OpenSelector(OverlayKind::kTrust, many_trust, 0);
  const std::optional<OverlaySpec> trust_spec =
      overlays.BuildModalOverlay(base, dark, 90, 14, &kb);
  REQUIRE(trust_spec.has_value());
  CHECK(static_cast<int>(trust_spec->lines.size()) <= trust_spec->max_height);

  // Session rows retain selectedBg across inner resets with zero \x1b[7m.
  overlays.OpenSessionOverlay({pike::session::SessionSummary{
                                  .session_id = "s1",
                                  .path = "/tmp/s1.jsonl",
                                  .cwd = "/tmp/pike-test",
                                  .message_count = 3,
                                  .name = "Named Session",
                                  .first_message = "hello",
                              }},
                              false);
  const std::string sess_raw = RenderOverlayRaw(overlays, base, dark, kb);
  CHECK(sess_raw.find("\x1b[7m") == std::string::npos);
  CHECK(sess_raw.find("› ") != std::string::npos);
  CHECK(sess_raw.find(dark.BgSgr(ThemeToken::kSelectedBg)) !=
        std::string::npos);

  overlays.OpenCompletion(
      CompletionRequest{.kind = CompletionRequest::Kind::kSlashCommand,
                        .token = "/"},
      {CompletionItem{.label = "/settings  open settings",
                      .insert = "/settings"},
       CompletionItem{.label = "/model     switch model", .insert = "/model"}});
  std::vector<std::string> dock;
  overlays.AppendCompletionDock(dock, dark, 80, 24, 1);
  const std::string dock_raw = JoinLines(dock);
  CHECK(dock_raw.find("\x1b[7m") == std::string::npos);
  CHECK(dock_raw.find(dark.BgSgr(ThemeToken::kSelectedBg)) !=
        std::string::npos);
}
