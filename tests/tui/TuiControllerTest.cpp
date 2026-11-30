#include "MockSse.hpp"
#include "TuiTestHarness.hpp"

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

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::frontend::FrontendRuntime;
using pike::test::FakeTerminalHost;
using pike::test::JoinLines;
using pike::test::MockProviderEnvironment;
using pike::test::OpenAiToolTurn;
using pike::test::OpenAiTurn;
using pike::test::PressKey;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::TryWriteFile;
using pike::test::TuiTestSession;
using pike::test::TypeText;
using pike::tui::DifferentialRenderer;
using pike::tui::InputEvent;
using pike::tui::Key;
using pike::tui::StripAnsi;
using pike::tui::TuiMode;
using pike::tui::TuiOptions;
using pike::tui::detail::OverlayKind;
using pike::tui::detail::TuiController;

constexpr const char* kTwoModels = R"([
  {"id":"claude-sonnet-4-5","name":"Claude Sonnet 4.5","provider":"anthropic","context_window":200000,"max_output_tokens":16384,"reasoning_levels":["low","medium","high"],"input_modalities":["text","image"]},
  {"id":"gpt-4o-mini","name":"GPT-4o mini","provider":"openai","context_window":128000,"max_output_tokens":16384,"input_modalities":["text"]}
])";

std::size_t CountStr(std::string_view hay, std::string_view needle) {
  std::size_t n = 0;
  for (std::size_t p = 0; (p = hay.find(needle, p)) != std::string_view::npos;
       p += needle.size()) {
    ++n;
  }
  return n;
}

}  // namespace

TEST_CASE(
    "TuiController: commands, overlays, shortcuts, host lifecycle, and running "
    "admission") {
  TempDir dir;
  const std::string agent = dir.Path() + "/agent";
  std::filesystem::create_directories(agent + "/prompts");
  REQUIRE(TryWriteFile(agent + "/prompts/new-pr.md",
                       "---\ndescription: PR\n---\nPR\n"));
  MockProviderEnvironment env{
      dir.Path(), agent, {.models = std::string{kTwoModels}}};
  ScopedEnv ed{"EDITOR", std::string{"fake-vim"}};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.runtime.model_scope_patterns = {"anthropic/*:high", "openai/*"};
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";

  SUBCASE(
      "slash completion, /name, /model, shortcuts, external editor, /copy, "
      "/quit, undo") {
    TuiTestSession s{opts};
    auto& ctrl = s.controller;
    auto& host = s.host;
    ctrl.Start();

    CHECK(pike::tui::FindBuiltinSlashCommand("/name")->allow_while_running);
    CHECK_FALSE(
        pike::tui::FindBuiltinSlashCommand("/new")->allow_while_running);

    // Prefix-sharing /new keeps completion open; /model auto-closes.
    TypeText(ctrl, "/new");
    REQUIRE(ctrl.Overlays().IsCompletionOpen());
    CHECK(ctrl.Overlays().CompletionItems().size() >= 2);
    PressKey(ctrl, Key::kCtrlC);
    TypeText(ctrl, "/model");
    CHECK_FALSE(ctrl.Overlays().IsCompletionOpen());
    PressKey(ctrl, Key::kCtrlC);

    // Tab completes without submit; Enter completes and submits.
    TypeText(ctrl, "/ses");
    PressKey(ctrl, Key::kTab);
    CHECK(ctrl.EditorText() == "/session ");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.StatusMessage().find("session ") != std::string_view::npos);

    TypeText(ctrl, "/name headless-test");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.State().session_name == "headless-test");

    // Ctrl+P cycles models & clamps thinking; Shift+Tab cycles thinking;
    // Ctrl+O/T toggle visibility.
    ctrl.HandleInputBytes("\x10");
    CHECK(ctrl.State().model == "gpt-4o-mini");
    CHECK(ctrl.State().thinking_level == "off");
    ctrl.HandleInputBytes("\x10");
    CHECK(ctrl.State().model == "claude-sonnet-4-5");
    CHECK(ctrl.State().thinking_level == "high");
    PressKey(ctrl, Key::kShiftTab);
    CHECK(ctrl.State().thinking_level == "off");
    PressKey(ctrl, Key::kCtrlO);
    CHECK(ctrl.ExpandTools());
    PressKey(ctrl, Key::kCtrlT);
    CHECK(ctrl.HideThinking());

    // Jump-mode Ctrl+C preserves text; Ctrl+C clears & Ctrl+- undoes.
    TypeText(ctrl, "keep this");
    ctrl.HandleInputBytes("\x1d");
    PressKey(ctrl, Key::kCtrlC);
    CHECK(ctrl.EditorText() == "keep this");
    PressKey(ctrl, Key::kCtrlC);
    CHECK(ctrl.EditorText().empty());
    ctrl.HandleInputBytes("\x1f");
    CHECK(ctrl.EditorText() == "keep this");

    // Ctrl+G external editor -> Enter submits -> keep-awake & notify -> /copy
    // -> /quit.
    PressKey(ctrl, Key::kCtrlG);
    CHECK(host.external_editor_cmd == "fake-vim");
    CHECK(ctrl.EditorText() == "edited prompt");
    PressKey(ctrl, Key::kEnter);
    CHECK(host.notify_turn_complete_count >= 1);
    CHECK_FALSE(host.keep_awake_active);

    TypeText(ctrl, "/copy");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(host.clipboard_writes.size() == 1);
    CHECK(host.clipboard_writes[0] == "Hello, world 🎉");

    TypeText(ctrl, "/quit");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.ExitRequested());
    CHECK(host.exit_code == std::optional<int>{0});
    ctrl.Stop();
  }

  SUBCASE(
      "running-state admission blocks /new while allowing /name and /session") {
    const std::string sse_dir = dir.Path() + "/sse-slow";
    std::filesystem::create_directories(sse_dir);
    REQUIRE(TryWriteFile(
        sse_dir + "/turn-0.sse",
        OpenAiToolTurn("c0", "call_1", "bash", R"({"command":"sleep 5"})")));
    ScopedEnv es{"PIKE_MOCK_SSE", std::nullopt};
    ScopedEnv ed2{"PIKE_MOCK_SSE_DIR", sse_dir};
    TuiTestSession s{opts};
    auto& ctrl = s.controller;
    ctrl.Start();

    TypeText(ctrl, "go");
    PressKey(ctrl, Key::kEnter);
    REQUIRE(ctrl.State().status == pike::session::SessionStatus::kRunning);
    CHECK(s.host.keep_awake_active);

    TypeText(ctrl, "/new");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.StatusMessage() == "a run is active; Esc/Ctrl+C interrupts");
    PressKey(ctrl, Key::kCtrlU);
    TypeText(ctrl, "/name live-name");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.State().session_name == "live-name");
    TypeText(ctrl, "/session");
    PressKey(ctrl, Key::kEnter);
    CHECK(ctrl.StatusMessage().starts_with("session "));

    PressKey(ctrl, Key::kEscape);
    const auto dl = pike::EventLoop::Now() + 2s;
    while (ctrl.State().status == pike::session::SessionStatus::kRunning &&
           pike::EventLoop::Now() < dl) {
      (void)pike::test::PumpTick(s.runtime->Loop(), dl, 10ms);
    }
    CHECK(ctrl.State().last_outcome == pike::session::RunOutcome::kAborted);
    CHECK_FALSE(s.host.keep_awake_active);
    CHECK(CountStr(StripAnsi(JoinLines(s.renderer.last_screen())),
                   "prompt run interrupted") == 1);
    ctrl.Stop();
  }
}

TEST_CASE(
    "TranscriptView: cards, OSC 133, output_pad cache, thinking, footers, and "
    "sanitization") {
  const auto theme = pike::tui::Theme::Dark(true);
  pike::session::ReadModelBase base;
  base.records = {
      {.id = "u1",
       .record =
           pike::session::UserPromptRecord{
               .text = "hello `code` world",
               .content_blocks = {pike::ai::ImageBlock{
                   .data = "AAAA", .mime_type = "image/png"}}}},
      {.id = "a1",
       .parent_id = "u1",
       .record = pike::session::AssistantTurnRecord{.text = "final answer",
                                                    .reasoning = "step *one*",
                                                    .stop_reason = "stop"}},
      {.id = "b1",
       .parent_id = "a1",
       .record =
           pike::session::UserBashRecord{
               .command = "echo hi", .output = "hi\n", .success = true}},
      {.id = "c1",
       .parent_id = "b1",
       .record =
           pike::session::CompactionBoundaryRecord{.summary = "sum",
                                                   .tokens_before = 12000}},
      {.id = "bs1",
       .parent_id = "c1",
       .record = pike::session::BranchSummaryRecord{.summary = "branch note"}},
  };
  base.lineage = {"u1", "a1", "b1", "c1", "bs1"};

  pike::tui::TranscriptView view;
  pike::tui::TranscriptRenderOptions opts;
  opts.output_pad = 1;
  opts.expand_tools = true;
  opts.caps.images = pike::tui::ImageProtocol::kNone;

  const auto lines = view.Render(base, 60, theme, opts);
  const std::string joined = JoinLines(lines);
  const std::string plain = StripAnsi(joined);
  CHECK(joined.find("\x1b]133;A\x07") != std::string::npos);
  CHECK(plain.find("you> ") == std::string::npos);
  CHECK(plain.find("assistant> ") == std::string::npos);
  CHECK(plain.find("[image image/png") != std::string::npos);
  CHECK(plain.find("final answer") != std::string::npos);
  CHECK(plain.find("$ echo hi") != std::string::npos);
  CHECK(plain.find("branch note") != std::string::npos);

  // output_pad invalidates cache; untrusted ANSI in active tool tail is
  // sanitized.
  const std::uint64_t misses = view.cache_misses();
  opts.output_pad = 3;
  (void)view.Render(base, 60, theme, opts);
  CHECK(view.cache_misses() > misses);

  base.status = pike::session::SessionStatus::kRunning;
  base.active_tools = {
      {.tool_call_id = "t1",
       .tool_name = "bash",
       .arguments_json = R"({"command":"echo \u001b]52;c;bad\u0007"})",
       .stdout_tail = "safe\x1b]52;c;evil\x07tail"}};
  const std::string live = JoinLines(view.Render(base, 60, theme, opts));
  CHECK(live.find("\x1b]52;") == std::string::npos);
}

TEST_CASE(
    "TuiController: Kitty/DA1 negotiation, OSC 0/9;4/7501, suspend, "
    "Ctrl+C/Esc, selection copy") {
  TempDir dir;
  const std::string ws = dir.Path() + "/proj-alpha";
  const std::string agent = dir.Path() + "/agent";
  std::filesystem::create_directories(ws);
  std::filesystem::create_directories(agent);
  REQUIRE(TryWriteFile(
      agent + "/config.json",
      R"({"tui":{"terminal":{"show_terminal_progress":true},"double_escape_action":"fork","fullscreen_copy_on_select":false}})"));
  MockProviderEnvironment env{ws, agent};
  ScopedEnv eps{"PIKE_PROGRAM_STATUS", std::nullopt};

  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "system";

  SUBCASE(
      "Kitty reply precedes DA1, switches ESC+CR to newline; DA1 fallback "
      "activates modifyOtherKeys") {
    std::string written;
    TuiTestSession s{opts, 100, 24, [&](std::string_view c) { written += c; }};
    auto& ctrl = s.controller;
    ctrl.Start();
    CHECK(written.find("\x1b[>7u\x1b[?u") < written.find("\x1b]10;?"));
    ctrl.HandleInputBytes("\x1b[?7u");
    CHECK(s.renderer.kitty_keyboard_active());
    CHECK_FALSE(s.renderer.modify_other_keys_active());
    ctrl.HandleInputBytes("\x1b\r");
    CHECK(ctrl.EditorText() == "\n");
    ctrl.Stop();

    TuiTestSession s2{opts};
    s2.controller.Start();
    s2.renderer.Suspend();
    s2.controller.HandleInputBytes("\x1b[?64;1c");
    CHECK_FALSE(s2.renderer.modify_other_keys_active());
    s2.renderer.Resume();
    s2.controller.HandleInputBytes("\x1b[?64;1c");
    CHECK(s2.renderer.modify_other_keys_active());
    s2.controller.Stop();
  }

  SUBCASE(
      "OSC 0 title sanitization, OSC 9;4 progress, OSC 7501 status, Ctrl+Z "
      "suspend") {
    opts.use_theme = "dark";
    std::string out;
    TuiTestSession s{opts, 100, 24, [&](std::string_view c) { out += c; }};
    auto& ctrl = s.controller;
    ctrl.Start();
    CHECK(out.find("\x1b]0;pike - proj-alpha\x07") != std::string::npos);

    out.clear();
    ctrl.HandleInputBytes("\x1b]7501;?\x1b\\");
    CHECK(s.renderer.program_status_supported());
    CHECK(out.find("\x1b]7501;state=idle:app=pike\x1b\\") != std::string::npos);

    REQUIRE(s.runtime->Session()
                .Submit(pike::session::SessionCommand{
                    pike::session::SetSessionName{.name = "a\x07"
                                                          "b"}})
                .has_value());
    CHECK(out.find("\x1b]0;pike - a b - proj-alpha\x07") != std::string::npos);

    out.clear();
    TypeText(ctrl, "hi");
    PressKey(ctrl, Key::kEnter);
    CHECK(out.find("\x1b]9;4;3\x07") != std::string::npos);
    CHECK(out.find("\x1b]9;4;0\x07") != std::string::npos);

    out.clear();
    ctrl.ShowOAuthPrompt("github", "https://example.com/auth");
    CHECK(out.find("state=blocked:app=pike:kind=auth:") != std::string::npos);

    PressKey(ctrl, Key::kCtrlZ);
    CHECK(s.host.suspend_process_count == 1);
    ctrl.HandleResumeAfterSuspend(90, 20);
    CHECK(s.renderer.columns() == 90);
    ctrl.Stop();
  }

  SUBCASE(
      "selection copy precedes Ctrl+C clear; double Ctrl+C exit; "
      "doubleEscapeAction") {
    opts.use_theme = "dark";
    auto now = pike::EventLoop::Deadline{10000ms};
    TuiTestSession s{opts};
    auto& ctrl = s.controller;
    ctrl.SetClockForTest([&now]() { return now; });
    ctrl.Start();

    TypeText(ctrl, "first prompt");
    PressKey(ctrl, Key::kEnter);

    // Active selection: Ctrl+C copies selection without clearing editor or
    // arming exit.
    s.renderer.BeginSelection(0, 0);
    s.renderer.UpdateSelection(40, 15);
    const auto sel = s.renderer.FinishSelection();
    REQUIRE(sel.has_value());
    TypeText(ctrl, "draft");
    PressKey(ctrl, Key::kCtrlC);
    REQUIRE(s.host.clipboard_writes.size() == 1);
    CHECK(s.host.clipboard_writes[0] == *sel);
    CHECK(ctrl.EditorText() == "draft");
    CHECK_FALSE(ctrl.ExitRequested());

    // Clear draft, then verify Esc on bash mode doesn't arm double-Escape,
    // while double Escape within 500ms opens /fork.
    PressKey(ctrl, Key::kCtrlU);
    TypeText(ctrl, "!echo hi");
    PressKey(ctrl, Key::kEscape);
    now += 100ms;
    PressKey(ctrl, Key::kEscape);
    CHECK_FALSE(ctrl.Overlays().IsOpen());
    now += 500ms;
    PressKey(ctrl, Key::kEscape);
    now += 200ms;
    PressKey(ctrl, Key::kEscape);
    CHECK(ctrl.Overlays().Kind() == OverlayKind::kFork);
    PressKey(ctrl, Key::kEscape);

    // Double Ctrl+C within 500ms exits; >=500ms resets window.
    now += 600ms;
    PressKey(ctrl, Key::kCtrlC);
    CHECK_FALSE(ctrl.ExitRequested());
    now += 500ms;
    PressKey(ctrl, Key::kCtrlC);
    CHECK_FALSE(ctrl.ExitRequested());
    now += 499ms;
    PressKey(ctrl, Key::kCtrlC);
    CHECK(ctrl.ExitRequested());
    ctrl.Stop();
  }
}

TEST_CASE(
    "TuiController: fullscreen search, prompt jump + flash, and custom scroll "
    "keybindings") {
  TempDir dir;
  const std::string agent = dir.Path() + "/agent";
  const std::string sse_dir = dir.Path() + "/sse";
  std::filesystem::create_directories(agent);
  std::filesystem::create_directories(sse_dir);
  REQUIRE(TryWriteFile(
      agent + "/keybindings.json",
      R"({"tui.alt_screen.half_page_up":"alt+u","tui.alt_screen.half_page_down":"alt+d","tui.alt_screen.line_up":"alt+k","tui.alt_screen.line_down":"alt+j"})"));
  auto make_turn = [](int i, std::string_view tag) {
    std::string body;
    for (int l = 0; l < 10; ++l) {
      if (l > 0) body += "\\n";
      body += std::string{tag} + " line " + std::to_string(l);
      if (l == 4) body += " needle_target";
    }
    return "data: {\"id\":\"c" + std::to_string(i) +
           "\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"" + body +
           "\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n";
  };
  REQUIRE(TryWriteFile(sse_dir + "/turn-0.sse", make_turn(0, "alpha")));
  REQUIRE(TryWriteFile(sse_dir + "/turn-1.sse", make_turn(1, "beta")));
  REQUIRE(TryWriteFile(sse_dir + "/turn-2.sse", make_turn(2, "gamma")));

  MockProviderEnvironment env{
      dir.Path(), agent, {.sse = std::nullopt, .sse_directory = sse_dir}};
  TuiOptions opts;
  opts.runtime.session = pike::session::SessionOpenSpec::InMemory();
  opts.tui_mode = "fullscreen";
  opts.use_theme = "dark";
  TuiTestSession s{opts, 90, 14};
  auto& ctrl = s.controller;
  auto& renderer = s.renderer;
  ctrl.SetFlashDurationForTest(25ms);
  ctrl.Start();

  for (const auto p : {"first prompt", "second prompt", "third prompt"}) {
    TypeText(ctrl, p);
    PressKey(ctrl, Key::kEnter);
  }

  // Custom scroll keybindings.
  PressKey(ctrl, Key::kHome, false, true);
  CHECK(renderer.scroll_top() == 0);
  ctrl.HandleInputEvent({.key = Key::kModifiedChar, .text = "d", .alt = true});
  const int half = renderer.scroll_top();
  CHECK(half > 0);
  ctrl.HandleInputEvent({.key = Key::kModifiedChar, .text = "j", .alt = true});
  CHECK(renderer.scroll_top() == half + 1);
  ctrl.HandleInputEvent({.key = Key::kModifiedChar, .text = "k", .alt = true});
  CHECK(renderer.scroll_top() == half);
  ctrl.HandleInputEvent({.key = Key::kModifiedChar, .text = "u", .alt = true});
  CHECK(renderer.scroll_top() == 0);

  // Prompt jump & flash auto-dismiss.
  PressKey(ctrl, Key::kDown, false, true);
  CHECK(renderer.flash_message() == "Prompt 1/3");
  PressKey(ctrl, Key::kDown, false, true);
  CHECK(renderer.flash_message() == "Prompt 2/3");
  PressKey(ctrl, Key::kUp, false, true);
  CHECK(renderer.flash_message() == "Prompt 1/3");
  const pike::OpId wait = s.runtime->Loop().CreateOp();
  (void)s.runtime->Loop().ScheduleTimerAfter(
      60ms, [&]() { s.runtime->Loop().Complete(wait); });
  (void)s.runtime->Loop().RunUntil(wait, pike::EventLoop::Now() + 2s);
  CHECK(renderer.flash_message().empty());

  // Fullscreen search lifecycle & keyboard/mouse nav.
  PressKey(ctrl, Key::kCtrlF, true, true);
  CHECK(renderer.search_active());
  TypeText(ctrl, "NEEDLE_TARGET");
  CHECK(ctrl.EditorText().empty());
  CHECK(renderer.search_match_count() == 3);
  PressKey(ctrl, Key::kEnter);
  CHECK(renderer.search_selected_index() == 1);
  PressKey(ctrl, Key::kNewline, true);
  CHECK(renderer.search_selected_index() == 0);
  PressKey(ctrl, Key::kEscape);
  CHECK_FALSE(renderer.search_active());
  TypeText(ctrl, "ok");
  CHECK(ctrl.EditorText() == "ok");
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
      JoinLines(view.Render(base, 80, theme, opts));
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
  const std::string expanded_plain =
      pike::tui::StripAnsi(JoinLines(view.Render(base, 80, theme, opts)));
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
  REQUIRE(TryWriteFile(sse_dir + "/turn-0.sse", turn0));
  REQUIRE(TryWriteFile(sse_dir + "/turn-1.sse", turn1));
  REQUIRE(TryWriteFile(sse_dir + "/turn-2.sse", turn2));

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
      pike::tui::StripAnsi(JoinLines(renderer.last_screen()));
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
      pike::tui::StripAnsi(JoinLines(renderer.last_screen()));
  CHECK(screen_after_jobs.find("bg_1") != std::string::npos);

  TypeText(ctrl, "/jobs stop bg_1");
  PressKey(ctrl, Key::kEnter);
  REQUIRE(pump_until([&]() { return ctrl.State().quiescent(); }));
  CHECK_FALSE(ctrl.State().has_active_background_jobs());

  const std::string screen_quiescent =
      pike::tui::StripAnsi(JoinLines(renderer.last_screen()));
  CHECK(screen_quiescent.find("bg: 1 running") == std::string::npos);

  ctrl.Stop();
}

TEST_CASE(
    "TuiController: Alt+Up restores user queued prompts while preserving "
    "synthetic background completions") {
  TempDir dir;
  REQUIRE(!dir.Path().empty());
  const std::string sse_dir = dir.Path() + "/sse";
  std::error_code ec;
  std::filesystem::create_directories(sse_dir, ec);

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
  REQUIRE(TryWriteFile(sse_dir + "/turn-0.sse", turn0));
  REQUIRE(TryWriteFile(sse_dir + "/turn-1.sse", turn1));
  REQUIRE(TryWriteFile(sse_dir + "/turn-2.sse", turn2));
  REQUIRE(TryWriteFile(sse_dir + "/turn-3.sse", turn3));
  REQUIRE(TryWriteFile(sse_dir + "/turn-4.sse", turn4));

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
