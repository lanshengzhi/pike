#include "LoopbackHttpServer.hpp"
#include "TestDsl.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/tui/TuiApp.hpp"
#include "pike/tui/TuiSession.hpp"

#include <doctest/doctest.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using pike::test::CheckContainsAll;
using pike::test::CheckContainsNone;
using pike::test::CreateDirectories;
using pike::test::FindToolRecord;
using pike::test::MakeCodeArgs;
using pike::test::ReadFileOrEmpty;
using pike::test::RunTaskSync;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::TuiHarness;
using pike::test::VirtualTerminal;
using pike::test::WriteFile;
using pike::test::sse::BashTurn;
using pike::test::sse::ChatTurn;
using pike::test::sse::CodemodeTurn;
using pike::test::sse::JsonResponse;
using pike::test::sse::StreamBuilder;
using pike::test::sse::ToolCallTurn;
using pike::tui::ClipboardPaste;
using pike::tui::TuiOptions;

void CheckScreenHas(const VirtualTerminal& vt,
                    std::initializer_list<std::string_view> needles) {
  CheckContainsAll(vt.ScreenText(), needles);
}

void CheckScreenLacks(const VirtualTerminal& vt,
                      std::initializer_list<std::string_view> needles) {
  CheckContainsNone(vt.ScreenText(), needles);
}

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
    TuiHarness h{{ChatTurn("first answer")}};
    h.Type("hellx\x7fo");
    CHECK(h.vt.Contains("hello"));
    h.Type("\x1b[200~ world\x1b[201~");
    CHECK(h.vt.Contains("hello world"));

    h.Type("\r");
    h.WaitQuiescent("first answer");
    CHECK(h.vt.Contains("hello world"));
    CHECK(h.vt.NotifyCount() >= 1);
    REQUIRE(!h.vt.KeepAwakeHistory().empty());
    CHECK(h.vt.KeepAwakeHistory().front() == true);
    CHECK(h.vt.KeepAwakeHistory().back() == false);
  }

  SUBCASE("up recalls the previous prompt") {
    TuiHarness h{{ChatTurn("first answer")}};
    h.SubmitAndWait("hello world", "first answer");
    h.Type("\x1b[A!");
    CHECK(h.vt.Contains("hello world!"));
  }

  SUBCASE("the external editor returns edited text and updates the viewport") {
    TuiHarness h{{ChatTurn("unused reply")}};
    h.Type("hello world");
    ScopedEnv env_editor{"EDITOR", "vi"};
    h.vt.SetEditResult(std::string{"edited externally"});
    h.vt.SetOnEdit([&] { h.vt.Resize(112, 32); });
    h.Type("\x07");
    CHECK(h.vt.AltScreenDuringEdit() == false);
    CHECK(h.vt.AltScreen());
    CHECK(h.vt.LastEditorInitial() == "hello world");
    CHECK(h.vt.Contains("edited externally"));
    CHECK_FALSE(h.vt.Row(31).empty());
  }

  SUBCASE("clipboard paste inserts text") {
    TuiHarness h{{ChatTurn("unused reply")}};
    h.vt.SetNextPaste(
        {.kind = ClipboardPaste::Kind::kText, .text = "pasted snippet"});
    h.Type("\x16");
    CHECK(h.vt.ClipboardReads() >= 1);
    CHECK(h.vt.Contains("pasted snippet"));
  }
}

TEST_CASE("TuiSession: clipboard copying honors PIKE_CLIPBOARD_OSC52") {
  SUBCASE("enabled OSC 52 emits base64 payload on /copy") {
    ScopedEnv env_osc52{"PIKE_CLIPBOARD_OSC52", "1"};
    TuiHarness h{{ChatTurn("first answer")}};
    h.SubmitAndWait("say hi", "first answer");
    h.SubmitLine("/copy");
    CHECK(h.vt.HasOsc("52;c;Zmlyc3QgYW5zd2Vy"));
  }

  SUBCASE("disabled OSC 52 rejects /copy without emitting OSC 52 bytes") {
    ScopedEnv env_osc52{"PIKE_CLIPBOARD_OSC52", "0"};
    TuiHarness h{{ChatTurn("first answer")}};
    h.SubmitAndWait("say hi", "first answer");
    h.SubmitLine("/copy");
    CHECK(h.vt.CountOscPrefix("52;c;") == 0U);
    CHECK(h.vt.Contains("first answer"));
    CHECK_FALSE(h.session->ExitRequested());
  }
}

TEST_CASE(
    "TuiSession: tool execution renders sanitized output and background jobs "
    "keep input unlocked with /jobs control") {
  SUBCASE("bash tool output renders while stripping hostile terminal escapes") {
    TuiHarness h{{
        BashTurn(
            "c1",
            R"({"command":"printf 'safe-line \\033]52;c;ZXZpbA==\\007 ok\\n'"})"),
        ChatTurn("tool finished"),
    }};
    h.SubmitAndWait("run tool", "tool finished");
    CHECK(h.vt.Contains("safe-line"));
    for (const std::string& osc : h.vt.OscPayloads()) {
      CHECK(osc.find("ZXZpbA==") == std::string::npos);
    }
  }

  SUBCASE(
      "background job keeps input unlocked, shows status indicator, and stops "
      "via /jobs") {
    TuiHarness h{{
        BashTurn("c_bg", R"({"command":"sleep 30","background":true})"),
        ChatTurn("background started"),
    }};
    h.SubmitLine("launch bg");
    REQUIRE(h.WaitUntil([&] {
      return h.channel->Snapshot().turn_settled() &&
             h.channel->Snapshot().has_active_background_jobs() &&
             h.vt.Contains("bg: 1 running");
    }));
    CHECK(h.vt.Contains("bg: 1 running"));

    h.Type("typing while bg runs");
    CHECK(h.vt.Contains("typing while bg runs"));

    h.Type("\x15");
    h.SubmitLine("/jobs stop all");
    REQUIRE(h.WaitUntil([&] {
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
  TuiHarness h{{ChatTurn("overlay test reply")}};

  SUBCASE("tab completes slash commands") {
    h.Type("/he\t");
    CHECK(h.vt.Contains("/help"));
    h.Type("\x15");
  }

  SUBCASE("Escape closes command overlays without exiting") {
    for (const auto& [cmd, title] :
         std::array<std::pair<std::string_view, std::string_view>, 5>{{
             {"/settings", "Settings"},
             {"/model", "Select model"},
             {"/tree", "Session tree"},
             {"/resume", "Select session"},
             {"/provider", "Providers"},
         }}) {
      CAPTURE(cmd);
      REQUIRE_FALSE(h.vt.Contains(title));
      h.SubmitLine(cmd);
      REQUIRE(h.vt.Contains(title));
      h.Type("\x1b");
      REQUIRE(h.WaitUntil([&] { return !h.vt.Contains(title); }));
      CHECK_FALSE(h.session->ExitRequested());
    }
  }

  SUBCASE("Escape returns from the theme picker to Settings") {
    h.SubmitLine("/settings");
    REQUIRE(h.vt.Contains("Color theme for the interface"));
    h.Type("\r");
    REQUIRE(h.vt.Contains("Settings › Theme"));
    h.Type("\x1b");
    REQUIRE(h.WaitUntil([&] {
      return !h.vt.Contains("Settings › Theme") &&
             h.vt.Contains("Color theme for the interface");
    }));
    h.Type("\x1b");
    REQUIRE(h.WaitUntil([&] { return !h.vt.Contains("Settings"); }));
    CHECK_FALSE(h.session->ExitRequested());
  }

  SUBCASE("slash commands name the session and start a fresh session") {
    h.SubmitLine("/name spec-renamed");
    CHECK(h.channel->Snapshot().session_name == "spec-renamed");
    const std::string before_id = h.channel->Snapshot().session_id;
    h.SubmitLine("/new");
    CHECK(h.channel->Snapshot().session_id != before_id);
  }

  SUBCASE("the OAuth authorization URL is visible") {
    h.session->ShowOAuthPrompt("demo-mcp", "https://example.test/oauth");
    CHECK(h.vt.Contains("https://example.test/oauth"));
  }

  SUBCASE("resuming restores the fullscreen layout at the new size") {
    h.vt.SetOnSuspend([&] { h.vt.Resize(120, 34); });
    h.session->HandleSuspendSignal();
    CHECK(h.vt.SuspendCount() == 1);
    CHECK(h.vt.AltScreenDuringSuspend() == false);
    CHECK(h.vt.AltScreen());
    CHECK_FALSE(h.vt.Row(33).empty());
  }
}

TEST_CASE(
    "TuiSession: fullscreen viewport scrolling, scrollbar drag, and prompt "
    "jumping work with flash feedback") {
  auto make_numbered_lines = [](std::string_view prefix, int count) {
    std::string body;
    for (int i = 1; i <= count; ++i) {
      if (i > 1) body += '\n';
      body += "- " + std::string{prefix} + "-" + (i < 10 ? "0" : "") +
              std::to_string(i);
    }
    return ChatTurn(body);
  };

  TuiOptions opts;
  opts.tui_mode = "fullscreen";
  TuiHarness h{
      {make_numbered_lines("ALPHA", 14), make_numbered_lines("OMEGA", 14)},
      opts,
      80,
      16};

  h.SubmitAndWait("first question", "ALPHA-14");
  h.SubmitAndWait("second question", "OMEGA-14");
  CHECK(h.vt.Contains("OMEGA-14"));
  CHECK_FALSE(h.vt.Contains("ALPHA-01"));

  int last_sb_row = -1;
  for (int r = 0; r < h.vt.Rows(); ++r) {
    const std::string row = h.vt.Row(r);
    if (row.find("┃") != std::string::npos ||
        row.find("│") != std::string::npos) {
      last_sb_row = r;
    }
  }
  REQUIRE(last_sb_row >= 1);

  SUBCASE("Ctrl+Home and Ctrl+End move to transcript boundaries") {
    h.Type("\x1b[1;5H");
    CHECK_FALSE(h.vt.Contains("OMEGA-14"));
    const std::string top_screen = h.vt.ScreenText();
    h.Type("\x1b[1;5F");
    CHECK(h.vt.Contains("OMEGA-14"));
    CHECK(h.vt.ScreenText() != top_screen);
  }

  SUBCASE("the mouse wheel scrolls the transcript") {
    h.Type("\x1b[<64;10;4M");
    CHECK_FALSE(h.vt.Contains("OMEGA-14"));
    h.Type("\x1b[<65;10;4M");
    CHECK(h.vt.Contains("OMEGA-14"));
  }

  SUBCASE("page keys scroll the transcript") {
    h.Type("\x1b[5~");
    CHECK_FALSE(h.vt.Contains("OMEGA-14"));
    h.Type("\x1b[6~");
    CHECK(h.vt.Contains("OMEGA-14"));
  }

  SUBCASE("dragging the scrollbar moves the viewport") {
    h.Type("\x1b[1;5H");
    const std::string top_screen = h.vt.ScreenText();
    h.Type("\x1b[1;5F");
    h.Type(VirtualTerminal::SgrDrag(79, 0, 79, 0));
    CHECK(h.vt.ScreenText() == top_screen);
    h.Type(VirtualTerminal::SgrDrag(79, 0, 79, last_sb_row));
    CHECK(h.vt.Contains("OMEGA-14"));
  }

  SUBCASE("previous prompt navigation flashes its destination") {
    h.Type("\x1b[1;5A");
    CheckScreenHas(h.vt, {"2/2", "second question"});
    h.Type("\x1b[1;5A");
    CheckScreenHas(h.vt, {"1/2", "first question"});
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
  TuiHarness h{{ChatTurn("SelectionTarget alpha beta")}, opts, 90, 20};
  h.SubmitAndWait("show target", "SelectionTarget alpha beta");

  const auto target = h.vt.FindCell("SelectionTarget");
  const auto alpha = h.vt.FindCell("alpha");
  REQUIRE(target.has_value());
  REQUIRE(alpha.has_value());
  const auto [target_row, target_col] = *target;
  const int alpha_col = alpha->second;

  SUBCASE("dragging copies the selected text") {
    h.Type(VirtualTerminal::SgrDrag(target_col, target_row, target_col + 15,
                                    target_row));
    CHECK(h.vt.HasOsc("52;c;U2VsZWN0aW9uVGFyZ2V0"));
  }

  SUBCASE("double-click copies the selected word") {
    h.Type(VirtualTerminal::SgrClick(alpha_col + 1, target_row, 2));
    CHECK(h.vt.HasOsc("52;c;YWxwaGE="));
  }

  SUBCASE(
      "triple-click copies the complete line and Escape clears the selection") {
    REQUIRE(h.vt.Row(target_row).starts_with(" SelectionTarget alpha beta"));
    h.Type(VirtualTerminal::SgrClick(target_col, target_row, 3));
    CHECK(h.vt.HasOsc("52;c;IFNlbGVjdGlvblRhcmdldCBhbHBoYSBiZXRh"));

    const std::size_t osc52_before = h.vt.CountOscPrefix("52;c;");
    h.Type("\x1b[27u\x03");
    CHECK(h.vt.CountOscPrefix("52;c;") == osc52_before);
    CHECK_FALSE(h.session->ExitRequested());
    h.Type("\x03");
    CHECK(h.vt.CountOscPrefix("52;c;") == osc52_before);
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
  TuiHarness h{{ChatTurn("| 项目 | 说明 |\n| --- | --- |\n"
                         "| ADR-0002 | 三阶段消息模型 + 单一 `ReadModel` |\n"
                         "| ADR-0007 | 追加式 JSONL session store |\n")},
               opts,
               90,
               20};

  h.SubmitAndWait("show summary", "追加式 JSONL");
  REQUIRE(h.vt.Contains("三阶段消息模型"));
  const auto c2 = h.vt.FindCell("三");
  const auto c7 = h.vt.FindCell("追加式 JSONL");
  REQUIRE(c2.has_value());
  REQUIRE(c7.has_value());
  const auto [row_adr2, san_col] = *c2;
  const int row_adr7 = c7->first;
  REQUIRE(row_adr7 > row_adr2);
  const std::string before_adr2 = h.vt.Row(row_adr2);
  const std::string before_adr7 = h.vt.Row(row_adr7);

  SUBCASE(
      "mid-glyph start and end expand to whole graphemes without shifting "
      "table borders") {
    h.vt.ClearRawOutput();
    h.Type(VirtualTerminal::SgrDrag(san_col + 3, row_adr2, san_col + 5,
                                    row_adr2, /*release=*/false));
    CHECK(h.vt.Row(row_adr2) == before_adr2);
    CHECK(h.vt.RawOutput().find("\x1b[7m阶段\x1b[27m") != std::string::npos);
    h.Type(VirtualTerminal::SgrMouse(0, san_col + 5, row_adr2, 'm'));
    CHECK(h.vt.Row(row_adr2) == before_adr2);
    CHECK(h.vt.LastOscPrefix("52;c;") == "52;c;6Zi25q61");
  }

  SUBCASE("single-cell drag inside either half of a wide glyph selects it") {
    struct CjkDrag {
      int dc0, dc1;
      std::string_view highlight, osc52;
    };
    for (const auto& tc : std::array<CjkDrag, 2>{{
             {2, 3, "\x1b[7m阶\x1b[27m", "52;c;6Zi2"},
             {5, 1, "\x1b[7m三阶段\x1b[27m", "52;c;5LiJ6Zi25q61"},
         }}) {
      CAPTURE(tc.osc52);
      h.vt.ClearRawOutput();
      h.Type(VirtualTerminal::SgrDrag(san_col + tc.dc0, row_adr2,
                                      san_col + tc.dc1, row_adr2, false));
      CHECK(h.vt.Row(row_adr2) == before_adr2);
      CHECK(h.vt.RawOutput().find(tc.highlight) != std::string::npos);
      h.Type(VirtualTerminal::SgrMouse(0, san_col + tc.dc1, row_adr2, 'm'));
      CHECK(h.vt.LastOscPrefix("52;c;") == tc.osc52);
    }
  }

  SUBCASE("multi-line drag across mid-glyph boundaries preserves both rows") {
    h.vt.ClearRawOutput();
    h.Type(VirtualTerminal::SgrDrag(san_col + 3, row_adr2, san_col + 3,
                                    row_adr7, false));
    CHECK(h.vt.Row(row_adr2) == before_adr2);
    CHECK(h.vt.Row(row_adr7) == before_adr7);
    h.Type(VirtualTerminal::SgrMouse(0, san_col + 3, row_adr7, 'm'));
    CHECK(h.vt.Row(row_adr2) == before_adr2);
    CHECK(h.vt.Row(row_adr7) == before_adr7);
    REQUIRE(h.vt.LastOscPrefix("52;c;").starts_with("52;c;"));
    CHECK(h.vt.RawOutput().find("追加\x1b[27m") != std::string::npos);
  }
}

TEST_CASE(
    "TuiSession: fullscreen transcript search finds UTF-8 matches, navigates "
    "matches, and handles resize and close cleanly") {
  auto make_utf8_body = []() {
    std::string body = "- CAFÉ-needle-one";
    for (int i = 1; i <= 20; ++i) {
      body += "\n- filler-row-" + std::to_string(i);
    }
    body += "\n- café-needle-two";
    return body;
  };
  auto open_utf8_search = [](TuiHarness& h) {
    h.SubmitAndWait("emit utf8 transcript", "café-needle-two");
    CHECK_FALSE(h.vt.Contains("CAFÉ-needle-one"));
    h.Type("\x1b[102;6u");
    CHECK(h.vt.Contains("Find in transcript"));
    h.Type("café-needle");
    CHECK(h.vt.Contains("/2"));
  };

  SUBCASE("keyboard and mouse cycle between UTF-8 matches") {
    TuiOptions opts;
    opts.tui_mode = "fullscreen";
    TuiHarness h{{ChatTurn(make_utf8_body())}, opts, 80, 16};
    open_utf8_search(h);

    const bool initially_one = h.vt.Contains("CAFÉ-needle-one");
    const std::string_view other =
        initially_one ? "café-needle-two" : "CAFÉ-needle-one";
    const std::string_view first =
        initially_one ? "CAFÉ-needle-one" : "café-needle-two";

    h.Type("\r");
    CHECK(h.vt.Contains(other));
    h.Type("\x1b[13;2u");
    CHECK(h.vt.Contains(first));

    const auto nav = h.vt.FindCell("↓");
    REQUIRE(nav.has_value());
    h.Type(VirtualTerminal::SgrMouse(0, nav->second, nav->first, 'M'));
    CHECK(h.vt.Contains(other));
  }

  SUBCASE("search survives resize and closes with Escape") {
    TuiOptions opts;
    opts.tui_mode = "fullscreen";
    TuiHarness h{{ChatTurn(make_utf8_body())}, opts, 80, 16};
    open_utf8_search(h);

    h.vt.Resize(96, 18);
    h.session->Resize(96, 18);
    CHECK(h.vt.Contains("/2"));

    h.Type("\x1b");
    REQUIRE(h.WaitUntil([&] { return !h.vt.Contains("/2"); }));
    CHECK_FALSE(h.vt.Contains("Find in transcript"));
  }

  SUBCASE("regular mode disables fullscreen transcript search") {
    TuiOptions opts;
    opts.tui_mode = "fullscreen";
    TuiHarness h{{ChatTurn("unused reply")}, opts, 80, 16};

    h.SubmitLine("/settings");
    h.Type("TUI mode\r");
    CHECK_FALSE(h.vt.AltScreen());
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
          ToolCallTurn({
              {.id = "sh_body",
               .name = "bash",
               .arguments =
                   R"({"command":"printf 'Error[%s]: %s\\n' lint bad-body-token; exit 3"})"},
              {.id = "sh_bad",
               .name = "bash",
               .arguments = R"({"command":"   "})"},
              {.id = "sh_bad_timeout",
               .name = "bash",
               .arguments =
                   R"({"timeout":"bad","command":"echo tolerant-cmd"})"},
          }),
          ChatTurn("bash errors done"),
      },
      {},
      120,
      50,
  };

  h.SubmitAndWait("check bash errors", "bash errors done");
  const auto* bad = FindToolRecord(h.channel->Snapshot(), "sh_bad");
  REQUIRE(bad != nullptr);
  CHECK_FALSE(bad->success);
  CHECK(bad->error_code == "InvalidArgument");
  REQUIRE_FALSE(bad->error_message.empty());

  auto verify = [&](const VirtualTerminal& vt) {
    CheckScreenHas(vt, {"Error[lint]: bad-body-token", "(exit 3)",
                        bad->error_message, "$ echo tolerant-cmd"});
    CheckScreenLacks(
        vt, {"Error[InvalidArgument]:", "Error[ToolValidationFailed]:"});
  };
  verify(h.vt);
  const auto reloaded = h.ReopenPersisted(120, 50);
  verify(reloaded->vt);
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
            ToolCallTurn({
                {.id = "w1",
                 .name = "write",
                 .arguments =
                     R"({"path":"sample.txt","content":"a\nb\nc\nd\ne\n"})"},
                {.id = "r1",
                 .name = "read",
                 .arguments = R"({"path":"sample.txt","offset":2,"limit":3})"},
                {.id = "r2",
                 .name = "read",
                 .arguments = R"({"path":"sample.txt","offset":-2})"},
                {.id = "r3",
                 .name = "read",
                 .arguments =
                     R"({"file_path":"legacy.txt","offset":"10","limit":"5"})"},
                {.id = "e1",
                 .name = "edit",
                 .arguments =
                     R"({"path":"sample.txt","edits":[{"old_text":"b","new_text":"B"}]})"},
                {.id = "g1",
                 .name = "grep",
                 .arguments =
                     R"({"pattern":"B","path":"sample.txt","limit":5})"},
                {.id = "f1",
                 .name = "find",
                 .arguments = R"({"pattern":"*.txt","path":".","limit":5})"},
                {.id = "l1",
                 .name = "ls",
                 .arguments = R"({"path":".","limit":10})"},
                {.id = "ts1",
                 .name = "tool_search",
                 .arguments = R"({"query":"github issues","limit":4})"},
                {.id = "u1",
                 .name = "mcp__demo__ping",
                 .arguments = R"({"target":"alpha"})"},
            }),
            ChatTurn("all tools rendered"),
        },
        opts,
        120,
        110,
    };

    h.SubmitAndWait("exercise built-in tools", "all tools rendered");
    CheckScreenHas(
        h.vt,
        {"read sample.txt:2-4", "read sample.txt:-2", "read legacy.txt:10-14",
         "grep /B/ in sample.txt limit 5", "find *.txt in . (limit 5)",
         "ls . (limit 10)", "tool_search github issues (limit 4)",
         "mcp__demo__ping target=\"alpha\""});

    h.SubmitLine("/tree");
    CheckScreenHas(h.vt, {"[write: sample.txt]", "[read: sample.txt:2-4]",
                          "[read: sample.txt:-2]", "[read: legacy.txt:10-14]",
                          "[edit: sample.txt]", "[grep: /B/ in sample.txt]",
                          "[find: *.txt in .]", "[ls: .]",
                          "[tool_search: github issues]", "[mcp__demo__ping:"});
    h.Type("\x1b");
  }

  SUBCASE("bash_stop renders dedicated card and /tree preview") {
    TuiHarness h{
        {
            BashTurn("bg_start", R"({"command":"sleep 30","background":true})"),
            ToolCallTurn({{.id = "bg_stop",
                           .name = "bash_stop",
                           .arguments = R"({"id":"bg_1"})"}}),
            ChatTurn("stopped job"),
        },
        {},
        120,
        40,
    };
    h.SubmitAndWait("start and stop bg job", "stopped job");
    CHECK(h.vt.Contains("bash_stop bg_1"));
    CHECK_FALSE(h.vt.Contains("id=\"bg_1\""));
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
      "for (let i = 1; i <= 20; ++i) out.push('CM-OUT-' + "
      "String(i).padStart(2, '0'));\n"
      "return out.join('\\n');\n";

  TuiHarness h{
      {CodemodeTurn("cm_done_1", script), ChatTurn("codemode finished")},
      {},
      120,
      70};
  h.SubmitAndWait("run codemode", "codemode finished");

  CheckScreenHas(
      h.vt, {"codemode [completed]", "7 calls (7 ok)", "// script-line-1",
             "2 earlier calls, Ctrl+O to expand", "[ok] write", "\"f7.txt\"",
             "CM-OUT-01", "Ctrl+O to expand"});
  CHECK((h.vt.Contains("ms)") || h.vt.Contains("s)")));
  CheckScreenLacks(h.vt, {"code=\"// script-line-1",
                          "// script-line-5-hidden-when-collapsed",
                          "\"f1.txt\"", "CM-OUT-20"});

  h.Type("\x0f");
  CheckScreenHas(h.vt, {"// script-line-5-hidden-when-collapsed", "\"f1.txt\"",
                        "CM-OUT-20"});
  CHECK_FALSE(h.vt.Contains("2 earlier calls, Ctrl+O to expand"));

  h.Type("\x0f");
  CheckScreenLacks(h.vt, {"// script-line-5-hidden-when-collapsed",
                          "\"f1.txt\"", "CM-OUT-20"});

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
      {CodemodeTurn("cm_live_abort",
                    "// live-script-line-1\n// live-script-line-2\n"
                    "// live-script-line-3\n// live-script-line-4\n"
                    "// live-script-line-5-expanded-only\n"
                    "await tools.write({ path: 'before_abort.txt', content: "
                    "'persisted-ok' });\n"
                    "try { await tools.read({ path: 'missing-for-error.txt' "
                    "}); } catch (e) {}\n"
                    "text('partial-live-output');\n"
                    "await tools.bash({ command: 'exec sleep 30' });\n")},
      opts,
      120,
      50};

  h.SubmitLine("run live codemode");
  REQUIRE(h.WaitUntil(
      [&] {
        return h.vt.Contains("[running] bash") && h.vt.Contains("[ok] write") &&
               h.vt.Contains("[error] read");
      },
      std::chrono::seconds{10}));

  CheckScreenHas(
      h.vt,
      {"codemode [running]", "3 calls (1 running, 1 ok, 1 error)",
       "// live-script-line-1", "before_abort.txt", "missing-for-error.txt"});
  CHECK_FALSE(h.vt.Contains("// live-script-line-5-expanded-only"));

  h.Type("\x0f");
  CHECK(h.vt.Contains("// live-script-line-5-expanded-only"));
  h.Type("\x0f");
  CHECK_FALSE(h.vt.Contains("// live-script-line-5-expanded-only"));

  h.Type("\x1b[27u");
  h.WaitQuiescent("codemode [aborted]", std::chrono::seconds{10});
  CHECK(h.channel->Snapshot().last_outcome ==
        pike::session::RunOutcome::kAborted);
  CHECK(h.channel->Snapshot().active_tools.empty());
  CheckScreenHas(h.vt,
                 {"3 calls (1 ok, 1 error, 1 cancelled)", "[cancelled] bash",
                  "partial-live-output", "(aborted)"});
}

TEST_CASE(
    "TuiSession: codemode error, validation, and Output Spill cards render "
    "sanitized details live and after JSONL reload") {
  const std::string err_args = MakeCodeArgs(
      "await tools.write({ path: 'err_side.txt', content: 'ok' });\n"
      "text('partial-err-out \\x1b]52;c;ZXZpbA==\\x07 clean');\n"
      "throw new Error('boom-from-script');\n");
  const std::string spill_args = MakeCodeArgs(
      "const out = [];\n"
      "for (let i = 1; i <= 2500; ++i) out.push('CM-SPILL-' + "
      "String(i).padStart(4, '0'));\n"
      "return out.join('\\n');\n");

  TuiHarness h{
      {
          ToolCallTurn({
              {.id = "cm_err", .name = "codemode", .arguments = err_args},
              {.id = "cm_bad",
               .name = "codemode",
               .arguments = R"({"code":"   "})"},
              {.id = "cm_spill", .name = "codemode", .arguments = spill_args},
          }),
          ChatTurn("codemode errors and spill done"),
      },
      {},
      140,
      90,
  };

  h.SubmitAndWait("check codemode errors and spill",
                  "codemode errors and spill done", std::chrono::seconds{15});
  CAPTURE(h.vt.ScreenText());

  for (const std::string& osc : h.vt.OscPayloads()) {
    CHECK(osc.find("ZXZpbA==") == std::string::npos);
  }
  const auto* bad_rec = FindToolRecord(h.channel->Snapshot(), "cm_bad");
  REQUIRE(bad_rec != nullptr);
  CHECK_FALSE(bad_rec->success);
  REQUIRE_FALSE(bad_rec->error_message.empty());
  const auto* spill_rec = FindToolRecord(h.channel->Snapshot(), "cm_spill");
  REQUIRE(spill_rec != nullptr);
  REQUIRE_FALSE(spill_rec->spilled_output_path.empty());

  CheckScreenHas(h.vt, {"codemode [script_error]", "1 call (1 ok)",
                        "boom-from-script", "partial-err-out", "(script_error)",
                        bad_rec->error_message, "codemode [completed]",
                        "CM-SPILL-0001", "(truncated; spill:", "cm_spill.log"});
  CheckScreenLacks(
      h.vt, {"Error[InvalidArgument]:", "Error[ToolExecutionFailed]:",
             "[codemode completed in ", "[codemode script_error after "});

  const auto reloaded = h.ReopenPersisted(140, 90);
  CheckScreenHas(reloaded->vt, {"codemode [script_error]", "boom-from-script",
                                "(script_error)", bad_rec->error_message,
                                "(truncated; spill:", "cm_spill.log"});
  CHECK_FALSE(reloaded->vt.Contains("Error[InvalidArgument]:"));
}

TEST_CASE(
    "TuiSession: /provider add, test, reload, and remove hot-reload "
    "ModelRuntime with record_trace = false on probes") {
  TuiHarness h{TuiHarness::LiveTag{}};
  CheckScreenHas(h.vt, {"no provider (/provider)", "No providers configured"});

  std::size_t models_hits = 0, chat_hits = 0;
  bool include_third = false;
  pike::testing::LoopbackHttpServer server{
      h.channel->Loop(),
      [&](std::string_view req) -> pike::testing::HttpResponseScript {
        if (req.starts_with("GET /v1/models")) {
          ++models_hits;
          std::string body =
              R"({"data":[{"id":"gw-alpha","context_length":128000,"supported_parameters":["reasoning"]},{"id":"gw-beta","context_length":64000})";
          if (include_third) {
            body += R"(,{"id":"gw-gamma","context_length":32000})";
          }
          return JsonResponse(body + "]}");
        }
        if (req.starts_with("POST /v1/chat/completions")) {
          ++chat_hits;
          return {.status = 200,
                  .headers = {{"Content-Type", "text/event-stream"}},
                  .chunks = {ChatTurn("live gateway reply")}};
        }
        return {.status = 404, .status_text = "Not Found", .chunks = {"{}"}};
      }};
  REQUIRE(server.ok());

  h.SubmitLine("/provider");
  REQUIRE(h.vt.Contains("Providers"));
  REQUIRE(h.vt.Contains("+ Add custom gateway"));
  const std::size_t preset_count =
      h.channel->Models().Catalog().ProviderStatuses().size();
  REQUIRE(preset_count >= 1);
  for (std::size_t i = 0; i < preset_count; ++i) h.Type("\x1b[B");
  h.Type("\r");
  REQUIRE(h.vt.Contains("Add custom gateway (1/4: Name)"));
  h.SubmitLine("localgw");
  REQUIRE(h.vt.Contains("Add custom gateway (2/4: Base URL)"));
  h.SubmitLine(server.BaseUrl() + "/v1");
  REQUIRE(h.vt.Contains("Add custom gateway (3/4: Wire protocol)"));
  h.Type("\r");
  REQUIRE(h.vt.Contains("Add custom gateway (4/4: Authentication)"));
  h.Type("\x1b[B\x1b[B\r");
  REQUIRE(h.WaitUntil([&] {
    return h.vt.Contains("Added localgw") && h.vt.Contains("ready · 2 models");
  }));

  CHECK(models_hits == 1);
  CheckContainsNone(ReadFileOrEmpty(h.trace_path), {"/v1/models", "gw-alpha"});
  const auto status = h.channel->Models().Catalog().FindProvider("localgw");
  REQUIRE(status.has_value());
  CHECK(status->ready);
  CHECK(status->model_count == 2);
  CHECK(h.channel->Models().Catalog().AvailableModels().size() == 2);

  for (std::size_t i = 0; i <= preset_count; ++i) h.Type("\x1b[A");
  include_third = true;
  h.Type("t");
  REQUIRE(h.WaitUntil([&] {
    return h.vt.Contains("Tested localgw") && h.vt.Contains("3 models");
  }));
  CHECK(models_hits == 2);
  CHECK(h.channel->Models().Catalog().AvailableModels().size() == 3);
  CHECK(ReadFileOrEmpty(h.trace_path).find("/v1/models") == std::string::npos);

  h.Type("r");
  REQUIRE(h.WaitUntil(
      [&] { return h.vt.Contains("Reloaded providers and catalog"); }));
  CHECK(models_hits == 3);
  CHECK(ReadFileOrEmpty(h.trace_path).find("/v1/models") == std::string::npos);

  h.Type("\x1b[27u");
  REQUIRE_FALSE(h.vt.Contains("Manage ready providers"));
  CHECK_FALSE(h.vt.Contains("No providers configured"));

  h.SubmitLine("/model gw-alpha");
  CHECK(h.channel->Snapshot().model == "gw-alpha");
  CHECK(h.vt.Contains("gw-alpha"));

  h.SubmitAndWait("hello shared http", "live gateway reply");
  CHECK(chat_hits == 1);
  const std::string trace_after_chat = ReadFileOrEmpty(h.trace_path);
  CheckContainsAll(trace_after_chat,
                   {": PIKE_TRACE v1\n", "live gateway reply"});
  CHECK(trace_after_chat.find("/v1/models") == std::string::npos);

  h.SubmitLine("/provider");
  REQUIRE(h.vt.Contains("localgw"));
  h.Type("\r");
  REQUIRE(h.vt.Contains("Provider: localgw"));
  h.Type("\x1b[B\x1b[B\r");
  REQUIRE(h.vt.Contains("Removed provider localgw"));
  CHECK_FALSE(
      h.channel->Models().Catalog().FindProvider("localgw").has_value());
  CHECK(h.channel->Models().Catalog().AvailableModels().empty());
}

TEST_CASE(
    "TuiSession: /login and /logout hot-reload stored credentials with masked "
    "input and record_trace = false") {
  TuiHarness h{TuiHarness::LiveTag{}};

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
            return JsonResponse(
                R"({"data":[{"id":"secure-chat","context_length":100000,"supported_parameters":["reasoning"]}]})");
          }
          return JsonResponse(R"({"error":"missing key"})", 401, {},
                              "Unauthorized");
        }
        return {.status = 404, .status_text = "Not Found", .chunks = {"{}"}};
      }};
  REQUIRE(server.ok());

  REQUIRE(
      h.channel->Models()
          .Providers()
          .Add({.name = "authgw",
                .base_url = server.BaseUrl() + "/v1",
                .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
                .auth_mode = pike::ai::ProviderAuthMode::kEnvVar,
                .api_key_env = "PIKE_TUI_UNSET_TEST_KEY"})
          .has_value());
  const auto st = h.channel->Models().Catalog().FindProvider("authgw");
  REQUIRE(st.has_value());
  CHECK_FALSE(st->ready);

  h.SubmitLine("/login authgw");
  REQUIRE(h.vt.Contains("API Key: authgw"));
  h.Type("sk-tui-secret-123");
  CHECK_FALSE(h.vt.Contains("sk-tui-secret-123"));
  CHECK(h.vt.Contains("•"));
  h.Type("\r");

  REQUIRE(h.WaitUntil([&] {
    return h.vt.Contains("Saved key for authgw") &&
           h.vt.Contains("ready · 1 model");
  }));
  CHECK(auth_models_hits == 1);
  CHECK(last_auth_header == "Bearer sk-tui-secret-123");
  CHECK(ReadFileOrEmpty(h.trace_path).find("/v1/models") == std::string::npos);

  const auto ready_st = h.channel->Models().Catalog().FindProvider("authgw");
  REQUIRE(ready_st.has_value());
  CHECK(ready_st->ready);
  CHECK(ready_st->has_stored_key);
  CHECK(ready_st->model_count == 1);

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
  TuiHarness h{
      TuiHarness::LiveTag{},
      R"({"providers":{"broken":{"protocol":"bogus_proto","base_url":"https://broken.example/v1"}}})"};

  h.SubmitLine("/provider");
  REQUIRE(h.vt.Contains("broken"));
  REQUIRE(h.vt.Contains("bogus_proto"));
  h.Type("\x1b[27u");

  pike::testing::LoopbackHttpServer server{
      h.channel->Loop(),
      [](std::string_view req) -> pike::testing::HttpResponseScript {
        if (req.starts_with("GET /v1/models")) {
          return JsonResponse(
              R"({"data":[{"id":"reasoner-1","context_length":128000,"supported_parameters":["reasoning"]},{"id":"fast-2","context_length":64000}]})");
        }
        return {.status = 404, .status_text = "Not Found", .chunks = {"{}"}};
      }};
  REQUIRE(server.ok());

  h.SubmitLine("/model");
  REQUIRE(h.vt.Contains("Select model"));
  REQUIRE_FALSE(h.vt.Contains("reasoner-1"));

  h.AddNoAuthProvider("reactive", server.BaseUrl() + "/v1");
  h.RefreshCatalog(/*save_cache=*/true);
  REQUIRE(h.WaitUntil(
      [&] { return h.vt.Contains("reasoner-1") && h.vt.Contains("fast-2"); }));

  h.Type("reasoner-1\r");
  CHECK(h.channel->Snapshot().model == "reasoner-1");
  CHECK(h.channel->Snapshot().provider == "reactive");

  const std::string initial_thinking = h.channel->Snapshot().thinking_level;
  h.Type("\x1b[Z");
  CHECK(h.channel->Snapshot().thinking_level != initial_thinking);

  h.Type("\x10");
  CHECK(h.channel->Snapshot().model == "reactive/fast-2");
  h.Type("\x10");
  CHECK(h.channel->Snapshot().model == "reactive/reasoner-1");

  h.SubmitLine("/scoped-models");
  REQUIRE(h.vt.Contains("Scoped models"));
  REQUIRE(h.vt.Contains("reasoner-1"));
  REQUIRE(h.vt.Contains("fast-2"));
  h.Type(" \x13");
  CHECK(h.channel->Models().Catalog().ScopedModels().size() == 1);
  h.Type("\x1b[27u");
}

TEST_CASE(
    "TuiSession: coalesces streaming deltas at 16 ms while bypassing for "
    "keystrokes and flushing on RunFinished") {
  SUBCASE("40 synchronous SSE deltas coalesce into minimal sync frames") {
    StreamBuilder b;
    for (int i = 0; i < 40; ++i) b.ChatDelta("tok" + std::to_string(i) + " ");
    TuiHarness h{{b.ChatDelta({}, {}, "stop").ChatDone().Build()}};
    h.Type("burst stream");
    h.vt.ClearRawOutput();
    h.Type("\r");
    h.WaitQuiescent("tok39");
    CHECK(pike::test::CountSubstr(h.vt.RawOutput(), "\x1b[?2026h") <= 8);
    CheckScreenHas(h.vt, {"tok0", "tok39"});
  }

  SUBCASE("keystroke bypasses pending coalesced stream frame immediately") {
    TuiHarness h{TuiHarness::LiveTag{}, R"({"providers":{}})"};
    pike::testing::LoopbackHttpServer server{
        h.channel->Loop(),
        [](std::string_view req) -> pike::testing::HttpResponseScript {
          if (req.starts_with("GET /v1/models")) {
            return JsonResponse(R"({"data":[{"id":"stream-model"}]})");
          }
          if (req.starts_with("POST /v1/chat/completions")) {
            StreamBuilder burst;
            for (int i = 0; i < 30; ++i) {
              burst.ChatDelta("seg" + std::to_string(i) + " ");
            }
            return {.status = 200,
                    .headers = {{"Content-Type", "text/event-stream"}},
                    .chunks = {burst.Build(), ChatTurn("FINAL_MARKER")},
                    .chunk_delays_ms = {0, 120}};
          }
          return {.status = 404, .status_text = "Not Found", .chunks = {"{}"}};
        }};
    REQUIRE(server.ok());

    h.AddNoAuthProvider("localstream", server.BaseUrl() + "/v1");
    h.RefreshCatalog(/*save_cache=*/false);
    REQUIRE(
        h.channel
            ->Submit(pike::session::SessionCommand{pike::session::SwitchModel{
                .model = "localstream/stream-model"}})
            .has_value());

    h.SubmitLine("hello stream");
    REQUIRE(h.WaitUntil([&] {
      return h.channel->Snapshot().streaming_text.find("seg29") !=
             std::string::npos;
    }));

    h.vt.ClearRawOutput();
    h.Type("Z");
    CHECK(pike::test::CountSubstr(h.vt.RawOutput(), "\x1b[?2026h") == 1);
    CheckScreenHas(h.vt, {"Z", "seg29"});

    h.WaitQuiescent();
    CHECK(h.vt.Contains("FINAL_MARKER"));
  }
}

TEST_CASE(
    "TuiSession: regular mode freezes above-viewport scrollback during "
    "streaming and avoids rewriting unchanged dock rows") {
  StreamBuilder b;
  b.ChatDelta("| ColA | ColB |\n| --- | --- |\n");
  for (int i = 0; i < 30; ++i) {
    b.ChatDelta("| r" + std::to_string(i) + " | v" + std::to_string(i) +
                " |\n");
  }
  b.ChatDelta("| much_wider_column_a_value_0123456789 | tail_sentinel |\n");

  TuiOptions opts;
  opts.tui_mode = "regular";
  TuiHarness h{{b.ChatDelta({}, {}, "stop").ChatDone().Build()}, opts, 80, 24};
  REQUIRE_FALSE(h.vt.AltScreen());

  h.Type("stream regular");
  h.vt.ClearRawOutput();
  h.Type("\r");
  h.WaitQuiescent("tail_sentinel");
  CHECK(pike::test::CountSubstr(h.vt.RawOutput(), "\x1b[2J") == 0);
  CHECK(pike::test::CountSubstr(h.vt.RawOutput(), "\x1b[3J") == 0);
  CHECK(h.vt.Contains("tail_sentinel"));

  h.vt.ClearRawOutput();
  h.Type("x");
  CHECK(pike::test::CountSubstr(h.vt.RawOutput(), "\x1b[2K") == 1);
  CHECK(h.vt.Contains("x"));

  h.vt.ClearRawOutput();
  h.vt.Resize(100, 24);
  h.session->Resize(100, 24);
  CHECK(pike::test::CountSubstr(h.vt.RawOutput(), "\x1b[2J") == 1);
  CHECK(pike::test::CountSubstr(h.vt.RawOutput(), "\x1b[3J") == 1);
  CHECK(h.vt.Contains("tail_sentinel"));
}

TEST_CASE(
    "TuiSession: cold start clears once and Ctrl+C status embeds in bottom "
    "border without shifting transcript") {
  std::string long_reply;
  for (int i = 0; i < 35; ++i) {
    long_reply += "transcript-line-" + std::to_string(i) + '\n';
  }
  TuiHarness h{{ChatTurn(long_reply)}, {}, 100, 30};
  CHECK(pike::test::CountSubstr(h.vt.RawOutput(), "\x1b[2J") == 1);

  h.SubmitAndWait("fill viewport", "transcript-line-34");
  h.Type("draft prompt text");
  REQUIRE(h.vt.Contains("draft prompt text"));

  h.vt.ClearRawOutput();
  h.Type("\x03");
  CHECK(h.vt.Contains("Press Ctrl+C again to exit"));
  CHECK_FALSE(h.vt.Contains("draft prompt text"));
  CHECK(pike::test::CountSubstr(h.vt.RawOutput(), "\x1b[2K") <= 3);
  CHECK(h.vt.RawOutput().size() < 700);

  h.Type("\r");
  CHECK_FALSE(h.vt.Contains("Press Ctrl+C again to exit"));

  h.Type("\x03");
  REQUIRE(h.vt.Contains("Press Ctrl+C again to exit"));
  h.Type("a");
  CHECK_FALSE(h.vt.Contains("Press Ctrl+C again to exit"));
  CHECK(h.vt.Contains("a"));

  h.Type("\x03");
  REQUIRE(h.vt.Contains("Press Ctrl+C again to exit"));
  REQUIRE(
      h.WaitUntil([&] { return !h.vt.Contains("Press Ctrl+C again to exit"); },
                  std::chrono::milliseconds{1500}));
  CHECK_FALSE(h.session->ExitRequested());
}

TEST_CASE(
    "TuiSession: requests Kitty keyboard flags without key-release reporting "
    "and pops on Stop") {
  TuiHarness h;
  CHECK(h.vt.RawOutput().find("\x1b[>5u\x1b[?u") != std::string::npos);
  CHECK(h.vt.RawOutput().find("\x1b[>7u") == std::string::npos);

  h.Type("\x1b[?5u\x1b[?1;2c");
  h.Type("a\x1b[98;1:3uc");
  CHECK(h.vt.Contains("ac"));
  CheckScreenLacks(h.vt, {"abc", "1:3u"});

  h.vt.ClearRawOutput();
  h.session->Stop();
  CHECK(h.vt.RawOutput().find("\x1b[<u") != std::string::npos);
}

TEST_CASE(
    "TuiSession: Unicode grapheme width, multi-script case-folding search, and "
    "multi-byte UTF-8 editor stepping") {
  const std::string reply =
      "alpha 日本語 e\xCC\x81 \xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9"
      "\xE2\x80\x8D\xF0\x9F\x91\xA7 \xF0\x9F\x87\xBA\xF0\x9F\x87\xB8 "
      "\xCE\xA9-\xD0\x94-\xC3\x84-end";
  TuiOptions opts;
  opts.tui_mode = "fullscreen";
  TuiHarness h{{ChatTurn(reply)}, opts, 80, 18};

  h.Type(
      "A\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x9A\x80"
      "B\x1b[D\x1b[D\x7f!\r");
  h.WaitQuiescent("-end");
  CheckScreenHas(h.vt, {"A\xC3\xA9!\xF0\x9F\x9A\x80"
                        "B",
                        "日本語"});
  CHECK_FALSE(h.vt.Contains("\xE4\xB8\xAD"));

  h.Type("\x1b[102;6u");
  REQUIRE(h.vt.Contains("Find in transcript"));
  h.Type("\xCF\x89-\xD0\xB4-\xC3\xA4");
  CHECK(h.vt.Contains("1/1"));
  h.Type("\x7f");
  CHECK(h.vt.Contains("1/1"));
}

TEST_CASE(
    "TuiSession: Ctrl/Alt/CSI-u editor editing, kill-ring, undo, large paste "
    "markers, and custom keybindings") {
  SUBCASE(
      "Ctrl/Alt/CSI-u editing, kill-ring yank-pop, undo, and Ctrl+Shift+C") {
    TuiHarness h{{ChatTurn("edit-ok")}, {}, 100, 30};
    h.Type(
        "alpha beta gamma\x01\x1d"
        "b\x1b"
        "d");
    CHECK(h.vt.Contains("alpha  gamma"));
    h.Type("\x05\x17");
    CHECK_FALSE(h.vt.Contains("gamma"));
    h.Type("\x19");
    CHECK(h.vt.Contains("gamma"));
    h.Type("\x1by");
    CHECK(h.vt.Contains("beta"));
    h.Type("\x1b[99;6u");
    CHECK(h.vt.Contains("alpha  beta"));
    h.Type("\x1f");
    CHECK(h.vt.Contains("alpha  gamma"));
    h.Type("\x01\x06\x04");
    CHECK(h.vt.Contains("apha  gamma"));
    h.Type("\x0b");
    CHECK_FALSE(h.vt.Contains("gamma"));
    h.Type("\x1b[13;2uline2\nline3\r");
    h.WaitQuiescent("edit-ok");
    CheckScreenHas(h.vt, {"line2", "line3"});
    h.Type("\x04");
    CHECK(h.session->ExitRequested());
  }

  SUBCASE("large bracketed paste creates atomic marker and expands on submit") {
    TuiHarness h{{ChatTurn("paste-ack")}, {}, 100, 30};
    std::string big_paste;
    for (int i = 1; i <= 12; ++i) {
      big_paste += "PASTE_LINE_" + std::to_string(i) + "\n";
    }
    h.Type("pre \x1b[200~" + big_paste + "\x1b[201~");
    CHECK(h.vt.Contains("[paste #1 +13 lines]"));
    h.Type("\x7f");
    CHECK_FALSE(h.vt.Contains("[paste #1 +13 lines]"));
    h.Type("\x1f");
    CHECK(h.vt.Contains("[paste #1 +13 lines]"));
    h.Type("\r");
    h.WaitQuiescent("paste-ack");
    CHECK(h.vt.Contains("PASTE_LINE_12"));
  }

  SUBCASE("custom keybindings.json overrides and /hotkeys rendering") {
    TempDir custom_cfg;
    WriteFile(
        custom_cfg.Path() + "/keybindings.json",
        R"({"app.exit":"Control+Q","tui.alt_screen.page_up":"pgup","typo.unknown_action":"ctrl+k"})");
    TuiOptions opts;
    opts.runtime.resources.config_dir = custom_cfg.Path();
    TuiHarness h{{ChatTurn("kb-ok")}, opts, 100, 120};
    h.SubmitLine("/hotkeys");
    CheckScreenHas(h.vt, {"Hotkeys", "tui.editor.cursor_up", "ctrl+q"});
    h.Type("\x1b[27u\x11");
    CHECK(h.session->ExitRequested());
  }
}

TEST_CASE(
    "TuiSession: Dark, Light, System, and custom JSON themes emit expected "
    "color palettes") {
  ScopedEnv env_truecolor{"PIKE_TRUE_COLOR", "1"};
  auto run_with_theme = [](std::string_view sel,
                           std::string_view custom_json = {}) {
    TempDir cfg;
    WriteFile(cfg.Path() + "/config.json", std::string{R"({"tui":{"theme":")"} +
                                               std::string{sel} + R"("}})");
    if (!custom_json.empty()) {
      CreateDirectories(cfg.Path() + "/themes");
      WriteFile(cfg.Path() + "/themes/ocean.json", custom_json);
    }
    TuiOptions opts;
    opts.runtime.resources.config_dir = cfg.Path();
    TuiHarness h{{ChatTurn("themed reply")}, opts, 100, 30};
    h.SubmitAndWait("hello theme", "themed reply");
    return h.vt.RawOutput();
  };

  struct ThemeRow {
    const char* name;
    std::string_view custom_json;
    std::string_view bg_sgr;
    std::string_view fg_sgr;
  };
  std::string dark_out;
  for (
      const auto& tc : std::array<ThemeRow, 3>{{
          {"dark", "", "\x1b[48;2;33;59;73m", "\x1b[38;2;222;224;225m"},
          {"light", "", "\x1b[48;2;223;231;236m", "\x1b[38;2;59;63;65m"},
          {"ocean",
           R"json({"name":"ocean","appearance":"dark","vars":{"deep":"#112233","bright":"oklch(0.8 0.1 200)","ansi_idx":141},"colors":{"user_message_bg":"deep","user_message_text":"#eeddcc","accent":"ansi_idx","border":"okhsl(210 50% 60%)","text":"bright"}})json",
           "\x1b[48;2;17;34;51m", "\x1b[38;2;238;221;204m"},
      }}) {
    CAPTURE(tc.name);
    const std::string out = run_with_theme(tc.name, tc.custom_json);
    CheckContainsAll(out, {tc.bg_sgr, tc.fg_sgr});
    if (std::string_view{tc.name} == "dark") dark_out = out;
    if (std::string_view{tc.name} == "light") CHECK(out != dark_out);
  }
}

TEST_CASE(
    "TuiSession: Markdown rendering, edit intra-line diff cards, and ! user "
    "bash execution") {
  SUBCASE("Markdown headings, code blocks, quotes, lists, links, and tables") {
    const std::string md =
        "# Title One\n\n## Subtitle Two\n\n### Section Three\n\n"
        "> Quoted *italic* and **bold** and ~~strike~~ and `code`\n\n"
        "- [x] done item\n- [ ] todo item\n\n1. first\n2. second\n\n---\n\n"
        "Visit [Pike](https://example.com/pike)\n\n"
        "```cpp\nint add(int a, int b) { return a + b; } // sum\n```\n\n"
        "| Name | Val |\n| :--- | ---: |\n| alpha | 42 |\n";
    TuiHarness h{{ChatTurn(md)}, {}, 100, 50};
    h.SubmitAndWait("show markdown", "alpha");
    CheckScreenHas(h.vt, {"Title One", "Subtitle Two", "### Section Three",
                          "Quoted italic and bold and strike and code",
                          "[x] done item", "[ ] todo item", "1. first",
                          "```cpp", "int add(int a, int b)", "42"});
    CheckContainsAll(h.vt.RawOutput(), {"\x1b[1m", "\x1b[3m", "\x1b[9m"});
  }

  SUBCASE(
      "edit tool card renders intra-line word diff with inverse highlight") {
    TuiHarness h{
        {
            ToolCallTurn({
                {.id = "w_diff",
                 .name = "write",
                 .arguments =
                     R"({"path":"diff.txt","content":"alpha beta gamma\nkeep line\n"})"},
                {.id = "e_diff",
                 .name = "edit",
                 .arguments =
                     R"({"path":"diff.txt","edits":[{"old_text":"alpha beta gamma","new_text":"alpha DELTA gamma"}]})"},
            }),
            ChatTurn("diff rendered"),
        },
        {},
        100,
        40,
    };
    h.SubmitAndWait("apply edit", "diff rendered");
    CheckScreenHas(
        h.vt, {"edit diff.txt:1", "alpha beta gamma", "alpha DELTA gamma"});
    CHECK(h.vt.RawOutput().find("\x1b[7m") != std::string::npos);
  }

  SUBCASE(
      "! user bash renders collapsed tail output, exit status, and Ctrl+O") {
    TuiHarness h{{ChatTurn("unused")}, {}, 100, 40};
    h.SubmitLine(
        "!for i in $(seq 1 25); do printf 'UB-%02d\\n' \"$i\"; done; exit 2");
    REQUIRE(h.WaitUntil(
        [&] { return h.vt.Contains("UB-25") && h.vt.Contains("(exit 2)"); }));
    CHECK(h.vt.Contains("more lines"));
    CHECK_FALSE(h.vt.Contains("UB-01"));
    h.Type("\x0f");
    CheckScreenHas(h.vt, {"UB-01", "Ctrl+O to collapse"});
  }
}

TEST_CASE(
    "TuiSession: /settings cycling and submenus, /thinking, /trust, /fork, "
    "and /mcp overlays work through public seams") {
  SUBCASE("/settings cycles values and navigates automatic theme submenu") {
    TuiHarness h{{ChatTurn("ok")}, {}, 100, 30};
    h.SubmitLine("/settings");
    REQUIRE(h.vt.Contains("Settings"));

    h.Type("Auto-compact");
    const bool before_compact = h.channel->Snapshot().auto_compaction_enabled;
    h.Type("\r");
    CHECK(h.channel->Snapshot().auto_compaction_enabled == !before_compact);

    h.Type("\x1b[27uTheme\r");
    REQUIRE(h.vt.Contains("Settings › Theme"));
    h.Type("automatic\r");
    REQUIRE(h.vt.Contains("Settings › Automatic Theme"));
    CheckScreenHas(h.vt, {"Light theme", "Dark theme"});
    h.Type("\r");
    REQUIRE(h.vt.Contains("Settings › Light Theme"));
    h.Type("\x1b[27u");
    REQUIRE(h.vt.Contains("Settings › Automatic Theme"));
    h.Type("\x1b[27u");
    REQUIRE(h.vt.Contains("Color theme for the interface"));
    h.Type("\x1b[27u\x1b[27u");
    CHECK_FALSE(h.vt.Contains("Settings"));
  }

  SUBCASE("/thinking overlay, /thinking args, /trust, /fork, and /mcp") {
    TuiHarness h{{ChatTurn("reply one")}, {}, 100, 30};

    h.SubmitLine("/thinking low");
    CHECK(h.channel->Snapshot().thinking_level == "low");
    h.SubmitLine("/thinking invalid_level");
    CHECK(h.vt.Contains("usage: /thinking"));

    h.SubmitLine("/thinking");
    REQUIRE(h.vt.Contains("Thinking Level"));
    h.Type("medium\x13");
    CHECK(h.channel->Snapshot().thinking_level == "medium");
    CHECK_FALSE(h.vt.Contains("Thinking Level"));

    h.SubmitLine("/trust");
    REQUIRE(h.vt.Contains("Project trust"));
    REQUIRE(h.vt.Contains("Trust this project?"));
    h.Type("jk\x1b[27u");
    CHECK_FALSE(h.vt.Contains("Trust this project?"));

    h.SubmitLine("/mcp");
    REQUIRE(h.vt.Contains("MCP servers"));
    h.Type("/");
    h.Type("demo");
    CHECK(h.vt.Contains("search: demo"));
    h.Type("\x1b[27u");
    h.Type("\x1b[27u");
    h.Type("\x1b[27u");
    CHECK_FALSE(h.vt.Contains("MCP servers"));

    h.SubmitLine("/fork");
    CHECK(h.vt.Contains("no user messages to fork"));
    h.SubmitAndWait("forkable prompt", "reply one");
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
      {ChatTurn("first reply"), ChatTurn("second reply")}, {}, 110, 32};

  h.SubmitAndWait("first prompt", "first reply");
  h.SubmitAndWait("second prompt", "second reply");
  const std::string leaf_before = h.channel->Snapshot().active_cursor;

  h.SubmitLine("/tree");
  REQUIRE(h.vt.Contains("Session tree [default]"));
  CheckScreenHas(h.vt, {"first prompt", "second prompt"});

  h.Type("\x0f");
  CHECK(h.vt.Contains("[no_tools]"));
  h.Type("\x0f");
  CHECK(h.vt.Contains("[user]"));
  h.Type("\x0f\x0f\x0f");
  CHECK(h.vt.Contains("[default]"));

  h.Type("T");
  CHECK(h.vt.Contains("[+label time]"));
  h.Type("T");
  CHECK_FALSE(h.vt.Contains("[+label time]"));

  h.Type("\x18");
  CHECK(h.vt.Contains("copied tree entry"));

  h.Type("\x1b[A\x1b[AL");
  REQUIRE(h.vt.Contains("Edit bookmark label"));
  h.Type("mark-1\r");
  REQUIRE(h.vt.Contains("Session tree"));
  CHECK(h.vt.Contains("[mark-1]"));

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
  TuiHarness h{{ChatTurn("alpha reply"), ChatTurn("beta reply")}, {}, 110, 32};

  h.SubmitAndWait("alpha topic message", "alpha reply");
  h.SubmitLine("/name AlphaSession");
  const std::string first_id = h.channel->Snapshot().session_id;

  h.SubmitLine("/new");
  REQUIRE(h.channel->Snapshot().session_id != first_id);
  h.SubmitAndWait("beta topic message", "beta reply");

  h.SubmitLine("/resume");
  REQUIRE(h.vt.Contains("Select session"));
  CheckScreenHas(h.vt, {"[Threaded · All]", "AlphaSession"});

  for (std::string_view mode :
       {"[Recent · All]", "[Messages · All]", "[Threaded · All]"}) {
    CAPTURE(mode);
    h.Type("\x13");
    CHECK(h.vt.Contains(mode));
  }

  h.Type("\x0e");
  CheckScreenHas(h.vt, {"[Threaded · Named]", "AlphaSession"});
  h.Type("\x0e");
  CHECK(h.vt.Contains("[Threaded · All]"));
  h.Type("\x10");
  CHECK(h.vt.Contains("path (on)"));
  h.Type("\x10");

  h.Type("re:alpha");
  CHECK(h.vt.Contains("AlphaSession"));
  h.Type("\x15re:[");
  CHECK(h.vt.Contains("Invalid regex"));
  h.Type(
      "\x15"
      "AlphaSession\x12");
  REQUIRE(h.vt.Contains("Rename session"));
  h.Type("\x15RenamedAlpha\r");
  REQUIRE(h.vt.Contains("Select session"));
  h.Type("\x15RenamedAlpha");
  CHECK(h.vt.Contains("RenamedAlpha"));

  h.Type("\x04");
  REQUIRE(h.vt.Contains("Confirm delete?"));
  h.Type("\x04");
  REQUIRE(h.WaitUntil([&] {
    return !h.vt.Contains("RenamedAlpha") || h.vt.Contains("deleted session");
  }));
  h.Type("\x1b[27u");
  CHECK_FALSE(h.vt.Contains("Select session"));
}

TEST_CASE(
    "TuiSession: slash commands /help, /session, /clone, /export, /import, "
    "/compact, /reload, and unknown command") {
  TuiHarness h{{ChatTurn("stats reply")}, {}, 110, 32};

  h.SubmitLine("/help");
  CheckScreenHas(h.vt, {"/help", "/model"});

  h.SubmitAndWait("hello stats", "stats reply");

  h.SubmitLine("/session");
  CHECK(h.vt.Contains("Session statistics"));

  const std::string before_clone = h.channel->Snapshot().session_id;
  h.SubmitLine("/clone");
  CHECK(h.channel->Snapshot().session_id != before_clone);

  const std::string export_path = h.workspace.Path() + "/exported.html";
  h.SubmitLine("/export " + export_path);
  std::error_code ec;
  CHECK(std::filesystem::exists(export_path, ec));

  h.SubmitLine("/import");
  CHECK(h.vt.Contains("usage: /import"));

  h.SubmitLine("/reload");
  CHECK(h.vt.Contains("reloaded resources"));

  h.SubmitLine("/does-not-exist");
  CHECK(h.vt.Contains("unknown command /does-not-exist"));
}
