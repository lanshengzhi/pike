#include <doctest/doctest.h>

#include "Completion.hpp"
#include "DifferentialRenderer.hpp"
#include "OverlayController.hpp"
#include "TerminalHost.hpp"
#include "TerminalInput.hpp"
#include "TextLayout.hpp"
#include "Theme.hpp"
#include "TranscriptView.hpp"
#include "TuiController.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/tui/TuiApp.hpp"

#include <chrono>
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
using pike::tui::DifferentialRenderer;
using pike::tui::InputEvent;
using pike::tui::Key;
using pike::tui::TerminalCapabilities;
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
  TempDir() {
    std::string tmpl = "/tmp/pike-tui-ctrl-XXXXXX";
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
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) {
    return false;
  }
  const std::size_t n = std::fwrite(content.data(), 1, content.size(), f);
  std::fclose(f);
  return n == content.size();
}

class FakeTerminalHost final : public TerminalHost {
 public:
  std::vector<std::string> clipboard_writes{};
  std::string external_editor_cmd{};
  std::string external_editor_initial{};
  pike::Result<std::string> external_editor_result{
      std::string{"edited prompt"}};
  std::vector<bool> keep_awake_calls{};
  bool keep_awake_active{false};
  int notify_turn_complete_count{0};
  int suspend_process_count{0};
  std::optional<int> exit_code{};

  pike::Status CopyToClipboard(std::string_view text,
                               const TerminalCapabilities& /*caps*/) override {
    clipboard_writes.emplace_back(text);
    return pike::Ok();
  }

  pike::Result<std::string> EditExternally(
      std::string_view editor_cmd, std::string_view initial_text) override {
    external_editor_cmd = std::string{editor_cmd};
    external_editor_initial = std::string{initial_text};
    return external_editor_result;
  }

  void SetKeepAwake(bool active) override {
    keep_awake_active = active;
    keep_awake_calls.push_back(active);
  }

  void NotifyTurnComplete() override { ++notify_turn_complete_count; }

  void SuspendProcess() override { ++suspend_process_count; }

  void RequestExit(int code) override { exit_code = code; }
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

constexpr const char* kTwoModelCatalogJson = R"([
  {"id":"claude-sonnet-4-5","name":"Claude Sonnet 4.5","provider":"anthropic","context_window":200000,"max_output_tokens":16384,"reasoning_levels":["low","medium","high"],"input_modalities":["text","image"]},
  {"id":"gpt-4o-mini","name":"GPT-4o mini","provider":"openai","context_window":128000,"max_output_tokens":16384,"input_modalities":["text"]}
])";

}  // namespace

TEST_CASE("TuiController: headless commands, overlays, shortcuts, and host") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::string{kTwoModelCatalogJson}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};
  ScopedEnv env_editor{"EDITOR", std::string{"fake-vim"}};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.runtime.model_scope_patterns = {"anthropic/*:high", "openai/*"};
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());
  if (!runtime.has_value()) {
    return;
  }

  std::vector<std::string> rendered_chunks;
  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [&rendered_chunks](std::string_view chunk) {
                                  rendered_chunks.emplace_back(chunk);
                                });
  renderer.SetSize(100, 24);

  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();
  CHECK(!rendered_chunks.empty());

  SUBCASE("slash table, completion, /help, /name, and /session") {
    const auto* name_spec = pike::tui::FindBuiltinSlashCommand("/name");
    const auto* session_spec = pike::tui::FindBuiltinSlashCommand("/session");
    const auto* new_spec = pike::tui::FindBuiltinSlashCommand("/new");
    REQUIRE(name_spec != nullptr);
    REQUIRE(session_spec != nullptr);
    REQUIRE(new_spec != nullptr);
    CHECK(name_spec->allow_while_running);
    CHECK(session_spec->allow_while_running);
    CHECK(!new_spec->allow_while_running);

    TypeText(ctrl, "/help");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.StatusMessage().find("/quit") != std::string_view::npos);
    CHECK(ctrl.StatusMessage().find("/login") != std::string_view::npos);
    CHECK(ctrl.StatusMessage().find("/logout") != std::string_view::npos);
    CHECK(ctrl.StatusMessage().find("/name") != std::string_view::npos);

    TypeText(ctrl, "/ses");
    CHECK(ctrl.Overlays().IsCompletionOpen());
    // Tab accepts the highlighted /session without submitting and leaves
    // the caret after a trailing space, ready for arguments.
    PressKey(ctrl, Key::kTab);
    CHECK(!ctrl.Overlays().IsOpen());
    CHECK(ctrl.EditorText() == "/session ");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.StatusMessage().find("session ") != std::string_view::npos);

    // Enter on the open command-name menu accepts and submits in one step
    // so the completed command runs immediately.
    TypeText(ctrl, "/ses");
    CHECK(ctrl.Overlays().IsCompletionOpen());
    PressKey(ctrl, Key::kEnter);
    CHECK(!ctrl.Overlays().IsOpen());
    CHECK(ctrl.EditorText().empty());
    CHECK(ctrl.StatusMessage().find("session ") != std::string_view::npos);

    TypeText(ctrl, "/name headless-test");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.State().session_name == "headless-test");
    CHECK(ctrl.StatusMessage() == "session named: headless-test");
  }

  SUBCASE("overlays: model filter/select and fresh /settings cursor index") {
    // Open /model, move cursor down, cancel with Esc, then open /settings:
    // /settings must start at index 0 ("theme"), not inherit index 1.
    TypeText(ctrl, "/model");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.Overlays().Kind() == OverlayKind::kModel);
    PressKey(ctrl, Key::kDown);
    PressKey(ctrl, Key::kEscape);
    CHECK(!ctrl.Overlays().IsOpen());

    TypeText(ctrl, "/settings");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.Overlays().Kind() == OverlayKind::kSettings);
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.Overlays().IsSettingsSubmenuOpen());
    PressKey(ctrl, Key::kDown);
    PressKey(ctrl, Key::kDown);
    PressKey(ctrl, Key::kEnter);
    CHECK_FALSE(ctrl.Overlays().IsSettingsSubmenuOpen());
    CHECK(ctrl.StatusMessage().starts_with("theme="));
    PressKey(ctrl, Key::kEscape);
    CHECK(!ctrl.Overlays().IsOpen());

    // Re-open /model, type filter, confirm switches model.
    TypeText(ctrl, "/model");
    PressKey(ctrl, Key::kEnter);
    TypeText(ctrl, "gpt");
    CHECK(ctrl.Overlays().Filter() == "gpt");
    PressKey(ctrl, Key::kEnter);
    CHECK(!ctrl.Overlays().IsOpen());
    CHECK(ctrl.State().model == "gpt-4o-mini");
  }

  SUBCASE("model/thinking shortcuts, visibility toggles, and TerminalHost") {
    // Ctrl+P via raw bytes switches to gpt-4o-mini (clamping thinking to off),
    // then another Ctrl+P cycles back to claude-sonnet-4-5 (high), and
    // Shift+Tab wraps thinking to off.
    ctrl.HandleInputBytes("\x10");
    CHECK(ctrl.State().model == "gpt-4o-mini");
    CHECK(ctrl.State().thinking_level == "off");
    ctrl.HandleInputBytes("\x10");
    CHECK(ctrl.State().model == "claude-sonnet-4-5");
    CHECK(ctrl.State().thinking_level == "high");
    PressKey(ctrl, Key::kShiftTab);
    CHECK(ctrl.State().thinking_level == "off");

    CHECK(!ctrl.ExpandTools());
    PressKey(ctrl, Key::kCtrlO);
    CHECK(ctrl.ExpandTools());
    CHECK(!ctrl.HideThinking());
    PressKey(ctrl, Key::kCtrlT);
    CHECK(ctrl.HideThinking());

    TypeText(ctrl, "draft");
    PressKey(ctrl, Key::kCtrlG);
    CHECK(host.external_editor_cmd == "fake-vim");
    CHECK(host.external_editor_initial == "draft");
    CHECK(ctrl.EditorText() == "edited prompt");

    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.State().records.size() >= 3);
    TypeText(ctrl, "/copy");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(host.clipboard_writes.size() == 1);
    CHECK(host.clipboard_writes[0] == "Hello, world 🎉");

    TypeText(ctrl, "/quit");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.ExitRequested());
    CHECK(ctrl.ExitCode() == 0);
    REQUIRE(host.exit_code.has_value());
    CHECK(*host.exit_code == 0);
  }

  ctrl.Stop();
}

TEST_CASE(
    "TuiController: running-state slash admission blocks /new while allowing "
    "/name and /session") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());

  // Turn 0 invokes a slow bash tool call so the session stays in kRunning
  // while the EventLoop is idle between ticks; Turn 1 completes cleanly.
  const std::string sse_dir = dir.Path() + "/sse";
  std::filesystem::create_directories(sse_dir);
  const std::string turn0 =
      "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"type\":\"function\","
      "\"function\":{\"name\":\"bash\","
      "\"arguments\":\"{\\\"command\\\":\\\"sleep 0.5\\\"}\"}}]},"
      "\"finish_reason\":null}]}\n\n"
      "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
      "\"tool_calls\"}]}\n\n"
      "data: [DONE]\n\n";
  const std::string turn1 =
      "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"content\":\"done\"},\"finish_reason\":\"stop\"}]}\n\n"
      "data: [DONE]\n\n";
  REQUIRE(WriteFile(sse_dir + "/turn-0.sse", turn0));
  REQUIRE(WriteFile(sse_dir + "/turn-1.sse", turn1));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
  ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());
  if (!runtime.has_value()) {
    return;
  }

  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [](std::string_view) {});
  renderer.SetSize(100, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  const std::string initial_session_id = ctrl.State().session_id;
  TypeText(ctrl, "run slow bash");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.State().status == pike::session::SessionStatus::kRunning);

  // Idle-only builtin `/new` is blocked while running.
  TypeText(ctrl, "/new");
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.StatusMessage() == "a run is active; Esc/Ctrl+C interrupts");
  CHECK(ctrl.State().session_id == initial_session_id);

  // Clear blocked `/new` from editor, then verify `/name` and `/session`
  // succeed while running.
  PressKey(ctrl, Key::kCtrlU);
  TypeText(ctrl, "/name mid-run-name");
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.State().session_name == "mid-run-name");
  CHECK(ctrl.StatusMessage() == "session named: mid-run-name");

  TypeText(ctrl, "/session");
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.StatusMessage().starts_with("session "));

  // Interrupt and stop cleanly (also verifies Stop() disarms any pending
  // interrupt retry timer safely).
  PressKey(ctrl, Key::kEscape);
  ctrl.Stop();
}

TEST_CASE(
    "TuiController: drives TerminalHost SetKeepAwake and NotifyTurnComplete "
    "across turn lifecycle") {
  using namespace std::chrono_literals;

  TempDir dir;
  REQUIRE(!dir.Path().empty());

  const std::string sse_dir = dir.Path() + "/sse";
  std::filesystem::create_directories(sse_dir);
  // Turn 0 completes immediately.
  const std::string turn0 =
      "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"content\":\"hello\"},\"finish_reason\":\"stop\"}]}\n\n"
      "data: [DONE]\n\n";
  // Turn 1 invokes a slow bash tool so we can observe active keep-awake and
  // test abort via Esc.
  const std::string turn1 =
      "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"type\":\"function\","
      "\"function\":{\"name\":\"bash\","
      "\"arguments\":\"{\\\"command\\\":\\\"sleep 1\\\"}\"}}]},"
      "\"finish_reason\":null}]}\n\n"
      "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
      "\"tool_calls\"}]}\n\n"
      "data: [DONE]\n\n";
  REQUIRE(WriteFile(sse_dir + "/turn-0.sse", turn0));
  REQUIRE(WriteFile(sse_dir + "/turn-1.sse", turn1));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
  ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());
  if (!runtime.has_value()) {
    return;
  }

  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [](std::string_view) {});
  renderer.SetSize(100, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();
  CHECK_FALSE(host.keep_awake_active);
  CHECK(host.notify_turn_complete_count == 0);

  // 1. Completed turn: SetKeepAwake(true) -> SetKeepAwake(false) + notify.
  host.keep_awake_calls.clear();
  TypeText(ctrl, "quick turn");
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.State().status == pike::session::SessionStatus::kIdle);
  CHECK_FALSE(host.keep_awake_active);
  CHECK(host.notify_turn_complete_count == 1);
  REQUIRE(host.keep_awake_calls.size() >= 2);
  CHECK(host.keep_awake_calls.front() == true);
  CHECK(host.keep_awake_calls.back() == false);

  // 2. Running turn -> abort via Esc: SetKeepAwake(true) while running, then
  // SetKeepAwake(false) + notify when abort finishes.
  host.keep_awake_calls.clear();
  TypeText(ctrl, "slow turn");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.State().status == pike::session::SessionStatus::kRunning);
  CHECK(host.keep_awake_active);
  CHECK(host.notify_turn_complete_count == 1);

  PressKey(ctrl, Key::kEscape);
  const auto deadline = pike::EventLoop::Now() + 2s;
  while (ctrl.State().status == pike::session::SessionStatus::kRunning &&
         pike::EventLoop::Now() < deadline) {
    const pike::OpId tick = (*runtime)->Loop().CreateOp();
    (void)(*runtime)->Loop().ScheduleTimerAfter(
        10ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
    (void)(*runtime)->Loop().RunUntil(tick, deadline);
  }
  REQUIRE(ctrl.State().status == pike::session::SessionStatus::kIdle);
  CHECK_FALSE(host.keep_awake_active);
  CHECK(host.notify_turn_complete_count == 2);
  REQUIRE(host.keep_awake_calls.size() >= 2);
  CHECK(host.keep_awake_calls.front() == true);
  CHECK(host.keep_awake_calls.back() == false);

  // 3. Session replacement (/new) invokes SetKeepAwake(false) without notify.
  host.keep_awake_calls.clear();
  TypeText(ctrl, "/new");
  PressKey(ctrl, Key::kEnter);
  CHECK_FALSE(host.keep_awake_active);
  CHECK(host.notify_turn_complete_count == 2);
  REQUIRE(!host.keep_awake_calls.empty());
  CHECK(host.keep_awake_calls.back() == false);

  // 4. Stop() always releases keep-awake.
  host.keep_awake_calls.clear();
  host.keep_awake_active = true;
  ctrl.Stop();
  CHECK_FALSE(host.keep_awake_active);
  REQUIRE(!host.keep_awake_calls.empty());
  CHECK(host.keep_awake_calls.back() == false);
  CHECK(host.notify_turn_complete_count == 2);
}

TEST_CASE(
    "TuiController: streaming dock sanitizes untrusted active tool args and "
    "stdout tail") {
  using namespace std::chrono_literals;

  TempDir dir;
  REQUIRE(!dir.Path().empty());

  const std::string script_path = dir.Path() + "/emit.sh";
  REQUIRE(WriteFile(script_path,
                    "printf '\\033[2J\\033]52;c;ZXZpbA==\\007safe-stream"
                    "\\342\\200\\256\\n'\nsleep 1\n"));

  const std::string sse_dir = dir.Path() + "/sse";
  std::filesystem::create_directories(sse_dir);
  // Emit a bash tool call whose arguments contain an OSC title injection and
  // whose stdout emits CSI clear-screen + OSC 52 + BiDi override before
  // sleeping briefly so AppendStreamingDock renders the active tool card.
  const std::string turn0 =
      "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"tool_calls\":[{\"index\":0,\"id\":\"call_s\",\"type\":\"function\","
      "\"function\":{\"name\":\"bash\","
      "\"arguments\":\"{\\\"command\\\":\\\"sh emit.sh # "
      "\\\\u001b]0;arg-pwn\\\\u0007\\\"}\"}}"
      "]},\"finish_reason\":null}]}\n\n"
      "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
      "\"tool_calls\"}]}\n\n"
      "data: [DONE]\n\n";
  REQUIRE(WriteFile(sse_dir + "/turn-0.sse", turn0));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
  ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());
  if (!runtime.has_value()) {
    return;
  }

  std::string rendered_frames;
  DifferentialRenderer renderer(
      -1, TuiMode::kFullscreen,
      [&rendered_frames](std::string_view chunk) { rendered_frames += chunk; });
  renderer.SetSize(120, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  TypeText(ctrl, "stream sanitize");
  PressKey(ctrl, Key::kEnter);

  // Pump until the streaming tool stdout tail reaches the rendered dock.
  const auto deadline = pike::EventLoop::Now() + 2s;
  while (rendered_frames.find("safe-stream?") == std::string::npos &&
         pike::EventLoop::Now() < deadline) {
    const pike::OpId tick = (*runtime)->Loop().CreateOp();
    (void)(*runtime)->Loop().ScheduleTimerAfter(
        10ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
    (void)(*runtime)->Loop().RunUntil(tick, deadline);
  }

  CHECK(rendered_frames.find("safe-stream?") != std::string::npos);
  CHECK(rendered_frames.find("\x1b]52;") == std::string::npos);
  CHECK(rendered_frames.find("\x1b]0;arg-pwn") == std::string::npos);
  CHECK(rendered_frames.find("\xE2\x80\xAE") == std::string::npos);

  PressKey(ctrl, Key::kEscape);
  const auto abort_deadline = pike::EventLoop::Now() + 2s;
  while (ctrl.State().status == pike::session::SessionStatus::kRunning &&
         pike::EventLoop::Now() < abort_deadline) {
    const pike::OpId tick = (*runtime)->Loop().CreateOp();
    (void)(*runtime)->Loop().ScheduleTimerAfter(
        10ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
    (void)(*runtime)->Loop().RunUntil(tick, abort_deadline);
  }
  ctrl.Stop();
}

namespace {

std::string JoinTranscriptLines(const std::vector<std::string>& lines) {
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

TEST_CASE(
    "TranscriptView: UserPromptRecord renders Pi-aligned background card, "
    "OSC 133, output_pad cache key, and inline images") {
  const pike::tui::Theme theme = pike::tui::Theme::Dark(/*true_color=*/true);
  const std::string user_bg =
      theme.BgSgr(pike::tui::ThemeToken::kUserMessageBg);
  const std::string user_fg =
      theme.FgSgr(pike::tui::ThemeToken::kUserMessageText);
  REQUIRE(!user_bg.empty());
  REQUIRE(!user_fg.empty());

  pike::session::ReadModelBase base;
  pike::session::UserPromptRecord user_rec;
  user_rec.text = "hello `code` world";
  user_rec.content_blocks = {
      pike::ai::ImageBlock{.data = "AAAA", .mime_type = "image/png"},
  };
  base.records.push_back(pike::session::ReadRecord{
      .id = "u1",
      .record = pike::session::ConversationRecord{user_rec},
  });
  base.lineage.push_back("u1");

  pike::tui::TranscriptView view;
  pike::tui::TranscriptRenderOptions opts;
  opts.output_pad = 1;
  opts.caps.images = pike::tui::ImageProtocol::kNone;

  const std::vector<std::string> lines = view.Render(base, 40, theme, opts);
  // 1 top bg line + 1 content line + 1 bottom bg line + 1 image fallback line.
  REQUIRE(lines.size() == 4);
  const std::string joined = JoinTranscriptLines(lines);
  CHECK(joined.find("you> ") == std::string::npos);

  // Top/content/bottom box lines all span full width with userMessageBg.
  for (std::size_t i = 0; i < 3; ++i) {
    CHECK(pike::tui::VisibleWidth(lines[i]) == 40);
    CHECK(lines[i].find(user_bg) != std::string::npos);
  }
  // OSC 133 zone wraps the full box (starts on line 0, ends on line 2).
  CHECK(lines[0].find("\x1b]133;A\x07") != std::string::npos);
  CHECK(lines[0].find("\x1b]133;B\x07") == std::string::npos);
  CHECK(lines[2].starts_with("\x1b]133;B\x07\x1b]133;C\x07"));
  // Content line preserves userMessageBg and userMessageText after `code`.
  CHECK(pike::tui::StripAnsi(lines[1]).starts_with(" hello code world"));
  const std::size_t code_pos = lines[1].find("code");
  REQUIRE(code_pos != std::string::npos);
  CHECK(lines[1].find(user_bg, code_pos) != std::string::npos);
  CHECK(lines[1].find(user_fg, code_pos) != std::string::npos);
  // Inline image renders below the text box.
  CHECK(lines[3].find("[image image/png") != std::string::npos);

  // Changing output_pad invalidates the cache and updates horizontal padding.
  const std::uint64_t misses_before = view.cache_misses();
  opts.output_pad = 3;
  const std::vector<std::string> padded3 = view.Render(base, 40, theme, opts);
  CHECK(view.cache_misses() == misses_before + 1);
  CHECK(pike::tui::StripAnsi(padded3[1]).starts_with("   hello code world"));

  opts.output_pad = 0;
  const std::vector<std::string> padded0 = view.Render(base, 40, theme, opts);
  CHECK(pike::tui::StripAnsi(padded0[1]).starts_with("hello code world"));
}

TEST_CASE(
    "TranscriptView: AssistantTurnRecord retires prefixes, styles thinking, "
    "gates OSC 133, and renders error/aborted/length footers") {
  const pike::tui::Theme theme = pike::tui::Theme::Dark(/*true_color=*/true);
  const std::string thinking_fg =
      theme.FgSgr(pike::tui::ThemeToken::kThinkingText);
  const std::string error_fg = theme.FgSgr(pike::tui::ThemeToken::kError);

  pike::session::ReadModelBase base;
  base.records.push_back(pike::session::ReadRecord{
      .id = "a1",
      .record =
          pike::session::ConversationRecord{pike::session::AssistantTurnRecord{
              .text = "final answer",
              .reasoning = "step *one* and `two` end",
              .stop_reason = "stop",
          }},
  });
  base.lineage.push_back("a1");

  pike::tui::TranscriptView view;
  pike::tui::TranscriptRenderOptions opts;
  opts.output_pad = 2;
  opts.hide_thinking = true;

  // Collapsed thinking + text, no tool calls -> OSC 133 markers present.
  const std::vector<std::string> hidden = view.Render(base, 60, theme, opts);
  REQUIRE(hidden.size() == 3);
  CHECK(pike::tui::StripAnsi(hidden[0]) == "  Thinking...");
  CHECK(hidden[0].find("\x1b]133;A\x07") != std::string::npos);
  CHECK(hidden[0].find("\x1b[3m") != std::string::npos);
  CHECK(hidden[0].find(thinking_fg) != std::string::npos);
  CHECK(hidden[1].empty());
  CHECK(pike::tui::StripAnsi(hidden[2]) == "  final answer");
  CHECK(hidden[2].find("\x1b]133;B\x07\x1b]133;C\x07") != std::string::npos);
  const std::string hidden_joined = JoinTranscriptLines(hidden);
  CHECK(hidden_joined.find("assistant> ") == std::string::npos);
  CHECK(hidden_joined.find("thinking> ") == std::string::npos);

  // Expanded thinking preserves italic and kThinkingText across inner resets.
  opts.hide_thinking = false;
  const std::vector<std::string> expanded = view.Render(base, 60, theme, opts);
  REQUIRE(expanded.size() == 3);
  CHECK(pike::tui::StripAnsi(expanded[0]) == "  step one and two end");
  CHECK(expanded[0].find("\x1b[3m") != std::string::npos);
  CHECK(expanded[0].find("\x1b[23m") == std::string::npos);
  const std::size_t two_pos = expanded[0].find("two");
  REQUIRE(two_pos != std::string::npos);
  CHECK(expanded[0].find(thinking_fg, two_pos) != std::string::npos);

  // Single-line assistant turn without tool calls puts A before B+C.
  pike::session::ReadModelBase single_base;
  single_base.records.push_back(pike::session::ReadRecord{
      .id = "a_single",
      .record =
          pike::session::ConversationRecord{pike::session::AssistantTurnRecord{
              .text = "ok",
              .stop_reason = "stop",
          }},
  });
  single_base.lineage.push_back("a_single");
  const std::vector<std::string> single_lines =
      view.Render(single_base, 60, theme, opts);
  REQUIRE(single_lines.size() == 1);
  const std::size_t a_pos = single_lines[0].find("\x1b]133;A\x07");
  const std::size_t bc_pos =
      single_lines[0].find("\x1b]133;B\x07\x1b]133;C\x07");
  REQUIRE(a_pos != std::string::npos);
  REQUIRE(bc_pos != std::string::npos);
  CHECK(a_pos < bc_pos);

  // Turn with tool calls suppresses OSC 133 and suppresses aborted/error
  // footer, while still showing length truncation.
  pike::session::ReadModelBase tool_base;
  tool_base.records.push_back(pike::session::ReadRecord{
      .id = "a_tool",
      .record =
          pike::session::ConversationRecord{pike::session::AssistantTurnRecord{
              .text = "calling tool",
              .tool_calls = {pike::session::ToolCallRecord{
                  .id = "tc1", .name = "read", .arguments = "{}"}},
              .stop_reason = "length",
          }},
  });
  tool_base.lineage.push_back("a_tool");
  const std::string len_joined =
      JoinTranscriptLines(view.Render(tool_base, 80, theme, opts));
  CHECK(len_joined.find("\x1b]133;") == std::string::npos);
  CHECK(len_joined.find(error_fg) != std::string::npos);
  CHECK(pike::tui::StripAnsi(len_joined)
            .find("Response was truncated before completion.") !=
        std::string::npos);

  tool_base.records[0].record = pike::session::AssistantTurnRecord{
      .text = "calling tool",
      .tool_calls = {pike::session::ToolCallRecord{
          .id = "tc1", .name = "read", .arguments = "{}"}},
      .stop_reason = "error",
      .error_message = "ignored when tool call exists",
  };
  view.InvalidateAll();
  const std::string tool_err_joined =
      JoinTranscriptLines(view.Render(tool_base, 80, theme, opts));
  CHECK(tool_err_joined.find("Error:") == std::string::npos);

  // Aborted & error footers when there are no tool calls.
  pike::session::ReadModelBase end_base;
  end_base.records = {
      pike::session::ReadRecord{
          .id = "ab1",
          .record =
              pike::session::AssistantTurnRecord{
                  .stop_reason = "aborted",
                  .error_message = "Request was aborted"},
      },
      pike::session::ReadRecord{
          .id = "ab2",
          .record =
              pike::session::AssistantTurnRecord{
                  .stop_reason = "aborted",
                  .error_message = "Custom abort detail"},
      },
      pike::session::ReadRecord{
          .id = "err1",
          .record =
              pike::session::AssistantTurnRecord{
                  .stop_reason = "error", .error_message = "backend down"},
      },
  };
  end_base.lineage = {"ab1", "ab2", "err1"};
  const std::string end_plain = pike::tui::StripAnsi(
      JoinTranscriptLines(view.Render(end_base, 80, theme, opts)));
  CHECK(end_plain.find("Operation aborted") != std::string::npos);
  CHECK(end_plain.find("Custom abort detail") != std::string::npos);
  CHECK(end_plain.find("Error: backend down") != std::string::npos);
}

TEST_CASE(
    "TranscriptView: UserBashRecord renders Pi-aligned borders, $ header, "
    "20-line preview, and status lines") {
  const pike::tui::Theme theme = pike::tui::Theme::Dark(/*true_color=*/true);
  const std::string bash_fg = theme.FgSgr(pike::tui::ThemeToken::kBashMode);
  const std::string dim_fg = theme.FgSgr(pike::tui::ThemeToken::kDim);
  const std::string muted_fg = theme.FgSgr(pike::tui::ThemeToken::kMuted);

  std::string output25;
  for (int i = 1; i <= 25; ++i) {
    output25 += "line-" + std::to_string(i) + "\n";
  }

  pike::session::ReadModelBase base;
  base.records = {
      pike::session::ReadRecord{
          .id = "b1",
          .record =
              pike::session::UserBashRecord{
                  .command = "seq 1 25",
                  .output = output25,
                  .exit_code = 2,
                  .success = false,
                  .cancelled = false,
                  .truncated = true,
                  .full_output_path = "/tmp/full.log",
                  .exclude_from_context = false,
              },
      },
      pike::session::ReadRecord{
          .id = "b2",
          .record =
              pike::session::UserBashRecord{
                  .command = "echo hidden",
                  .output = "ok\n",
                  .exit_code = 0,
                  .success = true,
                  .cancelled = true,
                  .exclude_from_context = true,
              },
      },
  };
  base.lineage = {"b1"};

  pike::tui::TranscriptView view;
  pike::tui::TranscriptRenderOptions opts;
  opts.output_pad = 1;
  opts.expand_tools = false;

  const std::vector<std::string> collapsed = view.Render(base, 60, theme, opts);
  const std::string c_joined = JoinTranscriptLines(collapsed);
  const std::string c_plain = pike::tui::StripAnsi(c_joined);
  CHECK(c_joined.find("shell> ") == std::string::npos);
  CHECK(pike::tui::VisibleWidth(collapsed.front()) == 60);
  CHECK(collapsed.front().find(bash_fg) != std::string::npos);
  CHECK(collapsed.front() == collapsed.back());
  CHECK(pike::tui::StripAnsi(collapsed[1]) == " $ seq 1 25");
  CHECK(collapsed[1].find("\x1b[1m") != std::string::npos);
  CHECK(c_joined.find(muted_fg) != std::string::npos);
  CHECK(c_plain.find("line-1\n") == std::string::npos);
  CHECK(c_plain.find("line-5\n") == std::string::npos);
  CHECK(c_plain.find("line-6\n") != std::string::npos);
  CHECK(c_plain.find("line-25") != std::string::npos);
  CHECK(c_plain.find("... 5 more lines (Ctrl+O to expand)") !=
        std::string::npos);
  CHECK(c_plain.find("(exit 2)") != std::string::npos);
  CHECK(c_plain.find("Output truncated. Full output: /tmp/full.log") !=
        std::string::npos);

  opts.expand_tools = true;
  const std::string expanded_plain = pike::tui::StripAnsi(
      JoinTranscriptLines(view.Render(base, 60, theme, opts)));
  CHECK(expanded_plain.find("line-1\n") != std::string::npos);
  CHECK(expanded_plain.find("line-25") != std::string::npos);
  CHECK(expanded_plain.find("(Ctrl+O to collapse)") != std::string::npos);

  base.lineage = {"b2"};
  const std::vector<std::string> bang_bang = view.Render(base, 60, theme, opts);
  CHECK(bang_bang.front().find(dim_fg) != std::string::npos);
  const std::string bb_plain =
      pike::tui::StripAnsi(JoinTranscriptLines(bang_bang));
  CHECK(bb_plain.find("$ echo hidden") != std::string::npos);
  CHECK(bb_plain.find("(cancelled)") != std::string::npos);

  // Wrapped earlier line increments exact visual hidden count (`... N more
  // lines`), rather than slicing raw lines before wrapping.
  std::string wrapped_first = std::string(130, 'w') + "\n";
  for (int i = 1; i <= 20; ++i) {
    wrapped_first += "short-" + std::to_string(i) + "\n";
  }
  base.records.push_back(pike::session::ReadRecord{
      .id = "b_wrap",
      .record =
          pike::session::UserBashRecord{
              .command = "wrap-test",
              .output = wrapped_first,
              .exit_code = 0,
              .success = true,
          },
  });
  base.lineage = {"b_wrap"};
  opts.expand_tools = false;
  const std::string wrapped_plain = pike::tui::StripAnsi(
      JoinTranscriptLines(view.Render(base, 60, theme, opts)));
  CHECK(wrapped_plain.find("... 3 more lines (Ctrl+O to expand)") !=
        std::string::npos);
  CHECK(wrapped_plain.find("short-1\n") != std::string::npos);
  CHECK(wrapped_plain.find("short-20") != std::string::npos);
}

TEST_CASE(
    "TranscriptView: Compaction and BranchSummary render Pi-aligned cards "
    "without legacy prefixes") {
  const pike::tui::Theme theme = pike::tui::Theme::Dark(/*true_color=*/true);

  pike::session::ReadModelBase base;
  base.records = {
      pike::session::ReadRecord{
          .id = "c1",
          .record =
              pike::session::CompactionBoundaryRecord{
                  .summary = "Compacted **context** here",
                  .tokens_before = 12345,
              },
      },
      pike::session::ReadRecord{
          .id = "br1",
          .record =
              pike::session::BranchSummaryRecord{
                  .summary = "Explored *branch* option",
              },
      },
      pike::session::ReadRecord{
          .id = "rd1",
          .record =
              pike::session::RuntimeContextDeltaRecord{
                  .kind = "resources_reload",
                  .content = "Should not show in transcript",
              },
      },
  };
  base.lineage = {"c1", "br1", "rd1"};

  pike::tui::TranscriptView view;
  pike::tui::TranscriptRenderOptions opts;
  opts.output_pad = 1;
  opts.expand_tools = false;

  const std::vector<std::string> collapsed = view.Render(base, 60, theme, opts);
  const std::string c_joined = JoinTranscriptLines(collapsed);
  const std::string c_plain = pike::tui::StripAnsi(c_joined);
  CHECK(c_joined.find("compact> ") == std::string::npos);
  CHECK(c_joined.find("branch> ") == std::string::npos);
  CHECK(c_plain.find("Should not show in transcript") == std::string::npos);

  CHECK(c_plain.find("[compaction]") != std::string::npos);
  CHECK(c_plain.find("Compacted from 12,345 tokens (Ctrl+O to expand)") !=
        std::string::npos);
  CHECK(c_plain.find("Compacted context here") == std::string::npos);

  CHECK(c_plain.find("[branch]") != std::string::npos);
  CHECK(c_plain.find("Branch summary (Ctrl+O to expand)") != std::string::npos);
  CHECK(c_plain.find("Explored branch option") == std::string::npos);

  for (const std::string& line : collapsed) {
    if (!line.empty()) {
      CHECK(pike::tui::VisibleWidth(line) == 60);
    }
  }

  // Expanded state reveals compaction and branch Markdown summaries.
  opts.expand_tools = true;
  const std::string e_plain = pike::tui::StripAnsi(
      JoinTranscriptLines(view.Render(base, 60, theme, opts)));
  CHECK(e_plain.find("Compacted from 12,345 tokens") != std::string::npos);
  CHECK(e_plain.find("Compacted context here") != std::string::npos);
  CHECK(e_plain.find("Branch Summary") != std::string::npos);
  CHECK(e_plain.find("Explored branch option") != std::string::npos);

  // Notices render cleanly without legacy raw prefixes; kAborted uses kError.
  pike::session::ReadModelBase empty_base;
  pike::tui::TranscriptView aborted_only;
  aborted_only.AddNotice(pike::tui::TranscriptNotice{
      .kind = pike::tui::TranscriptNotice::Kind::kAborted,
      .body = "Interrupted by user",
  });
  const std::string aborted_joined =
      JoinTranscriptLines(aborted_only.Render(empty_base, 60, theme, opts));
  CHECK(aborted_joined.find(theme.FgSgr(pike::tui::ThemeToken::kError)) !=
        std::string::npos);
  CHECK(aborted_joined.find(theme.FgSgr(pike::tui::ThemeToken::kWarning)) ==
        std::string::npos);

  view.AddNotice(pike::tui::TranscriptNotice{
      .kind = pike::tui::TranscriptNotice::Kind::kAborted,
      .body = "Interrupted by user",
  });
  view.AddNotice(pike::tui::TranscriptNotice{
      .kind = pike::tui::TranscriptNotice::Kind::kError,
      .title = "RateLimited",
      .body = "Slow down",
  });
  view.AddNotice(pike::tui::TranscriptNotice{
      .kind = pike::tui::TranscriptNotice::Kind::kPartialAssistant,
      .body = "Partial **output**",
  });
  view.AddNotice(pike::tui::TranscriptNotice{
      .kind = pike::tui::TranscriptNotice::Kind::kInfo,
      .title = "Session statistics",
      .body = "line one",
  });
  const std::vector<std::string> n_lines =
      view.Render(empty_base, 60, theme, opts);
  const std::string n_joined = JoinTranscriptLines(n_lines);
  const std::string n_plain = pike::tui::StripAnsi(n_joined);
  CHECK(n_joined.find("aborted> ") == std::string::npos);
  CHECK(n_joined.find("error> ") == std::string::npos);
  CHECK(n_joined.find("assistant> [partial]") == std::string::npos);
  CHECK(n_joined.find("you> ") == std::string::npos);
  CHECK(n_plain.find(" Interrupted by user") != std::string::npos);
  CHECK(n_plain.find(" Error: RateLimited: Slow down") != std::string::npos);
  CHECK(n_plain.find(" Partial output") != std::string::npos);
  CHECK(n_plain.find(" Session statistics") != std::string::npos);
  CHECK(n_joined.find(theme.FgSgr(pike::tui::ThemeToken::kError)) !=
        std::string::npos);
  CHECK(n_joined.find(theme.FgSgr(pike::tui::ThemeToken::kAccent)) !=
        std::string::npos);
}

TEST_CASE("TuiController: wires settings.outputPad into transcript rendering") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string agent_dir = dir.Path() + "/agent";
  std::filesystem::create_directories(agent_dir);
  REQUIRE(
      WriteFile(agent_dir + "/config.json", R"({"tui":{"output_pad": 3}})"));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent_dir};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());
  if (!runtime.has_value()) {
    return;
  }

  std::string rendered_frames;
  DifferentialRenderer renderer(
      -1, TuiMode::kFullscreen,
      [&rendered_frames](std::string_view chunk) { rendered_frames += chunk; });
  renderer.SetSize(100, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  rendered_frames.clear();
  TypeText(ctrl, "pad3check");
  PressKey(ctrl, Key::kEnter);

  const std::string plain = pike::tui::StripAnsi(rendered_frames);
  CHECK(plain.find("   pad3check") != std::string::npos);
  CHECK(plain.find("   Hello, world") != std::string::npos);
  CHECK(plain.find("you> ") == std::string::npos);
  CHECK(plain.find("assistant> ") == std::string::npos);

  ctrl.Stop();
}

TEST_CASE(
    "TuiController: wires Kitty keyboard protocol and DA1 negotiation to "
    "renderer and parser") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "system";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());
  if (!runtime.has_value()) {
    return;
  }

  SUBCASE("Kitty reply precedes color DA1 and switches ESC+CR to newline") {
    std::string written;
    DifferentialRenderer renderer(
        -1, TuiMode::kFullscreen,
        [&written](std::string_view chunk) { written += chunk; });
    renderer.SetSize(100, 24);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    // Renderer startup (Kitty push/query + DA1 sentinel) is emitted before the
    // system-theme OSC color query sequence.
    const std::size_t kitty_pos = written.find("\x1b[>7u\x1b[?u");
    const std::size_t osc_pos = written.find("\x1b]10;?");
    REQUIRE(kitty_pos != std::string::npos);
    REQUIRE(osc_pos != std::string::npos);
    CHECK(kitty_pos < osc_pos);

    // Before Kitty reply, \x1b\r decodes as Alt+Enter (not newline).
    ctrl.HandleInputBytes("\x1b\r");
    CHECK(ctrl.EditorText().empty());

    // Receiving Kitty protocol reply enables Kitty mode without
    // modifyOtherKeys; subsequent DA1 sentinel replies remain no-ops.
    ctrl.HandleInputBytes("\x1b[?7u");
    CHECK(renderer.kitty_keyboard_active());
    CHECK_FALSE(renderer.modify_other_keys_active());
    ctrl.HandleInputBytes("\x1b[?64;1c");
    ctrl.HandleInputBytes("\x1b[?64;1c");
    CHECK(renderer.kitty_keyboard_active());
    CHECK_FALSE(renderer.modify_other_keys_active());

    // With Kitty active, \x1b\r decodes as Shift+Enter newline.
    ctrl.HandleInputBytes("\x1b\r");
    CHECK(ctrl.EditorText() == "\n");

    ctrl.Stop();
    CHECK_FALSE(renderer.kitty_keyboard_active());
  }

  SUBCASE("DA1 fallback activates modifyOtherKeys unless cleared by Suspend") {
    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 24);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    renderer.Suspend();
    ctrl.HandleInputBytes("\x1b[?64;1c");
    CHECK_FALSE(renderer.modify_other_keys_active());

    renderer.Resume();
    ctrl.HandleInputBytes("\x1b[?64;1c");
    CHECK(renderer.modify_other_keys_active());
    CHECK_FALSE(renderer.kitty_keyboard_active());

    ctrl.Stop();
  }
}

TEST_CASE(
    "TuiController: live aborted and error runs with committed history do not "
    "duplicate terminal footers") {
  using namespace std::chrono_literals;

  auto count_occurrences = [](std::string_view haystack,
                              std::string_view needle) {
    std::size_t count = 0;
    std::size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string_view::npos) {
      ++count;
      pos += needle.size();
    }
    return count;
  };

  SUBCASE("aborted live run with committed records renders abort footer once") {
    TempDir dir;
    REQUIRE(!dir.Path().empty());
    const std::string sse_dir = dir.Path() + "/sse";
    std::filesystem::create_directories(sse_dir);
    const std::string turn0 =
        "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
        "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
        "\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"type\":\"function\","
        "\"function\":{\"name\":\"bash\","
        "\"arguments\":\"{\\\"command\\\":\\\"sleep 1\\\"}\"}}]},"
        "\"finish_reason\":null}]}\n\n"
        "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
        "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
        "\"tool_calls\"}]}\n\n"
        "data: [DONE]\n\n";
    REQUIRE(WriteFile(sse_dir + "/turn-0.sse", turn0));

    ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
    ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
    ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
    ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
    ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
    ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
    ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
    ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};

    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";

    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());
    if (!runtime.has_value()) {
      return;
    }

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 30);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    TypeText(ctrl, "abort check");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.State().status == pike::session::SessionStatus::kRunning);

    PressKey(ctrl, Key::kEscape);
    const auto deadline = pike::EventLoop::Now() + 2s;
    while (ctrl.State().status == pike::session::SessionStatus::kRunning &&
           pike::EventLoop::Now() < deadline) {
      const pike::OpId tick = (*runtime)->Loop().CreateOp();
      (void)(*runtime)->Loop().ScheduleTimerAfter(
          10ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
      (void)(*runtime)->Loop().RunUntil(tick, deadline);
    }
    REQUIRE(ctrl.State().last_outcome == pike::session::RunOutcome::kAborted);

    const std::string screen =
        pike::tui::StripAnsi(JoinTranscriptLines(renderer.last_screen()));
    CHECK(count_occurrences(screen, "prompt run interrupted") == 1);
    ctrl.Stop();
  }

  SUBCASE("errored live run with committed history renders error footer once") {
    TempDir dir;
    REQUIRE(!dir.Path().empty());
    const std::string sse_dir = dir.Path() + "/sse";
    std::filesystem::create_directories(sse_dir);
    const std::string turn_ok =
        "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
        "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
        "\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";
    REQUIRE(WriteFile(sse_dir + "/turn-0.sse", turn_ok));
    REQUIRE(WriteFile(sse_dir + "/turn-1.sse", turn_ok));

    ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
    ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
    ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
    ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
    ScopedEnv env_err{"PIKE_MOCK_ERROR",
                      std::string{"RateLimited:mock rate limit"}};
    ScopedEnv env_retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};
    ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
    ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
    ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};

    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";

    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());
    if (!runtime.has_value()) {
      return;
    }

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 30);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    TypeText(ctrl, "first ok turn");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.State().status == pike::session::SessionStatus::kIdle);
    REQUIRE(!ctrl.State().records.empty());

    TypeText(ctrl, "second failing turn");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.State().status == pike::session::SessionStatus::kIdle);
    REQUIRE(ctrl.State().last_outcome == pike::session::RunOutcome::kError);

    const std::string screen =
        pike::tui::StripAnsi(JoinTranscriptLines(renderer.last_screen()));
    CHECK(count_occurrences(screen, "Error: mock rate limit") == 1);
    CHECK(screen.find("Error: RateLimited: mock rate limit") ==
          std::string::npos);
    ctrl.Stop();
  }
}

TEST_CASE(
    "TuiController: bracketed paste markers expand on submit, dequeue, and "
    "external editor") {
  using namespace std::chrono_literals;

  std::string big_payload;
  for (int i = 1; i <= 12; ++i) {
    if (i > 1) big_payload.push_back('\n');
    big_payload += "item-" + std::to_string(i);
  }
  const std::string framed = "\x1b[200~" + big_payload + "\x1b[201~";

  SUBCASE("small paste, external editor, and submit expand markers") {
    TempDir dir;
    REQUIRE(!dir.Path().empty());

    ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
    ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
    ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
    ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
    ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
    ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
    ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};
    ScopedEnv env_editor{"EDITOR", std::string{"fake-vim"}};

    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";

    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());
    if (!runtime.has_value()) {
      return;
    }

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 24);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    // Small multi-line bracketed paste inserts directly without
    // auto-submitting.
    const std::size_t initial_records = ctrl.State().records.size();
    ctrl.HandleInputBytes("\x1b[200~line1\r\nline2\x1b[201~");
    CHECK(ctrl.EditorText() == "line1\nline2");
    CHECK(ctrl.State().records.size() == initial_records);

    PressKey(ctrl, Key::kCtrlC);
    CHECK(ctrl.EditorText().empty());

    // Split paste across arbitrary chunks with surrounding typed text.
    TypeText(ctrl, "Check:\n");
    ctrl.HandleInputBytes(std::string_view{framed}.substr(0, 4));
    ctrl.HandleInputBytes(std::string_view{framed}.substr(4, 20));
    ctrl.HandleInputBytes(std::string_view{framed}.substr(24));
    TypeText(ctrl, "\nThanks");

    CHECK(ctrl.EditorText() == "Check:\n[paste #1 +12 lines]\nThanks");
    CHECK(ctrl.State().records.size() == initial_records);

    // External editor receives expanded text instead of the marker.
    PressKey(ctrl, Key::kCtrlG);
    CHECK(host.external_editor_cmd == "fake-vim");
    CHECK(host.external_editor_initial ==
          "Check:\n" + big_payload + "\nThanks");
    CHECK(ctrl.EditorText() == "edited prompt");

    // Clear and paste again, then submit: UserPromptRecord stores full payload.
    PressKey(ctrl, Key::kCtrlC);
    TypeText(ctrl, "Submit:\n");
    ctrl.HandleInputBytes(framed);
    REQUIRE(ctrl.EditorText() == "Submit:\n[paste #1 +12 lines]");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.EditorText().empty());

    std::string recorded_prompt;
    for (const auto& rec : ctrl.State().records) {
      if (const auto* up =
              std::get_if<pike::session::UserPromptRecord>(&rec.record)) {
        recorded_prompt = up->text;
      }
    }
    CHECK(recorded_prompt == "Submit:\n" + big_payload);

    ctrl.Stop();
  }

  SUBCASE("Alt+Up dequeue preserves expanded paste draft alongside queued") {
    TempDir dir;
    REQUIRE(!dir.Path().empty());
    const std::string sse_dir = dir.Path() + "/sse";
    std::filesystem::create_directories(sse_dir);
    const std::string turn0 =
        "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
        "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
        "\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"type\":\"function\","
        "\"function\":{\"name\":\"bash\","
        "\"arguments\":\"{\\\"command\\\":\\\"sleep 1\\\"}\"}}]},"
        "\"finish_reason\":null}]}\n\n"
        "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
        "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
        "\"tool_calls\"}]}\n\n"
        "data: [DONE]\n\n";
    REQUIRE(WriteFile(sse_dir + "/turn-0.sse", turn0));

    ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
    ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
    ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
    ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
    ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
    ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
    ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
    ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};

    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";

    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());
    if (!runtime.has_value()) {
      return;
    }

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 24);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    TypeText(ctrl, "initial run");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.State().status == pike::session::SessionStatus::kRunning);

    TypeText(ctrl, "queued follow-up");
    PressKey(ctrl, Key::kAltEnter);
    REQUIRE(ctrl.State().queued_prompts.size() == 1);

    ctrl.HandleInputBytes(framed);
    REQUIRE(ctrl.EditorText() == "[paste #1 +12 lines]");

    // Alt+Up restores queued prompt alongside expanded editor paste content.
    PressKey(ctrl, Key::kUp, /*shift_mod=*/false, /*ctrl_mod=*/false,
             /*alt_mod=*/true);
    CHECK(ctrl.EditorText() == "queued follow-up\n\n" + big_payload);

    PressKey(ctrl, Key::kEscape);
    const auto deadline = pike::EventLoop::Now() + 2s;
    while (ctrl.State().status == pike::session::SessionStatus::kRunning &&
           pike::EventLoop::Now() < deadline) {
      const pike::OpId tick = (*runtime)->Loop().CreateOp();
      (void)(*runtime)->Loop().ScheduleTimerAfter(
          10ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
      (void)(*runtime)->Loop().RunUntil(tick, deadline);
    }
    ctrl.Stop();
  }
}

TEST_CASE(
    "TuiController: OSC 0 title, OSC 9;4 progress, and OSC 7501 status "
    "transitions") {
  using namespace std::chrono_literals;

  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string ws = dir.Path() + "/proj-alpha";
  const std::string agent = dir.Path() + "/agent";
  std::filesystem::create_directories(ws);
  std::filesystem::create_directories(agent);
  REQUIRE(WriteFile(agent + "/config.json",
                    R"({"tui":{"terminal":{"show_terminal_progress":true}}})"));

  const std::string sse_dir = dir.Path() + "/sse";
  std::filesystem::create_directories(sse_dir);
  const std::string turn_ok =
      "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"content\":\"done\"},\"finish_reason\":\"stop\"}]}\n\n"
      "data: [DONE]\n\n";
  const std::string turn_slow =
      "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"type\":\"function\","
      "\"function\":{\"name\":\"bash\","
      "\"arguments\":\"{\\\"command\\\":\\\"sleep 1\\\"}\"}}]},"
      "\"finish_reason\":null}]}\n\n"
      "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
      "\"tool_calls\"}]}\n\n"
      "data: [DONE]\n\n";
  REQUIRE(WriteFile(sse_dir + "/turn-0.sse", turn_ok));
  REQUIRE(WriteFile(sse_dir + "/turn-1.sse", turn_ok));
  REQUIRE(WriteFile(sse_dir + "/turn-2.sse", turn_slow));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
  ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", ws};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent};
  ScopedEnv env_ps{"PIKE_PROGRAM_STATUS", std::nullopt};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());
  if (!runtime.has_value()) return;

  std::string output;
  DifferentialRenderer renderer(
      -1, TuiMode::kFullscreen,
      [&output](std::string_view chunk) { output += chunk; });
  renderer.SetSize(100, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.SetProgressKeepaliveIntervalForTest(15ms);
  ctrl.Start();

  // Start emits OSC 0 window title and OSC 7501 query.
  CHECK(output.find("\x1b]0;pike - proj-alpha\x07") != std::string::npos);
  CHECK(output.find(pike::tui::kProgramStatusQuery) != std::string::npos);
  CHECK_FALSE(renderer.program_status_supported());

  // Confirm OSC 7501 support via input bytes -> flushes stored idle status.
  output.clear();
  ctrl.HandleInputBytes("\x1b]7501;?\x1b\\");
  CHECK(renderer.program_status_supported());
  CHECK(output.find("\x1b]7501;state=idle:app=pike\x1b\\") !=
        std::string::npos);

  // SetSessionName with control chars sanitizes OSC 0 window title.
  output.clear();
  REQUIRE((*runtime)
              ->Session()
              .Submit(pike::session::SessionCommand{
                  pike::session::SetSessionName{.name = "alpha\x07"
                                                        "beta"}})
              .has_value());
  CHECK(output.find("\x1b]0;pike - alpha beta - proj-alpha\x07") !=
        std::string::npos);

  // Completed turn emits working -> done (with session name in msg=) and
  // OSC 9;4 start/clear when showTerminalProgress=true.
  output.clear();
  TypeText(ctrl, "hi");
  PressKey(ctrl, Key::kEnter);
  const std::string expected_done = pike::tui::FormatProgramStatus(
      {.state = pike::tui::ProgramStatusState::kDone,
       .app = "pike",
       .message = "alpha beta"});
  CHECK(output.find("\x1b]7501;state=working:app=pike:") != std::string::npos);
  CHECK(output.find(expected_done) != std::string::npos);
  CHECK(output.find("\x1b]9;4;3\x07") != std::string::npos);
  CHECK(output.find("\x1b]9;4;0\x07") != std::string::npos);
  CHECK_FALSE(renderer.terminal_progress_active());

  // Settings reload disabling showTerminalProgress suppresses OSC 9;4 on
  // subsequent runs.
  REQUIRE(
      WriteFile(agent + "/config.json",
                R"({"tui":{"terminal":{"show_terminal_progress":false}}})"));
  TypeText(ctrl, "/reload");
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.StatusMessage().starts_with("reloaded resources"));
  output.clear();
  TypeText(ctrl, "after-reload");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.State().status == pike::session::SessionStatus::kIdle);
  CHECK(ctrl.State().last_outcome == pike::session::RunOutcome::kCompleted);
  CHECK_FALSE(renderer.terminal_progress_active());
  CHECK(output.find("\x1b]9;4;3\x07") == std::string::npos);

  // OAuth prompt sets blocked/kind=auth; Escape leaves it active until a turn
  // starts or session changes (never swallowing double-Escape).
  output.clear();
  ctrl.ShowOAuthPrompt("github", "https://example.com/auth");
  CHECK(output.find("state=blocked:app=pike:kind=auth:") != std::string::npos);
  output.clear();
  PressKey(ctrl, Key::kEscape);
  CHECK(output.find(expected_done) == std::string::npos);

  // Re-enable showTerminalProgress and run slow turn to exercise keepalive +
  // abort cleanup.
  REQUIRE(WriteFile(agent + "/config.json",
                    R"({"tui":{"terminal":{"show_terminal_progress":true}}})"));
  TypeText(ctrl, "/reload");
  PressKey(ctrl, Key::kEnter);
  output.clear();
  TypeText(ctrl, "slow");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.State().status == pike::session::SessionStatus::kRunning);
  CHECK(renderer.terminal_progress_active());
  CHECK(output.find("\x1b]9;4;3\x07") != std::string::npos);

  const std::size_t before_ka = output.size();
  const auto ka_deadline = pike::EventLoop::Now() + 500ms;
  while (output.find("\x1b]9;4;3\x07", before_ka) == std::string::npos &&
         pike::EventLoop::Now() < ka_deadline) {
    const pike::OpId tick = (*runtime)->Loop().CreateOp();
    (void)(*runtime)->Loop().ScheduleTimerAfter(
        10ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
    (void)(*runtime)->Loop().RunUntil(tick, ka_deadline);
  }
  CHECK(output.find("\x1b]9;4;3\x07", before_ka) != std::string::npos);

  PressKey(ctrl, Key::kEscape);
  const auto abort_deadline = pike::EventLoop::Now() + 2s;
  while (ctrl.State().status == pike::session::SessionStatus::kRunning &&
         pike::EventLoop::Now() < abort_deadline) {
    const pike::OpId tick = (*runtime)->Loop().CreateOp();
    (void)(*runtime)->Loop().ScheduleTimerAfter(
        10ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
    (void)(*runtime)->Loop().RunUntil(tick, abort_deadline);
  }
  CHECK_FALSE(renderer.terminal_progress_active());
  CHECK(output.find("\x1b]9;4;0\x07") != std::string::npos);
  CHECK(output.find("\x1b]7501;state=idle:app=pike\x1b\\") !=
        std::string::npos);

  // OAuth prompt followed by /new resets title (unnamed) and program status to
  // idle.
  ctrl.ShowOAuthPrompt("github", "https://example.com/auth");
  output.clear();
  TypeText(ctrl, "/new");
  PressKey(ctrl, Key::kEnter);
  CHECK(output.find("\x1b]0;pike - proj-alpha\x07") != std::string::npos);
  CHECK(output.find("\x1b]7501;state=idle:app=pike\x1b\\") !=
        std::string::npos);

  output.clear();
  ctrl.Stop();
  CHECK(output.find("\x1b]7501;state=clear\x1b\\") != std::string::npos);

  // PIKE_PROGRAM_STATUS=0 suppresses OSC 7501 query and replies.
  {
    ScopedEnv env_ps_off{"PIKE_PROGRAM_STATUS", std::string{"0"}};
    std::string off_output;
    DifferentialRenderer off_renderer(
        -1, TuiMode::kFullscreen,
        [&off_output](std::string_view chunk) { off_output += chunk; });
    off_renderer.SetSize(100, 24);
    FakeTerminalHost off_host;
    TuiController off_ctrl{**runtime, off_renderer, off_host, opts};
    off_ctrl.Start();
    CHECK_FALSE(off_renderer.program_status_supported());
    CHECK(off_output.find(pike::tui::kProgramStatusQuery) == std::string::npos);
    off_output.clear();
    off_ctrl.HandleInputBytes("\x1b]7501;?\x1b\\");
    CHECK_FALSE(off_renderer.program_status_supported());
    CHECK(off_output.find("\x1b]7501;") == std::string::npos);
    off_ctrl.Stop();
  }

  // Error run reports first line of error_message when PIKE_PROGRAM_STATUS=1.
  {
    ScopedEnv env_sse_none{"PIKE_MOCK_SSE_DIR", std::nullopt};
    ScopedEnv env_sse_hello{"PIKE_MOCK_SSE", HelloFixturePath()};
    ScopedEnv env_fail{"PIKE_MOCK_ERROR",
                       std::string{"RateLimited:line1\nline2"}};
    ScopedEnv env_retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};
    ScopedEnv env_ps_on{"PIKE_PROGRAM_STATUS", std::string{"1"}};

    auto err_runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(err_runtime.has_value());
    std::string err_output;
    DifferentialRenderer err_renderer(
        -1, TuiMode::kFullscreen,
        [&err_output](std::string_view chunk) { err_output += chunk; });
    err_renderer.SetSize(100, 24);
    FakeTerminalHost err_host;
    TuiController err_ctrl{**err_runtime, err_renderer, err_host, opts};
    err_ctrl.Start();
    CHECK(err_renderer.program_status_supported());

    err_output.clear();
    TypeText(err_ctrl, "fail");
    PressKey(err_ctrl, Key::kEnter);
    const std::string expected_err = pike::tui::FormatProgramStatus(
        {.state = pike::tui::ProgramStatusState::kError,
         .app = "pike",
         .message = "line1"});
    CHECK(err_output.find(expected_err) != std::string::npos);
    err_ctrl.Stop();
  }
}

TEST_CASE(
    "TuiController: app.suspend, double Ctrl+C exit, and doubleEscapeAction") {
  using namespace std::chrono_literals;

  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string agent = dir.Path() + "/agent";
  std::filesystem::create_directories(agent);

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent};

  auto now = pike::EventLoop::Deadline{pike::EventLoop::Milliseconds{10000}};

  SUBCASE("Ctrl+Z suspends and HandleResumeAfterSuspend redraws") {
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    std::string output;
    DifferentialRenderer renderer(
        -1, TuiMode::kFullscreen,
        [&output](std::string_view chunk) { output += chunk; });
    renderer.SetSize(100, 24);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    PressKey(ctrl, Key::kCtrlZ);
    CHECK(host.suspend_process_count == 1);

    output.clear();
    ctrl.HandleResumeAfterSuspend(90, 20);
    CHECK(renderer.columns() == 90);
    CHECK(renderer.rows() == 20);
    CHECK(output.find("\x1b]0;pike - ") != std::string::npos);
    ctrl.Stop();
  }

  SUBCASE("double Ctrl+C exits within 500ms window and resets outside") {
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 24);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.SetClockForTest([&now]() { return now; });
    ctrl.Start();

    // First Ctrl+C clears non-empty editor and shows double-press hint.
    TypeText(ctrl, "draft");
    PressKey(ctrl, Key::kCtrlC);
    CHECK(ctrl.EditorText().empty());
    CHECK(ctrl.StatusMessage() == "Press Ctrl+C again to exit");
    CHECK_FALSE(ctrl.ExitRequested());

    // After >= 500ms, second Ctrl+C does NOT exit (only arms new window).
    now += 500ms;
    PressKey(ctrl, Key::kCtrlC);
    CHECK_FALSE(ctrl.ExitRequested());
    CHECK(ctrl.StatusMessage() == "Press Ctrl+C again to exit");

    // Intervening key resets the window even within < 500ms.
    now += 100ms;
    TypeText(ctrl, "x");
    now += 100ms;
    PressKey(ctrl, Key::kCtrlC);
    CHECK_FALSE(ctrl.ExitRequested());
    CHECK(ctrl.EditorText().empty());

    // Second Ctrl+C at +499ms exits with code 0.
    now += 499ms;
    PressKey(ctrl, Key::kCtrlC);
    CHECK(ctrl.ExitRequested());
    CHECK(ctrl.ExitCode() == 0);
    CHECK(host.exit_code == std::optional<int>{0});
    ctrl.Stop();
  }

  SUBCASE("doubleEscapeAction supports tree, fork, none, and bash clear") {
    REQUIRE(WriteFile(agent + "/config.json",
                      R"({"tui":{"double_escape_action":"fork"}})"));
    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";
    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 24);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.SetClockForTest([&now]() { return now; });
    ctrl.Start();

    // Submit one prompt so /fork has a forkable message.
    TypeText(ctrl, "first prompt");
    PressKey(ctrl, Key::kEnter);

    // Bash mode clear consumes Escape without arming double-escape.
    TypeText(ctrl, "!echo hi");
    PressKey(ctrl, Key::kEscape);
    CHECK(ctrl.EditorText().empty());
    now += 100ms;
    PressKey(ctrl, Key::kEscape);
    CHECK_FALSE(ctrl.Overlays().IsOpen());

    // >= 500ms does not trigger double-escape.
    now += 500ms;
    PressKey(ctrl, Key::kEscape);
    CHECK_FALSE(ctrl.Overlays().IsOpen());

    // < 500ms opens fork selector when doubleEscapeAction == "fork".
    now += 400ms;
    PressKey(ctrl, Key::kEscape);
    CHECK(ctrl.Overlays().Kind() == OverlayKind::kFork);

    // Closing overlay via Escape does not arm double-escape for next Escape.
    now += 50ms;
    PressKey(ctrl, Key::kEscape);
    CHECK_FALSE(ctrl.Overlays().IsOpen());
    now += 50ms;
    PressKey(ctrl, Key::kEscape);
    CHECK_FALSE(ctrl.Overlays().IsOpen());

    // Reload to "tree" -> double Escape opens tree selector, even if an
    // OAuth notice was posted.
    ctrl.ShowOAuthPrompt("github", "https://example.com/auth");
    REQUIRE(WriteFile(agent + "/config.json",
                      R"({"tui":{"double_escape_action":"tree"}})"));
    TypeText(ctrl, "/reload");
    PressKey(ctrl, Key::kEnter);
    now += 1000ms;
    PressKey(ctrl, Key::kEscape);
    now += 200ms;
    PressKey(ctrl, Key::kEscape);
    CHECK(ctrl.Overlays().Kind() == OverlayKind::kTree);
    PressKey(ctrl, Key::kEscape);

    // Reload to "none" -> double Escape is a no-op.
    REQUIRE(WriteFile(agent + "/config.json",
                      R"({"tui":{"double_escape_action":"none"}})"));
    TypeText(ctrl, "/reload");
    PressKey(ctrl, Key::kEnter);
    now += 1000ms;
    PressKey(ctrl, Key::kEscape);
    now += 100ms;
    PressKey(ctrl, Key::kEscape);
    CHECK_FALSE(ctrl.Overlays().IsOpen());

    ctrl.Stop();
  }
}

TEST_CASE(
    "TranscriptView: live streaming reasoning, text, pending tools, and user "
    "bash tail") {
  const pike::tui::Theme theme = pike::tui::Theme::Dark(/*true_color=*/true);
  const std::string thinking_fg =
      theme.FgSgr(pike::tui::ThemeToken::kThinkingText);
  const std::string pending_bg =
      theme.BgSgr(pike::tui::ThemeToken::kToolPendingBg);
  const std::string bash_fg = theme.FgSgr(pike::tui::ThemeToken::kBashMode);
  const std::string dim_fg = theme.FgSgr(pike::tui::ThemeToken::kDim);
  REQUIRE(!thinking_fg.empty());
  REQUIRE(!pending_bg.empty());
  REQUIRE(!bash_fg.empty());

  pike::session::ReadModelBase base;
  base.records.push_back(pike::session::ReadRecord{
      .id = "u1",
      .record =
          pike::session::ConversationRecord{
              pike::session::UserPromptRecord{.text = "hello"}},
  });
  base.lineage = {"u1"};

  pike::tui::TranscriptView view;
  pike::tui::TranscriptRenderOptions opts;
  opts.output_pad = 1;
  opts.hide_thinking = false;

  // Prime committed-record cache.
  (void)view.Render(base, 72, theme, opts);
  const std::uint64_t cached_misses = view.cache_misses();

  std::string bash_out;
  for (int i = 1; i <= 25; ++i) {
    bash_out += "bash-line-" + std::to_string(i) + "\n";
  }
  pike::tui::LiveUserBashState live_bash{
      .active = true,
      .command = "seq 1 25",
      .exclude_from_context = false,
      .output = bash_out,
      .spinner_frame = "⠙",
      .cancel_key = "esc",
  };
  opts.live_user_bash = &live_bash;

  base.status = pike::session::SessionStatus::kRunning;
  base.prompt = "hello";
  base.streaming_reasoning = "ponder *deeply*";
  base.streaming_text = "answer **soon**";
  base.active_tools = {pike::session::ActiveToolExecution{
      .tool_call_id = "tc_live",
      .tool_name = "bash",
      .arguments_json = R"({"command":"echo hi"})",
      .running = true,
      .stdout_tail = "live-stdout\n",
      .stderr_tail = "live-stderr\n",
  }};

  const std::vector<std::string> lines = view.Render(base, 72, theme, opts);
  CHECK(view.cache_misses() == cached_misses);

  const std::string joined = JoinTranscriptLines(lines);
  const std::string plain = pike::tui::StripAnsi(joined);
  CHECK(joined.find("streaming> ") == std::string::npos);
  CHECK(joined.find("thinking> ") == std::string::npos);
  CHECK(joined.find("run> ") == std::string::npos);
  CHECK(plain.find("tool bash") == std::string::npos);

  CHECK(plain.find(" ponder deeply") != std::string::npos);
  CHECK(joined.find(thinking_fg) != std::string::npos);
  CHECK(joined.find("\x1b[3m") != std::string::npos);
  CHECK(plain.find(" answer soon") != std::string::npos);

  CHECK(joined.find(pending_bg) != std::string::npos);
  CHECK(plain.find("$ echo hi") != std::string::npos);
  CHECK(plain.find("live-stdout") != std::string::npos);
  CHECK(plain.find("live-stderr") != std::string::npos);

  CHECK(joined.find(bash_fg) != std::string::npos);
  CHECK(plain.find("$ seq 1 25") != std::string::npos);
  CHECK(plain.find("bash-line-5\n") == std::string::npos);
  CHECK(plain.find("bash-line-6\n") != std::string::npos);
  CHECK(plain.find("bash-line-25") != std::string::npos);
  CHECK(plain.find("⠙ Running... (esc to cancel)") != std::string::npos);

  // `!!` live user bash uses kDim border and hide_thinking suppresses live
  // reasoning. Changing hide_thinking invalidates the committed CacheKey once,
  // then further live updates preserve it.
  live_bash.exclude_from_context = true;
  opts.hide_thinking = true;
  const std::vector<std::string> hidden_lines =
      view.Render(base, 72, theme, opts);
  CHECK(view.cache_misses() == cached_misses + 1);
  live_bash.output += "extra-line\n";
  (void)view.Render(base, 72, theme, opts);
  CHECK(view.cache_misses() == cached_misses + 1);
  const std::string hidden_joined = JoinTranscriptLines(hidden_lines);
  const std::string hidden_plain = pike::tui::StripAnsi(hidden_joined);
  CHECK(hidden_plain.find("ponder deeply") == std::string::npos);
  CHECK(hidden_joined.find(dim_fg) != std::string::npos);

  // Live user bash keeps the 20-line preview cap even when expand_tools is on
  // (26 lines total after extra-line -> last 20 lines start at bash-line-7).
  opts.expand_tools = true;
  const std::string expanded_plain = pike::tui::StripAnsi(
      JoinTranscriptLines(view.Render(base, 72, theme, opts)));
  CHECK(expanded_plain.find("bash-line-6\n") == std::string::npos);
  CHECK(expanded_plain.find("bash-line-7\n") != std::string::npos);
  CHECK(expanded_plain.find("extra-line") != std::string::npos);
}

TEST_CASE(
    "TuiController: live ! and !! bash streaming via UserBashOutputDelta") {
  using namespace std::chrono_literals;

  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string script_path = dir.Path() + "/live_bash.sh";
  REQUIRE(WriteFile(script_path, "printf 'live-bash-out\\n'\nsleep 1\n"));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};
  ScopedEnv env_tc{"PIKE_TRUE_COLOR", std::string{"1"}};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());
  if (!runtime.has_value()) {
    return;
  }

  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [](std::string_view) {});
  renderer.SetSize(100, 26);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  const pike::tui::Theme dark = pike::tui::Theme::Dark(/*true_color=*/true);
  const std::string bash_fg = dark.FgSgr(pike::tui::ThemeToken::kBashMode);
  const std::string dim_fg = dark.FgSgr(pike::tui::ThemeToken::kDim);

  TypeText(ctrl, "!sh " + script_path);
  PressKey(ctrl, Key::kEnter);

  const auto deadline = pike::EventLoop::Now() + 2s;
  std::string live_plain;
  while (pike::EventLoop::Now() < deadline) {
    live_plain =
        pike::tui::StripAnsi(JoinTranscriptLines(renderer.last_screen()));
    if (live_plain.find("live-bash-out") != std::string::npos &&
        live_plain.find("Running... (esc to cancel)") != std::string::npos) {
      break;
    }
    const pike::OpId tick = (*runtime)->Loop().CreateOp();
    (void)(*runtime)->Loop().ScheduleTimerAfter(
        10ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
    (void)(*runtime)->Loop().RunUntil(tick, deadline);
  }
  CHECK(live_plain.find("$ sh " + script_path) != std::string::npos);
  CHECK(live_plain.find("live-bash-out") != std::string::npos);
  CHECK(live_plain.find("Running... (esc to cancel)") != std::string::npos);
  CHECK(live_plain.find("Working...") == std::string::npos);
  CHECK(JoinTranscriptLines(renderer.last_screen()).find(bash_fg) !=
        std::string::npos);

  // Abort and verify transition to committed UserBashRecord.
  PressKey(ctrl, Key::kEscape);
  while (ctrl.State().records.empty() && pike::EventLoop::Now() < deadline) {
    const pike::OpId tick = (*runtime)->Loop().CreateOp();
    (void)(*runtime)->Loop().ScheduleTimerAfter(
        10ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
    (void)(*runtime)->Loop().RunUntil(tick, deadline);
  }
  REQUIRE(ctrl.State().records.size() == 1);
  const std::string after_abort =
      pike::tui::StripAnsi(JoinTranscriptLines(renderer.last_screen()));
  CHECK(after_abort.find("Running... (esc to cancel)") == std::string::npos);
  CHECK(after_abort.find("(cancelled)") != std::string::npos);

  // `!!` command renders with dim border while live.
  TypeText(ctrl, "!!sh " + script_path);
  PressKey(ctrl, Key::kEnter);
  std::string bang2_raw;
  std::string bang2_plain;
  while (pike::EventLoop::Now() < deadline) {
    bang2_raw = JoinTranscriptLines(renderer.last_screen());
    bang2_plain = pike::tui::StripAnsi(bang2_raw);
    if (bang2_plain.find("live-bash-out") != std::string::npos &&
        bang2_plain.find("Running... (esc to cancel)") != std::string::npos) {
      break;
    }
    const pike::OpId tick = (*runtime)->Loop().CreateOp();
    (void)(*runtime)->Loop().ScheduleTimerAfter(
        10ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
    (void)(*runtime)->Loop().RunUntil(tick, deadline);
  }
  CHECK(bang2_plain.find("Running... (esc to cancel)") != std::string::npos);
  CHECK(bang2_raw.find(dim_fg) != std::string::npos);

  PressKey(ctrl, Key::kEscape);
  ctrl.Stop();
}

TEST_CASE(
    "TuiController: double-bordered editor, scroll indicators, editorPaddingX, "
    "border tokens, and embedded spinner") {
  using namespace std::chrono_literals;

  SUBCASE(
      "double borders, paddingX, border tokens, scroll indicators, and "
      "spinner") {
    TempDir dir;
    REQUIRE(!dir.Path().empty());
    const std::string agent_dir = dir.Path() + "/agent";
    std::filesystem::create_directories(agent_dir);
    REQUIRE(WriteFile(
        agent_dir + "/config.json",
        R"({"tui":{"editor_padding_x": 2}, "default_thinking": "high"})"));

    const std::string sse_dir = dir.Path() + "/sse";
    std::filesystem::create_directories(sse_dir);
    const std::string turn0 =
        "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
        "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
        "\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";
    const std::string turn1 =
        "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\","
        "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
        "\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"type\":\"function\","
        "\"function\":{\"name\":\"bash\","
        "\"arguments\":\"{\\\"command\\\":\\\"sleep 1\\\"}\"}}]},"
        "\"finish_reason\":null}]}\n\n"
        "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\","
        "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
        "\"tool_calls\"}]}\n\n"
        "data: [DONE]\n\n";
    REQUIRE(WriteFile(sse_dir + "/turn-0.sse", turn0));
    REQUIRE(WriteFile(sse_dir + "/turn-1.sse", turn1));

    ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
    ScopedEnv env_models{"PIKE_MOCK_MODELS", std::string{kTwoModelCatalogJson}};
    ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
    ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
    ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
    ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
    ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
    ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent_dir};
    ScopedEnv env_tc{"PIKE_TRUE_COLOR", std::string{"1"}};

    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";

    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());
    if (!runtime.has_value()) {
      return;
    }

    std::string rendered_stream;
    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [&rendered_stream](std::string_view chunk) {
                                    rendered_stream += chunk;
                                  });
    renderer.SetSize(80, 24);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    const pike::tui::Theme dark = pike::tui::Theme::Dark(/*true_color=*/true);
    const std::string high_fg =
        dark.FgSgr(pike::tui::ThemeToken::kThinkingHigh);
    const std::string bash_fg = dark.FgSgr(pike::tui::ThemeToken::kBashMode);

    // Double borders with thinkingHigh color, editorPaddingX=2, no "> " gutter.
    TypeText(ctrl, "hello");
    const std::string screen_hello =
        JoinTranscriptLines(renderer.last_screen());
    const std::string plain_hello = pike::tui::StripAnsi(screen_hello);
    CHECK(screen_hello.find(high_fg) != std::string::npos);
    CHECK(plain_hello.find("> hello") == std::string::npos);
    CHECK(plain_hello.find("\n  hello") != std::string::npos);
    int border_rows = 0;
    for (const std::string& row : renderer.last_screen()) {
      const std::string p = pike::tui::StripAnsi(row);
      if (p.find("──────────") != std::string::npos) {
        ++border_rows;
      }
    }
    CHECK(border_rows >= 2);

    // Leading '!' switches border token to kBashMode and omits "! " gutter.
    PressKey(ctrl, Key::kCtrlC);
    TypeText(ctrl, "!ls");
    const std::string screen_bash = JoinTranscriptLines(renderer.last_screen());
    CHECK(screen_bash.find(bash_fg) != std::string::npos);
    CHECK(pike::tui::StripAnsi(screen_bash).find("\n  !ls") !=
          std::string::npos);

    // Scroll indicators `↑ N more` and `↓ N more` when content exceeds cap (7).
    PressKey(ctrl, Key::kCtrlC);
    for (int i = 1; i <= 12; ++i) {
      if (i > 1) {
        PressKey(ctrl, Key::kEnter, /*shift_mod=*/true);
      }
      TypeText(ctrl, "l" + std::to_string(i));
    }
    const std::string scrolled_bottom =
        pike::tui::StripAnsi(JoinTranscriptLines(renderer.last_screen()));
    CHECK(scrolled_bottom.find("↑ 5 more") != std::string::npos);

    for (int i = 0; i < 11; ++i) {
      PressKey(ctrl, Key::kUp);
    }
    const std::string scrolled_top =
        pike::tui::StripAnsi(JoinTranscriptLines(renderer.last_screen()));
    CHECK(scrolled_top.find("↓ 5 more") != std::string::npos);

    // Compacting embedded spinner (from /compact after turn 0).
    PressKey(ctrl, Key::kCtrlC);
    TypeText(ctrl, "first");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.State().status == pike::session::SessionStatus::kIdle);
    rendered_stream.clear();
    TypeText(ctrl, "/compact");
    PressKey(ctrl, Key::kEnter);
    CHECK(pike::tui::StripAnsi(rendered_stream).find("Compacting context...") !=
          std::string::npos);

    // Running embedded spinner advances Braille frames on 80ms EventLoop timer.
    TypeText(ctrl, "slow run");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.State().status == pike::session::SessionStatus::kRunning);
    const std::string initial_running =
        pike::tui::StripAnsi(JoinTranscriptLines(renderer.last_screen()));
    CHECK(initial_running.find("⠋ Working...") != std::string::npos);

    const auto find_spinner_top_border = [&]() -> std::optional<std::string> {
      for (const std::string& row : renderer.last_screen()) {
        const std::string p = pike::tui::StripAnsi(row);
        for (const std::string_view frame :
             {"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"}) {
          if (p.find(frame) != std::string::npos) {
            return p;
          }
        }
      }
      return std::nullopt;
    };

    const auto deadline = pike::EventLoop::Now() + 2s;
    bool saw_advanced_frame = false;
    while (!saw_advanced_frame && pike::EventLoop::Now() < deadline) {
      const std::string screen =
          pike::tui::StripAnsi(JoinTranscriptLines(renderer.last_screen()));
      for (const std::string_view frame :
           {"⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"}) {
        if (screen.find(std::string{frame} + " Working...") !=
            std::string::npos) {
          saw_advanced_frame = true;
          break;
        }
      }
      if (!saw_advanced_frame) {
        const pike::OpId tick = (*runtime)->Loop().CreateOp();
        (void)(*runtime)->Loop().ScheduleTimerAfter(
            20ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
        (void)(*runtime)->Loop().RunUntil(tick, deadline);
      }
    }
    CHECK(saw_advanced_frame);

    // Insert 12 short lines while running so the top border carries ↑ 5 more.
    for (int i = 1; i <= 12; ++i) {
      if (i > 1) {
        PressKey(ctrl, Key::kEnter, /*shift_mod=*/true);
      }
      TypeText(ctrl, "l" + std::to_string(i));
    }

    // Narrow top-border fallback with overflow drops "Working..." to keep
    // spinner + ↑ 5 more within 24 columns.
    ctrl.HandleResize(24, 24);
    if (const auto narrow_top = find_spinner_top_border();
        narrow_top.has_value()) {
      CHECK(pike::tui::VisibleWidth(*narrow_top) <= 24);
      CHECK(narrow_top->find("Working...") == std::string::npos);
      CHECK(narrow_top->find("↑ 5 more") != std::string::npos);
    } else {
      FAIL("expected spinner in narrow top border");
    }

    // Wide running spinner + scrolled editor overflow fit both Working... and
    // ↑ 5 more in the top border.
    ctrl.HandleResize(80, 24);
    if (const auto overflow_top = find_spinner_top_border();
        overflow_top.has_value()) {
      CHECK(overflow_top->find("Working...") != std::string::npos);
      CHECK(overflow_top->find("↑ 5 more") != std::string::npos);
    } else {
      FAIL("expected spinner alongside scroll overflow in top border");
    }

    rendered_stream.clear();
    PressKey(ctrl, Key::kEscape);
    bool saw_stopping =
        pike::tui::StripAnsi(rendered_stream).find("Stopping...") !=
        std::string::npos;
    while (ctrl.State().status == pike::session::SessionStatus::kRunning &&
           pike::EventLoop::Now() < deadline) {
      if (pike::tui::StripAnsi(rendered_stream).find("Stopping...") !=
          std::string::npos) {
        saw_stopping = true;
      }
      const pike::OpId tick = (*runtime)->Loop().CreateOp();
      (void)(*runtime)->Loop().ScheduleTimerAfter(
          10ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
      (void)(*runtime)->Loop().RunUntil(tick, deadline);
    }
    CHECK(saw_stopping);
    ctrl.Stop();
  }

  SUBCASE(
      "retry scheduled embeds warning spinner and countdown in top border") {
    TempDir dir;
    REQUIRE(!dir.Path().empty());

    ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
    ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
    ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
    ScopedEnv env_err{"PIKE_MOCK_ERROR",
                      std::string{"RateLimited:transient rate limit"}};
    ScopedEnv env_retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"2"}};
    ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
    ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
    ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};
    ScopedEnv env_tc{"PIKE_TRUE_COLOR", std::string{"1"}};

    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";

    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());
    if (!runtime.has_value()) {
      return;
    }

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(100, 24);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    TypeText(ctrl, "trigger retry");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.State().recovery.phase ==
            pike::session::RecoveryPhase::kRetryScheduled);

    const pike::tui::Theme dark = pike::tui::Theme::Dark(/*true_color=*/true);
    const std::string raw = JoinTranscriptLines(renderer.last_screen());
    const std::string plain = pike::tui::StripAnsi(raw);
    CHECK(raw.find(dark.FgSgr(pike::tui::ThemeToken::kWarning)) !=
          std::string::npos);
    CHECK(plain.find("Retrying (1/2) in ") != std::string::npos);
    CHECK(plain.find("(esc to cancel)") != std::string::npos);

    PressKey(ctrl, Key::kEscape);
    ctrl.Stop();
  }
}

TEST_CASE("TuiController: Pi queued messages display format") {
  using namespace std::chrono_literals;

  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string sse_dir = dir.Path() + "/sse";
  std::filesystem::create_directories(sse_dir);
  const std::string turn0 =
      "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"type\":\"function\","
      "\"function\":{\"name\":\"bash\","
      "\"arguments\":\"{\\\"command\\\":\\\"sleep 1\\\"}\"}}]},"
      "\"finish_reason\":null}]}\n\n"
      "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
      "\"tool_calls\"}]}\n\n"
      "data: [DONE]\n\n";
  REQUIRE(WriteFile(sse_dir + "/turn-0.sse", turn0));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
  ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());
  if (!runtime.has_value()) {
    return;
  }

  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [](std::string_view) {});
  renderer.SetSize(100, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  TypeText(ctrl, "start work");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.State().status == pike::session::SessionStatus::kRunning);

  TypeText(ctrl, "steer-msg");
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, "follow-msg");
  PressKey(ctrl, Key::kEnter, /*shift_mod=*/false, /*ctrl_mod=*/false,
           /*alt_mod=*/true);

  const std::string plain =
      pike::tui::StripAnsi(JoinTranscriptLines(renderer.last_screen()));
  CHECK(plain.find(" Steering: steer-msg") != std::string::npos);
  CHECK(plain.find(" Follow-up: follow-msg") != std::string::npos);
  CHECK(plain.find(" ↳ Alt+Up to edit all queued messages") !=
        std::string::npos);
  CHECK(plain.find("[steer]") == std::string::npos);
  CHECK(plain.find("[follow-up]") == std::string::npos);
  CHECK(plain.find("(Alt+Up restore)") == std::string::npos);

  PressKey(ctrl, Key::kEscape);
  const auto deadline = pike::EventLoop::Now() + 2s;
  while (ctrl.State().status == pike::session::SessionStatus::kRunning &&
         pike::EventLoop::Now() < deadline) {
    const pike::OpId tick = (*runtime)->Loop().CreateOp();
    (void)(*runtime)->Loop().ScheduleTimerAfter(
        10ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
    (void)(*runtime)->Loop().RunUntil(tick, deadline);
  }
  ctrl.Stop();
}

TEST_CASE(
    "TuiController: two-line aligned Pi footer with git branch, stats, cache "
    "hit rate, cost, context coloring, and provider fallback") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string repo = dir.Path() + "/repo";
  std::filesystem::create_directories(repo + "/.git");
  REQUIRE(WriteFile(repo + "/.git/HEAD", "ref: refs/heads/feat/footer\n"));

  const std::string sse_dir = dir.Path() + "/sse";
  std::filesystem::create_directories(sse_dir);
  const std::string turn0 =
      "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"content\":\"warn\"},\"finish_reason\":\"stop\"}],"
      "\"usage\":{\"prompt_tokens\":149000,\"completion_tokens\":1000,"
      "\"total_tokens\":150000,"
      "\"prompt_tokens_details\":{\"cached_tokens\":120000,"
      "\"cache_write_tokens\":10000},\"cost\":0.123}}\n\n"
      "data: [DONE]\n\n";
  const std::string turn1 =
      "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"content\":\"crit\"},\"finish_reason\":\"stop\"}],"
      "\"usage\":{\"prompt_tokens\":188000,\"completion_tokens\":2000,"
      "\"total_tokens\":190000,"
      "\"prompt_tokens_details\":{\"cached_tokens\":150000,"
      "\"cache_write_tokens\":0},\"cost\":0.050}}\n\n"
      "data: [DONE]\n\n";
  REQUIRE(WriteFile(sse_dir + "/turn-0.sse", turn0));
  REQUIRE(WriteFile(sse_dir + "/turn-1.sse", turn1));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::string{kTwoModelCatalogJson}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
  ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", repo};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};
  ScopedEnv env_tc{"PIKE_TRUE_COLOR", std::string{"1"}};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.runtime.model_pattern = "claude-sonnet-4-5:high";
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());
  if (!runtime.has_value()) {
    return;
  }

  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [](std::string_view) {});
  renderer.SetSize(120, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  TypeText(ctrl, "/name demo-session");
  PressKey(ctrl, Key::kEnter);

  const pike::tui::Theme dark = pike::tui::Theme::Dark(/*true_color=*/true);
  const std::string dim_fg = dark.FgSgr(pike::tui::ThemeToken::kDim);
  const std::string warn_fg = dark.FgSgr(pike::tui::ThemeToken::kWarning);
  const std::string err_fg = dark.FgSgr(pike::tui::ThemeToken::kError);

  {
    const auto& screen = renderer.last_screen();
    REQUIRE(screen.size() >= 2);
    const std::string l1 = pike::tui::StripAnsi(screen[screen.size() - 2]);
    const std::string l2_raw = screen[screen.size() - 1];
    const std::string l2 = pike::tui::StripAnsi(l2_raw);
    CHECK(l1.find("(feat/footer) • demo-session") != std::string::npos);
    CHECK(l2.find("?/200k (auto)") != std::string::npos);
    CHECK(l2.find("(anthropic) claude-sonnet-4-5 • high") != std::string::npos);
    CHECK(pike::tui::VisibleWidth(l2_raw) == 120);
  }

  TypeText(ctrl, "turn0");
  PressKey(ctrl, Key::kEnter);
  {
    const auto& screen = renderer.last_screen();
    REQUIRE(screen.size() >= 2);
    const std::string l2_raw = screen[screen.size() - 1];
    const std::string l2 = pike::tui::StripAnsi(l2_raw);
    CHECK(l2.find("↑19k") != std::string::npos);
    CHECK(l2.find("↓1.0k") != std::string::npos);
    CHECK(l2.find("R120k") != std::string::npos);
    CHECK(l2.find("W10k") != std::string::npos);
    CHECK(l2.find("CH80.5%") != std::string::npos);
    CHECK(l2.find("$0.123") != std::string::npos);
    CHECK(l2.find("75.0%/200k (auto)") != std::string::npos);
    CHECK(l2_raw.find(warn_fg + "75.0%/200k (auto)") != std::string::npos);
    CHECK(l2_raw.find(dim_fg + "(anthropic) claude-sonnet-4-5") !=
          std::string::npos);
  }

  TypeText(ctrl, "turn1");
  PressKey(ctrl, Key::kEnter);
  {
    const auto& screen = renderer.last_screen();
    REQUIRE(screen.size() >= 2);
    const std::string l2_raw = screen[screen.size() - 1];
    const std::string l2 = pike::tui::StripAnsi(l2_raw);
    CHECK(l2.find("95.0%/200k (auto)") != std::string::npos);
    CHECK(l2_raw.find(err_fg + "95.0%/200k (auto)") != std::string::npos);
  }

  ctrl.HandleResize(88, 24);
  {
    const auto& screen = renderer.last_screen();
    REQUIRE(screen.size() >= 2);
    const std::string l2 = pike::tui::StripAnsi(screen[screen.size() - 1]);
    CHECK(l2.find("(anthropic)") == std::string::npos);
    CHECK(l2.find("claude-sonnet-4-5 • high") != std::string::npos);
    CHECK(pike::tui::VisibleWidth(screen[screen.size() - 1]) <= 88);
  }

  ctrl.Stop();
}

TEST_CASE(
    "TuiController: tui.input.copy copies active selection before app.clear") {
  using namespace std::chrono_literals;

  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string agent = dir.Path() + "/agent";
  std::filesystem::create_directories(agent);
  REQUIRE(WriteFile(agent + "/config.json",
                    R"({"tui":{"fullscreen_copy_on_select":false}})"));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());

  auto now = pike::EventLoop::Deadline{pike::EventLoop::Milliseconds{1000}};
  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [](std::string_view) {});
  renderer.SetSize(100, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.SetClockForTest([&now]() { return now; });
  ctrl.Start();

  // Populate transcript with a response so fullscreen text selection exists.
  TypeText(ctrl, "hi");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.State().status == pike::session::SessionStatus::kIdle);

  // Drag across visible transcript area; copyOnSelect=false keeps selection.
  renderer.BeginSelection(0, 0);
  renderer.UpdateSelection(40, 15);
  const auto finished_sel = renderer.FinishSelection();
  REQUIRE(finished_sel.has_value());
  REQUIRE(!finished_sel->empty());
  REQUIRE(renderer.SelectedText().has_value());

  TypeText(ctrl, "keep draft");
  PressKey(ctrl, Key::kCtrlC);
  REQUIRE(host.clipboard_writes.size() == 1);
  CHECK(host.clipboard_writes[0] == *finished_sel);
  CHECK_FALSE(renderer.SelectedText().has_value());
  CHECK(ctrl.EditorText() == "keep draft");
  CHECK(ctrl.StatusMessage().find("copied selection") !=
        std::string_view::npos);
  CHECK_FALSE(ctrl.ExitRequested());

  // Next Ctrl+C (with no active selection) must clear editor and only arm exit,
  // proving the selection copy did not arm the double-Ctrl+C window.
  now += 100ms;
  PressKey(ctrl, Key::kCtrlC);
  CHECK(ctrl.EditorText().empty());
  CHECK(ctrl.StatusMessage() == "Press Ctrl+C again to exit");
  CHECK_FALSE(ctrl.ExitRequested());

  now += 100ms;
  PressKey(ctrl, Key::kCtrlC);
  CHECK(ctrl.ExitRequested());
  ctrl.Stop();
}

TEST_CASE(
    "TuiController: jump mode, Emacs word/kill/yank/undo, page motion, and "
    "history bindings") {
  using namespace std::chrono_literals;

  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string agent = dir.Path() + "/agent";
  std::filesystem::create_directories(agent);
  REQUIRE(WriteFile(agent + "/keybindings.json", R"json({
    "tui.editor.history_previous": "ctrl+p",
    "tui.editor.history_next": "ctrl+n"
  })json"));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::string{kTwoModelCatalogJson}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.runtime.model_scope_patterns = {"anthropic/*:high", "openai/*"};
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());

  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [](std::string_view) {});
  renderer.SetSize(100, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  // Submit two prompts to populate history; verify user-bound ctrl+p/ctrl+n
  // recall history on multi-line draft without cycling models.
  TypeText(ctrl, "hist-one");
  PressKey(ctrl, Key::kEnter);
  TypeText(ctrl, "hist-two");
  PressKey(ctrl, Key::kEnter);
  const std::string initial_model = ctrl.State().model;

  TypeText(ctrl, "line1");
  PressKey(ctrl, Key::kNewline);
  TypeText(ctrl, "line2");
  PressKey(ctrl, Key::kCtrlP);
  CHECK(ctrl.EditorText() == "hist-two");
  CHECK(ctrl.State().model == initial_model);
  PressKey(ctrl, Key::kCtrlP);
  CHECK(ctrl.EditorText() == "hist-one");
  PressKey(ctrl, Key::kCtrlN);
  CHECK(ctrl.EditorText() == "hist-two");
  PressKey(ctrl, Key::kCtrlN);
  CHECK(ctrl.EditorText() == "line1\nline2");

  // Clear editor and exercise Emacs word motion, deleteWordForward, kill-ring
  // yank / yankPop, and undo (with paste marker expansion).
  PressKey(ctrl, Key::kCtrlC);
  TypeText(ctrl, "alpha beta gamma");
  ctrl.HandleInputBytes(
      "\x1b"
      "b\x1b"
      "b");  // Alt+B twice -> before "beta"
  ctrl.HandleInputBytes(
      "\x1b"
      "d");  // Alt+D -> kills "beta"
  CHECK(ctrl.EditorText() == "alpha  gamma");
  // Break kill accumulation so Ctrl+U pushes a distinct entry onto kill ring.
  PressKey(ctrl, Key::kLeft);
  PressKey(ctrl, Key::kRight);
  PressKey(ctrl, Key::kCtrlU);  // kills "alpha "
  CHECK(ctrl.EditorText() == " gamma");
  PressKey(ctrl, Key::kCtrlY);  // yanks "alpha "
  CHECK(ctrl.EditorText() == "alpha  gamma");
  ctrl.HandleInputBytes("\x1by");  // Alt+Y -> yankPop to "beta"
  CHECK(ctrl.EditorText() == "beta gamma");
  ctrl.HandleInputBytes("\x1f");  // Ctrl+- -> undo yankPop
  CHECK(ctrl.EditorText() == "alpha  gamma");

  // Jump forward (Ctrl+]), jump backward (Ctrl+Alt+]), Escape cancellation,
  // and coalesced bytes.
  PressKey(ctrl, Key::kCtrlC);
  TypeText(ctrl, "abracadabra");
  PressKey(ctrl, Key::kHome);
  CHECK(ctrl.EditorCursor() == 0);
  ctrl.HandleInputBytes(
      "\x1d"
      "c");  // Ctrl+] then 'c'
  CHECK(ctrl.EditorCursor() == 4);
  ctrl.HandleInputBytes(
      "\x1b\x1d"
      "b");  // Ctrl+Alt+] then 'b'
  CHECK(ctrl.EditorCursor() == 1);
  // Escape cancels pending jump mode without arming double-escape or aborting.
  ctrl.HandleInputBytes("\x1d");
  PressKey(ctrl, Key::kEscape);
  PressKey(ctrl, Key::kEscape);
  CHECK_FALSE(ctrl.Overlays().IsOpen());
  CHECK(ctrl.EditorText() == "abracadabra");

  // Ctrl+PageUp / Ctrl+PageDown moves cursor in fullscreen mode without
  // scrolling transcript.
  PressKey(ctrl, Key::kCtrlC);
  TypeText(ctrl, "L0\nL1\nL2\nL3\nL4\nL5\nL6\nL7\nL8");
  CHECK(ctrl.EditorCursor() == ctrl.EditorText().size());
  ctrl.HandleInputBytes("\x1b[5;5~");  // Ctrl+PageUp
  CHECK(ctrl.EditorCursor() < 12);
  ctrl.HandleInputBytes("\x1b[6;5~");  // Ctrl+PageDown
  CHECK(ctrl.EditorCursor() > 20);

  // Undo restores large paste payload.
  PressKey(ctrl, Key::kCtrlC);
  std::string big_paste;
  for (int i = 0; i < 12; ++i) {
    if (i > 0) big_paste.push_back('\n');
    big_paste += "item" + std::to_string(i);
  }
  ctrl.HandleInputBytes("\x1b[200~" + big_paste + "\x1b[201~");
  REQUIRE(ctrl.EditorText() == "[paste #1 +12 lines]");
  PressKey(ctrl, Key::kCtrlU);
  CHECK(ctrl.EditorText().empty());
  ctrl.HandleInputBytes("\x1f");  // Ctrl+-
  CHECK(ctrl.EditorText() == "[paste #1 +12 lines]");
  CHECK(ctrl.EditorExpandedText() == big_paste);

  ctrl.Stop();

  // In regular mode, bare PageUp/PageDown reaches
  // PromptEditor::MovePageUp/Down.
  TuiOptions reg_opts = opts;
  reg_opts.tui_mode = "regular";
  DifferentialRenderer reg_renderer(-1, TuiMode::kRegular,
                                    [](std::string_view) {});
  reg_renderer.SetSize(100, 24);
  FakeTerminalHost reg_host;
  TuiController reg_ctrl{**runtime, reg_renderer, reg_host, reg_opts};
  reg_ctrl.Start();
  TypeText(reg_ctrl, "r0\nr1\nr2\nr3\nr4\nr5\nr6\nr7\nr8");
  const std::size_t end_pos = reg_ctrl.EditorCursor();
  PressKey(reg_ctrl, Key::kPageUp);
  CHECK(reg_ctrl.EditorCursor() < end_pos);
  PressKey(reg_ctrl, Key::kPageDown);
  CHECK(reg_ctrl.EditorCursor() == end_pos);
  reg_ctrl.Stop();
}

TEST_CASE(
    "TuiController: autocompleteMaxVisible, PageUp/PageDown, fuzzy resource "
    "slash, and quoted paths") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string agent = dir.Path() + "/agent";
  std::filesystem::create_directories(agent + "/prompts");
  REQUIRE(WriteFile(agent + "/config.json",
                    R"({"tui":{"autocomplete_max_visible":3}})"));
  REQUIRE(WriteFile(agent + "/prompts/quick-review.md",
                    "---\ndescription: Quick code review\n---\nReview $1\n"));
  for (int i = 1; i <= 8; ++i) {
    REQUIRE(WriteFile(dir.Path() + "/item0" + std::to_string(i) + ".txt", "x"));
  }
  REQUIRE(WriteFile(dir.Path() + "/my file.txt", "hello"));
  std::filesystem::create_directories(dir.Path() + "/dir with space");
  REQUIRE(WriteFile(dir.Path() + "/dir with space/nested doc.md", "nested"));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());

  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [](std::string_view) {});
  renderer.SetSize(100, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  CHECK(ctrl.Overlays().AutocompleteMaxVisible() == 3);

  // Open @ completion and verify rendered dock shows at most 3 items.
  TypeText(ctrl, "@item0");
  REQUIRE(ctrl.Overlays().IsCompletionOpen());
  REQUIRE(ctrl.Overlays().CompletionItems().size() == 8);
  std::vector<std::string> dock_rows;
  ctrl.Overlays().AppendCompletionDock(dock_rows, pike::tui::Theme::Dark(false),
                                       80, 24, 1);
  CHECK(dock_rows.size() == 4);  // 1 header + 3 visible items

  // PageDown jumps by autocompleteMaxVisible (3), PageUp jumps back.
  CHECK(ctrl.Overlays().CompletionIndex() == 0);
  PressKey(ctrl, Key::kPageDown);
  CHECK(ctrl.Overlays().CompletionIndex() == 3);
  PressKey(ctrl, Key::kPageDown);
  CHECK(ctrl.Overlays().CompletionIndex() == 6);
  PressKey(ctrl, Key::kPageDown);
  CHECK(ctrl.Overlays().CompletionIndex() == 7);
  PressKey(ctrl, Key::kPageUp);
  CHECK(ctrl.Overlays().CompletionIndex() == 4);
  PressKey(ctrl, Key::kEscape);

  // /reload dynamically updates autocompleteMaxVisible.
  REQUIRE(WriteFile(agent + "/config.json",
                    R"({"tui":{"autocomplete_max_visible":2}})"));
  PressKey(ctrl, Key::kCtrlC);
  TypeText(ctrl, "/reload");
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.Overlays().AutocompleteMaxVisible() == 2);

  // Fuzzy resource slash command completion finds /quick-review; Tab
  // accepts the insertion without submitting the command.
  TypeText(ctrl, "/qrev");
  REQUIRE(ctrl.Overlays().IsCompletionOpen());
  REQUIRE(!ctrl.Overlays().CompletionItems().empty());
  CHECK(ctrl.Overlays().CompletionItems()[0].insert == "/quick-review");
  PressKey(ctrl, Key::kTab);
  CHECK(ctrl.EditorText() == "/quick-review ");
  CHECK(!ctrl.Overlays().IsCompletionOpen());

  // Quoted @"dir with space/" keeps caret inside closing quote so nested file
  // completion triggers, then accepting "@\"dir with space/nested doc.md\"".
  PressKey(ctrl, Key::kCtrlC);
  TypeText(ctrl, "read @\"dir sp");
  REQUIRE(ctrl.Overlays().IsCompletionOpen());
  REQUIRE(!ctrl.Overlays().CompletionItems().empty());
  CHECK(ctrl.Overlays().CompletionItems()[0].insert == "dir with space/");
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.EditorText() == "read @\"dir with space/\"");
  CHECK(ctrl.EditorCursor() == ctrl.EditorText().size() - 1);
  REQUIRE(ctrl.Overlays().IsCompletionOpen());
  REQUIRE(!ctrl.Overlays().CompletionItems().empty());
  CHECK(ctrl.Overlays().CompletionItems()[0].insert ==
        "dir with space/nested doc.md");
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.EditorText() == "read @\"dir with space/nested doc.md\"");
  CHECK(ctrl.EditorCursor() == ctrl.EditorText().size());

  ctrl.Stop();
}

TEST_CASE(
    "TuiController: fullscreen search (Ctrl+Shift+F), prompt jump + flash, "
    "half-page/line scroll, scrollbar drag, multi-click, and card click "
    "toggle") {
  using namespace std::chrono_literals;

  auto send_mouse = [](TuiController& ctrl, pike::tui::MouseEventKind kind,
                       int button, int x, int y) {
    ctrl.HandleInputEvent(InputEvent{
        .key = Key::kMouse,
        .mouse =
            pike::tui::MouseEvent{
                .kind = kind,
                .button = button,
                .x = x,
                .y = y,
            },
    });
  };

  SUBCASE(
      "fullscreen search lifecycle, button clicks, prompt jump + flash, and "
      "scroll keybindings") {
    TempDir dir;
    REQUIRE(!dir.Path().empty());
    const std::string agent_dir = dir.Path() + "/agent";
    std::filesystem::create_directories(agent_dir);
    REQUIRE(WriteFile(agent_dir + "/keybindings.json",
                      R"json({
                        "tui.alt_screen.half_page_up": "alt+u",
                        "tui.alt_screen.half_page_down": "alt+d",
                        "tui.alt_screen.line_up": "alt+k",
                        "tui.alt_screen.line_down": "alt+j"
                      })json"));

    const std::string sse_dir = dir.Path() + "/sse";
    std::filesystem::create_directories(sse_dir);
    auto make_long_turn = [](int idx, std::string_view tag) {
      std::string content;
      for (int line = 0; line < 10; ++line) {
        if (line > 0) content += "\\n";
        content += std::string{tag} + " line " + std::to_string(line);
        if (line == 4) {
          content += " needle_target";
        }
      }
      return "data: {\"id\":\"c" + std::to_string(idx) +
             "\",\"object\":\"chat.completion.chunk\","
             "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
             "\"content\":\"" +
             content +
             "\"},\"finish_reason\":\"stop\"}]}\n\n"
             "data: [DONE]\n\n";
    };
    REQUIRE(WriteFile(sse_dir + "/turn-0.sse", make_long_turn(0, "alpha")));
    REQUIRE(WriteFile(sse_dir + "/turn-1.sse", make_long_turn(1, "beta")));
    REQUIRE(WriteFile(sse_dir + "/turn-2.sse", make_long_turn(2, "gamma")));

    ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
    ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
    ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
    ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
    ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
    ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
    ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
    ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent_dir};
    ScopedEnv env_tc{"PIKE_TRUE_COLOR", std::string{"1"}};

    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";

    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());
    if (!runtime.has_value()) return;

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(90, 14);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.SetFlashDurationForTest(25ms);
    ctrl.Start();

    for (const std::string_view p :
         {"first prompt_word", "second prompt_word", "third prompt_word"}) {
      TypeText(ctrl, p);
      PressKey(ctrl, Key::kEnter);
    }

    // Half-page / line scroll via custom keybindings.
    PressKey(ctrl, Key::kHome, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.scroll_top() == 0);
    ctrl.HandleInputEvent(
        InputEvent{.key = Key::kModifiedChar, .text = "d", .alt = true});
    CHECK(renderer.scroll_top() > 0);
    const int after_half_down = renderer.scroll_top();
    ctrl.HandleInputEvent(
        InputEvent{.key = Key::kModifiedChar, .text = "j", .alt = true});
    CHECK(renderer.scroll_top() == after_half_down + 1);
    ctrl.HandleInputEvent(
        InputEvent{.key = Key::kModifiedChar, .text = "k", .alt = true});
    CHECK(renderer.scroll_top() == after_half_down);
    ctrl.HandleInputEvent(
        InputEvent{.key = Key::kModifiedChar, .text = "u", .alt = true});
    CHECK(renderer.scroll_top() == 0);

    // Jump to next/previous prompt with Ctrl+Down / Ctrl+Shift+Up & flash.
    // From scroll_top == 0 on the StartupHeader, Ctrl+Down jumps to Prompt 1/3
    // first, then advances through Prompt 2/3 and 3/3.
    PressKey(ctrl, Key::kDown, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.scroll_top() > 0);
    CHECK(renderer.flash_message() == "Prompt 1/3");
    CHECK(pike::tui::StripAnsi(renderer.last_screen()[0]).find("Prompt 1/3") !=
          std::string::npos);

    PressKey(ctrl, Key::kDown, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "Prompt 2/3");

    PressKey(ctrl, Key::kDown, /*shift=*/true, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "Prompt 3/3");

    PressKey(ctrl, Key::kDown, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "No next prompt");

    PressKey(ctrl, Key::kUp, /*shift=*/true, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "Prompt 2/3");
    PressKey(ctrl, Key::kUp, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "Prompt 1/3");
    PressKey(ctrl, Key::kUp, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "No previous prompt");

    // Auto-dismiss flash after timer expires.
    const pike::OpId flash_wait = (*runtime)->Loop().CreateOp();
    (void)(*runtime)->Loop().ScheduleTimerAfter(60ms, [&runtime, flash_wait]() {
      (*runtime)->Loop().Complete(flash_wait);
    });
    (void)(*runtime)->Loop().RunUntil(flash_wait, pike::EventLoop::Now() + 2s);
    CHECK(renderer.flash_message().empty());

    // Open fullscreen search (Ctrl+Shift+F) and verify placeholder & editor
    // isolation.
    PressKey(ctrl, Key::kCtrlF, /*shift=*/true, /*ctrl=*/true);
    CHECK(renderer.search_active());
    CHECK(pike::tui::StripAnsi(JoinTranscriptLines(renderer.last_screen()))
              .find("Find in transcript") != std::string::npos);

    TypeText(ctrl, "NEEDLE_TARGET");
    CHECK(ctrl.EditorText().empty());
    CHECK(renderer.search_match_count() == 3);
    CHECK(renderer.search_selected_index() == 0);

    const pike::tui::Theme dark = pike::tui::Theme::Dark(/*true_color=*/true);
    const std::string raw_search_screen =
        JoinTranscriptLines(renderer.last_screen());
    CHECK(raw_search_screen.find(dark.BgSgr(
              pike::tui::ThemeToken::kSearchMatchBg)) != std::string::npos);
    CHECK(raw_search_screen.find(dark.FgSgr(
              pike::tui::ThemeToken::kSearchMatchText)) != std::string::npos);

    // Cycle next / previous via Enter, Ctrl+G, Shift+Enter, Shift+Ctrl+G.
    PressKey(ctrl, Key::kEnter);
    CHECK(renderer.search_selected_index() == 1);
    PressKey(ctrl, Key::kCtrlG);
    CHECK(renderer.search_selected_index() == 2);
    PressKey(ctrl, Key::kNewline, /*shift=*/true);
    CHECK(renderer.search_selected_index() == 1);
    PressKey(ctrl, Key::kCtrlG, /*shift=*/true, /*ctrl=*/true);
    CHECK(renderer.search_selected_index() == 0);

    // Click ↑ and ↓ navigation buttons on the search box bottom border.
    int prev_x = -1, prev_y = -1, next_x = -1, next_y = -1;
    const auto& scr = renderer.last_screen();
    for (int y = 0; y < static_cast<int>(scr.size()); ++y) {
      for (int x = 0; x < renderer.columns(); ++x) {
        const int nav_dir = renderer.SearchNavDirectionAt(x, y);
        if (nav_dir < 0 && prev_x < 0) {
          prev_x = x;
          prev_y = y;
        } else if (nav_dir > 0 && next_x < 0) {
          next_x = x;
          next_y = y;
        }
      }
    }
    REQUIRE(prev_x >= 0);
    REQUIRE(next_x >= 0);
    send_mouse(ctrl, pike::tui::MouseEventKind::kPress, 0, next_x, next_y);
    CHECK(renderer.search_selected_index() == 1);
    send_mouse(ctrl, pike::tui::MouseEventKind::kPress, 0, prev_x, prev_y);
    CHECK(renderer.search_selected_index() == 0);

    // Escape closes search and returns keyboard focus to PromptEditor.
    PressKey(ctrl, Key::kEscape);
    CHECK_FALSE(renderer.search_active());
    TypeText(ctrl, "editor_ok");
    CHECK(ctrl.EditorText() == "editor_ok");

    ctrl.Stop();
  }

  SUBCASE("scrollbar drag and double/triple-click selection copy") {
    TempDir dir;
    REQUIRE(!dir.Path().empty());
    const std::string sse_dir = dir.Path() + "/sse";
    std::filesystem::create_directories(sse_dir);
    std::string body;
    for (int i = 0; i < 25; ++i) {
      if (i > 0) body += "\\n";
      body += "row_" + std::to_string(i) + " alpha_token beta_token";
    }
    const std::string turn0 =
        "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
        "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
        "\"content\":\"" +
        body +
        "\"},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";
    REQUIRE(WriteFile(sse_dir + "/turn-0.sse", turn0));

    ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
    ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
    ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
    ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
    ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
    ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
    ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
    ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};

    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";

    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());
    if (!runtime.has_value()) return;

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(80, 14);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    auto fake_now = pike::EventLoop::Deadline{};
    ctrl.SetClockForTest([&fake_now]() { return fake_now; });
    ctrl.Start();

    TypeText(ctrl, "go");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(renderer.scrollbar_shown());
    const int sb_x = renderer.columns() - 1;
    const int bottom_scroll = renderer.scroll_top();
    REQUIRE(bottom_scroll > 0);

    // Drag scrollbar to top without modifying clipboard.
    send_mouse(ctrl, pike::tui::MouseEventKind::kPress, 0, sb_x, 0);
    CHECK(renderer.scrollbar_dragging());
    send_mouse(ctrl, pike::tui::MouseEventKind::kDrag, 0, sb_x, 0);
    CHECK(renderer.scroll_top() < bottom_scroll);
    send_mouse(ctrl, pike::tui::MouseEventKind::kRelease, 0, sb_x, 0);
    CHECK_FALSE(renderer.scrollbar_dragging());
    CHECK(host.clipboard_writes.empty());

    // Scroll back to bottom so assistant rows containing "alpha_token" are
    // visible in the 14-row viewport below StartupHeader.
    PressKey(ctrl, Key::kEnd, /*shift=*/false, /*ctrl=*/true);

    // Find a screen row containing "alpha_token" and locate its column.
    int target_y = -1;
    int target_x = -1;
    std::string target_plain;
    for (int y = 0; y < renderer.transcript_viewport_height(); ++y) {
      const std::string p = pike::tui::StripAnsi(
          renderer.last_screen()[static_cast<std::size_t>(y)]);
      const std::size_t pos = p.find("alpha_token");
      if (pos != std::string::npos) {
        target_y = y;
        target_x = static_cast<int>(pos) + 2;
        target_plain =
            p.substr(0, static_cast<std::size_t>(renderer.columns() - 1));
        break;
      }
    }
    REQUIRE(target_y >= 0);
    REQUIRE(target_x >= 0);

    // Click 1 at t=1000ms (single clean click -> clears selection, no copy).
    fake_now += 1000ms;
    send_mouse(ctrl, pike::tui::MouseEventKind::kPress, 0, target_x, target_y);
    send_mouse(ctrl, pike::tui::MouseEventKind::kRelease, 0, target_x,
               target_y);
    CHECK(host.clipboard_writes.empty());

    // Click 2 at t+150ms -> double-click selects word "alpha_token".
    fake_now += 150ms;
    send_mouse(ctrl, pike::tui::MouseEventKind::kPress, 0, target_x, target_y);
    send_mouse(ctrl, pike::tui::MouseEventKind::kRelease, 0, target_x,
               target_y);
    REQUIRE(host.clipboard_writes.size() == 1);
    CHECK(host.clipboard_writes.back() == "alpha_token");

    // Click 3 at t+150ms -> triple-click selects entire document line.
    fake_now += 150ms;
    send_mouse(ctrl, pike::tui::MouseEventKind::kPress, 0, target_x, target_y);
    send_mouse(ctrl, pike::tui::MouseEventKind::kRelease, 0, target_x,
               target_y);
    REQUIRE(host.clipboard_writes.size() == 2);
    CHECK(host.clipboard_writes.back().find("alpha_token beta_token") !=
          std::string::npos);

    // Click after >400ms resets to click_count == 1 (does not copy).
    fake_now += 500ms;
    send_mouse(ctrl, pike::tui::MouseEventKind::kPress, 0, target_x, target_y);
    send_mouse(ctrl, pike::tui::MouseEventKind::kRelease, 0, target_x,
               target_y);
    CHECK(host.clipboard_writes.size() == 2);

    ctrl.Stop();
  }

  SUBCASE(
      "single-click toggles single tool or thinking card without toggling "
      "siblings; Ctrl+O/Ctrl+T clears category overrides") {
    TempDir dir;
    REQUIRE(!dir.Path().empty());
    const std::string agent_dir = dir.Path() + "/agent";
    std::filesystem::create_directories(agent_dir);
    REQUIRE(WriteFile(agent_dir + "/config.json",
                      R"({"tui":{"hide_thinking_block": true}})"));

    std::string alpha_body;
    std::string beta_body;
    for (int i = 1; i <= 18; ++i) {
      alpha_body += "alpha_line_" + std::to_string(i) + "\n";
      beta_body += "beta_line_" + std::to_string(i) + "\n";
    }
    REQUIRE(WriteFile(dir.Path() + "/alpha.txt", alpha_body));
    REQUIRE(WriteFile(dir.Path() + "/beta.txt", beta_body));

    const std::string sse_dir = dir.Path() + "/sse";
    std::filesystem::create_directories(sse_dir);
    const std::string turn0 =
        "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
        "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
        "\"tool_calls\":["
        "{\"index\":0,\"id\":\"call_1\",\"type\":\"function\",\"function\":"
        "{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"alpha.txt\\\"}\"}"
        "},"
        "{\"index\":1,\"id\":\"call_2\",\"type\":\"function\",\"function\":"
        "{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"beta.txt\\\"}\"}}"
        "]},\"finish_reason\":null}]}\n\n"
        "data: {\"id\":\"c0\",\"object\":\"chat.completion.chunk\","
        "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
        "\"tool_calls\"}]}\n\n"
        "data: [DONE]\n\n";
    const std::string turn1 =
        "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\","
        "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
        "\"reasoning_content\":\"secret_reasoning_line\","
        "\"content\":\"done reading\"},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";
    REQUIRE(WriteFile(sse_dir + "/turn-0.sse", turn0));
    REQUIRE(WriteFile(sse_dir + "/turn-1.sse", turn1));

    ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
    ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
    ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
    ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
    ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
    ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
    ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
    ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent_dir};

    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";

    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());
    if (!runtime.has_value()) return;

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(90, 80);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    TypeText(ctrl, "read both");
    PressKey(ctrl, Key::kEnter);
    const auto run_deadline = pike::EventLoop::Now() + 2s;
    while (ctrl.State().status == pike::session::SessionStatus::kRunning &&
           pike::EventLoop::Now() < run_deadline) {
      const pike::OpId tick = (*runtime)->Loop().CreateOp();
      (void)(*runtime)->Loop().ScheduleTimerAfter(
          5ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
      (void)(*runtime)->Loop().RunUntil(tick, run_deadline);
    }
    REQUIRE(ctrl.State().status == pike::session::SessionStatus::kIdle);

    const auto& meta = ctrl.Transcript().LastLayoutMeta();
    REQUIRE(meta.card_spans.size() == 3);
    if (meta.card_spans.size() != 3) {
      ctrl.Stop();
      return;
    }
    CHECK(meta.card_spans[0].is_tool);
    CHECK(meta.card_spans[1].is_tool);
    CHECK(meta.card_spans[2].is_thinking);

    auto screen_plain = [&]() {
      return pike::tui::StripAnsi(JoinTranscriptLines(renderer.last_screen()));
    };
    CHECK(screen_plain().find("alpha_line_18") == std::string::npos);
    CHECK(screen_plain().find("beta_line_18") == std::string::npos);
    CHECK(screen_plain().find("secret_reasoning_line") == std::string::npos);
    CHECK(screen_plain().find("Thinking...") != std::string::npos);

    // Click first tool card only -> alpha expands while beta stays collapsed!
    const int card1_y = meta.card_spans[0].start_row - renderer.scroll_top();
    REQUIRE(card1_y >= 0);
    send_mouse(ctrl, pike::tui::MouseEventKind::kPress, 0, 2, card1_y);
    send_mouse(ctrl, pike::tui::MouseEventKind::kRelease, 0, 2, card1_y);
    CHECK(screen_plain().find("alpha_line_18") != std::string::npos);
    CHECK(screen_plain().find("beta_line_18") == std::string::npos);

    // Click first tool card again -> collapses back.
    send_mouse(ctrl, pike::tui::MouseEventKind::kPress, 0, 2, card1_y);
    send_mouse(ctrl, pike::tui::MouseEventKind::kRelease, 0, 2, card1_y);
    CHECK(screen_plain().find("alpha_line_18") == std::string::npos);

    // Re-expand first tool card, and expand thinking card by clicking it.
    send_mouse(ctrl, pike::tui::MouseEventKind::kPress, 0, 2, card1_y);
    send_mouse(ctrl, pike::tui::MouseEventKind::kRelease, 0, 2, card1_y);
    const int think_y =
        ctrl.Transcript().LastLayoutMeta().card_spans[2].start_row -
        renderer.scroll_top();
    REQUIRE(think_y >= 0);
    send_mouse(ctrl, pike::tui::MouseEventKind::kPress, 0, 2, think_y);
    send_mouse(ctrl, pike::tui::MouseEventKind::kRelease, 0, 2, think_y);
    CHECK(screen_plain().find("alpha_line_18") != std::string::npos);
    CHECK(screen_plain().find("secret_reasoning_line") != std::string::npos);

    // Ctrl+O toggles global tools and clears per-tool overrides, leaving the
    // thinking card override intact.
    PressKey(ctrl, Key::kCtrlO);
    CHECK(ctrl.ExpandTools());
    CHECK(screen_plain().find("alpha_line_18") != std::string::npos);
    CHECK(screen_plain().find("beta_line_18") != std::string::npos);
    CHECK(screen_plain().find("secret_reasoning_line") != std::string::npos);

    PressKey(ctrl, Key::kCtrlO);
    CHECK_FALSE(ctrl.ExpandTools());
    CHECK(screen_plain().find("alpha_line_18") == std::string::npos);
    CHECK(screen_plain().find("beta_line_18") == std::string::npos);
    CHECK(screen_plain().find("secret_reasoning_line") != std::string::npos);

    // Ctrl+T clears thinking override and resets global thinking visibility.
    PressKey(ctrl, Key::kCtrlT);
    CHECK_FALSE(ctrl.HideThinking());
    CHECK(screen_plain().find("secret_reasoning_line") != std::string::npos);
    PressKey(ctrl, Key::kCtrlT);
    CHECK(ctrl.HideThinking());
    CHECK(screen_plain().find("secret_reasoning_line") == std::string::npos);

    ctrl.Stop();
  }

  SUBCASE(
      "prompt jump steps through multiple prompts clamped to the final "
      "screenful") {
    TempDir dir;
    REQUIRE(!dir.Path().empty());
    const std::string sse_dir = dir.Path() + "/sse";
    std::filesystem::create_directories(sse_dir);
    auto make_turn = [](int idx, int extra_paragraphs) {
      std::string content = "reply_" + std::to_string(idx);
      for (int i = 0; i < extra_paragraphs; ++i) {
        content += "\\n\\nparagraph_" + std::to_string(i);
      }
      return "data: {\"id\":\"c" + std::to_string(idx) +
             "\",\"object\":\"chat.completion.chunk\","
             "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
             "\"content\":\"" +
             content +
             "\"},\"finish_reason\":\"stop\"}]}\n\n"
             "data: [DONE]\n\n";
    };
    REQUIRE(WriteFile(sse_dir + "/turn-0.sse", make_turn(0, 12)));
    REQUIRE(WriteFile(sse_dir + "/turn-1.sse", make_turn(1, 0)));
    REQUIRE(WriteFile(sse_dir + "/turn-2.sse", make_turn(2, 0)));

    ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
    ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
    ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
    ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
    ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
    ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
    ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
    ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};

    TuiOptions opts;
    opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
    opts.tui_mode = "fullscreen";
    opts.use_theme = "dark";

    auto runtime = FrontendRuntime::Open(opts.runtime);
    REQUIRE(runtime.has_value());
    if (!runtime.has_value()) return;

    DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                  [](std::string_view) {});
    renderer.SetSize(80, 20);
    FakeTerminalHost host;
    TuiController ctrl{**runtime, renderer, host, opts};
    ctrl.Start();

    for (const std::string_view p :
         {"prompt_one", "prompt_two", "prompt_three"}) {
      TypeText(ctrl, p);
      PressKey(ctrl, Key::kEnter);
      const auto run_deadline = pike::EventLoop::Now() + 2s;
      while (ctrl.State().status == pike::session::SessionStatus::kRunning &&
             pike::EventLoop::Now() < run_deadline) {
        const pike::OpId tick = (*runtime)->Loop().CreateOp();
        (void)(*runtime)->Loop().ScheduleTimerAfter(
            5ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
        (void)(*runtime)->Loop().RunUntil(tick, run_deadline);
      }
      REQUIRE(ctrl.State().status == pike::session::SessionStatus::kIdle);
    }

    const auto& rows = ctrl.Transcript().LastLayoutMeta().prompt_rows;
    REQUIRE(rows.size() == 3);
    const int max_top = renderer.max_scroll_top();
    REQUIRE(max_top > 0);
    // Prompts 2 and 3 both start at >= max_top inside the bottom screenful.
    REQUIRE(rows[1] >= max_top);
    REQUIRE(rows[2] > rows[1]);

    // Stepping forward from top (StartupHeader at row 0) advances through all
    // prompts without stopping early when trailing prompts clamp to max_top.
    PressKey(ctrl, Key::kHome, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.scroll_top() == 0);
    PressKey(ctrl, Key::kDown, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "Prompt 1/3");
    PressKey(ctrl, Key::kDown, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "Prompt 2/3");
    PressKey(ctrl, Key::kDown, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "Prompt 3/3");
    PressKey(ctrl, Key::kDown, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "No next prompt");

    // Stepping backward from bottom (End / max_top) visits trailing prompts
    // without skipping them.
    PressKey(ctrl, Key::kEnd, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.scroll_top() == max_top);
    PressKey(ctrl, Key::kDown, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "No next prompt");
    PressKey(ctrl, Key::kUp, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "Prompt 3/3");
    PressKey(ctrl, Key::kUp, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "Prompt 2/3");
    PressKey(ctrl, Key::kUp, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "Prompt 1/3");
    PressKey(ctrl, Key::kUp, /*shift=*/false, /*ctrl=*/true);
    CHECK(renderer.flash_message() == "No previous prompt");

    ctrl.Stop();
  }
}

TEST_CASE(
    "TuiController: Batch 4 review fixes (jump-mode Ctrl+C, Ctrl+- undo "
    "after Ctrl+C, prefix-sharing slash completion)") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string agent = dir.Path() + "/agent";
  std::filesystem::create_directories(agent + "/prompts");
  REQUIRE(WriteFile(agent + "/prompts/new-pr.md",
                    "---\ndescription: Open PR helper\n---\nPR\n"));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", agent};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());

  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [](std::string_view) {});
  renderer.SetSize(100, 24);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  // 1. Ctrl+C cancels jump mode without clearing editor text or arming exit.
  TypeText(ctrl, "keep this text");
  ctrl.HandleInputBytes("\x1d");  // Ctrl+] -> jump forward mode
  PressKey(ctrl, Key::kCtrlC);
  CHECK(ctrl.EditorText() == "keep this text");
  CHECK_FALSE(ctrl.ExitRequested());

  // 2. Ctrl+C clears non-empty buffer and Ctrl+- (Undo) restores it.
  PressKey(ctrl, Key::kCtrlC);
  CHECK(ctrl.EditorText().empty());
  ctrl.HandleInputBytes("\x1f");  // Ctrl+-
  CHECK(ctrl.EditorText() == "keep this text");

  // 3. Exact slash command `/new` keeps completion open when `/new-pr` also
  //    starts with `/new`, whereas `/model` auto-closes when unique by prefix.
  PressKey(ctrl, Key::kCtrlC);
  TypeText(ctrl, "/new");
  REQUIRE(ctrl.Overlays().IsCompletionOpen());
  REQUIRE(ctrl.Overlays().CompletionItems().size() >= 2);
  CHECK(ctrl.Overlays().CompletionItems()[0].insert == "/new");
  CHECK(ctrl.Overlays().CompletionItems()[1].insert == "/new-pr");

  PressKey(ctrl, Key::kCtrlC);
  TypeText(ctrl, "/model");
  CHECK_FALSE(ctrl.Overlays().IsCompletionOpen());

  ctrl.Stop();
}

TEST_CASE(
    "TranscriptView: synthetic background job records render distinctly from "
    "user prompts") {
  const pike::tui::Theme theme = pike::tui::Theme::Dark(/*true_color=*/true);
  const std::string user_bg =
      theme.BgSgr(pike::tui::ThemeToken::kUserMessageBg);
  const std::string custom_bg =
      theme.BgSgr(pike::tui::ThemeToken::kCustomMessageBg);
  REQUIRE(!user_bg.empty());
  REQUIRE(!custom_bg.empty());

  pike::session::ReadModelBase base;
  base.records.push_back(pike::session::ReadRecord{
      .id = "u1",
      .record =
          pike::session::ConversationRecord{
              pike::session::UserPromptRecord{.text = "run build"}},
  });
  base.records.push_back(pike::session::ReadRecord{
      .id = "r1",
      .parent_id = "u1",
      .record =
          pike::session::ConversationRecord{
              pike::session::RuntimeContextDeltaRecord{
                  .kind = "resources_reload",
                  .content = "internal reload delta hidden",
              }},
  });
  base.records.push_back(pike::session::ReadRecord{
      .id = "bg1",
      .parent_id = "r1",
      .record =
          pike::session::ConversationRecord{
              pike::session::RuntimeContextDeltaRecord{
                  .kind = "background_job_completed",
                  .content =
                      "Background job bg_1 finished (exited with code 0; "
                      "wall_time_ms=120).\nCommand: make -j4\n\nbuild ok",
              }},
  });
  base.records.push_back(pike::session::ReadRecord{
      .id = "bg2",
      .parent_id = "bg1",
      .record =
          pike::session::ConversationRecord{
              pike::session::RuntimeContextDeltaRecord{
                  .kind = "background_job_cleanup",
                  .content =
                      "Terminated 1 running background job (session_closed);\n"
                      "- bg_2: sleep 30",
              }},
  });
  base.lineage = {"u1", "r1", "bg1", "bg2"};

  pike::tui::TranscriptView view;
  pike::tui::TranscriptRenderOptions opts;
  opts.output_pad = 1;
  opts.expand_tools = false;

  const std::string collapsed_raw =
      JoinTranscriptLines(view.Render(base, 80, theme, opts));
  const std::string collapsed_plain = pike::tui::StripAnsi(collapsed_raw);
  CHECK(collapsed_plain.find("run build") != std::string::npos);
  CHECK(collapsed_plain.find("internal reload delta hidden") ==
        std::string::npos);
  CHECK(collapsed_plain.find("[background]") != std::string::npos);
  CHECK(collapsed_plain.find("Background job bg_1 finished") !=
        std::string::npos);
  CHECK(collapsed_plain.find("Terminated 1 running background job") !=
        std::string::npos);
  CHECK(collapsed_raw.find(custom_bg) != std::string::npos);

  opts.expand_tools = true;
  const std::string expanded_plain = pike::tui::StripAnsi(
      JoinTranscriptLines(view.Render(base, 80, theme, opts)));
  CHECK(expanded_plain.find("build ok") != std::string::npos);
  CHECK(expanded_plain.find("bg_2: sleep 30") != std::string::npos);
}

TEST_CASE(
    "TuiController: background jobs keep input unlocked, project footer "
    "indicator, and /jobs stops active jobs") {
  using namespace std::chrono_literals;

  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string sse_dir = dir.Path() + "/sse";
  std::error_code ec;
  std::filesystem::create_directories(sse_dir, ec);

  const std::string turn0 =
      "data: "
      "{\"id\":\"chatcmpl-tui-bg-0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"tool_calls\":[{\"index\":0,\"id\":\"call_tui_bg\",\"type\":"
      "\"function\","
      "\"function\":{\"name\":\"bash\","
      "\"arguments\":\"{\\\"command\\\":\\\"sleep "
      "10\\\",\\\"background\\\":true}\"}}]},"
      "\"finish_reason\":\"tool_calls\"}]}\n\n"
      "data: [DONE]\n\n";
  const std::string turn1 =
      "data: "
      "{\"id\":\"chatcmpl-tui-bg-1\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"content\":\"Background job launched.\"},"
      "\"finish_reason\":\"stop\"}]}\n\n"
      "data: [DONE]\n\n";
  const std::string turn2 =
      "data: "
      "{\"id\":\"chatcmpl-tui-bg-2\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"content\":\"Interactive turn while bg runs.\"},"
      "\"finish_reason\":\"stop\"}]}\n\n"
      "data: [DONE]\n\n";
  REQUIRE(WriteFile(sse_dir + "/turn-0.sse", turn0));
  REQUIRE(WriteFile(sse_dir + "/turn-1.sse", turn1));
  REQUIRE(WriteFile(sse_dir + "/turn-2.sse", turn2));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
  ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};
  ScopedEnv env_state{"PIKE_STATE_DIR", dir.Path() + "/state"};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.runtime.background_tasks_enabled = true;
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());

  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [](std::string_view) {});
  renderer.SetSize(100, 26);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  auto pump_until = [&](const auto& pred,
                        std::chrono::milliseconds limit = 5000ms) {
    const auto deadline = pike::EventLoop::Now() + limit;
    while (!pred() && pike::EventLoop::Now() < deadline) {
      const pike::OpId tick = (*runtime)->Loop().CreateOp();
      (void)(*runtime)->Loop().ScheduleTimerAfter(
          15ms, [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
      (void)(*runtime)->Loop().RunUntil(tick, deadline);
    }
    return pred();
  };

  // Launch background job via Turn 1.
  TypeText(ctrl, "start bg daemon");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(pump_until([&]() {
    return ctrl.State().prompt_runs >= 1U && ctrl.State().turn_settled() &&
           ctrl.State().has_active_background_jobs();
  }));

  CHECK(ctrl.State().turn_settled());
  CHECK(ctrl.State().has_active_background_jobs());
  CHECK_FALSE(ctrl.State().quiescent());

  const std::string screen_with_bg =
      pike::tui::StripAnsi(JoinTranscriptLines(renderer.last_screen()));
  CHECK(screen_with_bg.find("Working...") == std::string::npos);
  CHECK(screen_with_bg.find("bg: 1 running") != std::string::npos);

  // Slash commands work while background job is running.
  TypeText(ctrl, "/name responsive-tui");
  PressKey(ctrl, Key::kEnter);
  CHECK(ctrl.State().session_name == "responsive-tui");

  // User prompts are accepted while background job is running.
  TypeText(ctrl, "chat while bg runs");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(pump_until([&]() {
    return ctrl.State().prompt_runs >= 2U && ctrl.State().turn_settled();
  }));
  CHECK(ctrl.State().has_active_background_jobs());

  // `/jobs` lists the running job and `/jobs stop bg_1` stops it cleanly.
  TypeText(ctrl, "/jobs");
  PressKey(ctrl, Key::kEnter);
  const std::string screen_after_jobs =
      pike::tui::StripAnsi(JoinTranscriptLines(renderer.last_screen()));
  CHECK(screen_after_jobs.find("bg_1") != std::string::npos);

  TypeText(ctrl, "/jobs stop bg_1");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(pump_until([&]() { return ctrl.State().quiescent(); }));
  CHECK_FALSE(ctrl.State().has_active_background_jobs());

  const std::string screen_quiescent =
      pike::tui::StripAnsi(JoinTranscriptLines(renderer.last_screen()));
  CHECK(screen_quiescent.find("bg: 1 running") == std::string::npos);

  ctrl.Stop();
}

TEST_CASE(
    "TuiController: Alt+Up restores user queued prompts while preserving "
    "synthetic background completions") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string sse_dir = dir.Path() + "/sse";
  std::filesystem::create_directories(sse_dir);

  const std::string turn0 =
      "data: "
      "{\"id\":\"chatcmpl-altup-0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"tool_calls\":[{\"index\":0,\"id\":\"call_bg_altup\","
      "\"type\":\"function\",\"function\":{\"name\":\"bash\","
      "\"arguments\":\"{\\\"command\\\":\\\"sleep 2.3; echo "
      "bg-survived-altup\\\",\\\"background\\\":true}\"}}]},"
      "\"finish_reason\":null}]}\n\n"
      "data: "
      "{\"id\":\"chatcmpl-altup-0\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
      "\"tool_calls\"}]}\n\n"
      "data: [DONE]\n\n";
  const std::string turn1 =
      "data: "
      "{\"id\":\"chatcmpl-altup-1\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"content\":\"Started background job.\"},"
      "\"finish_reason\":\"stop\"}]}\n\n"
      "data: [DONE]\n\n";
  const std::string turn2 =
      "data: "
      "{\"id\":\"chatcmpl-altup-2\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"tool_calls\":[{\"index\":0,\"id\":\"call_fg_altup\","
      "\"type\":\"function\",\"function\":{\"name\":\"bash\","
      "\"arguments\":\"{\\\"command\\\":\\\"sleep 0.9; echo "
      "fg-finished\\\"}\"}}]},"
      "\"finish_reason\":null}]}\n\n"
      "data: "
      "{\"id\":\"chatcmpl-altup-2\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
      "\"tool_calls\"}]}\n\n"
      "data: [DONE]\n\n";
  const std::string turn3 =
      "data: "
      "{\"id\":\"chatcmpl-altup-3\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"content\":\"Foreground finished.\"},"
      "\"finish_reason\":\"stop\"}]}\n\n"
      "data: [DONE]\n\n";
  const std::string turn4 =
      "data: "
      "{\"id\":\"chatcmpl-altup-4\",\"object\":\"chat.completion.chunk\","
      "\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\","
      "\"content\":\"Synthetic completion delivered.\"},"
      "\"finish_reason\":\"stop\"}]}\n\n"
      "data: [DONE]\n\n";
  REQUIRE(WriteFile(sse_dir + "/turn-0.sse", turn0));
  REQUIRE(WriteFile(sse_dir + "/turn-1.sse", turn1));
  REQUIRE(WriteFile(sse_dir + "/turn-2.sse", turn2));
  REQUIRE(WriteFile(sse_dir + "/turn-3.sse", turn3));
  REQUIRE(WriteFile(sse_dir + "/turn-4.sse", turn4));

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_models{"PIKE_MOCK_MODELS", std::nullopt};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", std::nullopt};
  ScopedEnv env_sse_dir{"PIKE_MOCK_SSE_DIR", sse_dir};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_agent{"PIKE_CONFIG_DIR", dir.Path() + "/agent"};
  ScopedEnv env_state{"PIKE_STATE_DIR", dir.Path() + "/state"};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.runtime.background_tasks_enabled = true;
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  auto runtime = FrontendRuntime::Open(opts.runtime);
  REQUIRE(runtime.has_value());

  DifferentialRenderer renderer(-1, TuiMode::kFullscreen,
                                [](std::string_view) {});
  renderer.SetSize(100, 26);
  FakeTerminalHost host;
  TuiController ctrl{**runtime, renderer, host, opts};
  ctrl.Start();

  auto pump_until = [&](const auto& pred, std::chrono::milliseconds limit =
                                              std::chrono::milliseconds{6000}) {
    const auto deadline = pike::EventLoop::Now() + limit;
    while (!pred() && pike::EventLoop::Now() < deadline) {
      const pike::OpId tick = (*runtime)->Loop().CreateOp();
      (void)(*runtime)->Loop().ScheduleTimerAfter(
          std::chrono::milliseconds{15},
          [&runtime, tick]() { (*runtime)->Loop().Complete(tick); });
      (void)(*runtime)->Loop().RunUntil(tick, deadline);
    }
    return pred();
  };

  // Launch background job (takes ~2s launch window to detach, then ~0.3s more
  // to finish).
  TypeText(ctrl, "start bg");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(pump_until([&]() {
    return ctrl.State().prompt_runs >= 1U && ctrl.State().turn_settled() &&
           ctrl.State().has_active_background_jobs();
  }));

  // Start foreground work (~0.9s) and queue a user follow-up while running.
  TypeText(ctrl, "run foreground");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(ctrl.State().status == pike::session::SessionStatus::kRunning);

  TypeText(ctrl, "user queued draft");
  PressKey(ctrl, Key::kAltEnter);

  // Wait until bg_1 finishes mid-run and queues its synthetic completion.
  REQUIRE(pump_until([&]() {
    bool has_user = false;
    bool has_synth = false;
    for (const auto& qp : ctrl.State().queued_prompts) {
      if (qp.synthetic) {
        has_synth = true;
      } else {
        has_user = true;
      }
    }
    return has_user && has_synth;
  }));

  // Alt+Up restores ONLY the user prompt to the editor and keeps the synthetic
  // completion in the queue.
  PressKey(ctrl, Key::kUp, /*shift_mod=*/false, /*ctrl_mod=*/false,
           /*alt_mod=*/true);
  CHECK(ctrl.EditorText() == "user queued draft");
  REQUIRE(ctrl.State().queued_prompts.size() == 1U);
  CHECK(ctrl.State().queued_prompts[0].synthetic == true);

  // Foreground run finishes and drains the preserved synthetic completion.
  REQUIRE(pump_until([&]() { return ctrl.State().quiescent(); }));

  bool saw_synthetic_record = false;
  for (const auto& rec : ctrl.State().records) {
    if (const auto* delta =
            std::get_if<pike::session::RuntimeContextDeltaRecord>(
                &rec.record)) {
      if (delta->kind == "background_job_completed" &&
          delta->content.find("bg-survived-altup") != std::string::npos) {
        saw_synthetic_record = true;
      }
    }
  }
  CHECK(saw_synthetic_record);

  ctrl.Stop();
}
