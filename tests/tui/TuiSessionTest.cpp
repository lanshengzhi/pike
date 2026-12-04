#include "../session/SessionTestFixture.hpp"
#include "LoopbackHttpServer.hpp"
#include "TestUtils.hpp"
#include "VirtualTerminal.hpp"

#include <doctest/doctest.h>

#include <pike/ai/ModelRuntime.hpp>
#include <pike/ai/ProviderTypes.hpp>
#include <pike/frontend/SessionChannel.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/session/RunOutcome.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/support/Json.hpp>
#include <pike/tui/TuiApp.hpp>
#include <pike/tui/TuiSession.hpp>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using pike::frontend::SessionChannel;
using pike::session::SessionOpenSpec;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::VirtualTerminal;
using pike::test::WriteFile;
using pike::tui::ClipboardPaste;
using pike::tui::TuiOptions;
using pike::tui::TuiSession;

std::size_t CountSubstr(std::string_view hay, std::string_view needle) {
  std::size_t n = 0;
  std::size_t pos = 0;
  while ((pos = hay.find(needle, pos)) != std::string_view::npos) {
    ++n;
    pos += needle.size();
  }
  return n;
}

std::string MakeTextSse(std::string_view text) {
  return "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"" +
         std::string{text} +
         "\"},\"finish_reason\":null}]}\n\n"
         "data: {\"choices\":[{\"index\":0,\"delta\":{},"
         "\"finish_reason\":\"stop\"}]}\n\n"
         "data: [DONE]\n\n";
}

struct MockToolCall {
  std::string_view id{};
  std::string_view name{};
  std::string_view args_json{};
};

std::string EscapeJsonString(std::string_view raw) {
  std::string escaped;
  escaped.reserve(raw.size() + 8);
  for (const char ch : raw) {
    if (ch == '"' || ch == '\\') {
      escaped.push_back('\\');
    }
    escaped.push_back(ch);
  }
  return escaped;
}

std::string MakeToolCallsSse(const std::vector<MockToolCall>& calls) {
  std::string out =
      "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[";
  for (std::size_t i = 0; i < calls.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    out += "{\"index\":" + std::to_string(i) + ",\"id\":\"" +
           std::string{calls[i].id} +
           "\",\"type\":\"function\",\"function\":{\"name\":\"" +
           std::string{calls[i].name} + "\",\"arguments\":\"" +
           EscapeJsonString(calls[i].args_json) + "\"}}";
  }
  out +=
      "]},\"finish_reason\":\"tool_calls\"}]}\n\n"
      "data: [DONE]\n\n";
  return out;
}

std::string MakeBashToolSse(std::string_view id, std::string_view args_json) {
  return MakeToolCallsSse({{.id = id, .name = "bash", .args_json = args_json}});
}

std::string MakeCodemodeArgs(std::string_view code,
                             std::optional<std::uint64_t> timeout_ms = {}) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("code", code);
  w.OptField("timeout_ms", timeout_ms);
  w.EndObject();
  return w.Finish();
}

std::string MakeCodemodeToolSse(std::string_view id, std::string_view code,
                                std::optional<std::uint64_t> timeout_ms = {}) {
  const std::string args = MakeCodemodeArgs(code, timeout_ms);
  return MakeToolCallsSse({{.id = id, .name = "codemode", .args_json = args}});
}

struct TuiHarness {
  TempDir workspace;
  TempDir config_dir;
  TempDir data_dir;
  TempDir sse_dir;
  ScopedEnv env_provider{"PIKE_PROVIDER", "mock"};
  ScopedEnv env_offline{"PIKE_OFFLINE", "1"};
  ScopedEnv env_config{"PIKE_CONFIG_DIR", config_dir.Path()};
  ScopedEnv env_data{"PIKE_DATA_DIR", data_dir.Path()};
  ScopedEnv env_clear_sse{"PIKE_MOCK_SSE", std::nullopt};
  ScopedEnv env_clear_sse_dir{"PIKE_MOCK_SSE_DIR", std::nullopt};
  std::optional<ScopedEnv> env_sse{};
  VirtualTerminal vt;
  std::unique_ptr<SessionChannel> channel;
  std::unique_ptr<TuiSession> session;

  explicit TuiHarness(const std::vector<std::string>& sse_turns = {},
                      TuiOptions options = {}, int cols = 100, int rows = 30)
      : vt(cols, rows) {
    if (sse_turns.empty()) {
      const std::string p = sse_dir.Path() + "/turn-0.sse";
      WriteFile(p, MakeTextSse("mock reply"));
      env_sse.emplace("PIKE_MOCK_SSE", p);
    } else if (sse_turns.size() == 1) {
      const std::string p = sse_dir.Path() + "/turn-0.sse";
      WriteFile(p, sse_turns[0]);
      env_sse.emplace("PIKE_MOCK_SSE", p);
    } else {
      for (std::size_t i = 0; i < sse_turns.size(); ++i) {
        WriteFile(sse_dir.Path() + "/turn-" + std::to_string(i) + ".sse",
                  sse_turns[i]);
      }
      env_sse.emplace("PIKE_MOCK_SSE_DIR", sse_dir.Path());
    }

    if (options.runtime.session.mode == SessionOpenSpec::Mode::kNew &&
        options.runtime.session.name.empty() &&
        options.runtime.session.session_arg.empty()) {
      options.runtime.session = SessionOpenSpec::New("tui-spec");
    }
    if (options.runtime.session.cwd.empty()) {
      options.runtime.session.cwd = workspace.Path();
    }
    if (options.runtime.resources.cwd.empty()) {
      options.runtime.resources.cwd = workspace.Path();
    }
    if (options.runtime.resources.config_dir.empty()) {
      options.runtime.resources.config_dir = config_dir.Path();
    }
    options.runtime.resources.project_trust_override = true;
    options.runtime.resources.has_ui = true;
    options.runtime.tools.no_mcp = true;
    options.runtime.offline = true;
    options.runtime.background_tasks_enabled = true;

    auto opened = SessionChannel::Open(options.runtime);
    REQUIRE(opened.has_value());
    channel = std::move(*opened);
    session = std::make_unique<TuiSession>(*channel, vt, options, cols, rows);
    session->Start();
  }

  ~TuiHarness() {
    if (session) {
      session->Stop();
    }
  }

  void Type(std::string_view bytes) { session->SendInputBytes(bytes); }
  void SubmitLine(std::string_view line) {
    Type(line);
    Type("\r");
  }
};

}  // namespace

TEST_CASE(
    "TuiSession: startup enters alt screen in fullscreen mode, handles "
    "resize, and exits cleanly on /quit or EOF") {
  SUBCASE("fullscreen startup, initial prompt, resize, and /quit") {
    TuiOptions opts;
    opts.tui_mode = "fullscreen";
    opts.initial_prompt = "prefilled text";
    TuiHarness h{{}, opts, 90, 24};

    CHECK(h.vt.AltScreen());
    CHECK(h.vt.Contains("prefilled text"));

    h.vt.Resize(110, 32);
    h.session->Resize(110, 32);
    CHECK(h.vt.Contains("prefilled text"));

    // Clear prefilled line via Ctrl+U and run /quit.
    h.Type("\x15");
    h.SubmitLine("/quit");
    CHECK(h.session->ExitRequested());
    CHECK(h.session->ExitCode() == 0);
    CHECK(h.vt.ExitCode() == 0);

    h.session->Stop();
    CHECK_FALSE(h.vt.AltScreen());
  }

  SUBCASE("regular mode stays on main screen and exits cleanly on EOF") {
    TuiOptions opts;
    opts.tui_mode = "regular";
    TuiHarness h{{}, opts, 90, 24};

    CHECK_FALSE(h.vt.AltScreen());
    h.session->HandleEof(0);
    CHECK(h.session->ExitRequested());
    CHECK(h.session->ExitCode() == 0);
  }
}

TEST_CASE(
    "TuiSession: prompt editing, bracketed paste, history recall, external "
    "editor, and clipboard paste") {
  SUBCASE(
      "typing, bracketed paste, and prompt submission trigger notifications "
      "and keep-awake") {
    TuiHarness h{{MakeTextSse("first answer")}};

    // Typing, backspace, and bracketed paste edit visible input buffer.
    h.Type("hellx\x7fo");
    CHECK(h.vt.Contains("hello"));
    h.Type("\x1b[200~ world\x1b[201~");
    CHECK(h.vt.Contains("hello world"));

    // Submit prompt and wait for streamed reply.
    h.Type("\r");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() && h.vt.Contains("first answer");
    }));
    CHECK(h.vt.Contains("hello world"));
    CHECK(h.vt.NotifyCount() >= 1);
    REQUIRE(!h.vt.KeepAwakeHistory().empty());
    CHECK(h.vt.KeepAwakeHistory().front() == true);
    CHECK(h.vt.KeepAwakeHistory().back() == false);
  }

  SUBCASE("up recalls the previous prompt") {
    TuiHarness h{{MakeTextSse("first answer")}};
    h.SubmitLine("hello world");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() && h.vt.Contains("first answer");
    }));

    // Up arrow recalls previous prompt into the live input buffer.
    h.Type("\x1b[A!");
    CHECK(h.vt.Contains("hello world!"));
  }

  SUBCASE("the external editor returns edited text and updates the viewport") {
    TuiHarness h{{MakeTextSse("unused reply")}};
    // Ctrl+G opens the editor with current input and returns to the resized
    // viewport.
    h.Type("hello world");
    ScopedEnv env_editor{"EDITOR", "vi"};
    h.vt.SetEditResult(std::string{"edited externally"});
    h.vt.SetOnEdit([&] { h.vt.Resize(112, 32); });
    h.Type("\x07");
    CHECK(h.vt.AltScreenDuringEdit() == false);
    CHECK(h.vt.AltScreen());
    CHECK(h.vt.LastEditorInitial() == "hello world");
    CHECK(h.vt.Contains("edited externally"));
    // Initial viewport was 100x30; row 31 (32nd row) is only populated if
    // the editor returns to the resized viewport.
    CHECK_FALSE(h.vt.Row(31).empty());
  }

  SUBCASE("clipboard paste inserts text") {
    TuiHarness h{{MakeTextSse("unused reply")}};
    // Ctrl+V inserts clipboard text into the prompt.
    h.vt.SetNextPaste(ClipboardPaste{
        .kind = ClipboardPaste::Kind::kText,
        .text = "pasted snippet",
    });
    h.Type("\x16");
    CHECK(h.vt.ClipboardReads() >= 1);
    CHECK(h.vt.Contains("pasted snippet"));
  }
}

TEST_CASE(
    "TuiSession: clipboard copying honors "
    "PIKE_CLIPBOARD_OSC52") {
  SUBCASE("enabled OSC 52 emits base64 payload on /copy") {
    ScopedEnv env_osc52{"PIKE_CLIPBOARD_OSC52", "1"};
    TuiHarness h{{MakeTextSse("first answer")}};

    h.SubmitLine("say hi");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() && h.vt.Contains("first answer");
    }));

    h.SubmitLine("/copy");
    bool saw_osc52 = false;
    for (const std::string& osc : h.vt.OscPayloads()) {
      if (osc == "52;c;Zmlyc3QgYW5zd2Vy") {
        saw_osc52 = true;
      }
    }
    CHECK(saw_osc52);
  }

  SUBCASE("disabled OSC 52 rejects /copy without emitting OSC 52 bytes") {
    ScopedEnv env_osc52{"PIKE_CLIPBOARD_OSC52", "0"};
    TuiHarness h{{MakeTextSse("first answer")}};

    h.SubmitLine("say hi");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() && h.vt.Contains("first answer");
    }));

    h.SubmitLine("/copy");
    for (const std::string& osc : h.vt.OscPayloads()) {
      CHECK(osc.rfind("52;c;", 0) != 0);
    }
    CHECK(h.vt.Contains("first answer"));
    CHECK_FALSE(h.session->ExitRequested());
  }
}

TEST_CASE(
    "TuiSession: tool execution renders sanitized output and background jobs "
    "keep input unlocked with /jobs control") {
  SUBCASE("bash tool output renders while stripping hostile terminal escapes") {
    TuiHarness h{{
        MakeBashToolSse(
            "c1",
            R"({"command":"printf 'safe-line \\033]52;c;ZXZpbA==\\007 ok\\n'"})"),
        MakeTextSse("tool finished"),
    }};

    h.SubmitLine("run tool");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() &&
             h.vt.Contains("tool finished");
    }));
    CHECK(h.vt.Contains("safe-line"));
    for (const std::string& osc : h.vt.OscPayloads()) {
      CHECK(osc.find("ZXZpbA==") == std::string::npos);
    }
  }

  SUBCASE(
      "background job keeps input unlocked, shows status indicator, and stops "
      "via /jobs") {
    TuiHarness h{{
        MakeBashToolSse("c_bg", R"({"command":"sleep 30","background":true})"),
        MakeTextSse("background started"),
    }};

    h.SubmitLine("launch bg");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().turn_settled() &&
             h.channel->Snapshot().has_active_background_jobs() &&
             h.vt.Contains("bg: 1 running");
    }));
    CHECK(h.vt.Contains("bg: 1 running"));

    // Interactive input stays unlocked while background job runs.
    h.Type("typing while bg runs");
    CHECK(h.vt.Contains("typing while bg runs"));

    // Clear buffer and stop active background jobs via `/jobs stop all`.
    h.Type("\x15");
    h.SubmitLine("/jobs stop all");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return !h.channel->Snapshot().has_active_background_jobs() &&
             !h.vt.Contains("bg: 1 running");
    }));
    CHECK(h.channel->Snapshot().quiescent());
    CHECK_FALSE(h.vt.Contains("bg: 1 running"));
  }
}

TEST_CASE(
    "TuiSession: slash commands, tab completion, overlays, OAuth prompt, and "
    "suspend/resume round-trip cleanly") {
  TuiHarness h{{MakeTextSse("overlay test reply")}};

  SUBCASE("tab completes slash commands") {
    // Tab completion expands `/he` to `/help`.
    h.Type("/he\t");
    CHECK(h.vt.Contains("/help"));
    h.Type("\x15");
  }

  SUBCASE("Escape closes command overlays without exiting") {
    constexpr std::pair<std::string_view, std::string_view> kOverlays[] = {
        {"/settings", "Settings"},  {"/model", "Select model"},
        {"/tree", "Session tree"},  {"/resume", "Select session"},
        {"/provider", "Providers"},
    };
    for (const auto& [command, title] : kOverlays) {
      CAPTURE(command);
      REQUIRE_FALSE(h.vt.Contains(title));
      h.SubmitLine(command);
      REQUIRE(h.vt.Contains(title));
      h.Type("\x1b");
      REQUIRE(pike::test::PumpUntil(h.channel->Loop(),
                                    [&] { return !h.vt.Contains(title); }));
      CHECK_FALSE(h.session->ExitRequested());
    }
  }

  SUBCASE("Escape returns from the theme picker to Settings") {
    h.SubmitLine("/settings");
    REQUIRE(h.vt.Contains("Color theme for the interface"));
    h.Type("\r");
    REQUIRE(h.vt.Contains("Settings › Theme"));
    h.Type("\x1b");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return !h.vt.Contains("Settings › Theme") &&
             h.vt.Contains("Color theme for the interface");
    }));
    h.Type("\x1b");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(),
                                  [&] { return !h.vt.Contains("Settings"); }));
    CHECK_FALSE(h.session->ExitRequested());
  }

  SUBCASE("slash commands name the session and start a fresh session") {
    // `/name` renames session and `/new` starts a fresh session.
    h.SubmitLine("/name spec-renamed");
    CHECK(h.channel->Snapshot().session_name == "spec-renamed");

    const std::string before_id = h.channel->Snapshot().session_id;
    h.SubmitLine("/new");
    CHECK(h.channel->Snapshot().session_id != before_id);
  }

  SUBCASE("the OAuth authorization URL is visible") {
    // OAuth prompt surfaces visibly without crashing.
    h.session->ShowOAuthPrompt("demo-mcp", "https://example.test/oauth");
    CHECK(h.vt.Contains("https://example.test/oauth"));
  }

  SUBCASE("resuming restores the fullscreen layout at the new size") {
    // Suspend restores the main screen until the session resumes.
    h.vt.SetOnSuspend([&] { h.vt.Resize(120, 34); });
    h.session->HandleSuspendSignal();
    CHECK(h.vt.SuspendCount() == 1);
    CHECK(h.vt.AltScreenDuringSuspend() == false);
    CHECK(h.vt.AltScreen());
    // Initial viewport was 100x30; row 33 (34th row) is only populated if
    // the session resumes at the new size.
    CHECK_FALSE(h.vt.Row(33).empty());
  }
}

TEST_CASE(
    "TuiSession: fullscreen viewport scrolling, scrollbar drag, and prompt "
    "jumping work with flash feedback") {
  auto make_numbered_lines = [](std::string_view prefix, int count) {
    std::string body;
    for (int i = 1; i <= count; ++i) {
      if (i > 1) body += "\\n";
      body += "- " + std::string{prefix} + "-" + (i < 10 ? "0" : "") +
              std::to_string(i);
    }
    return MakeTextSse(body);
  };

  TuiOptions opts;
  opts.tui_mode = "fullscreen";
  TuiHarness h{
      {make_numbered_lines("ALPHA", 14), make_numbered_lines("OMEGA", 14)},
      opts,
      80,
      16};

  h.SubmitLine("first question");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() && h.vt.Contains("ALPHA-14");
  }));

  h.SubmitLine("second question");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() && h.vt.Contains("OMEGA-14");
  }));

  // Following end shows the latest lines and hides the earliest lines behind a
  // visible scrollbar in the rightmost column.
  CHECK(h.vt.Contains("OMEGA-14"));
  CHECK_FALSE(h.vt.Contains("ALPHA-01"));
  int last_scrollbar_row = -1;
  for (int r = 0; r < h.vt.Rows(); ++r) {
    const std::string row = h.vt.Row(r);
    if (row.find("┃") != std::string::npos ||
        row.find("│") != std::string::npos) {
      last_scrollbar_row = r;
    }
  }
  REQUIRE(last_scrollbar_row >= 1);

  SUBCASE("Ctrl+Home and Ctrl+End move to transcript boundaries") {
    // Ctrl+Home scrolls to top (leaving bottom); Ctrl+End returns to bottom.
    h.Type("\x1b[1;5H");
    CHECK_FALSE(h.vt.Contains("OMEGA-14"));
    const std::string top_screen = h.vt.ScreenText();

    h.Type("\x1b[1;5F");
    CHECK(h.vt.Contains("OMEGA-14"));
    CHECK(h.vt.ScreenText() != top_screen);
  }

  SUBCASE("the mouse wheel scrolls the transcript") {
    // Wheel up hides the last transcript line and wheel down brings it back.
    h.Type("\x1b[<64;10;4M");
    CHECK_FALSE(h.vt.Contains("OMEGA-14"));
    h.Type("\x1b[<65;10;4M");
    CHECK(h.vt.Contains("OMEGA-14"));
  }

  SUBCASE("page keys scroll the transcript") {
    // PageUp and PageDown move the viewport independently of mouse input.
    h.Type("\x1b[5~");
    CHECK_FALSE(h.vt.Contains("OMEGA-14"));
    h.Type("\x1b[6~");
    CHECK(h.vt.Contains("OMEGA-14"));
  }

  SUBCASE("dragging the scrollbar moves the viewport") {
    // SGR mouse press/drag/release on the rightmost scrollbar column jumps the
    // viewport to the top and then back to the bottom.
    h.Type("\x1b[1;5H");
    const std::string top_screen = h.vt.ScreenText();
    h.Type("\x1b[1;5F");
    const std::string bottom_sb_row = std::to_string(last_scrollbar_row + 1);
    h.Type("\x1b[<0;80;1M\x1b[<32;80;1M\x1b[<0;80;1m");
    CHECK(h.vt.ScreenText() == top_screen);

    h.Type("\x1b[<0;80;1M\x1b[<32;80;" + bottom_sb_row + "M\x1b[<0;80;" +
           bottom_sb_row + "m");
    CHECK(h.vt.Contains("OMEGA-14"));
  }

  SUBCASE("previous prompt navigation flashes its destination") {
    // Ctrl+Up jumps to previous prompts and renders the transient flash
    // overlay.
    h.Type("\x1b[1;5A");
    CHECK(h.vt.Contains("2/2"));
    CHECK(h.vt.Contains("second question"));
    h.Type("\x1b[1;5A");
    CHECK(h.vt.Contains("1/2"));
    CHECK(h.vt.Contains("first question"));
    const std::string at_first = h.vt.ScreenText();
    h.Type("\x1b[1;5A");
    CHECK(h.vt.Contains("first question"));
    CHECK_FALSE(h.vt.Contains("OMEGA-14"));
    CHECK(h.vt.ScreenText() != at_first);
  }
}

TEST_CASE(
    "TuiSession: fullscreen mouse selection copies via OSC 52 and Escape "
    "clears selection") {
  ScopedEnv env_osc52{"PIKE_CLIPBOARD_OSC52", "1"};
  TuiOptions opts;
  opts.tui_mode = "fullscreen";
  TuiHarness h{{MakeTextSse("SelectionTarget alpha beta")}, opts, 90, 20};

  h.SubmitLine("show target");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() &&
           h.vt.Contains("SelectionTarget alpha beta");
  }));

  int target_row = -1;
  int target_col = -1;
  int alpha_col = -1;
  for (int r = 0; r < h.vt.Rows(); ++r) {
    const std::string line = h.vt.Row(r);
    const std::size_t pos = line.find("SelectionTarget");
    if (pos != std::string::npos) {
      target_row = r;
      target_col = static_cast<int>(pos);
      const std::size_t apos = line.find("alpha");
      if (apos != std::string::npos) {
        alpha_col = static_cast<int>(apos);
      }
      break;
    }
  }
  REQUIRE(target_row >= 0);
  REQUIRE(target_col >= 0);
  REQUIRE(alpha_col >= 0);

  auto sgr_mouse = [](int btn, int col_0, int row_0, char final_ch) {
    return "\x1b[<" + std::to_string(btn) + ";" + std::to_string(col_0 + 1) +
           ";" + std::to_string(row_0 + 1) + std::string(1, final_ch);
  };
  auto has_osc = [&](std::string_view expected) {
    for (const std::string& osc : h.vt.OscPayloads()) {
      if (osc == expected) return true;
    }
    return false;
  };

  SUBCASE("dragging copies the selected text") {
    // Drag-select "SelectionTarget" -> base64 "U2VsZWN0aW9uVGFyZ2V0".
    const int end_col = target_col + 15;
    h.Type(sgr_mouse(0, target_col, target_row, 'M') +
           sgr_mouse(32, end_col, target_row, 'M') +
           sgr_mouse(0, end_col, target_row, 'm'));
    CHECK(has_osc("52;c;U2VsZWN0aW9uVGFyZ2V0"));
  }

  SUBCASE("double-click copies the selected word") {
    // Double-click "alpha" -> base64 "YWxwaGE=".
    h.Type(sgr_mouse(0, alpha_col + 1, target_row, 'M') +
           sgr_mouse(0, alpha_col + 1, target_row, 'm') +
           sgr_mouse(0, alpha_col + 1, target_row, 'M') +
           sgr_mouse(0, alpha_col + 1, target_row, 'm'));
    CHECK(has_osc("52;c;YWxwaGE="));
  }

  SUBCASE(
      "triple-click copies the complete line and Escape clears the selection") {
    // Triple-click selects the entire rendered line
    // " SelectionTarget alpha beta" -> base64
    // "IFNlbGVjdGlvblRhcmdldCBhbHBoYSBiZXRh".
    REQUIRE(h.vt.Row(target_row).starts_with(" SelectionTarget alpha beta"));
    h.Type(sgr_mouse(0, target_col, target_row, 'M') +
           sgr_mouse(0, target_col, target_row, 'm') +
           sgr_mouse(0, target_col, target_row, 'M') +
           sgr_mouse(0, target_col, target_row, 'm') +
           sgr_mouse(0, target_col, target_row, 'M') +
           sgr_mouse(0, target_col, target_row, 'm'));
    CHECK(has_osc("52;c;IFNlbGVjdGlvblRhcmdldCBhbHBoYSBiZXRh"));

    // Escape clears the active selection so a subsequent Ctrl+C falls through
    // to two-press exit confirmation rather than copying again.
    auto count_osc52 = [&]() {
      std::size_t n = 0;
      for (const std::string& osc : h.vt.OscPayloads()) {
        if (osc.rfind("52;c;", 0) == 0) ++n;
      }
      return n;
    };
    const std::size_t osc52_before_escape = count_osc52();
    h.Type("\x1b[27u");
    h.Type("\x03");
    CHECK(count_osc52() == osc52_before_escape);
    CHECK_FALSE(h.session->ExitRequested());
    h.Type("\x03");
    CHECK(count_osc52() == osc52_before_escape);
    CHECK(h.session->ExitRequested());
    CHECK(h.vt.ExitCode() == 0);
  }
}

TEST_CASE(
    "TuiSession: fullscreen mouse selection snaps wide CJK boundaries without "
    "corrupting or shifting rows") {
  ScopedEnv env_osc52{"PIKE_CLIPBOARD_OSC52", "1"};
  TuiOptions opts;
  opts.tui_mode = "fullscreen";
  TuiHarness h{
      {MakeTextSse("| 项目 | 说明 |\\n| --- | --- |\\n"
                   "| ADR-0002 | 三阶段消息模型 + 单一 `ReadModel` |\\n"
                   "| ADR-0007 | 追加式 JSONL session store |\\n")},
      opts,
      90,
      20};

  h.SubmitLine("show summary");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() &&
           h.vt.Contains("三阶段消息模型") && h.vt.Contains("追加式 JSONL");
  }));

  int row_adr2 = -1;
  int row_adr7 = -1;
  for (int r = 0; r < h.vt.Rows(); ++r) {
    const std::string line = h.vt.Row(r);
    if (line.find("三阶段消息模型") != std::string::npos) {
      row_adr2 = r;
    } else if (line.find("追加式 JSONL") != std::string::npos) {
      row_adr7 = r;
    }
  }
  REQUIRE(row_adr2 >= 0);
  REQUIRE(row_adr7 > row_adr2);
  const std::string before_adr2 = h.vt.Row(row_adr2);
  const std::string before_adr7 = h.vt.Row(row_adr7);

  // Locate display column of '三' in `before_adr2` (ASCII + single-width box
  // drawing precedes it: " │ ADR-0002 │ ").
  const std::size_t san_byte = before_adr2.find("三");
  REQUIRE(san_byte != std::string::npos);
  int san_col = 0;
  for (std::size_t i = 0; i < san_byte;) {
    const unsigned char ch = static_cast<unsigned char>(before_adr2[i]);
    if (ch < 0x80) {
      ++i;
      ++san_col;
    } else if ((ch & 0xE0) == 0xC0) {
      i += 2;
      ++san_col;
    } else if ((ch & 0xF0) == 0xE0) {
      i += 3;
      ++san_col;  // Box-drawing '│' is single-width.
    } else {
      i += 4;
      ++san_col;
    }
  }
  // Display columns starting at san_col:
  //   '三': [san_col,     san_col + 2)
  //   '阶': [san_col + 2, san_col + 4)
  //   '段': [san_col + 4, san_col + 6)
  //   '消': [san_col + 6, san_col + 8)
  // On row_adr7, the same table column starts with:
  //   '追': [san_col,     san_col + 2)
  //   '加': [san_col + 2, san_col + 4)
  //   '式': [san_col + 4, san_col + 6)

  auto sgr_mouse = [](int btn, int col_0, int row_0, char final_ch) {
    return "\x1b[<" + std::to_string(btn) + ";" + std::to_string(col_0 + 1) +
           ";" + std::to_string(row_0 + 1) + std::string(1, final_ch);
  };
  auto last_osc52 = [&]() -> std::string {
    for (auto it = h.vt.OscPayloads().rbegin(); it != h.vt.OscPayloads().rend();
         ++it) {
      if (it->starts_with("52;c;")) {
        return *it;
      }
    }
    return {};
  };

  SUBCASE(
      "mid-glyph start and end expand to whole graphemes without shifting "
      "table borders") {
    // Start on right cell of '阶' (san_col + 3) and drag to right cell of '段'
    // (san_col + 5): previously replaced both wide chars with spaces and
    // shifted the rest of the table row left by 2 columns.
    h.vt.ClearRawOutput();
    h.Type(sgr_mouse(0, san_col + 3, row_adr2, 'M') +
           sgr_mouse(32, san_col + 5, row_adr2, 'M'));
    CHECK(h.vt.Row(row_adr2) == before_adr2);
    CHECK(h.vt.RawOutput().find("\x1b[7m阶段\x1b[27m") != std::string::npos);
    h.Type(sgr_mouse(0, san_col + 5, row_adr2, 'm'));
    CHECK(h.vt.Row(row_adr2) == before_adr2);
    // base64("阶段") = "6Zi25q61"
    CHECK(last_osc52() == "52;c;6Zi25q61");
  }

  SUBCASE("single-cell drag inside either half of a wide glyph selects it") {
    // Left half of '阶': [san_col + 2, san_col + 3)
    h.vt.ClearRawOutput();
    h.Type(sgr_mouse(0, san_col + 2, row_adr2, 'M') +
           sgr_mouse(32, san_col + 3, row_adr2, 'M'));
    CHECK(h.vt.Row(row_adr2) == before_adr2);
    CHECK(h.vt.RawOutput().find("\x1b[7m阶\x1b[27m") != std::string::npos);
    h.Type(sgr_mouse(0, san_col + 3, row_adr2, 'm'));
    // base64("阶") = "6Zi2"
    CHECK(last_osc52() == "52;c;6Zi2");

    // Right half of '段' dragged right-to-left to right half of '三':
    // raw [san_col + 1, san_col + 5) -> snaps to "三阶段".
    h.vt.ClearRawOutput();
    h.Type(sgr_mouse(0, san_col + 5, row_adr2, 'M') +
           sgr_mouse(32, san_col + 1, row_adr2, 'M'));
    CHECK(h.vt.Row(row_adr2) == before_adr2);
    CHECK(h.vt.RawOutput().find("\x1b[7m三阶段\x1b[27m") != std::string::npos);
    h.Type(sgr_mouse(0, san_col + 1, row_adr2, 'm'));
    // base64("三阶段") = "5LiJ6Zi25q61"
    CHECK(last_osc52() == "52;c;5LiJ6Zi25q61");
  }

  SUBCASE("multi-line drag across mid-glyph boundaries preserves both rows") {
    h.vt.ClearRawOutput();
    h.Type(sgr_mouse(0, san_col + 3, row_adr2, 'M') +
           sgr_mouse(32, san_col + 3, row_adr7, 'M'));
    CHECK(h.vt.Row(row_adr2) == before_adr2);
    CHECK(h.vt.Row(row_adr7) == before_adr7);
    h.Type(sgr_mouse(0, san_col + 3, row_adr7, 'm'));
    CHECK(h.vt.Row(row_adr2) == before_adr2);
    CHECK(h.vt.Row(row_adr7) == before_adr7);
    // Start row must begin at whole '阶' (no leading space) and end row must
    // include whole '加' (san_col + 3 is right cell of '加').
    const std::string osc = last_osc52();
    REQUIRE(osc.starts_with("52;c;"));
    // Verify the highlight on row_adr7 included whole "追加".
    CHECK(h.vt.RawOutput().find("追加\x1b[27m") != std::string::npos);
  }
}

TEST_CASE(
    "TuiSession: fullscreen transcript search finds UTF-8 matches, navigates "
    "matches, and handles resize and close cleanly") {
  auto make_utf8_body = []() {
    std::string body = "- CAFÉ-needle-one";
    for (int i = 1; i <= 20; ++i) {
      body += "\\n- filler-row-" + std::to_string(i);
    }
    body += "\\n- café-needle-two";
    return body;
  };
  auto open_utf8_search = [](TuiHarness& h) {
    h.SubmitLine("emit utf8 transcript");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() &&
             h.vt.Contains("café-needle-two");
    }));
    CHECK_FALSE(h.vt.Contains("CAFÉ-needle-one"));

    // Shift+Ctrl+F opens fullscreen search overlay.
    h.Type("\x1b[102;6u");
    CHECK(h.vt.Contains("Find in transcript"));

    // Case-insensitive UTF-8 query matches both lines and reveals matches.
    h.Type("café-needle");
    CHECK(h.vt.Contains("/2"));
  };

  SUBCASE("keyboard and mouse cycle between UTF-8 matches") {
    TuiOptions opts;
    opts.tui_mode = "fullscreen";
    TuiHarness h{{MakeTextSse(make_utf8_body())}, opts, 80, 16};
    open_utf8_search(h);

    // Enter cycles to the other match, scrolling to reveal CAFÉ-needle-one.
    const bool initially_showing_one = h.vt.Contains("CAFÉ-needle-one");
    h.Type("\r");
    if (initially_showing_one) {
      CHECK(h.vt.Contains("café-needle-two"));
    } else {
      CHECK(h.vt.Contains("CAFÉ-needle-one"));
    }

    // Shift+Enter cycles back to the previous match.
    h.Type("\x1b[13;2u");
    if (initially_showing_one) {
      CHECK(h.vt.Contains("CAFÉ-needle-one"));
    } else {
      CHECK(h.vt.Contains("café-needle-two"));
    }

    // Clicking the search box's down-arrow nav button cycles to the next match.
    int nav_row = -1;
    int nav_col = -1;
    for (int r = 0; r < h.vt.Rows(); ++r) {
      const std::string line = h.vt.Row(r);
      const std::size_t pos = line.find("↓");
      if (pos != std::string::npos) {
        // Count display cells (UTF-8 codepoints in this ASCII+box-drawing row).
        int cell = 0;
        for (std::size_t i = 0; i < pos;) {
          const unsigned char ch = static_cast<unsigned char>(line[i]);
          std::size_t len = 1;
          if ((ch & 0xE0U) == 0xC0U) {
            len = 2;
          } else if ((ch & 0xF0U) == 0xE0U) {
            len = 3;
          } else if ((ch & 0xF8U) == 0xF0U) {
            len = 4;
          }
          i += len;
          ++cell;
        }
        nav_row = r;
        nav_col = cell;
        break;
      }
    }
    REQUIRE(nav_row >= 0);
    REQUIRE(nav_col >= 0);
    h.Type("\x1b[<0;" + std::to_string(nav_col + 1) + ";" +
           std::to_string(nav_row + 1) + "M");
    if (initially_showing_one) {
      CHECK(h.vt.Contains("café-needle-two"));
    } else {
      CHECK(h.vt.Contains("CAFÉ-needle-one"));
    }
  }

  SUBCASE("search survives resize and closes with Escape") {
    TuiOptions opts;
    opts.tui_mode = "fullscreen";
    TuiHarness h{{MakeTextSse(make_utf8_body())}, opts, 80, 16};
    open_utf8_search(h);

    // Resize while search is active keeps search box visible and valid.
    h.vt.Resize(96, 18);
    h.session->Resize(96, 18);
    CHECK(h.vt.Contains("/2"));

    // Escape closes the search box cleanly (wait for escape disambiguation).
    h.Type("\x1b");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(),
                                  [&] { return !h.vt.Contains("/2"); }));
    CHECK_FALSE(h.vt.Contains("Find in transcript"));
  }

  SUBCASE("regular mode disables fullscreen transcript search") {
    TuiOptions opts;
    opts.tui_mode = "fullscreen";
    TuiHarness h{{MakeTextSse("unused reply")}, opts, 80, 16};

    // Switching to regular mode via /settings exits alt-screen and disables
    // fullscreen search.
    h.SubmitLine("/settings");
    h.Type("TUI mode\r");
    CHECK_FALSE(h.vt.AltScreen());
    // First Escape clears the settings filter; second Escape closes Settings.
    h.Type("\x1b[27u\x1b[27u");
    CHECK_FALSE(h.vt.Contains("Type to filter"));
    h.Type("\x1b[102;6u");
    CHECK_FALSE(h.vt.Contains("Find in transcript"));
  }
}

TEST_CASE(
    "TuiSession: bash error cards distinguish tool-rendered failure output "
    "from framework validation errors live and after JSONL reload") {
  TuiHarness h{
      {
          MakeToolCallsSse({
              {.id = "sh_body",
               .name = "bash",
               .args_json =
                   R"({"command":"printf 'Error[%s]: %s\\n' lint bad-body-token; exit 3"})"},
              {.id = "sh_bad",
               .name = "bash",
               .args_json = R"({"command":"   "})"},
              {.id = "sh_bad_timeout",
               .name = "bash",
               .args_json =
                   R"({"timeout":"bad","command":"echo tolerant-cmd"})"},
          }),
          MakeTextSse("bash errors done"),
      },
      {},
      120,
      50,
  };

  h.SubmitLine("check bash errors");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() &&
           h.vt.Contains("bash errors done");
  }));

  // Shell output starting with
  // `Error[...]: ` is preserved verbatim alongside the typed `(exit 3)` status.
  CHECK(h.vt.Contains("Error[lint]: bad-body-token"));
  CHECK(h.vt.Contains("(exit 3)"));

  // The validation card displays the structured
  // `error_message` without leaking `Error[...]: ` prefixes, and tolerant
  // argument decoding preserves valid sibling fields (`command`) when another
  // field (`timeout`) fails type validation.
  const auto* validation =
      pike::test::FindRecord<pike::session::ToolExecutionRecord>(
          h.channel->Snapshot(),
          [](const auto& tool) { return tool.tool_call_id == "sh_bad"; });
  REQUIRE(validation != nullptr);
  const auto& error =
      std::get<pike::session::ToolExecutionRecord>(validation->record);
  CHECK_FALSE(error.success);
  CHECK(error.error_code == "InvalidArgument");
  REQUIRE_FALSE(error.error_message.empty());
  CHECK(h.vt.Contains(error.error_message));
  CHECK(h.vt.Contains("$ echo tolerant-cmd"));
  CHECK_FALSE(h.vt.Contains("Error[InvalidArgument]:"));
  CHECK_FALSE(h.vt.Contains("Error[ToolValidationFailed]:"));

  const std::string saved_locator = h.channel->Snapshot().session_locator;
  REQUIRE_FALSE(saved_locator.empty());

  // Reopen the persisted JSONL session in a fresh TuiSession and verify the
  // exact same error card rendering after reload.
  TuiOptions reload_opts;
  reload_opts.runtime.session.mode = SessionOpenSpec::Mode::kOpen;
  reload_opts.runtime.session.session_arg = saved_locator;
  reload_opts.runtime.session.cwd = h.workspace.Path();
  reload_opts.runtime.resources.cwd = h.workspace.Path();
  reload_opts.runtime.resources.config_dir = h.config_dir.Path();
  reload_opts.runtime.resources.project_trust_override = true;
  reload_opts.runtime.resources.has_ui = true;
  reload_opts.runtime.tools.no_mcp = true;
  reload_opts.runtime.offline = true;
  reload_opts.runtime.background_tasks_enabled = true;

  auto reopened = SessionChannel::Open(reload_opts.runtime);
  REQUIRE(reopened.has_value());
  VirtualTerminal vt2{120, 50};
  TuiSession reloaded_session{**reopened, vt2, reload_opts, 120, 50};
  reloaded_session.Start();

  CHECK(vt2.Contains("Error[lint]: bad-body-token"));
  CHECK(vt2.Contains("(exit 3)"));
  CHECK(vt2.Contains(error.error_message));
  CHECK(vt2.Contains("$ echo tolerant-cmd"));
  CHECK_FALSE(vt2.Contains("Error[InvalidArgument]:"));
  CHECK_FALSE(vt2.Contains("Error[ToolValidationFailed]:"));
  reloaded_session.Stop();
}

TEST_CASE(
    "TuiSession: built-in tool cards and /tree overlay share consistent "
    "rendering for read ranges, bash_stop, tool_search, file, search, and "
    "unknown tools") {
  SUBCASE("read ranges, write, edit, grep, find, ls, tool_search, unknown") {
    TuiOptions opts;
    opts.runtime.tools.tools = {"read", "write",     "edit",
                                "bash", "bash_stop", "grep",
                                "find", "ls",        "tool_search"};
    TuiHarness h{
        {
            MakeToolCallsSse({
                {.id = "w1",
                 .name = "write",
                 .args_json =
                     R"({"path":"sample.txt","content":"a\nb\nc\nd\ne\n"})"},
                {.id = "r1",
                 .name = "read",
                 .args_json = R"({"path":"sample.txt","offset":2,"limit":3})"},
                {.id = "r2",
                 .name = "read",
                 .args_json = R"({"path":"sample.txt","offset":-2})"},
                {.id = "r3",
                 .name = "read",
                 .args_json =
                     R"({"file_path":"legacy.txt","offset":"10","limit":"5"})"},
                {.id = "e1",
                 .name = "edit",
                 .args_json =
                     R"({"path":"sample.txt","edits":[{"old_text":"b","new_text":"B"}]})"},
                {.id = "g1",
                 .name = "grep",
                 .args_json =
                     R"({"pattern":"B","path":"sample.txt","limit":5})"},
                {.id = "f1",
                 .name = "find",
                 .args_json = R"({"pattern":"*.txt","path":".","limit":5})"},
                {.id = "l1",
                 .name = "ls",
                 .args_json = R"({"path":".","limit":10})"},
                {.id = "ts1",
                 .name = "tool_search",
                 .args_json = R"({"query":"github issues","limit":4})"},
                {.id = "u1",
                 .name = "mcp__demo__ping",
                 .args_json = R"({"target":"alpha"})"},
            }),
            MakeTextSse("all tools rendered"),
        },
        opts,
        120,
        110,
    };

    h.SubmitLine("exercise built-in tools");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() &&
             h.vt.Contains("all tools rendered");
    }));

    // Verify transcript cards for key built-in tools and generic fallback.
    CHECK(h.vt.Contains("read sample.txt:2-4"));
    CHECK(h.vt.Contains("read sample.txt:-2"));
    CHECK(h.vt.Contains("read legacy.txt:10-14"));
    CHECK(h.vt.Contains("grep /B/ in sample.txt limit 5"));
    CHECK(h.vt.Contains("find *.txt in . (limit 5)"));
    CHECK(h.vt.Contains("ls . (limit 10)"));
    CHECK(h.vt.Contains("tool_search github issues (limit 4)"));
    CHECK(h.vt.Contains("mcp__demo__ping target=\"alpha\""));

    // Open `/tree` overlay and verify unified built-in tool call previews.
    h.SubmitLine("/tree");
    CHECK(h.vt.Contains("[write: sample.txt]"));
    CHECK(h.vt.Contains("[read: sample.txt:2-4]"));
    CHECK(h.vt.Contains("[read: sample.txt:-2]"));
    CHECK(h.vt.Contains("[read: legacy.txt:10-14]"));
    CHECK(h.vt.Contains("[edit: sample.txt]"));
    CHECK(h.vt.Contains("[grep: /B/ in sample.txt]"));
    CHECK(h.vt.Contains("[find: *.txt in .]"));
    CHECK(h.vt.Contains("[ls: .]"));
    CHECK(h.vt.Contains("[tool_search: github issues]"));
    CHECK(h.vt.Contains("[mcp__demo__ping:"));
    h.Type("\x1b");
  }

  SUBCASE("bash_stop renders dedicated card and /tree preview") {
    TuiHarness h{
        {
            MakeToolCallsSse({
                {.id = "bg_start",
                 .name = "bash",
                 .args_json = R"({"command":"sleep 30","background":true})"},
            }),
            MakeToolCallsSse({
                {.id = "bg_stop",
                 .name = "bash_stop",
                 .args_json = R"({"id":"bg_1"})"},
            }),
            MakeTextSse("stopped job"),
        },
        {},
        120,
        40,
    };

    h.SubmitLine("start and stop bg job");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() && h.vt.Contains("stopped job");
    }));

    // Dedicated `bash_stop` card renders `bash_stop bg_1` (not generic `id=`).
    CHECK(h.vt.Contains("bash_stop bg_1"));
    CHECK_FALSE(h.vt.Contains("id=\"bg_1\""));

    // `/tree` renders structured `[bash_stop: bg_1]` preview.
    h.SubmitLine("/tree");
    CHECK(h.vt.Contains("[bash_stop: bg_1]"));
    h.Type("\x1b");
  }
}

TEST_CASE(
    "TuiSession: codemode completed card renders Script Stop, wall time, "
    "bounded previews, call summary, and toggles with Ctrl+O") {
  const std::string script =
      "// script-line-1\n"
      "await tools.write({ path: 'f1.txt', content: 'v1' });\n"
      "await tools.write({ path: 'f2.txt', content: 'v2' });\n"
      "await tools.write({ path: 'f3.txt', content: 'v3' });\n"
      "// script-line-5-hidden-when-collapsed\n"
      "await tools.write({ path: 'f4.txt', content: 'v4' });\n"
      "await tools.write({ path: 'f5.txt', content: 'v5' });\n"
      "await tools.write({ path: 'f6.txt', content: 'v6' });\n"
      "await tools.write({ path: 'f7.txt', content: 'v7' });\n"
      "const out = [];\n"
      "for (let i = 1; i <= 20; ++i) {\n"
      "  out.push('CM-OUT-' + String(i).padStart(2, '0'));\n"
      "}\n"
      "return out.join('\\n');\n";

  TuiHarness h{
      {
          MakeCodemodeToolSse("cm_done_1", script),
          MakeTextSse("codemode finished"),
      },
      {},
      120,
      70,
  };

  h.SubmitLine("run codemode");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() &&
           h.vt.Contains("codemode finished");
  }));

  // Dedicated codemode header with Script Stop, wall time, and call tally
  // (not generic `code=` fallback).
  CHECK(h.vt.Contains("codemode [completed]"));
  CHECK((h.vt.Contains("ms)") || h.vt.Contains("s)")));
  CHECK(h.vt.Contains("7 calls (7 ok)"));
  CHECK_FALSE(h.vt.Contains("code=\"// script-line-1"));

  // Collapsed view bounds script lines, recent nested calls, and output lines.
  CHECK(h.vt.Contains("// script-line-1"));
  CHECK_FALSE(h.vt.Contains("// script-line-5-hidden-when-collapsed"));
  CHECK(h.vt.Contains("2 earlier calls, Ctrl+O to expand"));
  CHECK(h.vt.Contains("[ok] write"));
  CHECK(h.vt.Contains("\"f7.txt\""));
  CHECK_FALSE(h.vt.Contains("\"f1.txt\""));
  CHECK(h.vt.Contains("CM-OUT-01"));
  CHECK_FALSE(h.vt.Contains("CM-OUT-20"));
  CHECK(h.vt.Contains("Ctrl+O to expand"));

  // Ctrl+O expands full script preview, earlier nested calls, and full output.
  h.Type("\x0f");
  CHECK(h.vt.Contains("// script-line-5-hidden-when-collapsed"));
  CHECK(h.vt.Contains("\"f1.txt\""));
  CHECK_FALSE(h.vt.Contains("2 earlier calls, Ctrl+O to expand"));
  CHECK(h.vt.Contains("CM-OUT-20"));

  // Pressing Ctrl+O again collapses the card back down.
  h.Type("\x0f");
  CHECK_FALSE(h.vt.Contains("// script-line-5-hidden-when-collapsed"));
  CHECK_FALSE(h.vt.Contains("\"f1.txt\""));
  CHECK_FALSE(h.vt.Contains("CM-OUT-20"));

  // `/tree` overlay shows structured `[codemode: ...]` preview.
  h.SubmitLine("/tree");
  CHECK(h.vt.Contains("[codemode: // script-line-1]"));
  h.Type("\x1b");
}

TEST_CASE(
    "TuiSession: codemode live card streams nested call progress and settles "
    "as an aborted card on Escape interrupt") {
  TuiOptions opts;
  opts.tui_mode = "fullscreen";
  TuiHarness h{
      {
          MakeCodemodeToolSse(
              "cm_live_abort",
              "// live-script-line-1\n"
              "// live-script-line-2\n"
              "// live-script-line-3\n"
              "// live-script-line-4\n"
              "// live-script-line-5-expanded-only\n"
              "await tools.write({ path: 'before_abort.txt', content: "
              "'persisted-ok' });\n"
              "try {\n"
              "  await tools.read({ path: 'missing-for-error.txt' });\n"
              "} catch (e) {}\n"
              "text('partial-live-output');\n"
              "await tools.bash({ command: 'exec sleep 30' });\n"),
      },
      opts,
      120,
      50,
  };

  h.SubmitLine("run live codemode");
  REQUIRE(pike::test::PumpUntil(
      h.channel->Loop(),
      [&] {
        return h.vt.Contains("[running] bash") && h.vt.Contains("[ok] write") &&
               h.vt.Contains("[error] read");
      },
      std::chrono::seconds{10}));

  CHECK(h.vt.Contains("codemode [running]"));
  CHECK(h.vt.Contains("3 calls (1 running, 1 ok, 1 error)"));
  CHECK(h.vt.Contains("// live-script-line-1"));
  CHECK_FALSE(h.vt.Contains("// live-script-line-5-expanded-only"));
  CHECK(h.vt.Contains("before_abort.txt"));
  CHECK(h.vt.Contains("missing-for-error.txt"));

  // Ctrl+O expands the running script preview live and toggles back cleanly.
  h.Type("\x0f");
  CHECK(h.vt.Contains("// live-script-line-5-expanded-only"));
  h.Type("\x0f");
  CHECK_FALSE(h.vt.Contains("// live-script-line-5-expanded-only"));

  // Interrupt running Script Execution via Escape and verify terminal Aborted
  // card renders Script Stop, cancelled nested call, partial output, and
  // status.
  h.Type("\x1b[27u");
  REQUIRE(pike::test::PumpUntil(
      h.channel->Loop(),
      [&] {
        return h.channel->Snapshot().quiescent() &&
               h.vt.Contains("codemode [aborted]");
      },
      std::chrono::seconds{10}));

  CHECK(h.channel->Snapshot().last_outcome ==
        pike::session::RunOutcome::kAborted);
  CHECK(h.channel->Snapshot().active_tools.empty());
  CHECK(h.vt.Contains("3 calls (1 ok, 1 error, 1 cancelled)"));
  CHECK(h.vt.Contains("[cancelled] bash"));
  CHECK(h.vt.Contains("partial-live-output"));
  CHECK(h.vt.Contains("(aborted)"));
}

TEST_CASE(
    "TuiSession: codemode error, validation, and Output Spill cards render "
    "sanitized details live and after JSONL reload") {
  const std::string err_args = MakeCodemodeArgs(
      "await tools.write({ path: 'err_side.txt', content: 'ok' });\n"
      "text('partial-err-out \\x1b]52;c;ZXZpbA==\\x07 clean');\n"
      "throw new Error('boom-from-script');\n");
  const std::string spill_args = MakeCodemodeArgs(
      "const out = [];\n"
      "for (let i = 1; i <= 2500; ++i) {\n"
      "  out.push('CM-SPILL-' + String(i).padStart(4, '0'));\n"
      "}\n"
      "return out.join('\\n');\n");

  TuiHarness h{
      {
          MakeToolCallsSse({
              {.id = "cm_err", .name = "codemode", .args_json = err_args},
              {.id = "cm_bad",
               .name = "codemode",
               .args_json = R"({"code":"   "})"},
              {.id = "cm_spill", .name = "codemode", .args_json = spill_args},
          }),
          MakeTextSse("codemode errors and spill done"),
      },
      {},
      140,
      90,
  };

  h.SubmitLine("check codemode errors and spill");
  REQUIRE(pike::test::PumpUntil(
      h.channel->Loop(),
      [&] {
        return h.channel->Snapshot().quiescent() &&
               h.vt.Contains("codemode errors and spill done");
      },
      std::chrono::seconds{15}));

  // Script error card shows Script Stop, partial output, diagnostic, call
  // summary, and strips hostile terminal escapes.
  CAPTURE(h.vt.ScreenText());
  CHECK(h.vt.Contains("codemode [script_error]"));
  CHECK(h.vt.Contains("1 call (1 ok)"));
  CHECK(h.vt.Contains("boom-from-script"));
  CHECK(h.vt.Contains("partial-err-out"));
  CHECK(h.vt.Contains("(script_error)"));
  for (const std::string& osc : h.vt.OscPayloads()) {
    CHECK(osc.find("ZXZpbA==") == std::string::npos);
  }

  // Framework validation error displays structured message without leaking
  // `Error[...]:` prefixes.
  const auto* validation =
      pike::test::FindRecord<pike::session::ToolExecutionRecord>(
          h.channel->Snapshot(),
          [](const auto& tool) { return tool.tool_call_id == "cm_bad"; });
  REQUIRE(validation != nullptr);
  const auto& bad_rec =
      std::get<pike::session::ToolExecutionRecord>(validation->record);
  CHECK_FALSE(bad_rec.success);
  REQUIRE_FALSE(bad_rec.error_message.empty());
  CHECK(h.vt.Contains(bad_rec.error_message));
  CHECK_FALSE(h.vt.Contains("Error[InvalidArgument]:"));
  CHECK_FALSE(h.vt.Contains("Error[ToolExecutionFailed]:"));

  // Spill card renders truncated metadata and the Output Spill path.
  const auto* spill_entry =
      pike::test::FindRecord<pike::session::ToolExecutionRecord>(
          h.channel->Snapshot(),
          [](const auto& tool) { return tool.tool_call_id == "cm_spill"; });
  REQUIRE(spill_entry != nullptr);
  const auto& spill_rec =
      std::get<pike::session::ToolExecutionRecord>(spill_entry->record);
  REQUIRE_FALSE(spill_rec.spilled_output_path.empty());
  CHECK(h.vt.Contains("codemode [completed]"));
  CHECK_FALSE(h.vt.Contains("[codemode completed in "));
  CHECK_FALSE(h.vt.Contains("[codemode script_error after "));
  CHECK(h.vt.Contains("CM-SPILL-0001"));
  CHECK(h.vt.Contains("(truncated; spill:"));
  CHECK(h.vt.Contains("cm_spill.log"));

  // Reopen the persisted JSONL session in a fresh TuiSession and verify the
  // exact same codemode error, validation, and spill cards render after reload.
  const std::string saved_locator = h.channel->Snapshot().session_locator;
  REQUIRE_FALSE(saved_locator.empty());

  TuiOptions reload_opts;
  reload_opts.runtime.session.mode = SessionOpenSpec::Mode::kOpen;
  reload_opts.runtime.session.session_arg = saved_locator;
  reload_opts.runtime.session.cwd = h.workspace.Path();
  reload_opts.runtime.resources.cwd = h.workspace.Path();
  reload_opts.runtime.resources.config_dir = h.config_dir.Path();
  reload_opts.runtime.resources.project_trust_override = true;
  reload_opts.runtime.resources.has_ui = true;
  reload_opts.runtime.tools.no_mcp = true;
  reload_opts.runtime.offline = true;
  reload_opts.runtime.background_tasks_enabled = true;

  auto reopened = SessionChannel::Open(reload_opts.runtime);
  REQUIRE(reopened.has_value());
  VirtualTerminal vt2{140, 90};
  TuiSession reloaded_session{**reopened, vt2, reload_opts, 140, 90};
  reloaded_session.Start();

  CHECK(vt2.Contains("codemode [script_error]"));
  CHECK(vt2.Contains("boom-from-script"));
  CHECK(vt2.Contains("(script_error)"));
  CHECK(vt2.Contains(bad_rec.error_message));
  CHECK_FALSE(vt2.Contains("Error[InvalidArgument]:"));
  CHECK(vt2.Contains("(truncated; spill:"));
  CHECK(vt2.Contains("cm_spill.log"));
  reloaded_session.Stop();
}

namespace {

struct LiveTuiHarness {
  TempDir workspace;
  TempDir config_dir;
  TempDir data_dir;
  TempDir state_dir;
  TempDir trace_dir;
  std::string trace_path{trace_dir.Path() + "/trace.sse"};
  ScopedEnv env_ant{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv env_oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv env_gem{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv env_goo{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv env_or{"OPENROUTER_API_KEY", std::nullopt};
  ScopedEnv env_provider{"PIKE_PROVIDER", std::nullopt};
  ScopedEnv env_offline{"PIKE_OFFLINE", std::nullopt};
  ScopedEnv env_agent_dir{"PIKE_AGENT_DIR", std::nullopt};
  ScopedEnv env_config{"PIKE_CONFIG_DIR", config_dir.Path()};
  ScopedEnv env_data{"PIKE_DATA_DIR", data_dir.Path()};
  ScopedEnv env_state{"PIKE_STATE_DIR", state_dir.Path()};
  ScopedEnv env_trace{"PIKE_TRACE", trace_path};
  VirtualTerminal vt;
  std::unique_ptr<SessionChannel> channel;
  std::unique_ptr<TuiSession> session;

  explicit LiveTuiHarness(std::string_view initial_config_json = {},
                          int cols = 120, int rows = 36)
      : vt(cols, rows) {
    if (!initial_config_json.empty()) {
      WriteFile(config_dir.Path() + "/config.json", initial_config_json);
    }
    TuiOptions options;
    options.tui_mode = "fullscreen";
    options.runtime.session = SessionOpenSpec::New("tui-live-providers");
    options.runtime.session.cwd = workspace.Path();
    options.runtime.resources.cwd = workspace.Path();
    options.runtime.resources.config_dir = config_dir.Path();
    options.runtime.resources.project_trust_override = true;
    options.runtime.resources.has_ui = true;
    options.runtime.tools.no_mcp = true;
    options.runtime.offline = false;
    options.runtime.background_tasks_enabled = true;

    auto opened = SessionChannel::Open(options.runtime);
    REQUIRE(opened.has_value());
    channel = std::move(*opened);
    session = std::make_unique<TuiSession>(*channel, vt, options, cols, rows);
    session->Start();
  }

  ~LiveTuiHarness() {
    if (session) {
      session->Stop();
    }
  }

  void Type(std::string_view bytes) { session->SendInputBytes(bytes); }
  void SubmitLine(std::string_view line) {
    Type(line);
    Type("\r");
  }
};

}  // namespace

TEST_CASE(
    "TuiSession: /provider add, test, reload, and remove hot-reload "
    "ModelRuntime with record_trace = false on probes") {
  LiveTuiHarness h;

  CHECK(h.vt.Contains("no provider (/provider)"));
  CHECK(h.vt.Contains("No providers configured"));

  std::size_t models_hits = 0;
  std::size_t chat_hits = 0;
  bool include_third_model = false;
  pike::testing::LoopbackHttpServer server{
      h.channel->Loop(),
      [&](std::string_view req) -> pike::testing::HttpResponseScript {
        if (req.starts_with("GET /v1/models")) {
          ++models_hits;
          std::string body =
              R"({"data":[{"id":"gw-alpha","context_length":128000,"supported_parameters":["reasoning"]},{"id":"gw-beta","context_length":64000})";
          if (include_third_model) {
            body += R"(,{"id":"gw-gamma","context_length":32000})";
          }
          body += "]}";
          return {.status = 200,
                  .headers = {{"Content-Type", "application/json"}},
                  .chunks = {std::move(body)}};
        }
        if (req.starts_with("POST /v1/chat/completions")) {
          ++chat_hits;
          return {.status = 200,
                  .headers = {{"Content-Type", "text/event-stream"}},
                  .chunks = {MakeTextSse("live gateway reply")}};
        }
        return {.status = 404, .status_text = "Not Found", .chunks = {"{}"}};
      }};
  REQUIRE(server.ok());

  // Open `/provider`, select `+ Add custom gateway` (last item after 4
  // presets).
  h.SubmitLine("/provider");
  REQUIRE(h.vt.Contains("Providers"));
  REQUIRE(h.vt.Contains("+ Add custom gateway"));
  const std::size_t preset_count =
      h.channel->Models().Catalog().ProviderStatuses().size();
  REQUIRE(preset_count >= 1);
  for (std::size_t i = 0; i < preset_count; ++i) {
    h.Type("\x1b[B");
  }
  h.Type("\r");
  REQUIRE(h.vt.Contains("Add custom gateway (1/4: Name)"));

  // Step 1: Name -> localgw
  h.SubmitLine("localgw");
  REQUIRE(h.vt.Contains("Add custom gateway (2/4: Base URL)"));

  // Step 2: Base URL -> loopback http://127.0.0.1:<port>/v1
  h.SubmitLine(server.BaseUrl() + "/v1");
  REQUIRE(h.vt.Contains("Add custom gateway (3/4: Wire protocol)"));

  // Step 3: Accept default OpenAI Chat Completions protocol.
  h.Type("\r");
  REQUIRE(h.vt.Contains("Add custom gateway (4/4: Authentication)"));

  // Step 4: Select Loopback no-auth (3rd choice: down, down, enter).
  h.Type("\x1b[B\x1b[B\r");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.vt.Contains("Added localgw") && h.vt.Contains("ready · 2 models");
  }));

  CHECK(models_hits == 1);
  // Probe MUST use `record_trace = false` over the shared HttpClient so
  // PIKE_TRACE contains zero HTTP request headers/bodies from `/v1/models`.
  const std::string trace_after_probe =
      pike::test::ReadFileOrEmpty(h.trace_path);
  CHECK(trace_after_probe.find("/v1/models") == std::string::npos);
  CHECK(trace_after_probe.find("gw-alpha") == std::string::npos);

  // Live ModelRuntime hot-reloaded immediately without secondary
  // ReloadProviders.
  const auto status = h.channel->Models().Catalog().FindProvider("localgw");
  REQUIRE(status.has_value());
  CHECK(status->ready);
  CHECK(status->model_count == 2);
  CHECK(h.channel->Models().Catalog().AvailableModels().size() == 2);

  // Navigate back to the top entry (`localgw`), press `t` to test connection,
  // and confirm probe picks up a newly advertised model while keeping
  // PIKE_TRACE clean.
  for (std::size_t i = 0; i <= preset_count; ++i) {
    h.Type("\x1b[A");
  }
  include_third_model = true;
  h.Type("t");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.vt.Contains("Tested localgw") && h.vt.Contains("3 models");
  }));
  CHECK(models_hits == 2);
  CHECK(h.channel->Models().Catalog().AvailableModels().size() == 3);
  CHECK(pike::test::ReadFileOrEmpty(h.trace_path).find("/v1/models") ==
        std::string::npos);

  // Press `r` to reload providers & catalog through `Providers().Reload()`.
  h.Type("r");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.vt.Contains("Reloaded providers and catalog");
  }));
  CHECK(models_hits == 3);
  CHECK(pike::test::ReadFileOrEmpty(h.trace_path).find("/v1/models") ==
        std::string::npos);

  // Close `/provider` overlay, switch to `localgw/gw-alpha`, and run a live
  // inference turn to confirm the shared HttpClient records inference traces.
  h.Type("\x1b[27u");
  REQUIRE_FALSE(h.vt.Contains("Manage ready providers"));
  CHECK_FALSE(h.vt.Contains("No providers configured"));

  h.SubmitLine("/model gw-alpha");
  CHECK(h.channel->Snapshot().model == "gw-alpha");
  CHECK(h.vt.Contains("gw-alpha"));

  h.SubmitLine("hello shared http");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() &&
           h.vt.Contains("live gateway reply");
  }));
  CHECK(chat_hits == 1);
  const std::string trace_after_chat =
      pike::test::ReadFileOrEmpty(h.trace_path);
  CHECK(trace_after_chat.find(": PIKE_TRACE v1\n") != std::string::npos);
  CHECK(trace_after_chat.find("live gateway reply") != std::string::npos);
  CHECK(trace_after_chat.find("/v1/models") == std::string::npos);

  // Reopen `/provider`, open actions for `localgw`, and remove it cleanly.
  h.SubmitLine("/provider");
  REQUIRE(h.vt.Contains("localgw"));
  h.Type("\r");
  REQUIRE(h.vt.Contains("Provider: localgw"));
  // Actions for no-auth custom provider: Update/Enter API key (0), Test (1),
  // Remove custom provider (2).
  h.Type("\x1b[B\x1b[B\r");
  REQUIRE(h.vt.Contains("Removed provider localgw"));
  CHECK_FALSE(
      h.channel->Models().Catalog().FindProvider("localgw").has_value());
  CHECK(h.channel->Models().Catalog().AvailableModels().empty());
}

TEST_CASE(
    "TuiSession: /login and /logout hot-reload stored credentials with masked "
    "input and record_trace = false") {
  LiveTuiHarness h;

  std::size_t auth_models_hits = 0;
  std::string last_auth_header;
  pike::testing::LoopbackHttpServer server{
      h.channel->Loop(),
      [&](std::string_view req) -> pike::testing::HttpResponseScript {
        const auto parsed = pike::testing::ParseRecordedRequest(req);
        if (parsed.method == "GET" && parsed.target == "/v1/models") {
          ++auth_models_hits;
          const std::string auth = parsed.Header("authorization");
          if (auth == "Bearer sk-tui-secret-123") {
            last_auth_header = auth;
            return {
                .status = 200,
                .headers = {{"Content-Type", "application/json"}},
                .chunks = {
                    R"({"data":[{"id":"secure-chat","context_length":100000,"supported_parameters":["reasoning"]}]})"}};
          }
          return {.status = 401,
                  .status_text = "Unauthorized",
                  .headers = {{"Content-Type", "application/json"}},
                  .chunks = {R"({"error":"missing key"})"}};
        }
        return {.status = 404, .status_text = "Not Found", .chunks = {"{}"}};
      }};
  REQUIRE(server.ok());

  // Add an unauthenticated-yet custom gateway expecting an unset env var so it
  // starts inactive, then log in via `/login authgw`.
  auto added = h.channel->Models().Providers().Add(pike::ai::AddProviderRequest{
      .name = "authgw",
      .base_url = server.BaseUrl() + "/v1",
      .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
      .auth_mode = pike::ai::ProviderAuthMode::kEnvVar,
      .api_key_env = "PIKE_TUI_UNSET_TEST_KEY",
  });
  REQUIRE(added.has_value());
  {
    const auto st = h.channel->Models().Catalog().FindProvider("authgw");
    REQUIRE(st.has_value());
    CHECK_FALSE(st->ready);
  }

  // `/login authgw` opens directly into masked API key entry for `authgw`.
  h.SubmitLine("/login authgw");
  REQUIRE(h.vt.Contains("API Key: authgw"));
  h.Type("sk-tui-secret-123");
  // Secret MUST be masked on screen and never echoed in plaintext.
  CHECK_FALSE(h.vt.Contains("sk-tui-secret-123"));
  CHECK(h.vt.Contains("•"));
  h.Type("\r");

  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.vt.Contains("Saved key for authgw") &&
           h.vt.Contains("ready · 1 model");
  }));
  CHECK(auth_models_hits == 1);
  CHECK(last_auth_header == "Bearer sk-tui-secret-123");
  CHECK(pike::test::ReadFileOrEmpty(h.trace_path).find("/v1/models") ==
        std::string::npos);

  const auto ready_st = h.channel->Models().Catalog().FindProvider("authgw");
  REQUIRE(ready_st.has_value());
  CHECK(ready_st->ready);
  CHECK(ready_st->has_stored_key);
  CHECK(ready_st->model_count == 1);

  // Close `/provider` and run `/logout authgw` to remove the stored key and
  // verify hot-reload marks `authgw` inactive immediately.
  h.Type("\x1b[27u");
  h.SubmitLine("/logout authgw");
  CHECK(h.vt.Contains("Removed stored API key for authgw"));
  const auto after_logout =
      h.channel->Models().Catalog().FindProvider("authgw");
  REQUIRE(after_logout.has_value());
  CHECK_FALSE(after_logout->ready);
  CHECK_FALSE(after_logout->has_stored_key);
}

TEST_CASE(
    "TuiSession: Catalog().SubscribeUpdated refreshes open /model and "
    "/scoped-models, cycling works via channel.Models(), and invalid protocol "
    "renders cleanly") {
  LiveTuiHarness h{
      R"({"providers":{"broken":{"protocol":"bogus_proto","base_url":"https://broken.example/v1"}}})"};

  // Invalid protocol renders cleanly in `/provider` without crashing or
  // silently guessing another wire protocol.
  h.SubmitLine("/provider");
  REQUIRE(h.vt.Contains("broken"));
  REQUIRE(h.vt.Contains("bogus_proto"));
  h.Type("\x1b[27u");

  pike::testing::LoopbackHttpServer server{
      h.channel->Loop(),
      [](std::string_view req) -> pike::testing::HttpResponseScript {
        if (req.starts_with("GET /v1/models")) {
          return {
              .status = 200,
              .headers = {{"Content-Type", "application/json"}},
              .chunks = {
                  R"({"data":[{"id":"reasoner-1","context_length":128000,"supported_parameters":["reasoning"]},{"id":"fast-2","context_length":64000}]})"}};
        }
        return {.status = 404, .status_text = "Not Found", .chunks = {"{}"}};
      }};
  REQUIRE(server.ok());

  // Open `/model` while catalog is empty, then add a ready provider and probe
  // via `channel.Models()` directly to verify reactive `SubscribeUpdated`.
  h.SubmitLine("/model");
  REQUIRE(h.vt.Contains("Select model"));
  REQUIRE_FALSE(h.vt.Contains("reasoner-1"));

  auto added = h.channel->Models().Providers().Add(pike::ai::AddProviderRequest{
      .name = "reactive",
      .base_url = server.BaseUrl() + "/v1",
      .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
      .auth_mode = pike::ai::ProviderAuthMode::kNoAuth,
  });
  REQUIRE(added.has_value());

  bool refresh_done = false;
  auto op = pike::StartTask(
      h.channel->Loop(),
      h.channel->Models().Catalog().Refresh(pike::ai::CatalogRefreshOptions{
          .force_refresh = true, .save_cache = true}),
      [&](pike::Result<pike::ai::CatalogRefreshReport> res) {
        CHECK(res.has_value());
        refresh_done = true;
      });
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return refresh_done && h.vt.Contains("reasoner-1") &&
           h.vt.Contains("fast-2");
  }));
  op.Cancel();

  // Select `reasoner-1` from `/model` overlay (filter + Enter).
  h.Type("reasoner-1\r");
  CHECK(h.channel->Snapshot().model == "reasoner-1");
  CHECK(h.channel->Snapshot().provider == "reactive");

  // Cycle thinking level with Shift+Tab (`\x1b[Z`) on reasoning-capable model.
  const std::string initial_thinking = h.channel->Snapshot().thinking_level;
  h.Type("\x1b[Z");
  CHECK(h.channel->Snapshot().thinking_level != initial_thinking);

  // Cycle models with Ctrl+P (`\x10`) through `SessionChannel::CycleModel`
  // backed by `ModelRuntime::Catalog()`.
  h.Type("\x10");
  CHECK(h.channel->Snapshot().model == "reactive/fast-2");
  h.Type("\x10");
  CHECK(h.channel->Snapshot().model == "reactive/reasoner-1");

  // Open `/scoped-models`, toggle first item off (Space), and save (Ctrl+S).
  h.SubmitLine("/scoped-models");
  REQUIRE(h.vt.Contains("Scoped models"));
  REQUIRE(h.vt.Contains("reasoner-1"));
  REQUIRE(h.vt.Contains("fast-2"));
  h.Type(" ");
  h.Type("\x13");
  CHECK(h.channel->Models().Catalog().ScopedModels().size() == 1);
  h.Type("\x1b[27u");
}

TEST_CASE(
    "TuiSession: coalesces streaming deltas at 16 ms while bypassing for "
    "keystrokes and flushing on RunFinished") {
  SUBCASE("40 synchronous SSE deltas coalesce into minimal sync frames") {
    std::string sse;
    for (int i = 0; i < 40; ++i) {
      sse += "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"tok" +
             std::to_string(i) + " \"},\"finish_reason\":null}]}\n\n";
    }
    sse +=
        "data: {\"choices\":[{\"index\":0,\"delta\":{},"
        "\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";

    TuiHarness h{{sse}};
    h.Type("burst stream");
    h.vt.ClearRawOutput();
    h.Type("\r");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() && h.vt.Contains("tok39");
    }));

    const std::size_t sync_frames =
        CountSubstr(h.vt.RawOutput(), "\x1b[?2026h");
    CHECK(sync_frames <= 8);
    CHECK(h.vt.Contains("tok0"));
    CHECK(h.vt.Contains("tok39"));
  }

  SUBCASE("keystroke bypasses pending coalesced stream frame immediately") {
    LiveTuiHarness h{R"({"providers":{}})"};
    pike::testing::LoopbackHttpServer server{
        h.channel->Loop(),
        [](std::string_view req) -> pike::testing::HttpResponseScript {
          if (req.starts_with("GET /v1/models")) {
            return {
                .status = 200,
                .headers = {{"Content-Type", "application/json"}},
                .chunks = {R"({"data":[{"id":"stream-model"}]})"},
            };
          }
          if (req.starts_with("POST /v1/chat/completions")) {
            std::string burst;
            for (int i = 0; i < 30; ++i) {
              burst +=
                  "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                  "\"seg" +
                  std::to_string(i) + " \"},\"finish_reason\":null}]}\n\n";
            }
            return {
                .status = 200,
                .headers = {{"Content-Type", "text/event-stream"}},
                .chunks =
                    {
                        std::move(burst),
                        "data: {\"choices\":[{\"index\":0,\"delta\":{"
                        "\"content\":\"FINAL_MARKER\"},\"finish_reason\":null}]"
                        "}\n\n"
                        "data: {\"choices\":[{\"index\":0,\"delta\":{},"
                        "\"finish_reason\":\"stop\"}]}\n\n"
                        "data: [DONE]\n\n",
                    },
                .chunk_delays_ms = {0, 120},
            };
          }
          return {.status = 404, .status_text = "Not Found", .chunks = {"{}"}};
        }};
    REQUIRE(server.ok());

    auto added =
        h.channel->Models().Providers().Add(pike::ai::AddProviderRequest{
            .name = "localstream",
            .base_url = server.BaseUrl() + "/v1",
            .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
            .auth_mode = pike::ai::ProviderAuthMode::kNoAuth,
        });
    REQUIRE(added.has_value());
    bool refresh_done = false;
    auto op = pike::StartTask(
        h.channel->Loop(),
        h.channel->Models().Catalog().Refresh(pike::ai::CatalogRefreshOptions{
            .force_refresh = true, .save_cache = false}),
        [&](pike::Result<pike::ai::CatalogRefreshReport> res) {
          CHECK(res.has_value());
          refresh_done = true;
        });
    REQUIRE(
        pike::test::PumpUntil(h.channel->Loop(), [&] { return refresh_done; }));
    op.Cancel();
    REQUIRE(
        h.channel
            ->Submit(pike::session::SessionCommand{pike::session::SwitchModel{
                .model = "localstream/stream-model"}})
            .has_value());

    h.SubmitLine("hello stream");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().streaming_text.find("seg29") !=
             std::string::npos;
    }));

    // Even if the 30-delta burst is coalesced behind the 16 ms timer, typing
    // a key must bypass coalescing and echo synchronously in this call.
    h.vt.ClearRawOutput();
    h.Type("Z");
    CHECK(CountSubstr(h.vt.RawOutput(), "\x1b[?2026h") == 1);
    CHECK(h.vt.Contains("Z"));
    CHECK(h.vt.Contains("seg29"));

    // Stream completion flushes FINAL_MARKER synchronously on RunFinished
    // without waiting for a trailing 16 ms coalescing timer.
    REQUIRE(pike::test::PumpUntil(
        h.channel->Loop(), [&] { return h.channel->Snapshot().quiescent(); }));
    CHECK(h.vt.Contains("FINAL_MARKER"));
  }
}

TEST_CASE(
    "TuiSession: regular mode freezes above-viewport scrollback during "
    "streaming and avoids rewriting unchanged dock rows") {
  // Stream >40 lines (exceeding the 24-row viewport) followed by a Markdown
  // table whose later row widens column 0, plus turn commit (OSC 133).
  std::string sse;
  auto push_delta = [&](std::string_view text) {
    std::string escaped;
    for (const char ch : text) {
      if (ch == '\n') {
        escaped += "\\n";
      } else if (ch == '"' || ch == '\\') {
        escaped.push_back('\\');
        escaped.push_back(ch);
      } else {
        escaped.push_back(ch);
      }
    }
    sse += "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"" +
           escaped + "\"},\"finish_reason\":null}]}\n\n";
  };

  push_delta("| ColA | ColB |\n| --- | --- |\n");
  for (int i = 0; i < 30; ++i) {
    push_delta("| r" + std::to_string(i) + " | v" + std::to_string(i) + " |\n");
  }
  // Wide final table row forces earlier above-viewport table rows to widen.
  push_delta("| much_wider_column_a_value_0123456789 | tail_sentinel |\n");
  sse +=
      "data: {\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"stop\"}]}\n\n"
      "data: [DONE]\n\n";

  TuiOptions opts;
  opts.tui_mode = "regular";
  TuiHarness h{{sse}, opts, 80, 24};
  REQUIRE_FALSE(h.vt.AltScreen());

  h.Type("stream regular");
  h.vt.ClearRawOutput();
  h.Type("\r");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() && h.vt.Contains("tail_sentinel");
  }));

  CHECK(CountSubstr(h.vt.RawOutput(), "\x1b[2J") == 0);
  CHECK(CountSubstr(h.vt.RawOutput(), "\x1b[3J") == 0);
  CHECK(h.vt.Contains("tail_sentinel"));

  // Typing a single character in regular mode rewrites only the changed editor
  // row rather than erasing the unchanged bottom border and footer rows.
  h.vt.ClearRawOutput();
  h.Type("x");
  CHECK(CountSubstr(h.vt.RawOutput(), "\x1b[2K") == 1);
  CHECK(h.vt.Contains("x"));

  // Explicit width change still triggers deterministic clear-and-replay.
  h.vt.ClearRawOutput();
  h.vt.Resize(100, 24);
  h.session->Resize(100, 24);
  CHECK(CountSubstr(h.vt.RawOutput(), "\x1b[2J") == 1);
  CHECK(CountSubstr(h.vt.RawOutput(), "\x1b[3J") == 1);
  CHECK(h.vt.Contains("tail_sentinel"));
}

TEST_CASE(
    "TuiSession: cold start clears once and Ctrl+C status embeds in bottom "
    "border without shifting transcript") {
  std::string long_reply;
  for (int i = 0; i < 35; ++i) {
    long_reply += "transcript-line-" + std::to_string(i) + "\\n";
  }
  TuiHarness h{{MakeTextSse(long_reply)}, {}, 100, 30};

  // Cold start enters alt-screen and clears exactly once inside the first sync
  // frame (no eager pre-frame \x1b[2J\x1b[H).
  CHECK(CountSubstr(h.vt.RawOutput(), "\x1b[2J") == 1);

  h.SubmitLine("fill viewport");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() &&
           h.vt.Contains("transcript-line-34");
  }));

  h.Type("draft prompt text");
  REQUIRE(h.vt.Contains("draft prompt text"));

  // Pressing Ctrl+C clears the editor and embeds the exit hint in the bottom
  // border without changing Dock height or redrawing the transcript.
  h.vt.ClearRawOutput();
  h.Type("\x03");
  CHECK(h.vt.Contains("Press Ctrl+C again to exit"));
  CHECK_FALSE(h.vt.Contains("draft prompt text"));
  CHECK(CountSubstr(h.vt.RawOutput(), "\x1b[2K") <= 3);
  CHECK(h.vt.RawOutput().size() < 700);

  // Even a non-rendering key (Enter on empty editor) clears the Ctrl+C hint
  // immediately instead of leaving it stuck on screen.
  h.Type("\r");
  CHECK_FALSE(h.vt.Contains("Press Ctrl+C again to exit"));

  // Pressing Ctrl+C again and typing clears the hint immediately.
  h.Type("\x03");
  REQUIRE(h.vt.Contains("Press Ctrl+C again to exit"));
  h.Type("a");
  CHECK_FALSE(h.vt.Contains("Press Ctrl+C again to exit"));
  CHECK(h.vt.Contains("a"));

  // Pressing Ctrl+C again without a second press auto-clears after the 500 ms
  // double-press window expires.
  h.Type("\x03");
  REQUIRE(h.vt.Contains("Press Ctrl+C again to exit"));
  REQUIRE(pike::test::PumpUntil(
      h.channel->Loop(),
      [&] { return !h.vt.Contains("Press Ctrl+C again to exit"); },
      std::chrono::milliseconds{1500}));
  CHECK_FALSE(h.session->ExitRequested());
}

TEST_CASE(
    "TuiSession: requests Kitty keyboard flags without key-release reporting "
    "and pops on Stop") {
  TuiHarness h;

  // Startup pushes flags 5 (disambiguate + alternate keys), omitting flag 2
  // (report event types / key releases) so abrupt disconnects do not leave
  // shells flooded with `;1:3u` sequences.
  CHECK(h.vt.RawOutput().find("\x1b[>5u\x1b[?u") != std::string::npos);
  CHECK(h.vt.RawOutput().find("\x1b[>7u") == std::string::npos);

  // Confirming Kitty keyboard mode keeps shifted/disambiguated keys working
  // while still defensively discarding any `:3` key-release events. Interleave
  // a release for 'b' (98) between 'a' and 'c' so processing releases would
  // visibly insert 'b' ("abc") instead of "ac".
  h.Type("\x1b[?5u\x1b[?1;2c");
  h.Type("a\x1b[98;1:3uc");
  CHECK(h.vt.Contains("ac"));
  CHECK_FALSE(h.vt.Contains("abc"));
  CHECK_FALSE(h.vt.Contains("1:3u"));

  h.vt.ClearRawOutput();
  h.session->Stop();
  CHECK(h.vt.RawOutput().find("\x1b[<u") != std::string::npos);
}

TEST_CASE(
    "TuiSession: Unicode grapheme width, multi-script case-folding search, and "
    "multi-byte UTF-8 editor stepping") {
  // Transcript covers CJK wide glyphs, combining diacritic (e + U+0301),
  // ZWJ emoji sequence, regional indicator flag, Greek/Cyrillic/Latin-Extended
  // uppercase letters (Ω, Д, Ä) that fold to lowercase via Unicode ToLower.
  const std::string reply =
      "alpha 日本語 e\xCC\x81 \xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9"
      "\xE2\x80\x8D\xF0\x9F\x91\xA7 \xF0\x9F\x87\xBA\xF0\x9F\x87\xB8 "
      "\xCE\xA9-\xD0\x94-\xC3\x84-end";
  TuiOptions opts;
  opts.tui_mode = "fullscreen";
  TuiHarness h{{MakeTextSse(reply)}, opts, 80, 18};

  // Multi-byte UTF-8 editor stepping: type multi-byte chars, move left across
  // two codepoints, insert an ASCII marker, backspace one multi-byte char, and
  // submit so the exact resulting string appears in the transcript.
  // Input: "Aé中🚀B" -> Left, Left (before 🚀), Backspace (deletes 中),
  // type "!", result should be "Aé!🚀B".
  h.Type(
      "A\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x9A\x80"
      "B");
  h.Type("\x1b[D\x1b[D\x7f!");
  h.Type("\r");

  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() && h.vt.Contains("-end");
  }));
  CHECK(
      h.vt.Contains("A\xC3\xA9!\xF0\x9F\x9A\x80"
                    "B"));
  CHECK_FALSE(h.vt.Contains("\xE4\xB8\xAD"));
  CHECK(h.vt.Contains("日本語"));

  // Open fullscreen transcript search (Shift+Ctrl+F) and query lowercase Greek,
  // Cyrillic, and Latin-Extended ("ω-д-ä") to match uppercase "Ω-Д-Ä".
  h.Type("\x1b[102;6u");
  REQUIRE(h.vt.Contains("Find in transcript"));
  h.Type("\xCF\x89-\xD0\xB4-\xC3\xA4");
  CHECK(h.vt.Contains("1/1"));

  // Backspace in the search input steps cleanly by whole UTF-8 codepoint
  // (removes 'ä' = 2 bytes, leaving "ω-д-") and still matches.
  h.Type("\x7f");
  CHECK(h.vt.Contains("1/1"));
}

TEST_CASE(
    "TuiSession: Ctrl/Alt/CSI-u editor editing, kill-ring, undo, large paste "
    "markers, and custom keybindings") {
  SUBCASE(
      "Ctrl/Alt/CSI-u editing, kill-ring yank-pop, undo, and Ctrl+Shift+C") {
    TuiHarness h{{MakeTextSse("edit-ok")}, {}, 100, 30};

    // Type "alpha beta gamma", jump with Ctrl+A/Ctrl+E/Ctrl+B/Ctrl+F/Ctrl+],
    // erase word forward (Alt+D), erase word backward (Ctrl+W), erase to end
    // (Ctrl+K), yank (Ctrl+Y), yank-pop (Alt+Y), undo (Ctrl+-), and verify
    // Ctrl+Shift+C does not clear the editor.
    h.Type("alpha beta gamma");
    // Ctrl+A -> start; Ctrl+] + 'b' -> jump to 'b' of beta; Alt+D -> kills
    // "beta"
    h.Type(
        "\x01\x1d"
        "b\x1b"
        "d");
    CHECK(h.vt.Contains("alpha  gamma"));
    // Ctrl+E -> end; Ctrl+W -> kills "gamma" (separate kill after Ctrl+E)
    h.Type("\x05\x17");
    CHECK_FALSE(h.vt.Contains("gamma"));
    // Ctrl+Y yanks "gamma"; Alt+Y cycles to "beta".
    h.Type("\x19");
    CHECK(h.vt.Contains("gamma"));
    h.Type("\x1by");
    CHECK(h.vt.Contains("beta"));
    // Ctrl+Shift+C (CSI-u 99;6u) must NOT clear the draft buffer.
    h.Type("\x1b[99;6u");
    CHECK(h.vt.Contains("alpha  beta"));
    // Ctrl+- (\x1f) undoes yank-pop back to "alpha  gamma".
    h.Type("\x1f");
    CHECK(h.vt.Contains("alpha  gamma"));
    // Ctrl+A, Ctrl+F, Ctrl+D deletes 'l' forward -> "apha  gamma".
    h.Type("\x01\x06\x04");
    CHECK(h.vt.Contains("apha  gamma"));
    // Ctrl+K erases from cursor to end of line -> "a".
    h.Type("\x0b");
    CHECK_FALSE(h.vt.Contains("gamma"));
    // Shift+Enter (CSI-u) and Ctrl+J insert newlines inside the draft.
    h.Type("\x1b[13;2uline2\nline3\r");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() && h.vt.Contains("edit-ok");
    }));
    CHECK(h.vt.Contains("line2"));
    CHECK(h.vt.Contains("line3"));

    // Ctrl+D on an empty editor exits cleanly.
    h.Type("\x04");
    CHECK(h.session->ExitRequested());
  }

  SUBCASE("large bracketed paste creates atomic marker and expands on submit") {
    TuiHarness h{{MakeTextSse("paste-ack")}, {}, 100, 30};
    std::string big_paste;
    for (int i = 1; i <= 12; ++i) {
      big_paste += "PASTE_LINE_" + std::to_string(i) + "\n";
    }
    h.Type("pre ");
    h.Type("\x1b[200~" + big_paste + "\x1b[201~");
    CHECK(h.vt.Contains("[paste #1 +13 lines]"));
    // Single backspace removes the entire marker atomically; Ctrl+- restores
    // it.
    h.Type("\x7f");
    CHECK_FALSE(h.vt.Contains("[paste #1 +13 lines]"));
    h.Type("\x1f");
    CHECK(h.vt.Contains("[paste #1 +13 lines]"));
    h.Type("\r");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() && h.vt.Contains("paste-ack");
    }));
    CHECK(h.vt.Contains("PASTE_LINE_12"));
  }

  SUBCASE("custom keybindings.json overrides and /hotkeys rendering") {
    TempDir custom_cfg{"/tmp/pike-tui-kb-cfg-XXXXXX"};
    WriteFile(custom_cfg.Path() + "/keybindings.json",
              R"({
  "app.exit": "Control+Q",
  "tui.alt_screen.page_up": "pgup",
  "typo.unknown_action": "ctrl+k"
})");
    TuiOptions opts;
    opts.runtime.resources.config_dir = custom_cfg.Path();
    TuiHarness h{{MakeTextSse("kb-ok")}, opts, 100, 120};

    h.SubmitLine("/hotkeys");
    CHECK(h.vt.Contains("Hotkeys"));
    CHECK(h.vt.Contains("tui.editor.cursor_up"));
    CHECK(h.vt.Contains("ctrl+q"));
    // Close the hotkeys overlay with unambiguous CSI-u Escape, then exit via
    // overridden Ctrl+Q (0x11) on empty editor.
    h.Type("\x1b[27u");
    h.Type("\x11");
    CHECK(h.session->ExitRequested());
  }
}

TEST_CASE(
    "TuiSession: Dark, Light, System, and custom JSON themes emit expected "
    "color palettes") {
  ScopedEnv env_truecolor{"PIKE_TRUE_COLOR", "1"};

  auto run_with_theme = [](std::string_view theme_selector,
                           std::string_view custom_theme_json = {}) {
    TempDir cfg{"/tmp/pike-tui-theme-cfg-XXXXXX"};
    WriteFile(cfg.Path() + "/config.json",
              std::string{"{\"tui\":{\"theme\":\""} +
                  std::string{theme_selector} + "\"}}");
    if (!custom_theme_json.empty()) {
      std::error_code ec;
      std::filesystem::create_directories(cfg.Path() + "/themes", ec);
      WriteFile(cfg.Path() + "/themes/ocean.json", custom_theme_json);
    }
    TuiOptions opts;
    opts.runtime.resources.config_dir = cfg.Path();
    TuiHarness h{{MakeTextSse("themed reply")}, opts, 100, 30};
    h.SubmitLine("hello theme");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() && h.vt.Contains("themed reply");
    }));
    return h.vt.RawOutput();
  };

  // Built-in Dark theme uses its exact OKHSL-derived palette:
  // user_message_bg = (33,59,73), user_message_text = (222,224,225).
  const std::string dark_out = run_with_theme("dark");
  CHECK(dark_out.find("\x1b[48;2;33;59;73m") != std::string::npos);
  CHECK(dark_out.find("\x1b[38;2;222;224;225m") != std::string::npos);

  // Built-in Light theme emits its exact OKHSL-derived palette:
  // user_message_bg = (223,231,236), user_message_text = (59,63,65).
  const std::string light_out = run_with_theme("light");
  CHECK(light_out.find("\x1b[48;2;223;231;236m") != std::string::npos);
  CHECK(light_out.find("\x1b[38;2;59;63;65m") != std::string::npos);
  CHECK(light_out != dark_out);

  // Custom theme exercising vars, #RRGGBB, okhsl(), oklch(), ANSI-256 index,
  // and missing-token fallback.
  const std::string custom_out = run_with_theme("ocean",
                                                R"json({
  "name": "ocean",
  "appearance": "dark",
  "vars": {
    "deep": "#112233",
    "bright": "oklch(0.8 0.1 200)",
    "ansi_idx": 141
  },
  "colors": {
    "user_message_bg": "deep",
    "user_message_text": "#eeddcc",
    "accent": "ansi_idx",
    "border": "okhsl(210 50% 60%)",
    "text": "bright"
  }
})json");
  // Exact hex RGB values #112233 -> 17;34;51 and #eeddcc -> 238;221;204.
  CHECK(custom_out.find("\x1b[48;2;17;34;51m") != std::string::npos);
  CHECK(custom_out.find("\x1b[38;2;238;221;204m") != std::string::npos);
}

TEST_CASE(
    "TuiSession: Markdown rendering, edit intra-line diff cards, and ! user "
    "bash execution") {
  SUBCASE("Markdown headings, code blocks, quotes, lists, links, and tables") {
    const std::string md =
        "# Title One\\n\\n"
        "## Subtitle Two\\n\\n"
        "### Section Three\\n\\n"
        "> Quoted *italic* and **bold** and ~~strike~~ and `code`\\n\\n"
        "- [x] done item\\n"
        "- [ ] todo item\\n\\n"
        "1. first\\n"
        "2. second\\n\\n"
        "---\\n\\n"
        "Visit [Pike](https://example.com/pike)\\n\\n"
        "```cpp\\n"
        "int add(int a, int b) { return a + b; } // sum\\n"
        "```\\n\\n"
        "| Name | Val |\\n"
        "| :--- | ---: |\\n"
        "| alpha | 42 |\\n";
    TuiHarness h{{MakeTextSse(md)}, {}, 100, 50};
    h.SubmitLine("show markdown");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() && h.vt.Contains("alpha");
    }));
    CHECK(h.vt.Contains("Title One"));
    CHECK(h.vt.Contains("Subtitle Two"));
    CHECK(h.vt.Contains("### Section Three"));
    CHECK(h.vt.Contains("Quoted italic and bold and strike and code"));
    CHECK(h.vt.Contains("[x] done item"));
    CHECK(h.vt.Contains("[ ] todo item"));
    CHECK(h.vt.Contains("1. first"));
    CHECK(h.vt.Contains("```cpp"));
    CHECK(h.vt.Contains("int add(int a, int b)"));
    CHECK(h.vt.Contains("42"));
    // Bold / italic / strikethrough / underline SGR markers present.
    CHECK(h.vt.RawOutput().find("\x1b[1m") != std::string::npos);
    CHECK(h.vt.RawOutput().find("\x1b[3m") != std::string::npos);
    CHECK(h.vt.RawOutput().find("\x1b[9m") != std::string::npos);
  }

  SUBCASE(
      "edit tool card renders intra-line word diff with inverse highlight") {
    TuiHarness h{
        {
            MakeToolCallsSse({
                {.id = "w_diff",
                 .name = "write",
                 .args_json =
                     R"({"path":"diff.txt","content":"alpha beta gamma\nkeep line\n"})"},
                {.id = "e_diff",
                 .name = "edit",
                 .args_json =
                     R"({"path":"diff.txt","edits":[{"old_text":"alpha beta gamma","new_text":"alpha DELTA gamma"}]})"},
            }),
            MakeTextSse("diff rendered"),
        },
        {},
        100,
        40,
    };
    h.SubmitLine("apply edit");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() &&
             h.vt.Contains("diff rendered");
    }));
    CHECK(h.vt.Contains("edit diff.txt:1"));
    CHECK(h.vt.Contains("alpha beta gamma"));
    CHECK(h.vt.Contains("alpha DELTA gamma"));
    // Intra-line word diff wraps changed token in inverse video (\x1b[7m).
    CHECK(h.vt.RawOutput().find("\x1b[7m") != std::string::npos);
  }

  SUBCASE(
      "! user bash renders collapsed tail output, exit status, and Ctrl+O") {
    TuiHarness h{{MakeTextSse("unused")}, {}, 100, 40};
    h.SubmitLine(
        "!for i in $(seq 1 25); do printf 'UB-%02d\\n' \"$i\"; done; exit 2");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.vt.Contains("UB-25") && h.vt.Contains("(exit 2)");
    }));
    CHECK(h.vt.Contains("more lines"));
    CHECK_FALSE(h.vt.Contains("UB-01"));
    // Ctrl+O expands the user bash card to reveal UB-01.
    h.Type("\x0f");
    CHECK(h.vt.Contains("UB-01"));
    CHECK(h.vt.Contains("Ctrl+O to collapse"));
  }
}

TEST_CASE(
    "TuiSession: /settings cycling and submenus, /thinking, /trust, /fork, "
    "and /mcp overlays work through public seams") {
  SUBCASE("/settings cycles values and navigates automatic theme submenu") {
    TuiHarness h{{MakeTextSse("ok")}, {}, 100, 30};

    h.SubmitLine("/settings");
    REQUIRE(h.vt.Contains("Settings"));

    // Filter to Auto-compact and toggle with Enter.
    h.Type("Auto-compact");
    const bool before_compact = h.channel->Snapshot().auto_compaction_enabled;
    h.Type("\r");
    CHECK(h.channel->Snapshot().auto_compaction_enabled == !before_compact);

    // Clear filter (Esc), filter to Theme, open submenu, select automatic,
    // verify Light/Dark theme options, then Esc reverts back to Settings.
    h.Type("\x1b[27u");
    h.Type("Theme\r");
    REQUIRE(h.vt.Contains("Settings › Theme"));
    h.Type("automatic\r");
    REQUIRE(h.vt.Contains("Settings › Automatic Theme"));
    CHECK(h.vt.Contains("Light theme"));
    CHECK(h.vt.Contains("Dark theme"));
    h.Type("\r");
    REQUIRE(h.vt.Contains("Settings › Light Theme"));
    h.Type("\x1b[27u");
    REQUIRE(h.vt.Contains("Settings › Automatic Theme"));
    h.Type("\x1b[27u");
    REQUIRE(h.vt.Contains("Color theme for the interface"));
    h.Type("\x1b[27u");
    h.Type("\x1b[27u");
    CHECK_FALSE(h.vt.Contains("Settings"));
  }

  SUBCASE("/thinking overlay, /thinking args, /trust, /fork, and /mcp") {
    TuiHarness h{{MakeTextSse("reply one")}, {}, 100, 30};

    // Direct /thinking arg and invalid usage.
    h.SubmitLine("/thinking low");
    CHECK(h.channel->Snapshot().thinking_level == "low");
    h.SubmitLine("/thinking invalid_level");
    CHECK(h.vt.Contains("usage: /thinking"));

    // /thinking overlay opens, filters, and saves default with Ctrl+S.
    h.SubmitLine("/thinking");
    REQUIRE(h.vt.Contains("Thinking Level"));
    h.Type("medium\x13");
    CHECK(h.channel->Snapshot().thinking_level == "medium");
    CHECK_FALSE(h.vt.Contains("Thinking Level"));

    // /trust opens Project trust overlay, navigates with j/k, closes on Esc.
    h.SubmitLine("/trust");
    REQUIRE(h.vt.Contains("Project trust"));
    REQUIRE(h.vt.Contains("Trust this project?"));
    h.Type("jk\x1b[27u");
    CHECK_FALSE(h.vt.Contains("Trust this project?"));

    // /mcp opens MCP servers overlay, '/' enters search mode, Esc exits search
    // then closes overlay.
    h.SubmitLine("/mcp");
    REQUIRE(h.vt.Contains("MCP servers"));
    h.Type("/");
    h.Type("demo");
    CHECK(h.vt.Contains("search: demo"));
    h.Type("\x1b[27u");  // clears filter
    h.Type("\x1b[27u");  // exits search
    h.Type("\x1b[27u");  // closes overlay
    CHECK_FALSE(h.vt.Contains("MCP servers"));

    // /fork on empty session reports status; after a turn opens fork picker
    // and forks to a fresh session.
    h.SubmitLine("/fork");
    CHECK(h.vt.Contains("no user messages to fork"));
    h.SubmitLine("forkable prompt");
    REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
      return h.channel->Snapshot().quiescent() && h.vt.Contains("reply one");
    }));
    const std::string orig_id = h.channel->Snapshot().session_id;
    h.SubmitLine("/fork");
    REQUIRE(h.vt.Contains("Fork from message"));
    CHECK(h.vt.Contains("forkable prompt"));
    h.Type("\r");
    CHECK(h.channel->Snapshot().session_id != orig_id);
  }
}

TEST_CASE(
    "TuiSession: /tree overlay filters, folds, labels, copies, and switches "
    "branches with summary choice") {
  ScopedEnv env_osc52{"PIKE_CLIPBOARD_OSC52", "1"};
  TuiHarness h{
      {MakeTextSse("first reply"), MakeTextSse("second reply")}, {}, 110, 32};

  h.SubmitLine("first prompt");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() && h.vt.Contains("first reply");
  }));
  h.SubmitLine("second prompt");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() && h.vt.Contains("second reply");
  }));
  const std::string leaf_before = h.channel->Snapshot().active_cursor;

  h.SubmitLine("/tree");
  REQUIRE(h.vt.Contains("Session tree [default]"));
  CHECK(h.vt.Contains("first prompt"));
  CHECK(h.vt.Contains("second prompt"));

  // Cycle filter modes with Ctrl+O: default -> no_tools -> user -> labeled ->
  // all -> default.
  h.Type("\x0f");
  CHECK(h.vt.Contains("[no_tools]"));
  h.Type("\x0f");
  CHECK(h.vt.Contains("[user]"));
  h.Type("\x0f\x0f\x0f");
  CHECK(h.vt.Contains("[default]"));

  // Toggle timestamps with Shift+T.
  h.Type("T");
  CHECK(h.vt.Contains("[+label time]"));
  h.Type("T");
  CHECK_FALSE(h.vt.Contains("[+label time]"));

  // Copy selected node with Ctrl+X emits OSC 52.
  h.Type("\x18");
  CHECK(h.vt.Contains("copied tree entry"));

  // Navigate up to an earlier node and attach a bookmark label via Shift+L.
  h.Type("\x1b[A\x1b[A");
  h.Type("L");
  REQUIRE(h.vt.Contains("Edit bookmark label"));
  h.Type("mark-1\r");
  REQUIRE(h.vt.Contains("Session tree"));
  CHECK(h.vt.Contains("[mark-1]"));

  // Pressing Enter on an earlier node opens the abandoned-branch summary
  // choice; selecting "No summary" switches branch.
  h.Type("\r");
  REQUIRE(h.vt.Contains("Summarize abandoned branch?"));
  CHECK(h.vt.Contains("No summary"));
  h.Type("\r");
  CHECK_FALSE(h.vt.Contains("Session tree"));
  CHECK(h.channel->Snapshot().active_cursor != leaf_before);
}

TEST_CASE(
    "TuiSession: /resume session picker searches, sorts, filters, renames, "
    "and deletes sessions") {
  TuiHarness h{
      {MakeTextSse("alpha reply"), MakeTextSse("beta reply")}, {}, 110, 32};

  // Create two persisted sessions.
  h.SubmitLine("alpha topic message");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() && h.vt.Contains("alpha reply");
  }));
  h.SubmitLine("/name AlphaSession");
  const std::string first_id = h.channel->Snapshot().session_id;

  h.SubmitLine("/new");
  REQUIRE(h.channel->Snapshot().session_id != first_id);
  h.SubmitLine("beta topic message");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() && h.vt.Contains("beta reply");
  }));

  h.SubmitLine("/resume");
  REQUIRE(h.vt.Contains("Select session"));
  CHECK(h.vt.Contains("[Threaded · All]"));
  CHECK(h.vt.Contains("AlphaSession"));

  // Cycle sort modes with Ctrl+S: Threaded -> Recent -> Messages -> Threaded.
  h.Type("\x13");
  CHECK(h.vt.Contains("[Recent · All]"));
  h.Type("\x13");
  CHECK(h.vt.Contains("[Messages · All]"));
  h.Type("\x13");
  CHECK(h.vt.Contains("[Threaded · All]"));

  // Toggle named-only filter with Ctrl+N and path display with Ctrl+P.
  h.Type("\x0e");
  CHECK(h.vt.Contains("[Threaded · Named]"));
  CHECK(h.vt.Contains("AlphaSession"));
  h.Type("\x0e");
  CHECK(h.vt.Contains("[Threaded · All]"));
  h.Type("\x10");
  CHECK(h.vt.Contains("path (on)"));
  h.Type("\x10");

  // Search with regex and invalid regex diagnostics, then clear via Ctrl+U.
  h.Type("re:alpha");
  CHECK(h.vt.Contains("AlphaSession"));
  h.Type("\x15");
  h.Type("re:[");
  CHECK(h.vt.Contains("Invalid regex"));
  h.Type("\x15");

  // Filter to AlphaSession, rename via Ctrl+R, then delete via Ctrl+D twice.
  h.Type("AlphaSession");
  h.Type("\x12");
  REQUIRE(h.vt.Contains("Rename session"));
  h.Type("\x15RenamedAlpha\r");
  REQUIRE(h.vt.Contains("Select session"));
  h.Type("\x15RenamedAlpha");
  CHECK(h.vt.Contains("RenamedAlpha"));

  h.Type("\x04");
  REQUIRE(h.vt.Contains("Confirm delete?"));
  h.Type("\x04");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return !h.vt.Contains("RenamedAlpha") || h.vt.Contains("deleted session");
  }));
  h.Type("\x1b[27u");
  CHECK_FALSE(h.vt.Contains("Select session"));
}

TEST_CASE(
    "TuiSession: slash commands /help, /session, /clone, /export, /import, "
    "/compact, /reload, and unknown command") {
  TuiHarness h{{MakeTextSse("stats reply")}, {}, 110, 32};

  h.SubmitLine("/help");
  CHECK(h.vt.Contains("/help"));
  CHECK(h.vt.Contains("/model"));

  h.SubmitLine("hello stats");
  REQUIRE(pike::test::PumpUntil(h.channel->Loop(), [&] {
    return h.channel->Snapshot().quiescent() && h.vt.Contains("stats reply");
  }));

  h.SubmitLine("/session");
  CHECK(h.vt.Contains("Session statistics"));

  const std::string before_clone = h.channel->Snapshot().session_id;
  h.SubmitLine("/clone");
  CHECK(h.channel->Snapshot().session_id != before_clone);

  const std::string export_path = h.workspace.Path() + "/exported.html";
  h.SubmitLine("/export " + export_path);
  CHECK(std::filesystem::exists(export_path));

  h.SubmitLine("/import");
  CHECK(h.vt.Contains("usage: /import"));

  h.SubmitLine("/reload");
  CHECK(h.vt.Contains("reloaded resources"));

  h.SubmitLine("/does-not-exist");
  CHECK(h.vt.Contains("unknown command /does-not-exist"));
}
