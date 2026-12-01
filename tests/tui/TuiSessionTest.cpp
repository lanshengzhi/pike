#include "TestUtils.hpp"
#include "VirtualTerminal.hpp"

#include <doctest/doctest.h>

#include <pike/frontend/SessionChannel.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tui/TuiApp.hpp>
#include <pike/tui/TuiSession.hpp>

#include <chrono>
#include <filesystem>
#include <functional>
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

std::string MakeTextSse(std::string_view text) {
  return "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"" +
         std::string{text} +
         "\"},\"finish_reason\":null}]}\n\n"
         "data: {\"choices\":[{\"index\":0,\"delta\":{},"
         "\"finish_reason\":\"stop\"}]}\n\n"
         "data: [DONE]\n\n";
}

std::string MakeBashToolSse(std::string_view id, std::string_view args_json) {
  std::string escaped;
  for (const char ch : args_json) {
    if (ch == '"' || ch == '\\') escaped.push_back('\\');
    escaped.push_back(ch);
  }
  return "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{"
         "\"index\":0,\"id\":\"" +
         std::string{id} +
         "\",\"type\":\"function\",\"function\":{\"name\":\"bash\","
         "\"arguments\":\"" +
         escaped +
         "\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
         "data: [DONE]\n\n";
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

    options.runtime.session = SessionOpenSpec::New("tui-spec");
    options.runtime.session.cwd = workspace.Path();
    options.runtime.resources.cwd = workspace.Path();
    options.runtime.resources.config_dir = config_dir.Path();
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

  bool PumpUntil(const std::function<bool()>& pred,
                 std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
    if (pred()) return true;
    const auto deadline = pike::EventLoop::Now() + timeout;
    while (!pred() && pike::EventLoop::Now() < deadline) {
      const pike::OpId tick = channel->Loop().CreateOp();
      (void)channel->Loop().ScheduleTimerAfter(
          std::chrono::milliseconds{10},
          [this, tick]() { channel->Loop().Complete(tick); });
      (void)channel->Loop().RunUntil(tick, deadline);
    }
    return pred();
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
    "editor, and clipboard paste work through TerminalPort") {
  TuiHarness h{{MakeTextSse("first answer"), MakeTextSse("second answer")}};

  // Typing, backspace, and bracketed paste edit visible input buffer.
  h.Type("hellx\x7fo");
  CHECK(h.vt.Contains("hello"));
  h.Type("\x1b[200~ world\x1b[201~");
  CHECK(h.vt.Contains("hello world"));

  // Submit first prompt and wait for streamed reply.
  h.Type("\r");
  REQUIRE(h.PumpUntil([&] {
    return h.channel->Snapshot().quiescent() && h.vt.Contains("first answer");
  }));
  CHECK(h.vt.Contains("hello world"));
  CHECK(h.vt.NotifyCount() >= 1);
  REQUIRE(!h.vt.KeepAwakeHistory().empty());
  CHECK(h.vt.KeepAwakeHistory().front() == true);
  CHECK(h.vt.KeepAwakeHistory().back() == false);

  // Up arrow recalls previous prompt from input history.
  h.Type("\x1b[A");
  CHECK(h.vt.Contains("hello world"));

  // External editor (Ctrl+G) suspends alt-screen, delegates to
  // TerminalPort::EditExternally, picks up resize via QuerySize(), and
  // re-enters alt-screen.
  ScopedEnv env_editor{"EDITOR", "vi"};
  h.vt.SetEditResult(std::string{"edited externally"});
  h.vt.SetOnEdit([&] { h.vt.Resize(112, 32); });
  h.Type("\x07");
  CHECK(h.vt.AltScreenDuringEdit() == false);
  CHECK(h.vt.AltScreen());
  CHECK(h.vt.LastEditorInitial() == "hello world");
  CHECK(h.vt.Contains("edited externally"));
  // Initial viewport was 100x30; row 31 (32nd row) is only populated if
  // SyncSizeFromPort() picked up the resized 112x32 dimensions on return.
  CHECK_FALSE(h.vt.Row(31).empty());

  // Clipboard paste via Ctrl+V delegates to TerminalPort::ReadClipboardAsync.
  h.Type("\x15");
  h.vt.SetNextPaste(ClipboardPaste{
      .kind = ClipboardPaste::Kind::kText,
      .text = "pasted snippet",
  });
  h.Type("\x16");
  CHECK(h.vt.ClipboardReads() >= 1);
  CHECK(h.vt.Contains("pasted snippet"));
}

TEST_CASE(
    "TuiSession: OSC 52 clipboard copy emits through WriteOutput and honors "
    "PIKE_CLIPBOARD_OSC52") {
  SUBCASE("enabled OSC 52 emits base64 payload on /copy") {
    ScopedEnv env_osc52{"PIKE_CLIPBOARD_OSC52", "1"};
    TuiHarness h{{MakeTextSse("first answer")}};

    h.SubmitLine("say hi");
    REQUIRE(h.PumpUntil([&] {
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
    CHECK(h.vt.Contains("copied last assistant message"));
  }

  SUBCASE("disabled OSC 52 rejects /copy without emitting OSC 52 bytes") {
    ScopedEnv env_osc52{"PIKE_CLIPBOARD_OSC52", "0"};
    TuiHarness h{{MakeTextSse("first answer")}};

    h.SubmitLine("say hi");
    REQUIRE(h.PumpUntil([&] {
      return h.channel->Snapshot().quiescent() && h.vt.Contains("first answer");
    }));

    h.SubmitLine("/copy");
    for (const std::string& osc : h.vt.OscPayloads()) {
      CHECK(osc.rfind("52;c;", 0) != 0);
    }
    CHECK_FALSE(h.vt.Contains("copied last assistant message"));
    CHECK(h.vt.Contains("PIKE_CLIPBOARD_OSC52=0"));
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
    REQUIRE(h.PumpUntil([&] {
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
    REQUIRE(h.PumpUntil([&] {
      return h.channel->Snapshot().turn_settled() &&
             h.channel->Snapshot().has_active_background_jobs();
    }));

    // Interactive input stays unlocked while background job runs.
    h.Type("typing while bg runs");
    CHECK(h.vt.Contains("typing while bg runs"));

    // Clear buffer and stop active background jobs via `/jobs stop all`.
    h.Type("\x15");
    h.SubmitLine("/jobs stop all");
    REQUIRE(h.PumpUntil(
        [&] { return !h.channel->Snapshot().has_active_background_jobs(); }));
    CHECK(h.channel->Snapshot().quiescent());
  }
}

TEST_CASE(
    "TuiSession: slash commands, tab completion, overlays, OAuth prompt, and "
    "suspend/resume round-trip cleanly") {
  TuiHarness h{{MakeTextSse("overlay test reply")}};

  // Tab completion expands `/he` to `/help`.
  h.Type("/he\t");
  CHECK(h.vt.Contains("/help"));
  h.Type("\x15");

  // Interactive overlays open and dismiss cleanly on Escape.
  for (std::string_view cmd :
       {"/settings", "/model", "/tree", "/resume", "/provider", "/theme"}) {
    h.SubmitLine(cmd);
    h.Type("\x1b");
    CHECK_FALSE(h.session->ExitRequested());
  }

  // `/name` renames session and `/new` starts a fresh session.
  h.SubmitLine("/name spec-renamed");
  CHECK(h.channel->Snapshot().session_name == "spec-renamed");

  const std::string before_id = h.channel->Snapshot().session_id;
  h.SubmitLine("/new");
  CHECK(h.channel->Snapshot().session_id != before_id);

  // OAuth prompt surfaces visibly without crashing.
  h.session->ShowOAuthPrompt("demo-mcp", "https://example.test/oauth");
  CHECK(h.vt.Contains("https://example.test/oauth"));

  // Suspend exits alt-screen around TerminalPort::SuspendProcess, queries the
  // post-resume dimensions via QuerySize(), and re-enters alt-screen cleanly.
  h.vt.SetOnSuspend([&] { h.vt.Resize(120, 34); });
  h.session->HandleSuspendSignal();
  CHECK(h.vt.SuspendCount() == 1);
  CHECK(h.vt.AltScreenDuringSuspend() == false);
  CHECK(h.vt.AltScreen());
  // Initial viewport was 100x30; row 33 (34th row) is only populated if
  // SyncSizeFromPort() picked up the resized 120x34 dimensions after resume.
  CHECK_FALSE(h.vt.Row(33).empty());
}
