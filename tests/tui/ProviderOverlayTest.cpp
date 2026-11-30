#include "LoopbackHttpServer.hpp"
#include "TuiTestHarness.hpp"

#include <doctest/doctest.h>

#include "Completion.hpp"
#include "Keybindings.hpp"
#include "OverlayController.hpp"
#include "Theme.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProviderCredentialStore.hpp"

#include <sys/stat.h>

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using pike::frontend::FrontendRuntime;
using pike::test::FakeTerminalHost;
using pike::test::JoinLines;
using pike::test::PressKey;
using pike::test::PumpUntil;
using pike::test::ReadFileOrEmpty;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::TryWriteFileWithParents;
using pike::test::TuiTestSession;
using pike::test::TypeText;
using pike::tui::DifferentialRenderer;
using pike::tui::Key;
using pike::tui::KeybindingsManager;
using pike::tui::StripAnsi;
using pike::tui::Theme;
using pike::tui::TuiMode;
using pike::tui::TuiOptions;
using pike::tui::detail::OverlayKind;
using pike::tui::detail::ProviderActionKind;
using pike::tui::detail::ProviderOverlayMode;
using pike::tui::detail::TuiController;

struct IsolatedProviderEnv {
  TempDir dir{"/tmp/pike-tui-prov-XXXXXX"};
  std::string config_dir{dir.Path() + "/config"};
  std::string data_dir{dir.Path() + "/data"};
  std::string state_dir{dir.Path() + "/state"};
  std::string workspace_dir{dir.Path() + "/work"};
  ScopedEnv e1{"PIKE_PROVIDER", std::nullopt};
  ScopedEnv e2{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv e3{"PIKE_MOCK_SSE", std::nullopt};
  ScopedEnv e4{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv e5{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv e6{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv e7{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv e8{"OPENROUTER_API_KEY", std::nullopt};
  ScopedEnv e9{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv e10{"PIKE_OFFLINE", std::nullopt};
  ScopedEnv ec{"PIKE_CONFIG_DIR", config_dir};
  ScopedEnv ed{"PIKE_DATA_DIR", data_dir};
  ScopedEnv es{"PIKE_STATE_DIR", state_dir};
  ScopedEnv ew{"PIKE_WORKSPACE", workspace_dir};

  IsolatedProviderEnv() {
    std::error_code fs_ec;
    for (const auto& d : {config_dir, data_dir, state_dir, workspace_dir}) {
      std::filesystem::create_directories(d, fs_ec);
    }
  }

  TuiOptions MakeOpts() const {
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.runtime.session.cwd = workspace_dir;
    opts.runtime.resources.cwd = workspace_dir;
    opts.runtime.resources.config_dir = config_dir;
    opts.runtime.tools.no_mcp = true;
    return opts;
  }
};

std::string RenderOverlayPlain(TuiController& ctrl) {
  const KeybindingsManager kb;
  const auto spec = ctrl.Overlays().BuildModalOverlay(
      ctrl.State(), Theme::Dark(true), 100, 26, &kb);
  return spec.has_value() ? StripAnsi(JoinLines(spec->lines)) : std::string{};
}

void SelectRow(TuiController& ctrl, std::string_view name,
               bool add_custom = false) {
  const auto& entries = ctrl.Overlays().ProviderState().entries;
  std::optional<std::size_t> idx;
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if ((add_custom && entries[i].is_add_custom) ||
        (!add_custom && !entries[i].is_add_custom &&
         entries[i].status.name == name)) {
      idx = i;
      break;
    }
  }
  REQUIRE(idx.has_value());
  for (int g = 0; g < 32 && ctrl.Overlays().SelectorIndex() != *idx; ++g) {
    PressKey(ctrl, Key::kDown);
  }
  REQUIRE(ctrl.Overlays().SelectorIndex() == *idx);
}

void PickAction(TuiController& ctrl, ProviderActionKind kind) {
  REQUIRE(ctrl.Overlays().ProviderMode() == ProviderOverlayMode::kActions);
  const auto& actions = ctrl.Overlays().ProviderState().actions;
  std::optional<std::size_t> idx;
  for (std::size_t i = 0; i < actions.size(); ++i) {
    if (actions[i].kind == kind) idx = i;
  }
  REQUIRE(idx.has_value());
  for (std::size_t i = 0; i < *idx; ++i) PressKey(ctrl, Key::kDown);
  PressKey(ctrl, Key::kEnter);
}

class CapturingHost final : public pike::test::RecordingOverlayHost {
 public:
  std::optional<pike::tui::detail::ProviderAddDraft> draft{};
  void OnProviderAdd(const pike::tui::detail::ProviderAddDraft& d) override {
    draft = d;
  }
};

}  // namespace

TEST_CASE(
    "ProviderOverlay: onboarding, honest unknown pricing/window, and "
    "non-loopback http gate") {
  CHECK(pike::tui::FindBuiltinSlashCommand("/provider") != nullptr);
  CHECK(pike::tui::FindBuiltinSlashCommand("/login") != nullptr);
  CHECK(pike::tui::FindBuiltinSlashCommand("/logout") != nullptr);

  SUBCASE(
      "zero-provider onboarding shows actionable guidance and /login jumps to "
      "key input") {
    IsolatedProviderEnv env;
    std::string out;
    TuiTestSession s{env.MakeOpts(), 100, 26,
                     [&](std::string_view c) { out += c; }};
    auto& ctrl = s.controller;
    ctrl.Start();
    CHECK(s.runtime->AvailableModels().empty());
    CHECK(StripAnsi(out).find("/provider") != std::string::npos);
    CHECK(StripAnsi(out).find("no provider") != std::string::npos);

    TypeText(ctrl, "/login openai");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.Overlays().Kind() == OverlayKind::kProvider);
    CHECK(ctrl.Overlays().ProviderMode() == ProviderOverlayMode::kApiKeyInput);
    ctrl.Stop();
  }

  SUBCASE(
      "unknown pricing and unknown context_window display honestly without "
      "fake $0/128k") {
    IsolatedProviderEnv env;
    const std::string sse = env.dir.Path() + "/u.sse";
    REQUIRE(TryWriteFileWithParents(
        sse,
        "data: "
        "{\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Hi\"}"
        "}]}\n\n"
        "data: "
        "{\"id\":\"c\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_"
        "reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":1500,\"completion_tokens\":200,\"total_"
        "tokens\":1700}}\n\n"
        "data: [DONE]\n\n"));
    ScopedEnv ep{"PIKE_PROVIDER", std::string{"mock"}};
    ScopedEnv es{"PIKE_MOCK_SSE", sse};
    ScopedEnv em{
        "PIKE_MOCK_MODELS",
        std::string{
            R"([{"id":"opaque","name":"Opaque","provider":"gw","context_window":0}])"}};
    std::string out;
    TuiTestSession s{env.MakeOpts(), 100, 26,
                     [&](std::string_view c) { out += c; }};
    auto& ctrl = s.controller;
    ctrl.Start();
    CHECK(StripAnsi(out).find("$0.00") == std::string::npos);
    CHECK(StripAnsi(out).find("/128k") == std::string::npos);

    out.clear();
    TypeText(ctrl, "hi");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(PumpUntil(s.runtime->Loop(), [&]() {
      return ctrl.State().prompt_runs >= 1 &&
             ctrl.State().status == pike::session::SessionStatus::kIdle;
    }));
    CHECK(StripAnsi(out).find("1.7k ctx") != std::string::npos);
    out.clear();
    TypeText(ctrl, "/session");
    PressKey(ctrl, Key::kEnter);
    CHECK(StripAnsi(out).find("Cost: —") != std::string::npos);
    CHECK(StripAnsi(out).find("(window unknown)") != std::string::npos);
    ctrl.Stop();
  }

  SUBCASE(
      "non-loopback http:// wizard requires explicit confirmation and masks "
      "secret") {
    pike::tui::detail::OverlayController ov;
    CapturingHost host;
    const KeybindingsManager kb;
    const pike::session::ReadModelBase base;
    pike::test::OverlayDriver driver{ov, kb, base, host};
    ov.OpenProviderOverlay({{.is_add_custom = true}});
    ov.HandleKey({.key = Key::kEnter}, kb, base, host);
    driver.Type("lan_gw");
    ov.HandleKey({.key = Key::kEnter}, kb, base, host);
    driver.Type("http://gateway.lan.invalid:4000/v1");
    ov.HandleKey({.key = Key::kEnter}, kb, base, host);
    ov.HandleKey({.key = Key::kEnter}, kb, base, host);  // protocol
    ov.HandleKey({.key = Key::kEnter}, kb, base, host);  // saved key
    const std::string secret = "sk-lan-secret-000";
    driver.Type(secret);
    const std::string masked = StripAnsi(JoinLines(
        ov.BuildModalOverlay(base, Theme::Dark(true), 100, 26, &kb)->lines));
    CHECK(masked.find("•••••") != std::string::npos);
    CHECK(masked.find(secret) == std::string::npos);

    ov.HandleKey({.key = Key::kEnter}, kb, base, host);
    REQUIRE(ov.ProviderMode() == ProviderOverlayMode::kAddConfirmHttp);
    CHECK_FALSE(host.draft.has_value());
    ov.HandleKey({.key = Key::kText, .text = "y"}, kb, base, host);
    REQUIRE(host.draft.has_value());
    CHECK(host.draft->allow_insecure_http);
    CHECK(host.draft->api_key == secret);
  }
}

TEST_CASE(
    "ProviderOverlay: masked login, live probe/503, logout, custom gateway hot "
    "reload, and remove") {
  IsolatedProviderEnv env;
  ScopedEnv unset_var{"PIKE_TEST_UNSET_GW_KEY", std::nullopt};
  auto opts = env.MakeOpts();
  auto rt = FrontendRuntime::Open(opts.runtime);
  REQUIRE(rt.has_value());
  pike::EventLoop& loop = (*rt)->Loop();

  bool fail_503 = false;
  std::string last_auth;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        auto p = req.find("Authorization:");
        if (p == std::string_view::npos) p = req.find("authorization:");
        if (p != std::string_view::npos) {
          last_auth = std::string{req.substr(p, req.find("\r\n", p) - p)};
        }
        if (fail_503) {
          return {.status = 503,
                  .headers = {{"Content-Type", "application/json"}},
                  .chunks = {"{}"}};
        }
        return {
            .status = 200,
            .headers = {{"Content-Type", "application/json"}},
            .chunks = {
                R"({"data":[{"id":"live-a","context_window":131072},{"id":"live-b","context_window":0}]})"}};
      }};
  REQUIRE(server.ok());

  std::string out;
  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [&](std::string_view c) { out += c; });
  renderer.SetSize(100, 26);
  FakeTerminalHost host;
  TuiController ctrl{**rt, renderer, host, opts};
  ctrl.Start();

  // 1. Preset masked key login -> 0600 cred store -> 503 unreachable -> logout.
  REQUIRE(TryWriteFileWithParents(
      env.config_dir + "/config.json",
      std::string{
          R"({"providers":{"openai":{"protocol":"openai_responses","base_url":")"} +
          server.BaseUrl() + R"(/v1"}}})"));
  TypeText(ctrl, "/provider");
  PressKey(ctrl, Key::kEnter);
  SelectRow(ctrl, "openai");
  PressKey(ctrl, Key::kEnter);  // actions
  PressKey(ctrl, Key::kEnter);  // api key input
  const std::string secret = "sk-top-secret-98765";
  out.clear();
  TypeText(ctrl, secret);
  CHECK(out.find(secret) == std::string::npos);
  PressKey(ctrl, Key::kEnter);
  REQUIRE(PumpUntil(loop, [&]() {
    return ctrl.Overlays().ProviderMode() == ProviderOverlayMode::kList &&
           (*rt)->AvailableModels().size() == 2;
  }));
  CHECK(last_auth.find(secret) != std::string::npos);
  struct stat st{};
  REQUIRE(::stat(pike::config::ProviderCredentialsPath(env.data_dir).c_str(),
                 &st) == 0);
  CHECK((st.st_mode & 077) == 0);

  fail_503 = true;
  SelectRow(ctrl, "openai");
  TypeText(ctrl, "t");
  REQUIRE(PumpUntil(loop, [&]() {
    return ctrl.Overlays().ProviderMode() == ProviderOverlayMode::kList;
  }));
  CHECK(RenderOverlayPlain(ctrl).find("unreachable") != std::string::npos);

  PressKey(ctrl, Key::kEnter);
  PickAction(ctrl, ProviderActionKind::kLogoutKey);
  REQUIRE(PumpUntil(loop, [&]() {
    return ctrl.Overlays().ProviderMode() == ProviderOverlayMode::kList;
  }));
  CHECK_FALSE(
      *pike::config::ProviderCredentialStore{env.data_dir}.Has("openai"));
  REQUIRE(TryWriteFileWithParents(env.config_dir + "/config.json", "{}"));

  // 2. Add custom env-var gateway with unset env var -> saves with export
  // guidance.
  SelectRow(ctrl, "", true);
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, "env_gw");
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, "https://gateway.example.invalid/v1");
  PressKey(ctrl, Key::kEnter);
  PressKey(ctrl, Key::kEnter);
  PressKey(ctrl, Key::kDown);
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, "PIKE_TEST_UNSET_GW_KEY");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(PumpUntil(loop, [&]() {
    return ctrl.Overlays().ProviderMode() == ProviderOverlayMode::kList;
  }));
  CHECK(RenderOverlayPlain(ctrl).find("export PIKE_TEST_UNSET_GW_KEY") !=
        std::string::npos);

  // 3. Add loopback no-auth custom gateway -> hot reload -> remove ->
  // onboarding returns.
  fail_503 = false;
  SelectRow(ctrl, "", true);
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, "temp_gw");
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, server.BaseUrl() + "/v1");
  PressKey(ctrl, Key::kEnter);
  PressKey(ctrl, Key::kEnter);
  PressKey(ctrl, Key::kDown);
  PressKey(ctrl, Key::kDown);
  PressKey(ctrl, Key::kEnter);
  REQUIRE(PumpUntil(loop, [&]() {
    return ctrl.Overlays().ProviderMode() == ProviderOverlayMode::kList &&
           (*rt)->AvailableModels().size() >= 2;
  }));

  SelectRow(ctrl, "temp_gw");
  PressKey(ctrl, Key::kEnter);
  PickAction(ctrl, ProviderActionKind::kRemoveProvider);
  REQUIRE(PumpUntil(loop, [&]() {
    return ctrl.Overlays().ProviderMode() == ProviderOverlayMode::kList &&
           (*rt)->AvailableModels().empty();
  }));
  CHECK((*rt)->Session().Snapshot().model.empty());
  ctrl.Stop();
}
