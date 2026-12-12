#include "TestDsl.hpp"
#include "pike/tui/TuiApp.hpp"

#include <array>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;
using namespace pike::test::sse;
using pike::tui::ClipboardPaste;
using pike::tui::TuiOptions;

void Has(const VirtualTerminal& vt,
         std::initializer_list<std::string_view> ns) {
  CheckContainsAll(vt.ScreenText(), ns);
}
void Lacks(const VirtualTerminal& vt,
           std::initializer_list<std::string_view> ns) {
  CheckContainsNone(vt.ScreenText(), ns);
}
TuiOptions ModeOpts(const char* mode, std::string prompt = {}) {
  TuiOptions o;
  o.tui_mode = mode;
  o.initial_prompt = std::move(prompt);
  return o;
}

}  // namespace

TEST_CASE("TuiSession: startup, input/clipboard, tools, overlays, suspend") {
  SUBCASE(
      "fullscreen/regular startup, resize, /quit, EOF, editing, clipboard") {
    {
      TuiHarness h{{}, ModeOpts("fullscreen", "prefilled text"), 90, 24};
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
    {
      TuiHarness hr{{}, ModeOpts("regular"), 90, 24};
      CHECK_FALSE(hr.vt.AltScreen());
      hr.session->HandleEof(0);
      CHECK(hr.session->ExitRequested());
      CHECK(hr.session->ExitCode() == 0);
    }
    {
      TuiHarness he{{ChatTurn("first answer")}};
      he.Type("hellx\x7fo");
      CHECK(he.vt.Contains("hello"));
      he.Type("\x1b[200~ world\x1b[201~");
      CHECK(he.vt.Contains("hello world"));
      he.Type("\r");
      he.WaitSettled("first answer");
      CHECK(he.vt.Contains("hello world"));
      CHECK(he.vt.NotifyCount() >= 1);
      REQUIRE(!he.vt.KeepAwakeHistory().empty());
      CHECK(he.vt.KeepAwakeHistory().front() == true);
      CHECK(he.vt.KeepAwakeHistory().back() == false);

      he.Type("\x1b[A!");
      CHECK(he.vt.Contains("hello world!"));
      he.Type("\x15hello world");
      ScopedEnv env_ed{"EDITOR", "vi"};
      he.vt.SetEditResult(std::string{"edited externally"});
      he.vt.SetOnEdit([&] { he.vt.Resize(112, 32); });
      he.Type("\x07");
      CHECK(he.vt.AltScreenDuringEdit() == false);
      CHECK(he.vt.AltScreen());
      CHECK(he.vt.LastEditorInitial() == "hello world");
      CHECK(he.vt.Contains("edited externally"));
      CHECK_FALSE(he.vt.Row(31).empty());

      he.vt.SetNextPaste(
          {.kind = ClipboardPaste::Kind::kText, .text = "pasted snippet"});
      he.Type("\x16");
      CHECK(he.vt.ClipboardReads() >= 1);
      CHECK(he.vt.Contains("pasted snippet"));
    }
    for (bool enabled : {true, false}) {
      CAPTURE(enabled);
      ScopedEnv e52{"PIKE_CLIPBOARD_OSC52", enabled ? "1" : "0"};
      TuiHarness hc{{ChatTurn("first answer")}};
      hc.SubmitAndWait("say hi", "first answer");
      hc.SubmitLine("/copy");
      if (enabled)
        CHECK(hc.vt.HasOsc("52;c;Zmlyc3QgYW5zd2Vy"));
      else {
        CHECK(hc.vt.CountOscPrefix("52;c;") == 0U);
        CHECK(hc.vt.Contains("first answer"));
        CHECK_FALSE(hc.session->ExitRequested());
      }
    }
  }

  SUBCASE("sanitized bash output, overlays, OAuth, suspend") {
    {
      TuiHarness h1{
          {BashTurn(
               "c1",
               R"({"command":"printf 'safe-line \\033]52;c;ZXZpbA==\\007 ok\\n'"})"),
           ChatTurn("tool finished")}};
      h1.SubmitAndWait("run tool", "tool finished");
      CHECK(h1.vt.Contains("safe-line"));
      for (const auto& o : h1.vt.OscPayloads()) CheckLacks(o, "ZXZpbA==");
    }
    {
      TuiHarness ho{{ChatTurn("overlay test reply")}};
      ho.Type("/he\t");
      CHECK(ho.vt.Contains("/help"));
      ho.Type("\x15");
      for (const auto& [cmd, title] :
           std::array<std::pair<std::string_view, std::string_view>, 5>{
               {{"/settings", "Settings"},
                {"/model", "Select model"},
                {"/tree", "Session tree"},
                {"/resume", "Select session"},
                {"/provider", "Providers"}}}) {
        CAPTURE(cmd);
        REQUIRE_FALSE(ho.vt.Contains(title));
        ho.SubmitLine(cmd);
        REQUIRE(ho.vt.Contains(title));
        ho.Type("\x1b");
        REQUIRE(ho.WaitUntil([&] { return !ho.vt.Contains(title); }));
        CHECK_FALSE(ho.session->ExitRequested());
      }
      ho.SubmitLine("/settings");
      REQUIRE(ho.vt.Contains("Color theme for the interface"));
      ho.Type("\r");
      REQUIRE(ho.vt.Contains("Settings › Theme"));
      ho.Type("\x1b");
      REQUIRE(ho.WaitUntil([&] {
        return !ho.vt.Contains("Settings › Theme") &&
               ho.vt.Contains("Color theme for the interface");
      }));
      ho.Type("\x1b");
      REQUIRE(ho.WaitUntil([&] { return !ho.vt.Contains("Settings"); }));
      CHECK_FALSE(ho.session->ExitRequested());

      ho.SubmitLine("/name spec-renamed");
      CHECK(ho.channel->Snapshot().session_name == "spec-renamed");
      const std::string bid = ho.channel->Snapshot().session_id;
      ho.SubmitLine("/new");
      CHECK(ho.channel->Snapshot().session_id != bid);
      ho.session->ShowOAuthPrompt("demo-mcp", "https://example.test/oauth");
      CHECK(ho.vt.Contains("https://example.test/oauth"));
      ho.vt.SetOnSuspend([&] { ho.vt.Resize(120, 34); });
      ho.session->HandleSuspendSignal();
      CHECK(ho.vt.SuspendCount() == 1);
      CHECK(ho.vt.AltScreenDuringSuspend() == false);
      CHECK(ho.vt.AltScreen());
      CHECK_FALSE(ho.vt.Row(33).empty());
    }
  }
}

TEST_CASE("TuiSession: scrolling, selection, CJK snapping, UTF-8 search") {
  SUBCASE("fullscreen scroll, wheel, pages, scrollbar drag, prompt jump") {
    auto numbered = [](std::string_view pfx, int n) {
      std::string b;
      for (int i = 1; i <= n; ++i)
        b += (i > 1 ? "\n- " : "- ") + std::string{pfx} + "-" +
             (i < 10 ? "0" : "") + std::to_string(i);
      return ChatTurn(b);
    };
    TuiHarness h{{numbered("ALPHA", 14), numbered("OMEGA", 14)},
                 ModeOpts("fullscreen"),
                 80,
                 16};
    h.SubmitAndWait("first question", "ALPHA-14");
    h.SubmitAndWait("second question", "OMEGA-14");
    CHECK(h.vt.Contains("OMEGA-14"));
    CHECK_FALSE(h.vt.Contains("ALPHA-01"));
    int last_sb = -1;
    for (int r = 0; r < h.vt.Rows(); ++r)
      if (const auto row = h.vt.Row(r); row.find("┃") != std::string::npos ||
                                        row.find("│") != std::string::npos)
        last_sb = r;
    REQUIRE(last_sb >= 1);

    h.Type("\x1b[1;5H");
    CHECK_FALSE(h.vt.Contains("OMEGA-14"));
    const std::string top = h.vt.ScreenText();
    h.Type("\x1b[1;5F");
    CHECK(h.vt.Contains("OMEGA-14"));
    CHECK(h.vt.ScreenText() != top);

    for (const auto& [up, down] :
         std::array<std::pair<std::string_view, std::string_view>, 2>{
             {{"\x1b[<64;10;4M", "\x1b[<65;10;4M"}, {"\x1b[5~", "\x1b[6~"}}}) {
      CAPTURE(up);
      h.Type(up);
      CHECK_FALSE(h.vt.Contains("OMEGA-14"));
      h.Type(down);
      CHECK(h.vt.Contains("OMEGA-14"));
    }
    h.Type(VirtualTerminal::SgrDrag(79, 0, 79, 0));
    CHECK(h.vt.ScreenText() == top);
    h.Type(VirtualTerminal::SgrDrag(79, 0, 79, last_sb));
    CHECK(h.vt.Contains("OMEGA-14"));

    h.Type("\x1b[1;5A");
    Has(h.vt, {"2/2", "second question"});
    h.Type("\x1b[1;5A");
    Has(h.vt, {"1/2", "first question"});
    const std::string at1 = h.vt.ScreenText();
    h.Type("\x1b[1;5A");
    CHECK(h.vt.Contains("first question"));
    CHECK_FALSE(h.vt.Contains("OMEGA-14"));
    CHECK(h.vt.ScreenText() != at1);
  }

  SUBCASE(
      "fullscreen scrolling up from bottom preserves position on long "
      "history") {
    auto numbered_body = [](int t, int n) {
      std::string body = "- turn-" + std::to_string(t) + "-line-01";
      for (int i = 2; i <= n; ++i) {
        body += "\n- turn-" + std::to_string(t) + "-line-" +
                (i < 10 ? "0" : "") + std::to_string(i);
      }
      return body;
    };
    constexpr int kPreCompactTurns = 42;
    std::vector<std::string> turns;
    for (int t = 1; t <= kPreCompactTurns; ++t) {
      const std::string body = numbered_body(t, 40);
      std::string reasoning;
      if (t <= 4)
        reasoning.assign(256 * 1024, 'x');
      else if (t >= 25)
        reasoning.assign(16 * 1024, 'x');
      if (!reasoning.empty()) {
        turns.push_back(sse::StreamBuilder{}
                            .ChatDelta(body, reasoning)
                            .ChatDelta({}, {}, "stop")
                            .ChatDone()
                            .Build());
      } else {
        turns.push_back(ChatTurn(body));
      }
    }
    turns.push_back(ChatTurn("compaction summary"));
    turns.push_back(ChatTurn(numbered_body(kPreCompactTurns + 1, 40)));
    TuiHarness h{turns, ModeOpts("fullscreen"), 80, 16};
    h.Type("\x14");  // Collapse thinking blocks so padding stays off-screen.
    for (int t = 1; t <= kPreCompactTurns; ++t) {
      h.SubmitAndWait("question " + std::to_string(t),
                      "turn-" + std::to_string(t) + "-line-40");
    }
    const std::string last_turn = std::to_string(kPreCompactTurns);
    const std::string next_turn = std::to_string(kPreCompactTurns + 1);
    REQUIRE(h.vt.Contains("turn-" + last_turn + "-line-40"));

    // One wheel notch (-3 lines) from the bottom must only move 3 lines, not
    // teleport hundreds of lines back when full history replaces tail-only.
    h.Type("\x1b[<64;10;4M");
    CHECK(h.vt.Contains("turn-" + last_turn + "-line-27"));
    CHECK(h.vt.Contains("turn-" + last_turn + "-line-37"));
    CHECK_FALSE(h.vt.Contains("turn-" + last_turn + "-line-40"));
    CHECK_FALSE(h.vt.Contains("turn-" + std::to_string(kPreCompactTurns - 1) +
                              "-line-40"));

    // PageUp from there moves one viewport page, still within the last turn.
    h.Type("\x1b[5~");
    CHECK(h.vt.Contains("turn-" + last_turn + "-line-18"));
    CHECK(h.vt.Contains("turn-" + last_turn + "-line-28"));
    CHECK_FALSE(h.vt.Contains("turn-" + std::to_string(kPreCompactTurns - 2) +
                              "-line-40"));

    // Prompt jump on a >24-record history expands tail-only prompt metadata
    // and must land on the actual earlier prompt without a huge jump.
    h.Type("\x1b[1;5F");
    REQUIRE(h.WaitUntil(
        [&] { return h.vt.Contains("turn-" + last_turn + "-line-40"); }));
    h.Type("\x1b[1;5A");
    Has(h.vt, {"Prompt ", "question "});
    CHECK_FALSE(h.vt.Contains("turn-5-line-01"));

    // Reopen after compaction: first scroll-up hydrates the deferred prefix
    // and must keep the viewport anchored near the post-compaction turn.
    h.Type("\x1b[1;5F");
    REQUIRE(h.WaitUntil(
        [&] { return h.vt.Contains("turn-" + last_turn + "-line-40"); }));
    h.SubmitLine("/compact");
    REQUIRE(h.WaitUntil([&] {
      return h.channel->Snapshot().turn_settled() &&
             h.channel->Snapshot().recovery.compaction_count > 0;
    }));
    h.SubmitAndWait("post-compact question", "turn-" + next_turn + "-line-40");
    auto reopened = h.ReopenPersisted(80, 16);
    REQUIRE(reopened->channel->Snapshot().has_deferred_prefix);
    REQUIRE(reopened->vt.Contains("turn-" + next_turn + "-line-40"));
    reopened->session->SendInputBytes("\x1b[<64;10;4M");
    CHECK(reopened->vt.Contains("turn-" + next_turn + "-line-27"));
    CHECK(reopened->vt.Contains("turn-" + next_turn + "-line-37"));
    CHECK_FALSE(reopened->vt.Contains("turn-5-line-01"));
  }

  SUBCASE("mouse drag/double/triple click OSC 52 and CJK grapheme snapping") {
    ScopedEnv e52{"PIKE_CLIPBOARD_OSC52", "1"};
    {
      TuiHarness h{{ChatTurn("SelectionTarget alpha beta")},
                   ModeOpts("fullscreen"),
                   90,
                   20};
      h.SubmitAndWait("show target", "SelectionTarget alpha beta");
      const auto tgt = h.vt.FindCell("SelectionTarget"),
                 alp = h.vt.FindCell("alpha");
      REQUIRE(tgt.has_value());
      REQUIRE(alp.has_value());
      const auto [tr, tc] = *tgt;
      h.Type(VirtualTerminal::SgrDrag(tc, tr, tc + 15, tr));
      CHECK(h.vt.HasOsc("52;c;U2VsZWN0aW9uVGFyZ2V0"));
      h.Type(VirtualTerminal::SgrClick(alp->second + 1, tr, 2));
      CHECK(h.vt.HasOsc("52;c;YWxwaGE="));
      REQUIRE(h.vt.Row(tr).starts_with(" SelectionTarget alpha beta"));
      h.Type(VirtualTerminal::SgrClick(tc, tr, 3));
      CHECK(h.vt.HasOsc("52;c;IFNlbGVjdGlvblRhcmdldCBhbHBoYSBiZXRh"));
      const auto before = h.vt.CountOscPrefix("52;c;");
      h.Type("\x1b[27u\x03");
      CHECK(h.vt.CountOscPrefix("52;c;") == before);
      CHECK_FALSE(h.session->ExitRequested());
      h.Type("\x03");
      CHECK(h.vt.CountOscPrefix("52;c;") == before);
      CHECK(h.session->ExitRequested());
      CHECK(h.vt.ExitCode() == 0);
    }
    {
      TuiHarness hc{
          {ChatTurn("| 项目 | 说明 |\n| --- | --- |\n"
                    "| Model    | 三阶段消息模型 + 单一 `ReadModel` |\n"
                    "| Store    | 追加式 JSONL session store |\n")},
          ModeOpts("fullscreen"),
          90,
          20};
      hc.SubmitAndWait("show summary", "追加式 JSONL");
      const auto c2 = hc.vt.FindCell("三"), c7 = hc.vt.FindCell("追加式 JSONL");
      REQUIRE(c2.has_value());
      REQUIRE(c7.has_value());
      const auto [r2, sc] = *c2;
      const int r7 = c7->first;
      REQUIRE(r7 > r2);
      const std::string b2 = hc.vt.Row(r2), b7 = hc.vt.Row(r7);
      struct Drag {
        int d0, d1;
        std::string_view hi, osc;
      };
      for (const auto& d : std::array<Drag, 3>{
               {{3, 5, "\x1b[7m阶段\x1b[27m", "52;c;6Zi25q61"},
                {2, 3, "\x1b[7m阶\x1b[27m", "52;c;6Zi2"},
                {5, 1, "\x1b[7m三阶段\x1b[27m", "52;c;5LiJ6Zi25q61"}}}) {
        CAPTURE(d.osc);
        hc.vt.ClearRawOutput();
        hc.Type(VirtualTerminal::SgrDrag(sc + d.d0, r2, sc + d.d1, r2, false));
        CHECK(hc.vt.Row(r2) == b2);
        CheckHas(hc.vt.RawOutput(), d.hi);
        hc.Type(VirtualTerminal::SgrMouse(0, sc + d.d1, r2, 'm'));
        CHECK(hc.vt.Row(r2) == b2);
        CHECK(hc.vt.LastOscPrefix("52;c;") == d.osc);
      }
      hc.vt.ClearRawOutput();
      hc.Type(VirtualTerminal::SgrDrag(sc + 3, r2, sc + 3, r7, false));
      CHECK(hc.vt.Row(r2) == b2);
      CHECK(hc.vt.Row(r7) == b7);
      hc.Type(VirtualTerminal::SgrMouse(0, sc + 3, r7, 'm'));
      CHECK(hc.vt.Row(r2) == b2);
      CHECK(hc.vt.Row(r7) == b7);
      REQUIRE(hc.vt.LastOscPrefix("52;c;").starts_with("52;c;"));
      CheckHas(hc.vt.RawOutput(), "追加\x1b[27m");
    }
  }

  SUBCASE("fullscreen UTF-8 transcript search, resize, and regular disable") {
    std::string body = "- CAFÉ-needle-one";
    for (int i = 1; i <= 20; ++i) body += "\n- filler-row-" + std::to_string(i);
    body += "\n- café-needle-two";
    TuiHarness h{{ChatTurn(body)}, ModeOpts("fullscreen"), 80, 16};
    h.SubmitAndWait("emit utf8", "café-needle-two");
    CHECK_FALSE(h.vt.Contains("CAFÉ-needle-one"));
    h.Type("\x1b[102;6u");
    CHECK(h.vt.Contains("Find in transcript"));
    h.Type("café-needle");
    CHECK(h.vt.Contains("/2"));
    const bool one = h.vt.Contains("CAFÉ-needle-one");
    const std::string_view other = one ? "café-needle-two" : "CAFÉ-needle-one",
                           first = one ? "CAFÉ-needle-one" : "café-needle-two";
    h.Type("\r");
    CHECK(h.vt.Contains(other));
    h.Type("\x1b[13;2u");
    CHECK(h.vt.Contains(first));
    const auto nav = h.vt.FindCell("↓");
    REQUIRE(nav.has_value());
    h.Type(VirtualTerminal::SgrMouse(0, nav->second, nav->first, 'M'));
    CHECK(h.vt.Contains(other));

    h.vt.Resize(96, 18);
    h.session->Resize(96, 18);
    CHECK(h.vt.Contains("/2"));
    h.Type("\x1b");
    REQUIRE(h.WaitUntil([&] { return !h.vt.Contains("/2"); }));
    CHECK_FALSE(h.vt.Contains("Find in transcript"));

    h.SubmitLine("/settings");
    h.Type("TUI mode\r");
    CHECK_FALSE(h.vt.AltScreen());
    h.Type("\x1b[27u\x1b[27u");
    CHECK_FALSE(h.vt.Contains("Type to filter"));
    h.Type("\x1b[102;6u");
    CHECK_FALSE(h.vt.Contains("Find in transcript"));
  }
}

TEST_CASE("TuiSession: tool cards, bash errors, and codemode cards/progress") {
  SUBCASE("bash error cards live & reload + built-in tool cards") {
    {
      TuiHarness hb{
          {ToolCallTurn(
               {{.id = "sh_body",
                 .name = "bash",
                 .arguments =
                     R"({"command":"printf 'Error[%s]: %s\\n' lint bad-body-token; exit 3"})"},
                {.id = "sh_bad",
                 .name = "bash",
                 .arguments = R"({"command":"   "})"},
                {.id = "sh_bad_to",
                 .name = "bash",
                 .arguments =
                     R"({"timeout":"bad","command":"echo tolerant-cmd"})"}}),
           ChatTurn("bash errors done")},
          {},
          120,
          50};
      hb.SubmitAndWait("check bash errors", "bash errors done");
      const auto* bad = FindToolRecord(hb.channel->Snapshot(), "sh_bad");
      REQUIRE(bad != nullptr);
      CHECK_FALSE(bad->success);
      CHECK(bad->error_code == "InvalidArgument");
      REQUIRE_FALSE(bad->error_message.empty());
      auto verify_bash = [&](const VirtualTerminal& vt) {
        Has(vt, {"Error[lint]: bad-body-token", "(exit 3)", bad->error_message,
                 "$ echo tolerant-cmd"});
        Lacks(vt, {"Error[InvalidArgument]:", "Error[ToolValidationFailed]:"});
      };
      verify_bash(hb.vt);
      verify_bash(hb.ReopenPersisted(120, 50)->vt);
    }
    {
      TuiOptions opts;
      opts.runtime.tools.tools = {"read", "write", "edit", "bash",
                                  "grep", "find",  "ls",   "tool_search"};
      TuiHarness ht{
          {ToolCallTurn(
               {{.id = "w1",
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
                 .arguments = R"({"target":"alpha"})"}}),
           ChatTurn("all tools rendered")},
          opts,
          120,
          110};
      ht.SubmitAndWait("exercise tools", "all tools rendered");
      Has(ht.vt,
          {"read sample.txt:2-4", "read sample.txt:-2", "read legacy.txt:10-14",
           "grep /B/ in sample.txt limit 5", "find *.txt in . (limit 5)",
           "ls . (limit 10)", "tool_search github issues (limit 4)",
           "mcp__demo__ping target=\"alpha\""});
      ht.SubmitLine("/tree");
      Has(ht.vt, {"[write: sample.txt]", "[read: sample.txt:2-4]",
                  "[read: sample.txt:-2]", "[read: legacy.txt:10-14]",
                  "[edit: sample.txt]", "[grep: /B/ in sample.txt]",
                  "[find: *.txt in .]", "[ls: .]",
                  "[tool_search: github issues]", "[mcp__demo__ping:"});
      ht.Type("\x1b");
    }
  }

  SUBCASE(
      "codemode completed, live abort, error/validation, and spill reload") {
    {
      const std::string script =
          "// script-line-1\n"
          "await tools.write({path:'f1.txt',content:'v1'});\n"
          "await tools.write({path:'f2.txt',content:'v2'});\n"
          "await tools.write({path:'f3.txt',content:'v3'});\n"
          "// script-line-5-hidden-when-collapsed\n"
          "await tools.write({path:'f4.txt',content:'v4'});\n"
          "await tools.write({path:'f5.txt',content:'v5'});\n"
          "await tools.write({path:'f6.txt',content:'v6'});\n"
          "await tools.write({path:'f7.txt',content:'v7'});\n"
          "const o=[];for(let "
          "i=1;i<=20;++i)o.push('CM-OUT-'+String(i).padStart(2,'0'));return "
          "o.join('\\n');\n";
      TuiHarness hc{{CodemodeTurn("cm_done_1", script), ChatTurn("cm done")},
                    {},
                    120,
                    70};
      hc.SubmitAndWait("run codemode", "cm done");
      Has(hc.vt, {"codemode [completed]", "7 calls (7 ok)", "// script-line-1",
                  "2 earlier calls, Ctrl+O to expand", "[ok] write",
                  "\"f7.txt\"", "CM-OUT-01", "Ctrl+O to expand"});
      CHECK((hc.vt.Contains("ms)") || hc.vt.Contains("s)")));
      Lacks(hc.vt, {"code=\"// script-line-1",
                    "// script-line-5-hidden-when-collapsed", "\"f1.txt\"",
                    "CM-OUT-20"});
      hc.Type("\x0f");
      Has(hc.vt, {"// script-line-5-hidden-when-collapsed", "\"f1.txt\"",
                  "CM-OUT-20"});
      CHECK_FALSE(hc.vt.Contains("2 earlier calls, Ctrl+O to expand"));
      hc.Type("\x0f");
      Lacks(hc.vt, {"// script-line-5-hidden-when-collapsed", "\"f1.txt\"",
                    "CM-OUT-20"});
      hc.SubmitLine("/tree");
      CHECK(hc.vt.Contains("[codemode: // script-line-1]"));
      hc.Type("\x1b");
    }
    {
      TuiHarness hl{
          {CodemodeTurn(
              "cm_live_abort",
              "// live-script-line-1\n// live-script-line-2\n// "
              "live-script-line-3\n"
              "// live-script-line-4\n// live-script-line-5-expanded-only\n"
              "await "
              "tools.write({path:'before_abort.txt',content:'persisted-ok'});\n"
              "try{await "
              "tools.read({path:'missing-for-error.txt'});}catch(e){}\n"
              "text('partial-live-output');\n"
              "await tools.bash({command:'exec sleep 30'});\n")},
          ModeOpts("fullscreen"),
          120,
          50};
      hl.SubmitLine("run live codemode");
      REQUIRE(hl.WaitUntil(
          [&] {
            return hl.vt.Contains("[running] bash") &&
                   hl.vt.Contains("[ok] write") &&
                   hl.vt.Contains("[error] read");
          },
          10s));
      Has(hl.vt, {"codemode [running]", "3 calls (1 running, 1 ok, 1 error)",
                  "// live-script-line-1", "before_abort.txt",
                  "missing-for-error.txt"});
      CHECK_FALSE(hl.vt.Contains("// live-script-line-5-expanded-only"));
      hl.Type("\x0f");
      CHECK(hl.vt.Contains("// live-script-line-5-expanded-only"));
      hl.Type("\x0f");
      CHECK_FALSE(hl.vt.Contains("// live-script-line-5-expanded-only"));
      hl.Type("\x1b[27u");
      hl.WaitSettled("codemode [aborted]", 10s);
      CHECK(hl.channel->Snapshot().last_outcome ==
            session::RunOutcome::kAborted);
      CHECK(hl.channel->Snapshot().active_tools.empty());
      Has(hl.vt, {"3 calls (1 ok, 1 error, 1 cancelled)", "[cancelled] bash",
                  "partial-live-output", "(aborted)"});
    }
    {
      const std::string ea = MakeCodeArgs(
          "await tools.write({path:'err_side.txt',content:'ok'});"
          "text('partial-err-out \\x1b]52;c;ZXZpbA==\\x07 clean');"
          "throw new Error('boom-from-script');");
      const std::string sa = MakeCodeArgs(
          "const o=[];for(let "
          "i=1;i<=2500;++i)o.push('CM-SPILL-'+String(i).padStart(4,'0'));"
          "return o.join('\\n');");
      TuiHarness he{
          {ToolCallTurn(
               {{.id = "cm_err", .name = "codemode", .arguments = ea},
                {.id = "cm_bad",
                 .name = "codemode",
                 .arguments = R"({"code":"   "})"},
                {.id = "cm_spill", .name = "codemode", .arguments = sa}}),
           ChatTurn("cm err spill done")},
          {},
          140,
          90};
      he.SubmitAndWait("check cm err/spill", "cm err spill done", 15s);
      for (const auto& o : he.vt.OscPayloads()) CheckLacks(o, "ZXZpbA==");
      const auto* br = FindToolRecord(he.channel->Snapshot(), "cm_bad");
      const auto* sr = FindToolRecord(he.channel->Snapshot(), "cm_spill");
      REQUIRE(br != nullptr);
      CHECK_FALSE(br->success);
      REQUIRE_FALSE(br->error_message.empty());
      REQUIRE(sr != nullptr);
      REQUIRE_FALSE(sr->spilled_output_path.empty());
      Has(he.vt, {"codemode [script_error]", "1 call (1 ok)",
                  "boom-from-script", "partial-err-out", "(script_error)",
                  br->error_message, "codemode [completed]", "CM-SPILL-0001",
                  "(truncated; spill:", "cm_spill.log"});
      Lacks(he.vt,
            {"Error[InvalidArgument]:", "Error[ToolExecutionFailed]:",
             "[codemode completed in ", "[codemode script_error after "});
      const auto rel = he.ReopenPersisted(140, 90);
      Has(rel->vt,
          {"codemode [script_error]", "boom-from-script", "(script_error)",
           br->error_message, "(truncated; spill:", "cm_spill.log"});
      CHECK_FALSE(rel->vt.Contains("Error[InvalidArgument]:"));
    }
  }
}

TEST_CASE("TuiSession: live /provider, /login, /logout, reactive catalog") {
  SUBCASE("/provider add, test, reload, remove + trace isolation") {
    TuiHarness h{TuiHarness::LiveTag{}};
    Has(h.vt, {"no provider (/provider)", "No providers configured"});
    std::size_t mhits = 0, chits = 0;
    bool third = false;
    testing::LoopbackHttpServer srv{
        h.channel->Loop(),
        [&](std::string_view req) -> testing::HttpResponseScript {
          if (req.starts_with("GET /v1/models")) {
            ++mhits;
            return JsonResponse(
                std::string{
                    R"({"data":[{"id":"gw-alpha","context_length":128000,"supported_parameters":["reasoning"]},{"id":"gw-beta","context_length":64000})"} +
                (third ? R"(,{"id":"gw-gamma","context_length":32000})" : "") +
                "]}");
          }
          if (req.starts_with("POST /v1/chat/completions")) {
            ++chits;
            return {.status = 200,
                    .headers = {{"Content-Type", "text/event-stream"}},
                    .chunks = {ChatTurn("live gateway reply")}};
          }
          return {.status = 404, .status_text = "Not Found", .chunks = {"{}"}};
        }};
    REQUIRE(srv.ok());

    h.SubmitLine("/provider");
    Has(h.vt, {"Providers", "+ Add custom gateway"});
    const auto npre = h.channel->Models().Catalog().ProviderStatuses().size();
    REQUIRE(npre >= 1);
    for (std::size_t i = 0; i < npre; ++i) h.Type("\x1b[B");
    h.Type("\r");
    REQUIRE(h.vt.Contains("Add custom gateway (1/4: Name)"));
    h.SubmitLine("localgw");
    REQUIRE(h.vt.Contains("Add custom gateway (2/4: Base URL)"));
    h.SubmitLine(srv.BaseUrl() + "/v1");
    REQUIRE(h.vt.Contains("Add custom gateway (3/4: Wire protocol)"));
    h.Type("\r");
    REQUIRE(h.vt.Contains("Add custom gateway (4/4: Authentication)"));
    h.Type("\x1b[B\x1b[B\r");
    REQUIRE(h.WaitUntil([&] {
      return h.vt.Contains("Added localgw") &&
             h.vt.Contains("ready · 2 models");
    }));
    CHECK(mhits == 1);
    CheckContainsNone(ReadFileOrEmpty(h.trace_path),
                      {"/v1/models", "gw-alpha"});
    const auto st = h.channel->Models().Catalog().FindProvider("localgw");
    REQUIRE(st.has_value());
    CHECK(st->ready);
    CHECK(st->model_count == 2);
    CHECK(h.channel->Models().Catalog().AvailableModels().size() == 2);

    for (std::size_t i = 0; i <= npre; ++i) h.Type("\x1b[A");
    third = true;
    h.Type("t");
    REQUIRE(h.WaitUntil([&] {
      return h.vt.Contains("Tested localgw") && h.vt.Contains("3 models");
    }));
    CHECK(mhits == 2);
    CHECK(h.channel->Models().Catalog().AvailableModels().size() == 3);
    CheckLacks(ReadFileOrEmpty(h.trace_path), "/v1/models");

    h.Type("r");
    REQUIRE(h.WaitUntil(
        [&] { return h.vt.Contains("Reloaded providers and catalog"); }));
    CHECK(mhits == 3);
    CheckLacks(ReadFileOrEmpty(h.trace_path), "/v1/models");

    h.Type("\x1b[27u");
    REQUIRE_FALSE(h.vt.Contains("Manage ready providers"));
    CHECK_FALSE(h.vt.Contains("No providers configured"));
    h.SubmitLine("/model gw-alpha");
    CHECK(h.channel->Snapshot().model == "gw-alpha");
    CHECK(h.vt.Contains("gw-alpha"));

    h.SubmitAndWait("hello shared http", "live gateway reply");
    CHECK(chits == 1);
    const std::string tr = ReadFileOrEmpty(h.trace_path);
    CheckContainsAll(tr, {": PIKE_TRACE v1\n", "live gateway reply"});
    CheckLacks(tr, "/v1/models");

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

  SUBCASE("/login, /logout masked input + reactive /model & /scoped-models") {
    {
      TuiHarness h{TuiHarness::LiveTag{}};
      std::size_t hits = 0;
      std::string auth;
      testing::LoopbackHttpServer srv{
          h.channel->Loop(),
          [&](std::string_view req) -> testing::HttpResponseScript {
            const auto p = testing::ParseRecordedRequest(req);
            if (p.method == "GET" && p.target == "/v1/models") {
              ++hits;
              if (p.Header("authorization") == "Bearer sk-tui-secret-123") {
                auth = p.Header("authorization");
                return JsonResponse(
                    R"({"data":[{"id":"secure-chat","context_length":100000,"supported_parameters":["reasoning"]}]})");
              }
              return JsonResponse(R"({"error":"missing key"})", 401, {},
                                  "Unauthorized");
            }
            return {
                .status = 404, .status_text = "Not Found", .chunks = {"{}"}};
          }};
      REQUIRE(srv.ok());
      REQUIRE(
          h.channel->Models()
              .Providers()
              .Add({.name = "authgw",
                    .base_url = srv.BaseUrl() + "/v1",
                    .protocol = ai::ProviderProtocol::kOpenAiChatCompletions,
                    .auth_mode = ai::ProviderAuthMode::kEnvVar,
                    .api_key_env = "PIKE_TUI_UNSET_TEST_KEY"})
              .has_value());
      CHECK_FALSE(h.channel->Models().Catalog().FindProvider("authgw")->ready);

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
      CHECK(hits == 1);
      CHECK(auth == "Bearer sk-tui-secret-123");
      CheckLacks(ReadFileOrEmpty(h.trace_path), "/v1/models");
      const auto rst = h.channel->Models().Catalog().FindProvider("authgw");
      REQUIRE(rst.has_value());
      CHECK(rst->ready);
      CHECK(rst->has_stored_key);
      CHECK(rst->model_count == 1);
      h.Type("\x1b[27u");
      h.SubmitLine("/logout authgw");
      CHECK(h.vt.Contains("Removed stored API key for authgw"));
      const auto lo = h.channel->Models().Catalog().FindProvider("authgw");
      CHECK_FALSE(lo->ready);
      CHECK_FALSE(lo->has_stored_key);
    }
    {
      TuiHarness hr{
          TuiHarness::LiveTag{},
          R"({"providers":{"broken":{"protocol":"bogus_proto","base_url":"https://broken.example/v1"}}})"};
      hr.SubmitLine("/provider");
      Has(hr.vt, {"broken", "bogus_proto"});
      hr.Type("\x1b[27u");
      testing::LoopbackHttpServer srv2{
          hr.channel->Loop(),
          [](std::string_view req) -> testing::HttpResponseScript {
            if (req.starts_with("GET /v1/models"))
              return JsonResponse(
                  R"({"data":[{"id":"reasoner-1","context_length":128000,"supported_parameters":["reasoning"]},{"id":"fast-2","context_length":64000}]})");
            return {
                .status = 404, .status_text = "Not Found", .chunks = {"{}"}};
          }};
      REQUIRE(srv2.ok());
      hr.SubmitLine("/model");
      REQUIRE(hr.vt.Contains("Select model"));
      REQUIRE_FALSE(hr.vt.Contains("reasoner-1"));
      hr.AddNoAuthProvider("reactive", srv2.BaseUrl() + "/v1");
      hr.RefreshCatalog(true);
      REQUIRE(hr.WaitUntil([&] {
        return hr.vt.Contains("reasoner-1") && hr.vt.Contains("fast-2");
      }));
      hr.Type("reasoner-1\r");
      CHECK(hr.channel->Snapshot().model == "reasoner-1");
      CHECK(hr.channel->Snapshot().provider == "reactive");
      const std::string t0 = hr.channel->Snapshot().thinking_level;
      hr.Type("\x1b[Z");
      CHECK(hr.channel->Snapshot().thinking_level != t0);
      hr.Type("\x10");
      CHECK(hr.channel->Snapshot().model == "reactive/fast-2");
      hr.Type("\x10");
      CHECK(hr.channel->Snapshot().model == "reactive/reasoner-1");
      hr.SubmitLine("/scoped-models");
      Has(hr.vt, {"Scoped models", "reasoner-1", "fast-2"});
      hr.Type(" \x13");
      CHECK(hr.channel->Models().Catalog().ScopedModels().size() == 1);
      hr.Type("\x1b[27u");
    }
  }
}

TEST_CASE("TuiSession: pacing, regular freeze, Ctrl+C, Kitty, editor, themes") {
  SUBCASE("fullscreen scroll and suffix updates bound terminal bytes") {
    std::string history;
    for (int i = 0; i < 40; ++i) {
      history += "history-line-" + std::to_string(i) + "\n";
    }
    // Render every update immediately: RenderScheduler's default real-time
    // 16 ms coalescing makes intermediate paint counts depend on machine
    // speed, which flakes the byte-bound checks on slow/loaded hosts.
    tui::TuiOptions opts;
    opts.render_frame_interval_ms = 0;
    TuiHarness h{
        {ChatTurn(history), ChatTurn("SCROLL_TAIL")}, std::move(opts), 100, 24};
    h.SubmitAndWait("first", "history-line-39");
    h.Type("second");
    h.vt.ClearRawOutput();
    h.Type("\r");
    h.WaitSettled("SCROLL_TAIL");

    // Bound, not exact: one spinner teardown plus a worst-case full repaint
    // of the 24-row frame is ~2.7 KiB; the assertion exists to catch
    // unbounded erase-line churn, not to pin the diff optimizer's choices.
    CHECK(h.vt.RawOutput().size() < 3500U);
    CheckHas(h.vt.RawOutput(), "\x1b]133;A\x07");
    CHECK(h.vt.Row(15).starts_with(" second"));
    CHECK(h.vt.Row(18).starts_with(" SCROLL_TAIL"));
    CHECK(h.vt.Contains("history-line-39"));

    h.Type("suffix-prefix");
    h.vt.ClearRawOutput();
    h.Type("x");
    h.WaitSettled("suffix-prefixx");
    CHECK(h.vt.RawOutput().size() < 50U);
    CHECK(h.vt.Contains("suffix-prefixx"));
  }

  SUBCASE(
      "streaming middle-diff preserves scrollbar without erase-line churn") {
    std::string history;
    for (int i = 0; i < 40; ++i) {
      history += "sb-history-" + std::to_string(i) + "\n";
    }
    TuiHarness h{TuiHarness::LiveTag{}, R"({"providers":{}})", 100, 24};
    int turn = 0;
    testing::LoopbackHttpServer srv{
        h.channel->Loop(),
        [&](std::string_view req) -> testing::HttpResponseScript {
          if (req.starts_with("GET /v1/models")) {
            return JsonResponse(
                R"({"data":[{"id":"sb-stream-model","context_window":128000}]})");
          }
          if (req.starts_with("POST /v1/chat/completions")) {
            if (turn++ == 0) {
              return {.status = 200,
                      .headers = {{"Content-Type", "text/event-stream"}},
                      .chunks = {ChatTurn(history)}};
            }
            return {
                .status = 200,
                .headers = {{"Content-Type", "text/event-stream"}},
                .chunks =
                    {StreamBuilder{}.ChatDelta("header line\n\nalpha").Build(),
                     StreamBuilder{}.ChatDelta(" beta").Build(),
                     StreamBuilder{}.ChatDelta(" gamma").Build(),
                     StreamBuilder{}.ChatDelta(" delta").Build(),
                     StreamBuilder{}
                         .ChatDelta(" epsilon")
                         .ChatDelta({}, {}, "stop")
                         .ChatDone()
                         .Build()},
                .chunk_delays_ms = {0, 35, 35, 35, 35}};
          }
          return {.status = 404, .status_text = "Not Found", .chunks = {"{}"}};
        }};
    REQUIRE(srv.ok());
    h.AddNoAuthProvider("sbstream", srv.BaseUrl() + "/v1");
    h.RefreshCatalog(false);
    REQUIRE(h.channel
                ->Submit(session::SessionCommand{
                    session::SwitchModel{.model = "sbstream/sb-stream-model"}})
                .has_value());
    h.SubmitAndWait("seed scrollback", "sb-history-39");

    h.SubmitLine("stream one line");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("alpha"); }, 3000ms));
    h.vt.ClearRawOutput();
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("delta"); }, 3000ms));

    // During streaming token appends, middle-diff overwrites only the newly
    // appended tokens in place without emitting \x1b[K or \x1b[2K on the
    // streaming row (leaving the right-hand scrollbar intact).
    CHECK(CountSubstr(h.vt.RawOutput(), "\x1b[K") == 0);
    CHECK(CountSubstr(h.vt.RawOutput(), "\x1b[2K") == 0);
    h.WaitSettled("alpha beta gamma delta epsilon");
    const auto pos = h.vt.FindCell("alpha beta gamma delta epsilon");
    REQUIRE(pos.has_value());
    const std::string row = h.vt.Row(pos->first);
    CHECK((row.find("┃") != std::string::npos ||
           row.find("│") != std::string::npos));

    // Footer cache must reflect auto-compaction toggles immediately.
    REQUIRE(h.channel
                ->Submit(session::SessionCommand{
                    session::SetAutoCompaction{.enabled = true}})
                .has_value());
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("(auto)"); }, 2000ms));
    REQUIRE(h.channel
                ->Submit(session::SessionCommand{
                    session::SetAutoCompaction{.enabled = false}})
                .has_value());
    REQUIRE(h.WaitUntil([&] { return !h.vt.Contains("(auto)"); }, 2000ms));
  }

  SUBCASE(
      "stream coalescing, keystroke bypass, regular freeze, Ctrl+C, Kitty") {
    {
      StreamBuilder b;
      for (int i = 0; i < 40; ++i) b.ChatDelta("tok" + std::to_string(i) + " ");
      TuiHarness h1{{b.ChatDelta({}, {}, "stop").ChatDone().Build()}};
      h1.Type("burst stream");
      h1.vt.ClearRawOutput();
      h1.Type("\r");
      h1.WaitSettled("tok39");
      CHECK(CountSubstr(h1.vt.RawOutput(), "\x1b[?2026h") <= 8);
      Has(h1.vt, {"tok0", "tok39"});
    }
    {
      TuiHarness h2{TuiHarness::LiveTag{}, R"({"providers":{}})"};
      testing::LoopbackHttpServer srv{
          h2.channel->Loop(),
          [](std::string_view req) -> testing::HttpResponseScript {
            if (req.starts_with("GET /v1/models"))
              return JsonResponse(R"({"data":[{"id":"stream-model"}]})");
            if (req.starts_with("POST /v1/chat/completions")) {
              StreamBuilder burst;
              for (int i = 0; i < 30; ++i)
                burst.ChatDelta("seg" + std::to_string(i) + " ");
              return {.status = 200,
                      .headers = {{"Content-Type", "text/event-stream"}},
                      .chunks = {burst.Build(), ChatTurn("FINAL_MARKER")},
                      .chunk_delays_ms = {0, 120}};
            }
            return {
                .status = 404, .status_text = "Not Found", .chunks = {"{}"}};
          }};
      REQUIRE(srv.ok());
      h2.AddNoAuthProvider("localstream", srv.BaseUrl() + "/v1");
      h2.RefreshCatalog(false);
      REQUIRE(h2.channel
                  ->Submit(session::SessionCommand{session::SwitchModel{
                      .model = "localstream/stream-model"}})
                  .has_value());
      h2.SubmitLine("hello stream");
      REQUIRE(h2.WaitUntil([&] {
        return h2.channel->Snapshot().streaming_text.find("seg29") !=
               std::string::npos;
      }));
      h2.vt.ClearRawOutput();
      h2.Type("Z");
      CHECK(CountSubstr(h2.vt.RawOutput(), "\x1b[?2026h") == 1);
      Has(h2.vt, {"Z", "seg29"});
      h2.WaitSettled();
      CHECK(h2.vt.Contains("FINAL_MARKER"));
    }
    {
      StreamBuilder rb;
      rb.ChatDelta("| ColA | ColB |\n| --- | --- |\n");
      for (int i = 0; i < 30; ++i)
        rb.ChatDelta("| r" + std::to_string(i) + " | v" + std::to_string(i) +
                     " |\n");
      rb.ChatDelta(
          "| much_wider_column_a_value_0123456789 | tail_sentinel |\n");
      TuiHarness hr{{rb.ChatDelta({}, {}, "stop").ChatDone().Build()},
                    ModeOpts("regular"),
                    80,
                    24};
      REQUIRE_FALSE(hr.vt.AltScreen());
      hr.Type("stream regular");
      hr.vt.ClearRawOutput();
      hr.Type("\r");
      hr.WaitSettled("tail_sentinel");
      CHECK(CountSubstr(hr.vt.RawOutput(), "\x1b[2J") == 0);
      CHECK(CountSubstr(hr.vt.RawOutput(), "\x1b[3J") == 0);
      CHECK(hr.vt.Contains("tail_sentinel"));
      hr.vt.ClearRawOutput();
      hr.Type("x");
      CHECK(CountSubstr(hr.vt.RawOutput(), "\x1b[2K") == 1);
      CHECK(hr.vt.Contains("x"));
      hr.vt.ClearRawOutput();
      hr.vt.Resize(100, 24);
      hr.session->Resize(100, 24);
      CHECK(CountSubstr(hr.vt.RawOutput(), "\x1b[2J") == 1);
      CHECK(CountSubstr(hr.vt.RawOutput(), "\x1b[3J") == 1);
      CHECK(hr.vt.Contains("tail_sentinel"));
    }
    {
      std::string long_r;
      for (int i = 0; i < 35; ++i)
        long_r += "transcript-line-" + std::to_string(i) + '\n';
      TuiHarness hc{{ChatTurn(long_r)}, {}, 100, 30};
      CHECK(CountSubstr(hc.vt.RawOutput(), "\x1b[2J") == 1);
      CheckHas(hc.vt.RawOutput(), "\x1b[>5u\x1b[?u");
      CheckLacks(hc.vt.RawOutput(), "\x1b[>7u");
      hc.SubmitAndWait("fill viewport", "transcript-line-34");
      hc.Type("draft prompt text");
      REQUIRE(hc.vt.Contains("draft prompt text"));
      hc.vt.ClearRawOutput();
      hc.Type("\x03");
      CHECK(hc.vt.Contains("Press Ctrl+C again to exit"));
      CHECK_FALSE(hc.vt.Contains("draft prompt text"));
      CHECK(CountSubstr(hc.vt.RawOutput(), "\x1b[2K") <= 3);
      CHECK(hc.vt.RawOutput().size() < 700);
      hc.Type("\r");
      CHECK_FALSE(hc.vt.Contains("Press Ctrl+C again to exit"));
      hc.Type("\x03");
      REQUIRE(hc.vt.Contains("Press Ctrl+C again to exit"));
      hc.Type("a");
      CHECK_FALSE(hc.vt.Contains("Press Ctrl+C again to exit"));
      CHECK(hc.vt.Contains("a"));
      hc.Type("\x03");
      REQUIRE(hc.vt.Contains("Press Ctrl+C again to exit"));
      REQUIRE(hc.WaitUntil(
          [&] { return !hc.vt.Contains("Press Ctrl+C again to exit"); },
          1500ms));
      CHECK_FALSE(hc.session->ExitRequested());

      hc.Type("\x15\x1b[?5u\x1b[?1;2ca\x1b[98;1:3uc");
      CHECK(hc.vt.Contains("ac"));
      Lacks(hc.vt, {"abc", "1:3u"});
      hc.vt.ClearRawOutput();
      hc.session->Stop();
      CheckHas(hc.vt.RawOutput(), "\x1b[<u");
    }
  }

  SUBCASE("Unicode editor, kill-ring/undo, large paste, keybindings, themes") {
    {
      TuiHarness hu{
          {ChatTurn("alpha 日本語 e\xCC\x81 \xF0\x9F\x91\xA8\xE2\x80\x8D"
                    "\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7 "
                    "\xF0\x9F\x87\xBA\xF0\x9F\x87\xB8 "
                    "\xCE\xA9-\xD0\x94-\xC3\x84-end")},
          ModeOpts("fullscreen"),
          80,
          18};
      hu.Type(
          "A\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x9A\x80"
          "B\x1b[D\x1b[D\x7f!\r");
      hu.WaitSettled("-end");
      Has(hu.vt, {"A\xC3\xA9!\xF0\x9F\x9A\x80"
                  "B",
                  "日本語"});
      CHECK_FALSE(hu.vt.Contains("\xE4\xB8\xAD"));
      hu.Type("\x1b[102;6u");
      REQUIRE(hu.vt.Contains("Find in transcript"));
      hu.Type("\xCF\x89-\xD0\xB4-\xC3\xA4");
      CHECK(hu.vt.Contains("1/1"));
      hu.Type("\x7f");
      CHECK(hu.vt.Contains("1/1"));
    }
    {
      TuiHarness hk{{ChatTurn("edit-ok")}, {}, 100, 30};
      hk.Type(
          "alpha beta gamma\x01\x1d"
          "b\x1b"
          "d");
      CHECK(hk.vt.Contains("alpha  gamma"));
      hk.Type("\x05\x17");
      CHECK_FALSE(hk.vt.Contains("gamma"));
      hk.Type("\x19");
      CHECK(hk.vt.Contains("gamma"));
      hk.Type("\x1by");
      CHECK(hk.vt.Contains("beta"));
      hk.Type("\x1b[99;6u");
      CHECK(hk.vt.Contains("alpha  beta"));
      hk.Type("\x1f");
      CHECK(hk.vt.Contains("alpha  gamma"));
      hk.Type("\x01\x06\x04");
      CHECK(hk.vt.Contains("apha  gamma"));
      hk.Type("\x0b");
      CHECK_FALSE(hk.vt.Contains("gamma"));
      hk.Type("\x1b[13;2uline2\nline3\r");
      hk.WaitSettled("edit-ok");
      Has(hk.vt, {"line2", "line3"});
      hk.Type("\x04");
      CHECK(hk.session->ExitRequested());
    }
    {
      TuiHarness hp{{ChatTurn("paste-ack")}, {}, 100, 30};
      std::string big;
      for (int i = 1; i <= 12; ++i)
        big += "PASTE_LINE_" + std::to_string(i) + "\n";
      hp.Type("pre \x1b[200~" + big + "\x1b[201~");
      CHECK(hp.vt.Contains("[paste #1 +13 lines]"));
      hp.Type("\x7f");
      CHECK_FALSE(hp.vt.Contains("[paste #1 +13 lines]"));
      hp.Type("\x1f");
      CHECK(hp.vt.Contains("[paste #1 +13 lines]"));
      hp.Type("\r");
      hp.WaitSettled("paste-ack");
      CHECK(hp.vt.Contains("PASTE_LINE_12"));
    }
    {
      TempDir kcfg;
      WriteFile(
          kcfg.Path() + "/keybindings.json",
          R"({"app.exit":"Control+Q","tui.alt_screen.page_up":"pgup","typo.unknown_action":"ctrl+k"})");
      TuiOptions ko;
      ko.runtime.resources.config_dir = kcfg.Path();
      TuiHarness hkb{{ChatTurn("kb-ok")}, ko, 100, 120};
      hkb.SubmitLine("/hotkeys");
      Has(hkb.vt, {"Hotkeys", "tui.editor.cursor_up", "ctrl+q"});
      hkb.Type("\x1b[27u\x11");
      CHECK(hkb.session->ExitRequested());
    }
    ScopedEnv tc_env{"PIKE_TRUE_COLOR", "1"};
    struct TRow {
      const char* name;
      std::string_view json, bg, fg;
    };
    std::string dark_out;
    for (
        const auto& t : std::array<TRow, 3>{
            {{"dark", "", "\x1b[48;2;33;59;73m", "\x1b[38;2;222;224;225m"},
             {"light", "", "\x1b[48;2;223;231;236m", "\x1b[38;2;59;63;65m"},
             {"ocean",
              R"json({"name":"ocean","appearance":"dark","vars":{"deep":"#112233","bright":"oklch(0.8 0.1 200)","ansi_idx":141},"colors":{"user_message_bg":"deep","user_message_text":"#eeddcc","accent":"ansi_idx","border":"okhsl(210 50% 60%)","text":"bright"}})json",
              "\x1b[48;2;17;34;51m", "\x1b[38;2;238;221;204m"}}}) {
      CAPTURE(t.name);
      TempDir c;
      WriteFile(c.Path() + "/config.json",
                std::string{R"({"tui":{"theme":")"} + t.name + R"("}})");
      if (!t.json.empty()) {
        CreateDirectories(c.Path() + "/themes");
        WriteFile(c.Path() + "/themes/ocean.json", t.json);
      }
      TuiOptions to;
      to.runtime.resources.config_dir = c.Path();
      TuiHarness ht{{ChatTurn("themed reply")}, to, 100, 30};
      ht.SubmitAndWait("hello theme", "themed reply");
      const std::string out = ht.vt.RawOutput();
      CheckContainsAll(out, {t.bg, t.fg});
      if (std::string_view{t.name} == "dark") dark_out = out;
      if (std::string_view{t.name} == "light") CHECK(out != dark_out);
    }
  }
}

TEST_CASE(
    "TuiSession: markdown, diff, !bash, /settings, /tree, /resume, cmds") {
  SUBCASE("Markdown, intra-line edit diff, and ! user bash collapse/expand") {
    {
      TuiHarness hm{
          {ChatTurn(
              "# Title One\n\n## Subtitle Two\n\n### Section Three\n\n"
              "> Quoted *italic* and **bold** and ~~strike~~ and `code`\n\n"
              "- [x] done item\n- [ ] todo item\n\n1. first\n2. "
              "second\n\n---\n\n"
              "Visit [Pike](https://example.com/pike)\n\n"
              "```cpp\nint add(int a, int b) { return a + b; } // sum\n```\n\n"
              "| Name | Val |\n| :--- | ---: |\n| alpha | 42 |\n")},
          {},
          100,
          50};
      hm.SubmitAndWait("show markdown", "alpha");
      Has(hm.vt, {"Title One", "Subtitle Two", "### Section Three",
                  "Quoted italic and bold and strike and code", "[x] done item",
                  "[ ] todo item", "1. first", "```cpp",
                  "int add(int a, int b)", "42"});
      CheckContainsAll(hm.vt.RawOutput(), {"\x1b[1m", "\x1b[3m", "\x1b[9m"});
    }
    {
      TuiHarness he{
          {ToolCallTurn(
               {{.id = "w_diff",
                 .name = "write",
                 .arguments =
                     R"({"path":"diff.txt","content":"alpha beta gamma\nkeep line\n"})"},
                {.id = "e_diff",
                 .name = "edit",
                 .arguments =
                     R"({"path":"diff.txt","edits":[{"old_text":"alpha beta gamma","new_text":"alpha DELTA gamma"}]})"}}),
           ChatTurn("diff rendered")},
          {},
          100,
          40};
      he.SubmitAndWait("apply edit", "diff rendered");
      Has(he.vt, {"edit diff.txt:1", "alpha beta gamma", "alpha DELTA gamma"});
      CheckHas(he.vt.RawOutput(), "\x1b[7m");
      he.SubmitLine(
          "!for i in $(seq 1 25); do printf 'UB-%02d\\n' \"$i\"; done; exit 2");
      REQUIRE(he.WaitUntil([&] {
        return he.vt.Contains("UB-25") && he.vt.Contains("(exit 2)");
      }));
      CHECK(he.vt.Contains("more lines"));
      CHECK_FALSE(he.vt.Contains("UB-01"));
      he.Type("\x0f");
      Has(he.vt, {"UB-01", "Ctrl+O to collapse"});
    }
  }

  SUBCASE("/settings, /thinking, /trust, /mcp, /fork, /tree, /resume, cmds") {
    ScopedEnv e52{"PIKE_CLIPBOARD_OSC52", "1"};
    TuiHarness h{
        {ChatTurn("reply one"), ChatTurn("reply two"), ChatTurn("alpha reply"),
         ChatTurn("beta reply"), ChatTurn("stats reply")},
        {},
        110,
        32};

    h.SubmitLine("/settings");
    REQUIRE(h.vt.Contains("Settings"));
    h.Type("Auto-compact");
    const bool bc = h.channel->Snapshot().auto_compaction_enabled;
    h.Type("\r");
    CHECK(h.channel->Snapshot().auto_compaction_enabled == !bc);
    h.Type("\x1b[27uTheme\r");
    REQUIRE(h.vt.Contains("Settings › Theme"));
    h.Type("automatic\r");
    Has(h.vt, {"Settings › Automatic Theme", "Light theme", "Dark theme"});
    h.Type("\r");
    REQUIRE(h.vt.Contains("Settings › Light Theme"));
    h.Type("\x1b[27u");
    REQUIRE(h.vt.Contains("Settings › Automatic Theme"));
    h.Type("\x1b[27u");
    REQUIRE(h.vt.Contains("Color theme for the interface"));
    h.Type("\x1b[27u\x1b[27u");
    CHECK_FALSE(h.vt.Contains("Settings"));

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
    Has(h.vt, {"Project trust", "Trust this project?"});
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
    h.SubmitAndWait("first prompt", "reply one");
    h.SubmitAndWait("second prompt", "reply two");

    const std::string leaf0 = h.channel->Snapshot().active_cursor;
    h.SubmitLine("/tree");
    Has(h.vt, {"Session tree [default]", "first prompt", "second prompt"});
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
    Has(h.vt, {"Session tree", "[mark-1]"});
    h.Type("\r");
    Has(h.vt, {"Summarize abandoned branch?", "No summary"});
    h.Type("\r");
    CHECK_FALSE(h.vt.Contains("Session tree"));
    CHECK(h.channel->Snapshot().active_cursor != leaf0);

    const std::string pre_fork = h.channel->Snapshot().session_id;
    h.SubmitLine("/fork");
    Has(h.vt, {"Fork from message", "first prompt"});
    h.Type("\r");
    CHECK(h.channel->Snapshot().session_id != pre_fork);
    h.Type("\x15");

    h.SubmitLine("/new");
    h.SubmitAndWait("alpha topic", "alpha reply");
    h.SubmitLine("/name AlphaSession");
    const std::string aid = h.channel->Snapshot().session_id;
    h.SubmitLine("/new");
    REQUIRE(h.channel->Snapshot().session_id != aid);
    h.SubmitAndWait("beta topic", "beta reply");
    h.SubmitLine("/resume");
    Has(h.vt, {"Select session", "[Threaded · All]", "AlphaSession"});
    for (std::string_view m :
         {"[Recent · All]", "[Messages · All]", "[Threaded · All]"}) {
      CAPTURE(m);
      h.Type("\x13");
      CHECK(h.vt.Contains(m));
    }
    h.Type("\x0e");
    Has(h.vt, {"[Threaded · Named]", "AlphaSession"});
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

    h.SubmitLine("/help");
    Has(h.vt, {"/help", "/model"});
    h.SubmitAndWait("hello stats", "stats reply");
    h.SubmitLine("/session");
    CHECK(h.vt.Contains("Session statistics"));
    const std::string pre_clone = h.channel->Snapshot().session_id;
    h.SubmitLine("/clone");
    CHECK(h.channel->Snapshot().session_id != pre_clone);
    const std::string exp = h.workspace.Path() + "/exported.html";
    h.SubmitLine("/export " + exp);
    std::error_code ec;
    CHECK(std::filesystem::exists(exp, ec));
    h.SubmitLine("/import");
    CHECK(h.vt.Contains("usage: /import"));
    h.SubmitLine("/reload");
    CHECK(h.vt.Contains("reloaded resources"));
    h.SubmitLine("/does-not-exist");
    CHECK(h.vt.Contains("unknown command /does-not-exist"));
  }

  SUBCASE("estimated cost is marked in the footer and session stats") {
    TuiHarness h{
        {StreamBuilder{}
             .ChatDelta("estimated reply")
             .ChatDelta(
                 {}, {}, "stop",
                 R"({"prompt_tokens":100,"completion_tokens":20,"cost":{"input":0.001,"output":0.002345,"total":0.003345,"totalFromProvider":false}})")
             .ChatDone()
             .Build()}};
    h.SubmitAndWait("show cost", "estimated reply");
    CHECK(h.vt.Contains("~$0.003"));
    h.SubmitLine("/session");
    Has(h.vt, {"Session statistics", "$0.0033 (estimated)"});
  }
}

TEST_CASE("TuiSession: Plan Mode indicator, /plan routing, and completion") {
  SUBCASE("/plan completion, toggle, on/off, prompt, and ReadModel sync") {
    TuiHarness h{{ChatTurn("plan reply ready")}};
    REQUIRE_FALSE(h.channel->Snapshot().plan_mode);
    CHECK_FALSE(h.vt.Contains("[PLAN]"));

    // Tab completion advertises /plan.
    h.Type("/pl\t");
    CHECK(h.vt.Contains("/plan"));
    h.Type("\x15");

    // Bare /plan toggles Plan Mode on without running a prompt.
    h.SubmitLine("/plan");
    CHECK(h.channel->Snapshot().plan_mode);
    CHECK(h.channel->Snapshot().prompt_runs == 0U);
    CHECK(h.vt.Contains("[PLAN]"));

    // /plan off disables Plan Mode without running a prompt.
    h.SubmitLine("/plan off");
    CHECK_FALSE(h.channel->Snapshot().plan_mode);
    CHECK(h.channel->Snapshot().prompt_runs == 0U);
    CHECK_FALSE(h.vt.Contains("[PLAN]"));

    // /plan on enables Plan Mode without running a prompt.
    h.SubmitLine("/plan on");
    CHECK(h.channel->Snapshot().plan_mode);
    CHECK(h.channel->Snapshot().prompt_runs == 0U);
    CHECK(h.vt.Contains("[PLAN]"));

    // Direct SessionChannel SetPlanMode(false) updates TUI with zero TUI-local
    // state.
    REQUIRE(h.channel
                ->Submit(pike::session::SessionCommand{
                    pike::session::SetPlanMode{.plan_mode = false}})
                .has_value());
    CHECK_FALSE(h.channel->Snapshot().plan_mode);
    CHECK_FALSE(h.vt.Contains("[PLAN]"));

    // /plan <prompt> enables Plan Mode and submits the prompt.
    h.SubmitAndWait("/plan draft a migration plan", "plan reply ready");
    CHECK(h.channel->Snapshot().plan_mode);
    CHECK(h.channel->Snapshot().prompt_runs == 1U);
    CHECK(h.vt.Contains("[PLAN]"));
  }
}

TEST_CASE(
    "TuiSession: Task Checklist and Proposed Plan streaming, branch switch, "
    "and reload") {
  SUBCASE(
      "todo_list progress, live-streaming and committed proposed_plan, branch "
      "switch, and reload") {
    // Turn 1: update_todo with 1/3 completed.
    const std::string t1 =
        StreamBuilder{}
            .ChatToolCallDelta(
                0, "tc_todo_1", "update_todo",
                R"({"explanation":"Phase 1","items":[{"id":"t1","text":"Inspect module","status":"completed"},{"id":"t2","text":"Write tests","status":"in_progress"},{"id":"t3","text":"Ship patch","status":"pending"}]})")
            .ChatDelta({}, {}, "tool_calls")
            .ChatDone()
            .Build();
    // Turn 2: chunked propose_plan streaming + commit, plus second update_todo
    // to 2/3.
    const std::string t2 =
        StreamBuilder{}
            .ChatToolCallDelta(0, "tc_plan_1", "propose_plan",
                               R"({"title":"Migration Plan","plan_mark)")
            .ChatToolCallDelta(
                0, "tc_plan_1", "",
                R"(down":"## Steps\n\n- Step one live\n- Roll out safely"})")
            .ChatDelta({}, {}, "tool_calls")
            .ChatDone()
            .Build();
    const std::string t3 =
        StreamBuilder{}
            .ChatToolCallDelta(
                0, "tc_todo_2", "update_todo",
                R"({"explanation":"Phase 2","items":[{"id":"t1","text":"Inspect module","status":"completed"},{"id":"t2","text":"Write tests","status":"completed"},{"id":"t3","text":"Ship patch","status":"in_progress"}]})")
            .ChatDelta({}, {}, "tool_calls")
            .ChatDone()
            .Build();
    const std::string t4 = ChatTurn("plan and checklist ready");

    TuiHarness h{{t1, t2, t3, t4}, ModeOpts("fullscreen"), 110, 32};

    bool saw_streaming_plan_on_screen = false;
    auto sub =
        h.channel->Subscribe([&](const pike::session::ReadModelEvent& ev) {
          const auto* patch = std::get_if<pike::session::ReadModelPatch>(&ev);
          if (!patch) return;
          if (const auto* d = std::get_if<pike::session::ProposedPlanDelta>(
                  &patch->payload)) {
            if (d->streaming && !d->plan_markdown.empty() &&
                h.vt.Contains("Migration Plan") && h.vt.Contains("streaming")) {
              saw_streaming_plan_on_screen = true;
            }
          }
        });

    h.SubmitAndWait("plan the migration", "plan and checklist ready");
    sub.Reset();

    // Streaming Proposed Plan was rendered live before commit.
    CHECK(saw_streaming_plan_on_screen);

    // Committed Proposed Plan & updated Task Checklist (2/3) are visible.
    Has(h.vt, {"Tasks (2/3)", "Inspect module", "Write tests", "Ship patch",
               "Proposed Plan", "Migration Plan", "Roll out safely"});
    CHECK_FALSE(h.vt.Contains("(streaming)"));

    const std::string leaf_cursor = h.channel->Snapshot().active_cursor;
    const std::string locator = h.channel->Snapshot().session_locator;
    REQUIRE_FALSE(leaf_cursor.empty());
    REQUIRE_FALSE(locator.empty());

    // Branch switch to root clears both Task Checklist and Proposed Plan.
    h.SubmitLine("/tree root");
    REQUIRE(h.WaitUntil([&] {
      return h.channel->Snapshot().active_cursor.empty() &&
             !h.vt.Contains("Tasks (2/3)") && !h.vt.Contains("Migration Plan");
    }));
    Lacks(h.vt, {"Tasks (2/3)", "Migration Plan", "Roll out safely"});

    // Branch switch back to leaf restores both Task Checklist and Proposed
    // Plan.
    h.SubmitLine("/tree " + leaf_cursor);
    REQUIRE(h.WaitUntil([&] {
      return h.channel->Snapshot().active_cursor == leaf_cursor &&
             h.vt.Contains("Tasks (2/3)") && h.vt.Contains("Migration Plan");
    }));
    Has(h.vt,
        {"Tasks (2/3)", "Proposed Plan", "Migration Plan", "Roll out safely"});

    // Reloading the persisted session into a fresh TuiSession stays
    // synchronized.
    h.session->Stop();
    h.session.reset();
    h.channel.reset();

    pike::frontend::SessionChannel::Options reload_opts;
    reload_opts.resources.cwd = h.workspace.Path();
    reload_opts.session = pike::session::SessionOpenSpec::Open(locator);
    reload_opts.provider_override = "mock";
    reload_opts.offline = true;
    auto reloaded_ch =
        pike::frontend::SessionChannel::Open(std::move(reload_opts));
    REQUIRE(reloaded_ch.has_value());

    VirtualTerminal vt2{110, 32};
    pike::tui::TuiSession tui2{**reloaded_ch, vt2, ModeOpts("fullscreen"), 110,
                               32};
    tui2.Start();
    Has(vt2, {"Tasks (2/3)", "Inspect module", "Write tests", "Ship patch",
              "Proposed Plan", "Migration Plan", "Roll out safely"});
    tui2.Stop();
  }
}

TEST_CASE(
    "TuiSession: StructuredQuestion OverlayEngine modal and OSC 7501 "
    "kQuestion") {
  auto last_osc7501 = [](const VirtualTerminal& vt) -> std::string {
    std::string last;
    for (const auto& osc : vt.OscPayloads()) {
      if (osc.starts_with("7501;")) last = osc;
    }
    return last;
  };

  SUBCASE("single-select, OSC 7501 kQuestion, and settlement") {
    ScopedEnv env_ps{"PIKE_PROGRAM_STATUS", "1"};
    const std::string ask_turn =
        StreamBuilder{}
            .ChatToolCallDelta(
                0, "tc_ask_1", "ask_user",
                R"({"questions":[{"id":"db","header":"Database","question":"Which database engine?","options":[{"label":"SQLite","description":"Embedded file DB","value":"sqlite"},{"label":"Postgres","description":"Client-server SQL","value":"postgres"}],"allow_custom_answer":false,"required":true}]})")
            .ChatDelta({}, {}, "tool_calls")
            .ChatDone()
            .Build();
    TuiHarness h{{ask_turn, ChatTurn("using postgres")},
                 ModeOpts("fullscreen"),
                 100,
                 30};

    h.SubmitLine("pick a database");
    REQUIRE(h.WaitUntil([&] {
      return !h.channel->Snapshot().pending_interactions.empty() &&
             h.vt.Contains("Which database engine?");
    }));

    // Modal renders question & options, does not offer custom answer when
    // disallowed, and emits OSC 7501 blocked kind=question.
    Has(h.vt, {"Database", "Which database engine?", "SQLite", "Postgres"});
    CHECK_FALSE(h.vt.Contains("Custom answer"));
    CHECK(last_osc7501(h.vt).find("state=blocked:app=pike:kind=question") !=
          std::string::npos);

    // Move Down to Postgres and confirm with Enter.
    h.Type("\x1b[B\r");
    h.WaitSettled("using postgres");
    CHECK(h.channel->Snapshot().pending_interactions.empty());
    CHECK_FALSE(h.vt.Contains("Which database engine?"));
    CHECK(last_osc7501(h.vt).find("state=blocked") == std::string::npos);

    // Verify tool execution record captured the selected value.
    bool found_postgres = false;
    for (const auto* rec :
         pike::session::ActiveLineageRecords(h.channel->Snapshot())) {
      if (!rec || !rec->record) continue;
      if (const auto* te = std::get_if<pike::session::ToolExecutionRecord>(
              rec->record.get());
          te && te->tool_name == "ask_user" && te->success) {
        found_postgres = te->content.find("postgres") != std::string::npos;
      }
    }
    CHECK(found_postgres);
  }

  SUBCASE("multi-select with inline validation_error keeps modal and state") {
    ScopedEnv env_ps{"PIKE_PROGRAM_STATUS", "1"};
    const std::string ask_turn =
        StreamBuilder{}
            .ChatToolCallDelta(
                0, "tc_ask_multi", "ask_user",
                R"({"questions":[{"id":"checks","header":"Checks","question":"Select at least two checks","options":[{"label":"Unit","description":"Unit tests","value":"unit"},{"label":"Sanitize","description":"ASan/UBSan","value":"asan"},{"label":"Lint","description":"clang-tidy","value":"lint"}],"multi_select":true,"min_selections":2,"allow_custom_answer":false,"required":true}]})")
            .ChatDelta({}, {}, "tool_calls")
            .ChatDone()
            .Build();
    TuiHarness h{{ask_turn, ChatTurn("checks configured")},
                 ModeOpts("fullscreen"),
                 100,
                 30};

    h.SubmitLine("configure checks");
    REQUIRE(h.WaitUntil([&] {
      return !h.channel->Snapshot().pending_interactions.empty() &&
             h.vt.Contains("Select at least two checks");
    }));

    // Select only 1 option (Space) and attempt Enter -> validation_error
    // displayed inline without closing modal or losing selection.
    h.Type(" \r");
    REQUIRE(h.WaitUntil([&] {
      return h.vt.Contains("at least 2") &&
             h.vt.Contains("Select at least two checks") &&
             !h.channel->Snapshot().pending_interactions.empty();
    }));

    // Move Down to Sanitize, toggle Space (now 2 selected), and press Enter.
    h.Type("\x1b[B \r");
    h.WaitSettled("checks configured");
    CHECK(h.channel->Snapshot().pending_interactions.empty());
    CHECK(last_osc7501(h.vt).find("state=blocked") == std::string::npos);

    bool found_both = false;
    for (const auto* rec :
         pike::session::ActiveLineageRecords(h.channel->Snapshot())) {
      if (!rec || !rec->record) continue;
      if (const auto* te = std::get_if<pike::session::ToolExecutionRecord>(
              rec->record.get());
          te && te->tool_name == "ask_user" && te->success) {
        found_both = te->content.find("unit") != std::string::npos &&
                     te->content.find("asan") != std::string::npos;
      }
    }
    CHECK(found_both);
  }

  SUBCASE("custom answer when allow_custom_answer is true") {
    const std::string ask_turn =
        StreamBuilder{}
            .ChatToolCallDelta(
                0, "tc_ask_custom", "ask_user",
                R"({"questions":[{"id":"region","header":"Region","question":"Target deployment region?","options":[{"label":"us-east","description":"Virginia"}],"allow_custom_answer":true,"required":true}]})")
            .ChatDelta({}, {}, "tool_calls")
            .ChatDone()
            .Build();
    TuiHarness h{{ask_turn, ChatTurn("deployed to eu-west")},
                 ModeOpts("fullscreen"),
                 100,
                 30};

    h.SubmitLine("deploy");
    REQUIRE(h.WaitUntil([&] {
      return !h.channel->Snapshot().pending_interactions.empty() &&
             h.vt.Contains("Target deployment region?");
    }));
    CHECK(h.vt.Contains("Custom answer"));

    // Down to Custom answer row, type "eu-west", press Enter.
    h.Type("\x1b[Beu-west\r");
    h.WaitSettled("deployed to eu-west");

    bool found_custom = false;
    for (const auto* rec :
         pike::session::ActiveLineageRecords(h.channel->Snapshot())) {
      if (!rec || !rec->record) continue;
      if (const auto* te = std::get_if<pike::session::ToolExecutionRecord>(
              rec->record.get());
          te && te->tool_name == "ask_user" && te->success) {
        found_custom = te->content.find("eu-west") != std::string::npos;
      }
    }
    CHECK(found_custom);
  }

  SUBCASE("cancel with Escape aborts run and clears OSC 7501 kQuestion") {
    ScopedEnv env_ps{"PIKE_PROGRAM_STATUS", "1"};
    const std::string ask_turn =
        StreamBuilder{}
            .ChatToolCallDelta(
                0, "tc_ask_cancel", "ask_user",
                R"({"questions":[{"id":"confirm","header":"Confirm","question":"Proceed with release?","options":[{"label":"Yes","description":"Ship it"}]}]})")
            .ChatDelta({}, {}, "tool_calls")
            .ChatDone()
            .Build();
    TuiHarness h{{ask_turn, ChatTurn("should not run")},
                 ModeOpts("fullscreen"),
                 100,
                 30};

    h.SubmitLine("release");
    REQUIRE(h.WaitUntil([&] {
      return !h.channel->Snapshot().pending_interactions.empty() &&
             h.vt.Contains("Proceed with release?");
    }));
    CHECK(last_osc7501(h.vt).find("state=blocked:app=pike:kind=question") !=
          std::string::npos);

    // Press Escape to cancel -> Aborted, modal closed, OSC 7501 cleared.
    h.Type("\x1b");
    REQUIRE(h.WaitUntil([&] {
      return h.channel->Snapshot().turn_settled() &&
             h.channel->Snapshot().pending_interactions.empty() &&
             !h.vt.Contains("Proceed with release?");
    }));
    CHECK(h.channel->Snapshot().last_outcome ==
          pike::session::RunOutcome::kAborted);
    CHECK(last_osc7501(h.vt).find("state=blocked") == std::string::npos);
  }
}
