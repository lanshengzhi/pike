#include <doctest/doctest.h>

#include "Completion.hpp"
#include "DifferentialRenderer.hpp"
#include "OverlayController.hpp"
#include "TerminalHost.hpp"
#include "TerminalInput.hpp"
#include "TuiController.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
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
  ScopedEnv env_agent{"PIKE_AGENT_DIR", dir.Path() + "/agent"};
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
    CHECK(ctrl.StatusMessage().find("/exit") != std::string_view::npos);
    CHECK(ctrl.StatusMessage().find("/name") != std::string_view::npos);

    TypeText(ctrl, "/ses");
    CHECK(ctrl.Overlays().IsCompletionOpen());
    PressKey(ctrl, Key::kEnter);
    CHECK(!ctrl.Overlays().IsOpen());
    CHECK(ctrl.EditorText() == "/session");
    PressKey(ctrl, Key::kEnter);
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
  ScopedEnv env_agent{"PIKE_AGENT_DIR", dir.Path() + "/agent"};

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
  // succeed while running (aligned with pi).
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
  ScopedEnv env_agent{"PIKE_AGENT_DIR", dir.Path() + "/agent"};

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
  ScopedEnv env_agent{"PIKE_AGENT_DIR", dir.Path() + "/agent"};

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
