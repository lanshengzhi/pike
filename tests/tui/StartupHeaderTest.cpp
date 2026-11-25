#include <doctest/doctest.h>

#include "DifferentialRenderer.hpp"
#include "Keybindings.hpp"
#include "OverlayController.hpp"
#include "StartupHeader.hpp"
#include "TerminalHost.hpp"
#include "TerminalInput.hpp"
#include "TextLayout.hpp"
#include "Theme.hpp"
#include "TranscriptView.hpp"
#include "TuiController.hpp"
#include "pike/cli/CliApp.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/tui/TuiApp.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {

using pike::cli::CliAction;
using pike::cli::CliEnvironment;
using pike::cli::ParsePikeCli;
using pike::frontend::FrontendRuntime;
using pike::tui::DifferentialRenderer;
using pike::tui::InputEvent;
using pike::tui::Key;
using pike::tui::KeybindingsManager;
using pike::tui::RenderStartupHeaderLines;
using pike::tui::StartupHeaderOptions;
using pike::tui::StripAnsi;
using pike::tui::TerminalCapabilities;
using pike::tui::Theme;
using pike::tui::ThemeToken;
using pike::tui::TranscriptRenderOptions;
using pike::tui::TranscriptView;
using pike::tui::TuiMode;
using pike::tui::TuiOptions;
using pike::tui::VisibleWidth;
using pike::tui::detail::OverlayKind;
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
  TempDir() {
    std::string tmpl = "/tmp/pike-startup-hdr-XXXXXX";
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

bool WriteFile(const std::string& path, std::string_view content) {
  std::error_code ec;
  const std::filesystem::path parent =
      std::filesystem::path{path}.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) return false;
  }
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) {
    return false;
  }
  const std::size_t n = std::fwrite(content.data(), 1, content.size(), f);
  return std::fclose(f) == 0 && n == content.size();
}

class FakeTerminalHost final : public TerminalHost {
 public:
  pike::Status CopyToClipboard(std::string_view,
                               const TerminalCapabilities&) override {
    return pike::Ok();
  }
  pike::Result<std::string> EditExternally(std::string_view,
                                           std::string_view) override {
    return std::string{};
  }
  void SetKeepAwake(bool) override {}
  void NotifyTurnComplete() override {}
  void SuspendProcess() override {}
  void RequestExit(int code) override { exit_code = code; }

  std::optional<int> exit_code{};
};

std::string JoinLines(const std::vector<std::string>& lines) {
  std::string out;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) out.push_back('\n');
    out += lines[i];
  }
  return out;
}

void PressKey(TuiController& ctrl, Key key, bool shift_mod = false,
              bool ctrl_mod = false, bool alt_mod = false) {
  ctrl.HandleInputEvent(InputEvent{
      .key = key, .shift = shift_mod, .ctrl = ctrl_mod, .alt = alt_mod});
}

}  // namespace

TEST_CASE("StartupHeader: CLI --verbose propagates into CliPlan") {
  const CliEnvironment tty_env{.stdin_tty = true, .stdout_tty = true};

  {
    const std::array<std::string_view, 1> args{"pike"};
    const auto plan = ParsePikeCli(args, tty_env);
    REQUIRE(plan.has_value());
    CHECK(plan->action == CliAction::kTui);
    CHECK_FALSE(plan->verbose);
  }
  {
    const std::array<std::string_view, 2> args{"pike", "--verbose"};
    const auto plan = ParsePikeCli(args, tty_env);
    REQUIRE(plan.has_value());
    CHECK(plan->action == CliAction::kTui);
    CHECK(plan->verbose);
  }
  {
    const std::array<std::string_view, 4> args{"pike", "exec", "--verbose",
                                               "hello"};
    const auto plan = ParsePikeCli(args, tty_env);
    REQUIRE(plan.has_value());
    CHECK(plan->action == CliAction::kExec);
    CHECK(plan->verbose);
  }
}

TEST_CASE(
    "StartupHeader: visibility predicates and quietStartup/verbose modes") {
  pike::config::Settings s;

  CHECK(pike::tui::ShouldShowStartupHeader(s, false));
  CHECK(pike::tui::ShouldShowStartupDetails(s, false));
  CHECK_FALSE(pike::tui::IsStartupHeaderExpanded(false, false));
  CHECK(pike::tui::IsStartupHeaderExpanded(true, false));
  CHECK(pike::tui::IsStartupHeaderExpanded(false, true));

  s.tui.quiet_startup = "header";
  CHECK(pike::tui::ShouldShowStartupHeader(s, false));
  CHECK_FALSE(pike::tui::ShouldShowStartupDetails(s, false));
  CHECK(pike::tui::ShouldShowStartupDetails(s, true));

  s.tui.quiet_startup = "true";
  CHECK_FALSE(pike::tui::ShouldShowStartupHeader(s, false));
  CHECK_FALSE(pike::tui::ShouldShowStartupDetails(s, false));
  CHECK(pike::tui::ShouldShowStartupHeader(s, true));
  CHECK(pike::tui::ShouldShowStartupDetails(s, true));

  const Theme theme = Theme::Dark(/*true_color=*/true);
  const KeybindingsManager kb;
  pike::session::ReadModelBase base;
  base.resources.context_files.push_back(
      pike::session::ReadContextFile{.path = "/tmp/ws/AGENTS.md"});
  base.resources.skills.push_back(pike::session::ReadSkill{
      .name = "zeta-skill",
      .file_path = "/tmp/ws/.pike/skills/zeta/SKILL.md",
  });
  base.resources.skills.push_back(pike::session::ReadSkill{
      .name = "alpha-skill",
      .file_path = "/tmp/ws/.pike/skills/alpha/SKILL.md",
  });
  base.resources.prompt_templates.push_back(pike::session::ReadPromptTemplate{
      .name = "review",
      .file_path = "/tmp/ws/.pike/prompts/review.md",
  });
  base.resources.themes.push_back(pike::session::ReadTheme{
      .name = "solarized",
      .file_path = "/tmp/ws/.pike/themes/solarized.json",
  });
  base.mcp_servers.push_back(pike::session::ReadMcpServer{
      .name = "docs",
      .scope = "project",
      .exposure = "deferred",
      .state = "failed",
      .tool_count = 2,
      .error_message = "spawn\x1b]0;pwn\x07 failed",
  });
  base.resources.diagnostics.push_back(pike::session::ReadResourceDiagnostic{
      .severity = "warning",
      .scope = "skills",
      .path = "/tmp/ws/bad\x1b[2J.md",
      .message = "collision\x1b]52;c;YQ==\x07 detected",
  });

  const std::vector<std::string> startup_diags{"model warning"};
  const std::vector<pike::ai::ScopedModel> scoped{
      pike::ai::ScopedModel{
          .model = pike::ai::ModelInfo{.id = "claude-sonnet-4-5"},
          .thinking_level = pike::ai::ThinkingLevel::kHigh,
      },
  };

  // quiet_startup="true" + !verbose -> empty.
  base.resources.settings.tui.quiet_startup = "true";
  CHECK(RenderStartupHeaderLines(
            base, kb, theme, 100,
            StartupHeaderOptions{.verbose = false, .expanded = true})
            .empty());

  // quietStartup="true" + verbose -> full expanded header + details.
  const std::vector<std::string> verbose_lines =
      RenderStartupHeaderLines(base, kb, theme, 100,
                               StartupHeaderOptions{
                                   .verbose = true,
                                   .expanded = false,
                                   .output_pad = 1,
                                   .version = "9.9.9",
                                   .startup_diagnostics = &startup_diags,
                                   .scoped_models = &scoped,
                               });
  REQUIRE(!verbose_lines.empty());
  const std::string verbose_raw = JoinLines(verbose_lines);
  const std::string verbose_plain = StripAnsi(verbose_raw);
  CHECK(verbose_raw.find(theme.FgSgr(ThemeToken::kAccent)) !=
        std::string::npos);
  CHECK(verbose_raw.find(theme.FgSgr(ThemeToken::kDim)) != std::string::npos);
  CHECK(verbose_raw.find(theme.FgSgr(ThemeToken::kWarning)) !=
        std::string::npos);
  CHECK(verbose_raw.find(theme.FgSgr(ThemeToken::kError)) != std::string::npos);
  CHECK(verbose_raw.find("\x1b]0;pwn") == std::string::npos);
  CHECK(verbose_raw.find("\x1b]52;") == std::string::npos);
  CHECK(verbose_raw.find("\x1b[2J") == std::string::npos);
  CHECK(verbose_plain.find("pike v9.9.9") != std::string::npos);
  CHECK(verbose_plain.find("to cycle thinking level") != std::string::npos);
  CHECK(verbose_plain.find("Model scope: claude-sonnet-4-5:high") !=
        std::string::npos);
  CHECK(verbose_plain.find("[Context]") != std::string::npos);
  CHECK(verbose_plain.find("/tmp/ws/AGENTS.md") != std::string::npos);
  CHECK(verbose_plain.find("[Skills]") != std::string::npos);
  CHECK(verbose_plain.find("/tmp/ws/.pike/skills/alpha/SKILL.md") !=
        std::string::npos);
  CHECK(verbose_plain.find("[Prompts]") != std::string::npos);
  CHECK(verbose_plain.find("/review") != std::string::npos);
  CHECK(verbose_plain.find("[Themes]") != std::string::npos);
  CHECK(verbose_plain.find("solarized") != std::string::npos);
  CHECK(verbose_plain.find("[MCP]") != std::string::npos);
  CHECK(verbose_plain.find("docs (failed)") != std::string::npos);
  CHECK(verbose_plain.find("[Diagnostics]") != std::string::npos);
  CHECK(verbose_plain.find("model warning") != std::string::npos);

  // quietStartup="header" -> compact header without loaded resources or model
  // scope, even when expanded via Ctrl+O.
  base.resources.settings.tui.quiet_startup = "header";
  const std::string hdr_collapsed = StripAnsi(JoinLines(
      RenderStartupHeaderLines(base, kb, theme, 100,
                               StartupHeaderOptions{
                                   .expanded = false,
                                   .startup_diagnostics = &startup_diags,
                                   .scoped_models = &scoped,
                               })));
  CHECK(hdr_collapsed.find("Press ctrl+o to show full startup help.") !=
        std::string::npos);
  CHECK(hdr_collapsed.find("and loaded resources") == std::string::npos);
  CHECK(hdr_collapsed.find("[Skills]") == std::string::npos);
  CHECK(hdr_collapsed.find("Model scope:") == std::string::npos);
  CHECK(hdr_collapsed.find("type a prompt") != std::string::npos);

  const std::string hdr_expanded = StripAnsi(JoinLines(RenderStartupHeaderLines(
      base, kb, theme, 100,
      StartupHeaderOptions{.expanded = true, .scoped_models = &scoped})));
  CHECK(hdr_expanded.find("to interrupt") != std::string::npos);
  CHECK(hdr_expanded.find("[Skills]") == std::string::npos);

  // quietStartup="false" collapsed -> compact summary, sorted skill list,
  // onboarding mentions loaded resources.
  base.resources.settings.tui.quiet_startup = "false";
  const std::string default_collapsed =
      StripAnsi(JoinLines(RenderStartupHeaderLines(
          base, kb, theme, 100, StartupHeaderOptions{.expanded = false})));
  CHECK(default_collapsed.find(
            "Press ctrl+o to show full startup help and loaded resources.") !=
        std::string::npos);
  CHECK(default_collapsed.find("  AGENTS.md") != std::string::npos);
  CHECK(default_collapsed.find("  alpha-skill, zeta-skill") !=
        std::string::npos);
  CHECK(default_collapsed.find("  /review") != std::string::npos);
  CHECK(default_collapsed.find("  solarized") != std::string::npos);
  CHECK(default_collapsed.find("  docs (failed)") != std::string::npos);

  // Narrow width wrapping respects width and output_pad.
  const std::vector<std::string> narrow = RenderStartupHeaderLines(
      base, kb, theme, 36,
      StartupHeaderOptions{.expanded = true, .output_pad = 2});
  for (const std::string& line : narrow) {
    CHECK(VisibleWidth(line) <= 36);
  }
}

TEST_CASE("StartupHeader: tracks custom KeybindingsManager overrides") {
  KeybindingsManager kb;
  kb.LoadFromJsonString(R"({
    "app.tools.expand": "f2",
    "app.interrupt": "ctrl+q",
    "app.thinking.cycle": "alt+t"
  })");
  const Theme theme = Theme::Dark(/*true_color=*/true);
  pike::session::ReadModelBase base;

  const std::string compact_plain =
      StripAnsi(JoinLines(RenderStartupHeaderLines(
          base, kb, theme, 100, StartupHeaderOptions{.expanded = false})));
  CHECK(compact_plain.find("ctrl+q interrupt") != std::string::npos);
  CHECK(compact_plain.find("f2 more") != std::string::npos);
  CHECK(compact_plain.find("Press f2 to show full startup help") !=
        std::string::npos);

  const std::string expanded_plain =
      StripAnsi(JoinLines(RenderStartupHeaderLines(
          base, kb, theme, 100, StartupHeaderOptions{.expanded = true})));
  CHECK(expanded_plain.find("alt+t to cycle thinking level") !=
        std::string::npos);
}

TEST_CASE(
    "TranscriptView: SetStartupHeaderLines prepends lines without invalidating "
    "cached records") {
  const Theme theme = Theme::Dark(/*true_color=*/true);
  pike::session::ReadModelBase base;
  base.records.push_back(pike::session::ReadRecord{
      .id = "u1",
      .record =
          pike::session::ConversationRecord{
              pike::session::UserPromptRecord{.text = "hello"}},
  });
  base.lineage.push_back("u1");

  TranscriptView view;
  const TranscriptRenderOptions opts;
  (void)view.Render(base, 60, theme, opts);
  const std::uint64_t misses = view.cache_misses();

  view.SetStartupHeaderLines({"HEADER LINE 1", "HEADER LINE 2"});
  const std::vector<std::string> rendered = view.Render(base, 60, theme, opts);
  CHECK(view.cache_misses() == misses);
  REQUIRE(rendered.size() >= 3);
  CHECK(rendered[0] == "HEADER LINE 1");
  CHECK(rendered[1] == "HEADER LINE 2");
  CHECK(StripAnsi(JoinLines(rendered)).find("hello") != std::string::npos);

  // Real RenderStartupHeaderLines output followed by a record uses a single
  // blank separator line (not a double blank gap).
  const std::vector<std::string> real_hdr = pike::tui::RenderStartupHeaderLines(
      pike::session::ReadModelBase{}, KeybindingsManager{}, theme, 60);
  view.SetStartupHeaderLines(real_hdr);
  const std::vector<std::string> with_real_hdr =
      view.Render(base, 60, theme, opts);
  bool has_double_blank = false;
  for (std::size_t i = 1; i < with_real_hdr.size(); ++i) {
    if (with_real_hdr[i - 1].empty() && with_real_hdr[i].empty()) {
      has_double_blank = true;
      break;
    }
  }
  CHECK_FALSE(has_double_blank);
}

TEST_CASE(
    "TuiController: renders startup header, toggles expansion with Ctrl+O, "
    "and respects quietStartup / --verbose") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  const std::string workspace_dir = dir.Path() + "/ws";
  REQUIRE(WriteFile(agent_dir + "/config.json",
                    R"({"tui":{"quiet_startup": true}})"));
  REQUIRE(WriteFile(workspace_dir + "/AGENTS.md", "# Project\n"));

  ScopedEnv env_home{"HOME", dir.Path() + "/home"};
  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", workspace_dir};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent_dir};

  // 1. quietStartup: true suppresses startup header & keeps status clear.
  {
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.use_theme = "dark";
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 24);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();
    CHECK(ctrl.StatusMessage().empty());
    const std::string screen = StripAnsi(JoinLines(renderer.last_screen()));
    CHECK(screen.find("pike v") == std::string::npos);
    ctrl.Stop();
  }

  // 2. --verbose overrides quietStartup: true and starts expanded.
  {
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.use_theme = "dark";
    opts.verbose = true;
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 40);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();
    const std::string screen = StripAnsi(JoinLines(renderer.last_screen()));
    CHECK(screen.find("pike v") != std::string::npos);
    CHECK(screen.find("to cycle thinking level") != std::string::npos);
    CHECK(screen.find("[Context]") != std::string::npos);
    CHECK(screen.find("AGENTS.md") != std::string::npos);
    ctrl.Stop();
  }

  // 3. Default startup expands header & resources on Ctrl+O.
  REQUIRE(WriteFile(agent_dir + "/config.json",
                    R"({"tui":{"quiet_startup": false}})"));
  {
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.use_theme = "dark";
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 40);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();
    const std::string before = StripAnsi(JoinLines(renderer.last_screen()));
    CHECK(before.find("Press ctrl+o to show full startup help") !=
          std::string::npos);
    CHECK(before.find("to cycle thinking level") == std::string::npos);

    PressKey(ctrl, Key::kCtrlO);
    const std::string after = StripAnsi(JoinLines(renderer.last_screen()));
    CHECK(after.find("to cycle thinking level") != std::string::npos);
    CHECK(after.find("AGENTS.md") != std::string::npos);
    ctrl.Stop();
  }
}

TEST_CASE(
    "TuiController: startup project trust modal opens in-TUI, persists, "
    "reloads resources, and avoids re-prompting on saved untrusted or "
    "--no-approve") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  const std::string workspace_dir = dir.Path() + "/ws";
  REQUIRE(WriteFile(workspace_dir + "/.pike/config.json",
                    R"({"default_thinking":"medium"})"));

  ScopedEnv env_home{"HOME", dir.Path() + "/home"};
  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", workspace_dir};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent_dir};

  // 1. Esc dismisses without saving; session stays untrusted.
  {
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.use_theme = "dark";
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 26);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();
    REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kTrust);

    const std::string modal_plain =
        StripAnsi(JoinLines(renderer.last_screen()));
    CHECK(modal_plain.find("Project trust") != std::string::npos);
    CHECK(modal_plain.find("Saved decision: none") != std::string::npos);
    CHECK(modal_plain.find("Current session: untrusted") != std::string::npos);
    CHECK(modal_plain.find("Trust this project?") != std::string::npos);
    CHECK(modal_plain.find("→ ") != std::string::npos);
    CHECK(modal_plain.find("↑↓ navigate  enter save  esc cancel") !=
          std::string::npos);

    PressKey(ctrl, Key::kEscape);
    CHECK(!ctrl.Overlays().IsOpen());
    CHECK_FALSE(ctrl.State().resources.project_trusted);
    ctrl.Stop();
  }

  // 2. Selecting "Do not trust (save to trust.json)" via j navigation saves
  // untrusted and suppresses re-prompting on subsequent launch.
  {
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.use_theme = "dark";
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 26);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();
    REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kTrust);

    // Unmapped/empty text key leaves the trust selector open and unchanged.
    PressKey(ctrl, Key::kText, false, false, false);
    CHECK(ctrl.Overlays().Kind() == OverlayKind::kTrust);
    ctrl.HandleInputEvent(InputEvent{.key = Key::kText, .text = "j"});
    ctrl.HandleInputEvent(InputEvent{.key = Key::kText, .text = "j"});
    ctrl.HandleInputEvent(InputEvent{.key = Key::kText, .text = "j"});
    PressKey(ctrl, Key::kEnter);
    CHECK(!ctrl.Overlays().IsOpen());
    CHECK_FALSE(ctrl.State().resources.project_trusted);
    ctrl.Stop();
  }
  {
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.use_theme = "dark";
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 26);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();
    CHECK(ctrl.Overlays().Kind() == OverlayKind::kNone);
    ctrl.Stop();
  }

  // 3. Clearing saved trust re-enables prompt; Enter approves and reloads
  // .pike/settings.json, and /trust shows ✓ next to Trust.
  const pike::config::ProjectTrustStore store{agent_dir};
  REQUIRE(store.Set(workspace_dir, pike::config::TrustDecision::kUndecided)
              .has_value());

  {
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.use_theme = "dark";
    opts.runtime.resources.project_trust_override = false;  // --no-approve
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 26);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();
    CHECK(ctrl.Overlays().Kind() == OverlayKind::kNone);
    ctrl.Stop();
  }

  {
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.use_theme = "dark";
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 26);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();
    REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kTrust);

    PressKey(ctrl, Key::kEnter);
    CHECK(!ctrl.Overlays().IsOpen());
    CHECK(ctrl.State().resources.project_trusted);
    CHECK(ctrl.State().thinking_level == "medium");

    for (const char c : std::string_view{"/trust"}) {
      ctrl.HandleInputEvent(
          InputEvent{.key = Key::kText, .text = std::string(1, c)});
    }
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kTrust);
    const std::string reopened = StripAnsi(JoinLines(renderer.last_screen()));
    CHECK(reopened.find("Saved decision: trusted (") != std::string::npos);
    CHECK(reopened.find("Current session: trusted") != std::string::npos);
    CHECK(reopened.find("✓ Trust (save to trust.json)") != std::string::npos);
    ctrl.Stop();
  }
}
