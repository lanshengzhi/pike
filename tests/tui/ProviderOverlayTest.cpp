#include <doctest/doctest.h>

#include "Completion.hpp"
#include "DifferentialRenderer.hpp"
#include "Keybindings.hpp"
#include "OverlayController.hpp"
#include "StartupHeader.hpp"
#include "TerminalHost.hpp"
#include "TerminalInput.hpp"
#include "TextLayout.hpp"
#include "Theme.hpp"
#include "TuiController.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/DaemonServer.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/frontend/ProviderManager.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/tui/TuiApp.hpp"

#include "LoopbackHttpServer.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {

using pike::frontend::DaemonServer;
using pike::frontend::FrontendRuntime;
using pike::frontend::SessionChannel;
using pike::tui::BuiltinSlashCommands;
using pike::tui::DifferentialRenderer;
using pike::tui::FindBuiltinSlashCommand;
using pike::tui::InputEvent;
using pike::tui::Key;
using pike::tui::KeybindingsManager;
using pike::tui::OverlaySpec;
using pike::tui::StripAnsi;
using pike::tui::TerminalCapabilities;
using pike::tui::Theme;
using pike::tui::ThemeToken;
using pike::tui::TuiMode;
using pike::tui::TuiOptions;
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
  explicit TempDir(const char* prefix = "/tmp/pike-tui-prov-XXXXXX") {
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

// Isolates every provider env var and XDG/PIKE directory to a clean TempDir.
struct IsolatedProviderEnv {
  TempDir dir;
  std::string config_dir;
  std::string data_dir;
  std::string state_dir;
  std::string workspace_dir;

  ScopedEnv env_provider{"PIKE_PROVIDER", std::nullopt};
  ScopedEnv env_mock_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_mock_sse{"PIKE_MOCK_SSE", std::nullopt};
  ScopedEnv env_anthropic{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv env_openai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv env_gemini{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv env_google{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv env_openrouter{"OPENROUTER_API_KEY", std::nullopt};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_offline{"PIKE_OFFLINE", std::nullopt};
  ScopedEnv env_config;
  ScopedEnv env_data;
  ScopedEnv env_state;
  ScopedEnv env_workspace;

  IsolatedProviderEnv()
      : dir("/tmp/pike-tui-prov-XXXXXX"),
        config_dir(dir.Path() + "/config"),
        data_dir(dir.Path() + "/data"),
        state_dir(dir.Path() + "/state"),
        workspace_dir(dir.Path() + "/work"),
        env_config("PIKE_CONFIG_DIR", config_dir),
        env_data("PIKE_DATA_DIR", data_dir),
        env_state("PIKE_STATE_DIR", state_dir),
        env_workspace("PIKE_WORKSPACE", workspace_dir) {
    std::error_code ec;
    std::filesystem::create_directories(config_dir, ec);
    std::filesystem::create_directories(data_dir, ec);
    std::filesystem::create_directories(state_dir, ec);
    std::filesystem::create_directories(workspace_dir, ec);
  }
};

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

std::string JoinLines(const std::vector<std::string>& lines) {
  std::string out;
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) out += '\n';
    out += lines[i];
  }
  return out;
}

std::string RenderOverlayRaw(TuiController& ctrl, int width = 100,
                             int height = 26) {
  const KeybindingsManager kb;
  const std::optional<OverlaySpec> spec = ctrl.Overlays().BuildModalOverlay(
      ctrl.State(), Theme::Dark(/*true_color=*/true), width, height, &kb);
  if (!spec.has_value()) {
    return {};
  }
  return JoinLines(spec->lines);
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
  return std::fclose(f) == 0 && n == content.size();
}

std::string ReadTextFile(const std::string& path) {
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

template <typename Pred>
bool PumpUntil(pike::EventLoop& loop, Pred&& pred,
               std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  const auto deadline = pike::EventLoop::Now() + timeout;
  while (!pred() && pike::EventLoop::Now() < deadline) {
    const pike::OpId tick = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{5},
                                  [&loop, tick]() { loop.Complete(tick); });
    if (!loop.RunUntil(tick, deadline).has_value()) {
      break;
    }
  }
  return pred();
}

std::optional<std::size_t> FindProviderRowIndex(const TuiController& ctrl,
                                                std::string_view name,
                                                bool add_custom = false) {
  const auto& entries = ctrl.Overlays().ProviderState().entries;
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (add_custom && entries[i].is_add_custom) {
      return i;
    }
    if (!add_custom && !entries[i].is_add_custom &&
        entries[i].status.name == name) {
      return i;
    }
  }
  return std::nullopt;
}

void SelectProviderRow(TuiController& ctrl, std::size_t target_index) {
  std::size_t guard = 0;
  while (ctrl.Overlays().SelectorIndex() != target_index && guard < 32) {
    PressKey(ctrl, Key::kDown);
    ++guard;
  }
  REQUIRE(ctrl.Overlays().SelectorIndex() == target_index);
}

class CapturingProviderOverlayHost final
    : public pike::tui::detail::OverlayHost {
 public:
  std::optional<pike::tui::detail::ProviderAddDraft> submitted_draft{};

  void OnSelectModel(const std::string& /*model*/) override {}
  void OnSelectDefaultModel(const std::string& /*provider*/,
                            const std::string& /*model_id*/) override {}
  void OnSelectThinking(pike::ai::ThinkingLevel /*level*/) override {}
  void OnSaveDefaultThinking(pike::ai::ThinkingLevel /*level*/) override {}
  void OnApplyScopedModels(
      const std::optional<std::vector<std::string>>& /*enabled*/,
      bool /*persist*/) override {}
  void OnCycleSetting(const std::string& /*key*/) override {}
  void OnPreviewTheme(const std::string& /*theme_selector*/) override {}
  void OnApplyTheme(const std::string& /*theme_selector*/) override {}
  void OnSetModelThinkingLevel(
      const std::string& /*provider*/, const std::string& /*model_id*/,
      const std::optional<pike::ai::ThinkingLevel>& /*level*/) override {}
  void OnSwitchBranch(
      const pike::tui::detail::BranchSwitchRequest& /*request*/) override {}
  void OnSetEntryLabel(const std::string& /*target_id*/,
                       const std::optional<std::string>& /*label*/) override {}
  void OnCopyTreeNode(const std::string& /*text*/) override {}
  void OnForkSession(const std::string& /*entry_id*/) override {}
  void OnSetProjectTrust(const std::string& /*action*/) override {}
  void OnMcpSubcommand(const std::string& /*argument*/) override {}
  void OnSessionSelected(const std::string& /*value*/) override {}
  void OnToggleSessionScope(bool /*all_dirs*/) override {}
  void OnRenameSession(const std::string& /*path*/,
                       const std::string& /*new_name*/,
                       bool /*all_dirs*/) override {}
  void OnDeleteSession(const std::string& /*path*/,
                       bool /*all_dirs*/) override {}
  void OnAcceptCompletion(const pike::tui::CompletionRequest& /*req*/,
                          const pike::tui::CompletionItem& /*item*/,
                          bool /*submit*/) override {}
  void OnRefreshCompletion(bool /*allow_exact*/) override {}
  void OnStatusMessage(std::string /*message*/) override {}
  void OnRequestRender() override {}
  void OnProviderAdd(
      const pike::tui::detail::ProviderAddDraft& draft) override {
    submitted_draft = draft;
  }
};

}  // namespace

TEST_CASE(
    "ProviderOverlay: canonical /provider slash command exists with zero "
    "/login alias") {
  CHECK(FindBuiltinSlashCommand("/provider") != nullptr);
  CHECK(FindBuiltinSlashCommand("/login") == nullptr);

  bool saw_provider = false;
  for (const auto& spec : BuiltinSlashCommands()) {
    CHECK(spec.name != "/login");
    if (spec.name == "/provider") {
      saw_provider = true;
      CHECK_FALSE(spec.allow_while_running);
    }
  }
  CHECK(saw_provider);
}

TEST_CASE(
    "ProviderOverlay: zero-provider startup shows actionable onboarding and "
    "no fake mock model") {
  IsolatedProviderEnv env;
  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.runtime.session.cwd = env.workspace_dir;
  opts.runtime.resources.cwd = env.workspace_dir;
  opts.runtime.resources.config_dir = env.config_dir;

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());
  CHECK((*runtime)->AvailableModels().empty());
  CHECK((*runtime)->ActiveModel().empty());

  std::string rendered_output;
  DifferentialRenderer renderer(
      -1, TuiMode::kFullscreen,
      [&rendered_output](std::string_view chunk) { rendered_output += chunk; });
  renderer.SetSize(100, 26);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  const std::string plain = StripAnsi(rendered_output);
  CHECK(plain.find("/provider") != std::string::npos);
  CHECK(plain.find("pike provider add") != std::string::npos);
  CHECK(plain.find("no provider") != std::string::npos);
  CHECK(plain.find("claude-sonnet") == std::string::npos);

  // Opening /model with zero ready providers must NOT fabricate a mock model.
  TypeText(ctrl, "/model");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kModel);
  CHECK(ctrl.Overlays().ModelState().all_models.empty());
  const std::string model_plain = StripAnsi(RenderOverlayRaw(ctrl));
  CHECK(model_plain.find("/provider") != std::string::npos);
  CHECK(model_plain.find("Mock Model") == std::string::npos);
  PressKey(ctrl, Key::kEscape);

  // Opening /scoped-models with zero ready providers also shows empty list.
  TypeText(ctrl, "/scoped-models");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kScopedModels);
  CHECK(ctrl.Overlays().ScopedModelsState().all_models.empty());
  PressKey(ctrl, Key::kEscape);

  // Unknown /login is rejected as unknown command (zero synonym aliases).
  TypeText(ctrl, "/login");
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.StatusMessage().find("unknown command /login") !=
        std::string::npos);
  CHECK_FALSE(ctrl.Overlays().IsOpen());

  ctrl.Stop();
}

TEST_CASE(
    "ProviderOverlay: unknown pricing and unknown context_window display "
    "honestly in status bar, /session, and /model") {
  IsolatedProviderEnv env;
  const std::string usage_sse = env.dir.Path() + "/usage.sse";
  REQUIRE(WriteFile(
      usage_sse,
      "data: {\"id\":\"chatcmpl-u\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"content\":\"Hello\"},\"finish_reason\":null}]}\n\n"
      "data: {\"id\":\"chatcmpl-u\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":1500,"
      "\"completion_tokens\":200,\"total_tokens\":1700}}\n\n"
      "data: [DONE]\n\n"));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", usage_sse};
  // Model with unknown pricing (omitted) and unknown context_window (0).
  ScopedEnv env_models{
      "PIKE_MOCK_MODELS",
      std::string{R"([{"id":"opaque-gw-model","name":"Opaque Gateway Model",)"
                  R"("provider":"custom_gw","context_window":0,)"
                  R"("max_output_tokens":0,"input_modalities":["text"]}])"}};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.runtime.session.cwd = env.workspace_dir;
  opts.runtime.resources.cwd = env.workspace_dir;
  opts.runtime.resources.config_dir = env.config_dir;

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());

  std::string rendered_output;
  DifferentialRenderer renderer(
      -1, TuiMode::kFullscreen,
      [&rendered_output](std::string_view chunk) { rendered_output += chunk; });
  renderer.SetSize(100, 26);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  // Status bar must never fabricate $0.00 or /0 or /128k.
  const std::string initial_plain = StripAnsi(rendered_output);
  CHECK(initial_plain.find("$0.00") == std::string::npos);
  CHECK(initial_plain.find("/0") == std::string::npos);
  CHECK(initial_plain.find("/128k") == std::string::npos);

  // /session stats must display Cost: — (never $0.0000) and no /0 denominator.
  rendered_output.clear();
  TypeText(ctrl, "/session");
  PressKey(ctrl, Key::kEnter);
  const std::string session_plain = StripAnsi(rendered_output);
  CHECK(session_plain.find("Cost: —") != std::string::npos);
  CHECK(session_plain.find("$0.0000") == std::string::npos);
  CHECK(session_plain.find("/ 0") == std::string::npos);
  CHECK(session_plain.find("/ 128k") == std::string::npos);

  // /model selector must show unknown pricing as — and omit fabricated context.
  TypeText(ctrl, "/model");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kModel);
  const std::string model_plain = StripAnsi(RenderOverlayRaw(ctrl));
  CHECK(model_plain.find("opaque-gw-model") != std::string::npos);
  CHECK(model_plain.find("Pricing: —") != std::string::npos);
  CHECK(model_plain.find("$0.00") == std::string::npos);
  CHECK(model_plain.find("128k") == std::string::npos);
  PressKey(ctrl, Key::kEscape);

  // Run one mock turn so tokens accumulate with unknown pricing & window=0.
  rendered_output.clear();
  TypeText(ctrl, "hello");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(PumpUntil((*runtime)->Loop(), [&ctrl]() {
    return ctrl.State().prompt_runs >= 1 &&
           ctrl.State().status == pike::session::SessionStatus::kIdle;
  }));
  const std::string after_turn_plain = StripAnsi(rendered_output);
  CHECK(after_turn_plain.find("↑1.5k") != std::string::npos);
  CHECK(after_turn_plain.find("1.7k ctx") != std::string::npos);
  CHECK(after_turn_plain.find("$0.00") == std::string::npos);
  CHECK(after_turn_plain.find("/0") == std::string::npos);
  CHECK(after_turn_plain.find("/128k") == std::string::npos);

  rendered_output.clear();
  TypeText(ctrl, "/session");
  PressKey(ctrl, Key::kEnter);
  const std::string after_session_plain = StripAnsi(rendered_output);
  CHECK(after_session_plain.find("Cost: —") != std::string::npos);
  CHECK(after_session_plain.find("$0.0000") == std::string::npos);
  CHECK(after_session_plain.find("(window unknown)") != std::string::npos);

  ctrl.Stop();
}

TEST_CASE(
    "ProviderOverlay: /provider list, masked key entry, live test/unreachable, "
    "and logout") {
  IsolatedProviderEnv env;

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.runtime.session.cwd = env.workspace_dir;
  opts.runtime.resources.cwd = env.workspace_dir;
  opts.runtime.resources.config_dir = env.config_dir;

  // Start a loopback OpenAI-compatible server; configure a custom route that
  // requires an API key (via a non-loopback-like preset override? Actually
  // override preset `openai` base_url to loopback? Loopback is auto-ready! So
  // let's test both:
  //  (a) dimmed uncredentialed presets in `/provider` list,
  //  (b) masked API key login on `openai` (pointing to loopback server so live
  //      probe succeeds deterministically!),
  //  (c) live `/models` test returning 503 -> `unreachable` status,
  //  (d) logout removing stored key from 0600 ProviderCredentialStore).
  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());
  pike::EventLoop& loop = (*runtime)->Loop();

  bool fail_models_endpoint = false;
  std::string last_auth_header;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        const std::size_t auth_pos = req.find("Authorization:");
        if (auth_pos == std::string_view::npos) {
          const std::size_t lower_pos = req.find("authorization:");
          if (lower_pos != std::string_view::npos) {
            const std::size_t eol = req.find("\r\n", lower_pos);
            last_auth_header =
                std::string{req.substr(lower_pos, eol == std::string_view::npos
                                                      ? req.size() - lower_pos
                                                      : eol - lower_pos)};
          }
        } else {
          const std::size_t eol = req.find("\r\n", auth_pos);
          last_auth_header = std::string{req.substr(
              auth_pos, eol == std::string_view::npos ? req.size() - auth_pos
                                                      : eol - auth_pos)};
        }
        if (fail_models_endpoint) {
          return pike::testing::HttpResponseScript{
              .status = 503,
              .headers = {{"Content-Type", "application/json"}},
              .chunks = {R"({"error":"service unavailable"})"},
          };
        }
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "application/json"}},
            .chunks =
                {R"({"data":[{"id":"preset-live-model","context_window":200000}]})"},
        };
      }};
  REQUIRE(server.ok());

  // Override `openai` base_url in config.json to the loopback server? Wait: if
  // base_url is loopback, `openai` becomes ready immediately; we want to see
  // uncredentialed presets dimmed FIRST before adding a custom URL!
  std::string rendered_output;
  DifferentialRenderer renderer(
      -1, TuiMode::kFullscreen,
      [&rendered_output](std::string_view chunk) { rendered_output += chunk; });
  renderer.SetSize(100, 26);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  // Open /provider: verify all 4 built-in presets appear dimmed with missing
  // credential reason + "+ Add custom gateway" row, zero ANSI inverse
  // (\x1b[7m).
  TypeText(ctrl, "/provider");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kProvider);
  REQUIRE(ctrl.Overlays().ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kList);

  const Theme dark = Theme::Dark(/*true_color=*/true);
  const std::string list_raw = RenderOverlayRaw(ctrl);
  const std::string list_plain = StripAnsi(list_raw);
  CHECK(list_raw.find("\x1b[7m") == std::string::npos);
  CHECK(list_raw.find(dark.FgSgr(ThemeToken::kDim)) != std::string::npos);
  CHECK(list_plain.find("anthropic [preset]") != std::string::npos);
  CHECK(list_plain.find("ANTHROPIC_API_KEY") != std::string::npos);
  CHECK(list_plain.find("openai [preset]") != std::string::npos);
  CHECK(list_plain.find("+ Add custom gateway") != std::string::npos);

  // Now configure `openai` to point to our local server via config.json so we
  // can exercise masked key entry + live probe + 503 unreachable + logout
  // offline without touching any remote host.
  REQUIRE(WriteFile(
      env.config_dir + "/config.json",
      std::string{R"({"providers":{"openai":{"protocol":"openai_responses",)"
                  R"("base_url":")"} +
          server.BaseUrl() + R"(/v1"}}})"));
  // Reload provider list inside /provider via 'r' shortcut.
  TypeText(ctrl, "r");
  REQUIRE(PumpUntil(loop, [&ctrl]() {
    return ctrl.Overlays().ProviderMode() ==
           pike::tui::detail::ProviderOverlayMode::kList;
  }));

  const auto openai_idx = FindProviderRowIndex(ctrl, "openai");
  REQUIRE(openai_idx.has_value());
  SelectProviderRow(ctrl, *openai_idx);

  // Enter -> actions menu -> Enter -> masked API key input.
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kActions);
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kApiKeyInput);

  // Type a secret key and assert raw secret NEVER appears in rendered overlay
  // or terminal output while mask characters ("•") DO appear!
  const std::string secret = "sk-top-secret-key-98765";
  rendered_output.clear();
  TypeText(ctrl, secret);
  const std::string masked_overlay = StripAnsi(RenderOverlayRaw(ctrl));
  CHECK(masked_overlay.find("•••••") != std::string::npos);
  CHECK(masked_overlay.find(secret) == std::string::npos);
  CHECK(rendered_output.find(secret) == std::string::npos);

  // Confirm -> saves to 0600 ProviderCredentialStore, probes /models, reloads!
  PressKey(ctrl, Key::kEnter);
  REQUIRE(PumpUntil(loop, [&ctrl]() {
    return ctrl.Overlays().ProviderMode() ==
           pike::tui::detail::ProviderOverlayMode::kList;
  }));

  CHECK(last_auth_header.find(secret) != std::string::npos);
  CHECK(rendered_output.find(secret) == std::string::npos);

  // Verify 0600 permissions on provider-credentials.json & secret-free config.
  const std::string cred_path =
      pike::config::ProviderCredentialsPath(env.data_dir);
  struct stat st{};
  REQUIRE(::stat(cred_path.c_str(), &st) == 0);
  CHECK((st.st_mode & 077) == 0);
  CHECK(ReadTextFile(env.config_dir + "/config.json").find(secret) ==
        std::string::npos);

  const std::string ready_plain = StripAnsi(RenderOverlayRaw(ctrl));
  CHECK(ready_plain.find("ready · 1 model") != std::string::npos);

  // Simulate upstream outage (HTTP 503) and press 't' to test `/models`:
  // status must transition to `unreachable`.
  fail_models_endpoint = true;
  const auto openai_after = FindProviderRowIndex(ctrl, "openai");
  REQUIRE(openai_after.has_value());
  SelectProviderRow(ctrl, *openai_after);
  TypeText(ctrl, "t");
  REQUIRE(PumpUntil(loop, [&ctrl]() {
    return ctrl.Overlays().ProviderMode() ==
           pike::tui::detail::ProviderOverlayMode::kList;
  }));
  const std::string unreach_plain = StripAnsi(RenderOverlayRaw(ctrl));
  CHECK(unreach_plain.find("unreachable") != std::string::npos);

  // Open actions for `openai` and remove stored API key (logout).
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kActions);
  const auto& actions = ctrl.Overlays().ProviderState().actions;
  std::optional<std::size_t> logout_idx;
  for (std::size_t i = 0; i < actions.size(); ++i) {
    if (actions[i].kind == pike::tui::detail::ProviderActionKind::kLogoutKey) {
      logout_idx = i;
      break;
    }
  }
  REQUIRE(logout_idx.has_value());
  for (std::size_t i = 0; i < *logout_idx; ++i) {
    PressKey(ctrl, Key::kDown);
  }
  PressKey(ctrl, Key::kEnter);
  REQUIRE(PumpUntil(loop, [&ctrl]() {
    return ctrl.Overlays().ProviderMode() ==
           pike::tui::detail::ProviderOverlayMode::kList;
  }));
  const pike::config::ProviderCredentialStore cred_store{env.data_dir};
  const auto has_cred = cred_store.Has("openai");
  REQUIRE(has_cred.has_value());
  CHECK_FALSE(*has_cred);

  ctrl.Stop();
}

TEST_CASE(
    "ProviderOverlay: + Add custom gateway wizard, non-loopback http:// "
    "confirmation, zero-restart hot reload, and /scoped-models persistence") {
  IsolatedProviderEnv env;

  // Part A: Verify explicit non-loopback http:// confirmation gate at the
  // OverlayController seam (zero external network traffic).
  {
    pike::tui::detail::OverlayController overlays;
    CapturingProviderOverlayHost cap_host;
    const KeybindingsManager kb;
    const pike::session::ReadModelBase base;

    overlays.OpenProviderOverlay(
        {pike::tui::detail::ProviderOverlayEntry{.is_add_custom = true}});
    overlays.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, cap_host);
    REQUIRE(overlays.ProviderMode() ==
            pike::tui::detail::ProviderOverlayMode::kAddName);
    for (const char c : std::string_view{"lan_gw"}) {
      overlays.HandleKey(InputEvent{.key = Key::kText, .text = {c}}, kb, base,
                         cap_host);
    }
    overlays.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, cap_host);
    REQUIRE(overlays.ProviderMode() ==
            pike::tui::detail::ProviderOverlayMode::kAddUrl);
    for (const char c :
         std::string_view{"http://gateway.lan.invalid:4000/v1"}) {
      overlays.HandleKey(InputEvent{.key = Key::kText, .text = {c}}, kb, base,
                         cap_host);
    }
    overlays.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, cap_host);
    REQUIRE(overlays.ProviderMode() ==
            pike::tui::detail::ProviderOverlayMode::kAddProtocol);
    overlays.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, cap_host);
    REQUIRE(overlays.ProviderMode() ==
            pike::tui::detail::ProviderOverlayMode::kAddAuthMode);
    // Index 0 = Saved API key (masked).
    overlays.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, cap_host);
    REQUIRE(overlays.ProviderMode() ==
            pike::tui::detail::ProviderOverlayMode::kAddAuthValue);
    const std::string lan_secret = "sk-lan-secret-000";
    for (const char c : lan_secret) {
      overlays.HandleKey(InputEvent{.key = Key::kText, .text = {c}}, kb, base,
                         cap_host);
    }
    const std::optional<OverlaySpec> masked_spec =
        overlays.BuildModalOverlay(base, Theme::Dark(true), 100, 26, &kb);
    REQUIRE(masked_spec.has_value());
    const std::string masked_plain = StripAnsi(JoinLines(masked_spec->lines));
    CHECK(masked_plain.find("•••••") != std::string::npos);
    CHECK(masked_plain.find(lan_secret) == std::string::npos);

    // Confirming auth value MUST stop at explicit non-loopback http:// confirm!
    overlays.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, cap_host);
    REQUIRE(overlays.ProviderMode() ==
            pike::tui::detail::ProviderOverlayMode::kAddConfirmHttp);
    CHECK_FALSE(cap_host.submitted_draft.has_value());
    const std::optional<OverlaySpec> confirm_spec =
        overlays.BuildModalOverlay(base, Theme::Dark(true), 100, 26, &kb);
    REQUIRE(confirm_spec.has_value());
    const std::string confirm_plain = StripAnsi(JoinLines(confirm_spec->lines));
    CHECK(confirm_plain.find("plaintext http://") != std::string::npos);
    CHECK(confirm_plain.find(lan_secret) == std::string::npos);

    // Declining ('n') returns to URL input without submitting.
    overlays.HandleKey(InputEvent{.key = Key::kText, .text = "n"}, kb, base,
                       cap_host);
    CHECK(overlays.ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kAddUrl);
    CHECK_FALSE(cap_host.submitted_draft.has_value());

    // Advance again and explicitly confirm ('y') -> submits with
    // allow_insecure_http = true.
    overlays.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, cap_host);
    overlays.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, cap_host);
    overlays.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, cap_host);
    for (const char c : lan_secret) {
      overlays.HandleKey(InputEvent{.key = Key::kText, .text = {c}}, kb, base,
                         cap_host);
    }
    overlays.HandleKey(InputEvent{.key = Key::kEnter}, kb, base, cap_host);
    REQUIRE(overlays.ProviderMode() ==
            pike::tui::detail::ProviderOverlayMode::kAddConfirmHttp);
    overlays.HandleKey(InputEvent{.key = Key::kText, .text = "y"}, kb, base,
                       cap_host);
    REQUIRE(cap_host.submitted_draft.has_value());
    CHECK(cap_host.submitted_draft->name == "lan_gw");
    CHECK(cap_host.submitted_draft->allow_insecure_http);
    CHECK(cap_host.submitted_draft->api_key == lan_secret);
  }

  // Part B: End-to-end zero-provider -> `+ Add custom gateway` against a live
  // loopback HTTP gateway -> zero-restart hot reload into /model,
  // /scoped-models, and footer -> save enabled_models -> add second provider
  // and verify saved enabled_models survives refresh!
  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.runtime.session.cwd = env.workspace_dir;
  opts.runtime.resources.cwd = env.workspace_dir;
  opts.runtime.resources.config_dir = env.config_dir;

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());
  pike::EventLoop& loop = (*runtime)->Loop();

  pike::testing::LoopbackHttpServer gw1{
      loop, [](std::string_view /*req*/) -> pike::testing::HttpResponseScript {
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "application/json"}},
            .chunks =
                {R"({"data":[{"id":"gw-alpha","context_window":131072},{"id":"gw-beta","context_window":0}]})"},
        };
      }};
  REQUIRE(gw1.ok());

  pike::testing::LoopbackHttpServer gw2{
      loop, [](std::string_view /*req*/) -> pike::testing::HttpResponseScript {
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "application/json"}},
            .chunks =
                {R"({"data":[{"id":"gw-gamma","context_window":65536}]})"},
        };
      }};
  REQUIRE(gw2.ok());

  std::string rendered_output;
  DifferentialRenderer renderer(
      -1, TuiMode::kFullscreen,
      [&rendered_output](std::string_view chunk) { rendered_output += chunk; });
  renderer.SetSize(100, 26);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  // Open /provider and select "+ Add custom gateway".
  TypeText(ctrl, "/provider");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kProvider);
  const auto add_idx = FindProviderRowIndex(ctrl, "", /*add_custom=*/true);
  REQUIRE(add_idx.has_value());
  SelectProviderRow(ctrl, *add_idx);
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kAddName);

  // Name -> URL -> Protocol (openai_chat_completions) -> Auth (saved masked
  // key).
  TypeText(ctrl, "local_gw");
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, gw1.BaseUrl() + "/v1");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kAddProtocol);
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kAddAuthMode);
  PressKey(ctrl, Key::kEnter);  // Saved API key (masked)
  REQUIRE(ctrl.Overlays().ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kAddAuthValue);

  const std::string gw_secret = "sk-local-gw-token-777";
  rendered_output.clear();
  TypeText(ctrl, gw_secret);
  CHECK(StripAnsi(RenderOverlayRaw(ctrl)).find("•••••") != std::string::npos);
  CHECK(StripAnsi(RenderOverlayRaw(ctrl)).find(gw_secret) == std::string::npos);
  CHECK(rendered_output.find(gw_secret) == std::string::npos);

  PressKey(ctrl, Key::kEnter);
  REQUIRE(PumpUntil(loop, [&ctrl, &runtime]() {
    return ctrl.Overlays().ProviderMode() ==
               pike::tui::detail::ProviderOverlayMode::kList &&
           (*runtime)->AvailableModels().size() == 2;
  }));

  CHECK(rendered_output.find(gw_secret) == std::string::npos);
  CHECK(ReadTextFile(env.config_dir + "/config.json").find(gw_secret) ==
        std::string::npos);
  const std::string after_add_list = StripAnsi(RenderOverlayRaw(ctrl));
  CHECK(after_add_list.find("local_gw") != std::string::npos);
  CHECK(after_add_list.find("ready · 2 models") != std::string::npos);
  PressKey(ctrl, Key::kEscape);

  // Zero-restart hot-reload: /model immediately shows gw-alpha and gw-beta
  // (and zero uncredentialed presets!).
  TypeText(ctrl, "/model");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kModel);
  const std::string model_plain = StripAnsi(RenderOverlayRaw(ctrl));
  CHECK(model_plain.find("gw-alpha") != std::string::npos);
  CHECK(model_plain.find("gw-beta") != std::string::npos);
  CHECK(model_plain.find("anthropic") == std::string::npos);
  CHECK(model_plain.find("openai") == std::string::npos);
  PressKey(ctrl, Key::kEscape);

  // /scoped-models with unset enabled_models treats ALL ready models as
  // enabled (orthogonal filter semantics, zero uncredentialed presets).
  TypeText(ctrl, "/scoped-models");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kScopedModels);
  CHECK_FALSE(ctrl.Overlays().ScopedModelsEnabledIds().has_value());
  REQUIRE(ctrl.Overlays().ScopedModelRows().size() == 2);
  CHECK(ctrl.Overlays().ScopedModelRows()[0].enabled);
  CHECK(ctrl.Overlays().ScopedModelRows()[1].enabled);

  // Toggle row 1 off (keep only row 0 enabled) and save with Ctrl+S.
  PressKey(ctrl, Key::kDown);
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().ScopedModelsEnabledIds().has_value());
  REQUIRE(ctrl.Overlays().ScopedModelsEnabledIds()->size() == 1);
  const std::string kept_model_id =
      ctrl.Overlays().ScopedModelsEnabledIds()->front();
  PressKey(ctrl, Key::kCtrlS);
  CHECK_FALSE(ctrl.Overlays().ScopedModelsDirty());
  PressKey(ctrl, Key::kEscape);

  // Now add a second loopback no-auth gateway via `/provider` and verify saved
  // `enabled_models` survives hot-reload cleanly!
  TypeText(ctrl, "/provider");
  PressKey(ctrl, Key::kEnter);
  const auto add_idx2 = FindProviderRowIndex(ctrl, "", /*add_custom=*/true);
  REQUIRE(add_idx2.has_value());
  SelectProviderRow(ctrl, *add_idx2);
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, "local_gw2");
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, gw2.BaseUrl() + "/v1");
  PressKey(ctrl, Key::kEnter);
  PressKey(ctrl, Key::kEnter);  // protocol
  PressKey(ctrl, Key::kDown);
  PressKey(ctrl, Key::kDown);  // Loopback no-auth
  PressKey(ctrl, Key::kEnter);
  REQUIRE(PumpUntil(loop, [&ctrl, &runtime]() {
    return ctrl.Overlays().ProviderMode() ==
               pike::tui::detail::ProviderOverlayMode::kList &&
           (*runtime)->AvailableModels().size() == 3;
  }));
  PressKey(ctrl, Key::kEscape);

  // Saved enabled_models MUST survive the hot-reload and refresh cleanly!
  TypeText(ctrl, "/scoped-models");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kScopedModels);
  REQUIRE(ctrl.Overlays().ScopedModelsEnabledIds().has_value());
  CHECK(*ctrl.Overlays().ScopedModelsEnabledIds() ==
        std::vector<std::string>{kept_model_id});
  CHECK(ctrl.Overlays().ScopedModelRows().size() == 3);
  PressKey(ctrl, Key::kEscape);

  ctrl.Stop();
}

TEST_CASE(
    "ProviderOverlay: hot-reload through Workspace Daemon updates both "
    "initiator and peer TUI controllers") {
  IsolatedProviderEnv env;

  FrontendRuntime::Options daemon_opts;
  daemon_opts.open_initial_session = false;
  daemon_opts.resources.cwd = env.workspace_dir;
  daemon_opts.resources.config_dir = env.config_dir;
  auto daemon_rt = FrontendRuntime::Open(std::move(daemon_opts));
  REQUIRE(daemon_rt.has_value());
  pike::EventLoop& loop = (*daemon_rt)->Loop();

  pike::testing::LoopbackHttpServer gw{
      loop, [](std::string_view /*req*/) -> pike::testing::HttpResponseScript {
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "application/json"}},
            .chunks =
                {R"({"data":[{"id":"daemon-live-model","context_window":131072}]})"},
        };
      }};
  REQUIRE(gw.ok());

  const std::string sock_path = env.dir.Path() + "/daemon.sock";
  auto daemon = DaemonServer::Start(
      **daemon_rt, DaemonServer::Config{.socket_path = sock_path});
  REQUIRE(daemon.has_value());

  pike::session::SessionOpenSpec spec{};
  spec.mode = pike::session::SessionOpenSpec::Mode::kNew;
  spec.cwd = env.workspace_dir;
  auto ch1 = SessionChannel::ConnectUnixSocket(loop, sock_path, spec);
  REQUIRE(ch1.has_value());
  auto ch2 = SessionChannel::ConnectUnixSocket(loop, sock_path, spec);
  REQUIRE(ch2.has_value());

  TuiOptions tui_opts;
  tui_opts.runtime.resources.cwd = env.workspace_dir;
  tui_opts.runtime.resources.config_dir = env.config_dir;

  std::string out1;
  DifferentialRenderer r1(-1, TuiMode::kFullscreen,
                          [&out1](std::string_view c) { out1 += c; });
  r1.SetSize(100, 26);
  FakeTerminalHost host1;
  TuiController ctrl1{**ch1, r1, host1, tui_opts};
  ctrl1.Start();

  std::string out2;
  DifferentialRenderer r2(-1, TuiMode::kFullscreen,
                          [&out2](std::string_view c) { out2 += c; });
  r2.SetSize(100, 26);
  FakeTerminalHost host2;
  TuiController ctrl2{**ch2, r2, host2, tui_opts};
  ctrl2.Start();

  // Both daemon TUI sessions start in zero-provider onboarding state.
  CHECK((*ch1)->AvailableModels().empty());
  CHECK((*ch2)->AvailableModels().empty());
  CHECK(StripAnsi(out1).find("/provider") != std::string::npos);

  // Add a custom loopback no-auth gateway via `/provider` on ctrl1.
  TypeText(ctrl1, "/provider");
  PressKey(ctrl1, Key::kEnter);
  REQUIRE(ctrl1.Overlays().Kind() == OverlayKind::kProvider);
  const auto add_idx = FindProviderRowIndex(ctrl1, "", /*add_custom=*/true);
  REQUIRE(add_idx.has_value());
  SelectProviderRow(ctrl1, *add_idx);
  PressKey(ctrl1, Key::kEnter);
  TypeText(ctrl1, "daemon_gw");
  PressKey(ctrl1, Key::kEnter);
  TypeText(ctrl1, gw.BaseUrl() + "/v1");
  PressKey(ctrl1, Key::kEnter);
  PressKey(ctrl1, Key::kEnter);  // protocol
  PressKey(ctrl1, Key::kDown);
  PressKey(ctrl1, Key::kDown);  // Loopback no-auth
  PressKey(ctrl1, Key::kEnter);

  REQUIRE(PumpUntil(loop, [&]() {
    return ctrl1.Overlays().ProviderMode() ==
               pike::tui::detail::ProviderOverlayMode::kList &&
           (*ch1)->AvailableModels().size() == 1 &&
           (*ch2)->AvailableModels().size() == 1;
  }));

  CHECK((*ch1)->AvailableModels().front().id == "daemon-live-model");
  CHECK((*ch2)->AvailableModels().front().id == "daemon-live-model");
  CHECK(StripAnsi(RenderOverlayRaw(ctrl1)).find("ready · 1 model") !=
        std::string::npos);
  PressKey(ctrl1, Key::kEscape);

  // Peer TUI controller (`ctrl2`) immediately sees the hot-reloaded model in
  // `/model` without restarting the daemon or client!
  TypeText(ctrl2, "/model");
  PressKey(ctrl2, Key::kEnter);
  REQUIRE(ctrl2.Overlays().Kind() == OverlayKind::kModel);
  CHECK(StripAnsi(RenderOverlayRaw(ctrl2)).find("daemon-live-model") !=
        std::string::npos);
  PressKey(ctrl2, Key::kEscape);

  ctrl1.Stop();
  ctrl2.Stop();
  (*ch1)->Disconnect();
  (*ch2)->Disconnect();
  (*daemon)->Stop();
}

TEST_CASE(
    "ProviderOverlay: env-var add with unset variable saves cleanly and "
    "removing last ready provider re-engages zero-provider onboarding") {
  IsolatedProviderEnv env;
  ScopedEnv unset_var{"PIKE_TEST_UNSET_GATEWAY_KEY", std::nullopt};

  FrontendRuntime::Options opts;
  opts.session.mode = pike::session::SessionOpenSpec::Mode::kInMemory;
  opts.session.cwd = env.workspace_dir;
  opts.resources.cwd = env.workspace_dir;
  opts.resources.config_dir = env.config_dir;
  opts.tools.no_mcp = true;

  auto rt = FrontendRuntime::Open(std::move(opts));
  REQUIRE(rt.has_value());
  pike::EventLoop& loop = (*rt)->Loop();
  auto ch = SessionChannel::CreateInProcess(**rt);

  std::string out;
  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [&out](std::string_view c) { out += c; });
  renderer.SetSize(100, 26);
  FakeTerminalHost host;
  TuiOptions tui_opts;
  tui_opts.runtime.resources.cwd = env.workspace_dir;
  tui_opts.runtime.resources.config_dir = env.config_dir;
  TuiController ctrl{*ch, renderer, host, tui_opts};
  ctrl.Start();

  // 1. Add a custom provider using Environment variable auth where the env var
  //    is currently unset -> must persist without blocking on a probe and show
  //    export guidance.
  TypeText(ctrl, "/provider");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().Kind() == OverlayKind::kProvider);

  const auto add_idx = FindProviderRowIndex(ctrl, "", /*add_custom=*/true);
  REQUIRE(add_idx.has_value());
  SelectProviderRow(ctrl, *add_idx);
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kAddName);
  TypeText(ctrl, "env_gw");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kAddUrl);
  TypeText(ctrl, "https://gateway.example.invalid/v1");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kAddProtocol);
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kAddAuthMode);
  // Index 1 = Environment variable.
  PressKey(ctrl, Key::kDown);
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kAddAuthValue);
  TypeText(ctrl, "PIKE_TEST_UNSET_GATEWAY_KEY");
  PressKey(ctrl, Key::kEnter);

  REQUIRE(PumpUntil(loop, [&ctrl]() {
    return ctrl.Overlays().ProviderMode() ==
           pike::tui::detail::ProviderOverlayMode::kList;
  }));
  const std::string saved_overlay = StripAnsi(RenderOverlayRaw(ctrl));
  CHECK(saved_overlay.find(
            "Saved 'env_gw'; export PIKE_TEST_UNSET_GATEWAY_KEY to activate") !=
        std::string::npos);
  CHECK(ReadTextFile(env.config_dir + "/config.json")
            .find("PIKE_TEST_UNSET_GATEWAY_KEY") != std::string::npos);

  // 2. Add a ready loopback gateway, then remove it via `/provider` ->
  //    removing the last ready provider clears active model/provider and
  //    re-engages zero-provider onboarding.
  pike::testing::LoopbackHttpServer gw{
      loop, [](std::string_view /*req*/) -> pike::testing::HttpResponseScript {
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "application/json"}},
            .chunks = {R"({"data":[{"id":"temp-gw-model"}]})"},
        };
      }};
  REQUIRE(gw.ok());

  const auto add_idx2 = FindProviderRowIndex(ctrl, "", /*add_custom=*/true);
  REQUIRE(add_idx2.has_value());
  SelectProviderRow(ctrl, *add_idx2);
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, "temp_gw");
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, gw.BaseUrl() + "/v1");
  PressKey(ctrl, Key::kEnter);
  PressKey(ctrl, Key::kEnter);  // protocol
  PressKey(ctrl, Key::kDown);
  PressKey(ctrl, Key::kDown);  // Loopback no-auth
  PressKey(ctrl, Key::kEnter);
  REQUIRE(PumpUntil(loop, [&]() {
    return ctrl.Overlays().ProviderMode() ==
               pike::tui::detail::ProviderOverlayMode::kList &&
           ch->AvailableModels().size() == 1;
  }));
  CHECK((*rt)->Session().Snapshot().model == "temp_gw/temp-gw-model");

  // Remove temp_gw from `/provider` actions menu.
  const auto temp_idx = FindProviderRowIndex(ctrl, "temp_gw");
  REQUIRE(temp_idx.has_value());
  SelectProviderRow(ctrl, *temp_idx);
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.Overlays().ProviderMode() ==
          pike::tui::detail::ProviderOverlayMode::kActions);
  const auto& actions = ctrl.Overlays().ProviderState().actions;
  std::optional<std::size_t> remove_idx;
  for (std::size_t i = 0; i < actions.size(); ++i) {
    if (actions[i].kind ==
        pike::tui::detail::ProviderActionKind::kRemoveProvider) {
      remove_idx = i;
      break;
    }
  }
  REQUIRE(remove_idx.has_value());
  for (std::size_t i = 0; i < *remove_idx; ++i) {
    PressKey(ctrl, Key::kDown);
  }
  out.clear();
  PressKey(ctrl, Key::kEnter);
  REQUIRE(PumpUntil(loop, [&]() {
    return ctrl.Overlays().ProviderMode() ==
               pike::tui::detail::ProviderOverlayMode::kList &&
           ch->AvailableModels().empty();
  }));
  PressKey(ctrl, Key::kEscape);

  // Active model/provider cleared and zero-provider onboarding banner is back.
  CHECK((*rt)->Session().Snapshot().model.empty());
  CHECK((*rt)->Session().Snapshot().provider.empty());
  const std::string after_remove = StripAnsi(out);
  CHECK(after_remove.find("no provider") != std::string::npos);
  CHECK(after_remove.find("pike provider add") != std::string::npos);
  CHECK(after_remove.find("/provider") != std::string::npos);

  ctrl.Stop();
}
