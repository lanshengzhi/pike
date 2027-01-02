#include "TestDsl.hpp"
#include "pike/ai/OAuthLogin.hpp"
#include "pike/cli/PrintMode.hpp"
#include "pike/support/ImageUtils.hpp"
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

// True when the screen row holding `key` also names every value in `values`.
bool StatusNames(const VirtualTerminal& vt, std::string_view key,
                 std::initializer_list<std::string_view> values) {
  for (int r = 0; r < vt.Rows(); ++r) {
    const auto row = vt.Row(r);
    if (row.contains(key)) {
      return std::ranges::all_of(
          values, [&](std::string_view v) { return row.contains(v); });
    }
  }
  return false;
}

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
      CHECK(ContainsName(he.vt.Notifications(), "pike: ready"));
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
                {"/login", "Select a provider to sign in"}}}) {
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
    // Thinking blocks default to collapsed so padding stays off-screen.
    for (int t = 1; t <= kPreCompactTurns; ++t) {
      h.SubmitAndWait("question " + std::to_string(t),
                      "turn-" + std::to_string(t) + "-line-40");
    }
    const std::string last_turn = std::to_string(kPreCompactTurns);
    const std::string next_turn = std::to_string(kPreCompactTurns + 1);
    REQUIRE(h.vt.Contains("turn-" + last_turn + "-line-40"));

    // One isolated wheel notch (-1 line in auto mode) from the bottom must only
    // move 1 line, not teleport hundreds of lines back.
    h.Type("\x1b[<64;10;4M");
    CHECK(h.vt.Contains("turn-" + last_turn + "-line-29"));
    CHECK(h.vt.Contains("turn-" + last_turn + "-line-39"));
    CHECK_FALSE(h.vt.Contains("turn-" + last_turn + "-line-40"));
    CHECK_FALSE(h.vt.Contains("turn-" + std::to_string(kPreCompactTurns - 1) +
                              "-line-40"));

    // PageUp from there moves one viewport page, still within the last turn.
    h.Type("\x1b[5~");
    CHECK(h.vt.Contains("turn-" + last_turn + "-line-20"));
    CHECK(h.vt.Contains("turn-" + last_turn + "-line-28"));
    CHECK_FALSE(h.vt.Contains("turn-" + std::to_string(kPreCompactTurns - 2) +
                              "-line-40"));

    // Prompt jump on a long history must land on the actual earlier prompt
    // without a huge jump.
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
    CHECK(reopened->vt.Contains("turn-" + next_turn + "-line-29"));
    CHECK(reopened->vt.Contains("turn-" + next_turn + "-line-39"));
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
      opts.runtime.spec.tools = {"read", "write", "edit", "bash",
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
      Has(hc.vt, {"codemode [completed]", "7 calls (7 ok)"});
      CHECK((hc.vt.Contains("ms)") || hc.vt.Contains("s)")));
      Lacks(hc.vt, {"code=\"// script-line-1", "// script-line-1",
                    "// script-line-5-hidden-when-collapsed", "\"f1.txt\"",
                    "CM-OUT-20"});
      hc.Type("\x0f");
      Has(hc.vt, {"// script-line-1", "// script-line-5-hidden-when-collapsed",
                  "1–12/"});
      // The card's scrollbar still scrolls inside the expanded fixed-height
      // codemode card to reach the tail.
      const auto cm_line = hc.vt.FindCell("// script-line-1");
      REQUIRE(cm_line.has_value());
      const int body_top = cm_line->first;
      const int body_bot = body_top + 11;
      int inner_sb_col = -1;
      {
        const std::string row = hc.vt.Row(body_top);
        int col = 0;
        for (std::size_t pos = 0; pos < row.size();) {
          const auto ch = static_cast<unsigned char>(row[pos]);
          std::size_t len = 1;
          if ((ch & 0xE0) == 0xC0)
            len = 2;
          else if ((ch & 0xF0) == 0xE0)
            len = 3;
          else if ((ch & 0xF8) == 0xF0)
            len = 4;
          const std::string_view glyph{row.data() + pos,
                                       std::min(len, row.size() - pos)};
          if (col < 119 && (glyph == "┃" || glyph == "│")) {
            inner_sb_col = col;
          }
          col += 1;
          pos += len;
        }
      }
      REQUIRE(inner_sb_col > 20);
      hc.Type(VirtualTerminal::SgrDrag(inner_sb_col, body_top, inner_sb_col,
                                       body_bot));
      CHECK(hc.vt.Contains("CM-OUT-20"));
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
                  "before_abort.txt", "missing-for-error.txt"});
      CHECK_FALSE(hl.vt.Contains("// live-script-line-5-expanded-only"));
      hl.Type("\x0f");
      Has(hl.vt,
          {"// live-script-line-5-expanded-only", "partial-live-output"});
      hl.Type("\x0f");
      CHECK_FALSE(hl.vt.Contains("// live-script-line-5-expanded-only"));
      hl.Type("\x1b[27u");
      hl.WaitSettled("codemode [aborted]", 10s);
      CHECK(hl.channel->Snapshot().last_outcome ==
            session::RunOutcome::kAborted);
      CHECK(hl.channel->Snapshot().active_tools.empty());
      Has(hl.vt, {"3 calls (1 ok, 1 error, 1 cancelled)", "[cancelled] bash",
                  "(aborted)"});
      hl.Type("\x0f");
      CHECK(hl.vt.Contains("partial-live-output"));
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
      const auto& sp = sr->spilled_output_path;  // L6 Q82
      REQUIRE_FALSE(sp.empty());
      const auto sp_base = std::filesystem::path{sp}.filename().string();
      Has(he.vt, {"codemode [script_error]", "1 call (1 ok)",
                  "boom-from-script", "(script_error)", br->error_message,
                  "codemode [completed]", "(truncated; spill:", sp_base});
      Lacks(he.vt,
            {"Error[InvalidArgument]:", "Error[ToolExecutionFailed]:",
             "[codemode completed in ", "[codemode script_error after "});
      he.Type("\x0f");
      Has(he.vt, {"partial-err-out", "CM-SPILL-0001"});
      he.Type("\x0f");
      const auto rel = he.ReopenPersisted(140, 90);
      Has(rel->vt,
          {"codemode [script_error]", "boom-from-script", "(script_error)",
           br->error_message, "(truncated; spill:", sp_base});
      CHECK_FALSE(rel->vt.Contains("Error[InvalidArgument]:"));
    }
  }
}

TEST_CASE("TuiSession: live /login, /logout, gateways, reactive catalog") {
  SUBCASE("/login add, test, reload, remove, /model bridge + trace isolation") {
    TuiHarness h{TuiHarness::LiveTag{}};
    Has(h.vt, {"no provider (/login)", "No providers configured"});

    // Empty /model jumps straight to /login on Enter.
    h.SubmitLine("/model");
    Has(h.vt, {"Select model", "No ready models", "connect provider"});
    h.Type("\r");
    Has(h.vt, {"Select a provider to sign in", "github-copilot",
               "OAuth \u00b7 API key", "+ Add custom gateway"});
    Lacks(h.vt, {"Login / Providers", "[preset]", "Missing API key"});
    h.Type("\x1b[27u");
    REQUIRE_FALSE(h.vt.Contains("Select a provider to sign in"));

    // /logout with zero stored credentials explains scope without opening
    // modal.
    h.SubmitLine("/logout");
    Has(h.vt, {"No stored credentials to remove", "config.json"});
    CHECK_FALSE(h.vt.Contains("Logout provider"));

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

    h.SubmitLine("/login");
    Has(h.vt, {"Select a provider to sign in", "+ Add custom gateway"});
    // Unconfigured OAuth+API-key preset opens the auth method chooser first.
    h.Type("\r");
    Has(h.vt, {"Login: anthropic", "Select authentication method:",
               "Sign in with Claude Pro/Max", "Enter API key"});
    h.Type("\x1b[B\r");
    Has(h.vt, {"API Key: anthropic"});
    CHECK_FALSE(h.vt.Contains("--oauth"));
    h.Type("\x1b[27u");
    REQUIRE(h.vt.Contains("Login: anthropic"));
    h.Type("\x1b[27u");
    REQUIRE(h.vt.Contains("Select a provider to sign in"));

    // Fuzzy filter directly to "+ Add custom gateway" and run wizard.
    h.Type("custom");
    REQUIRE(h.vt.Contains("+ Add custom gateway"));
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
             h.vt.Contains("ready \u00b7 2 models") &&
             h.vt.Contains("selected");
    }));
    CHECK(mhits == 1);
    CheckContainsNone(ReadFileOrEmpty(h.trace_path),
                      {"/v1/models", "gw-alpha"});
    const auto st = h.channel->Models().Catalog().FindProvider("localgw");
    REQUIRE(st.has_value());
    CHECK(st->ready);
    CHECK(st->model_count == 2);
    CHECK(h.channel->Models().Catalog().AvailableModels().size() == 2);

    // Filter is cleared on return to list; localgw is focused at top.
    third = true;
    h.Type("\x14");  // Ctrl+T tests highlighted provider.
    REQUIRE(h.WaitUntil([&] {
      return h.vt.Contains("Tested localgw") && h.vt.Contains("3 models");
    }));
    CHECK(mhits == 2);
    CHECK(h.channel->Models().Catalog().AvailableModels().size() == 3);
    CheckLacks(ReadFileOrEmpty(h.trace_path), "/v1/models");

    h.Type("\x12");  // Ctrl+R reloads providers & catalog.
    REQUIRE(h.WaitUntil(
        [&] { return h.vt.Contains("Reloaded providers and catalog"); }));
    CHECK(mhits == 3);
    CheckLacks(ReadFileOrEmpty(h.trace_path), "/v1/models");

    h.Type("\x1b[27u");
    REQUIRE_FALSE(h.vt.Contains("Select a provider to sign in"));
    CHECK_FALSE(h.vt.Contains("No providers configured"));
    h.SubmitLine("/model gw-alpha");
    CHECK(h.channel->Snapshot().model == "gw-alpha");
    CHECK(h.vt.Contains("gw-alpha"));

    h.SubmitAndWait("hello shared http", "live gateway reply");
    CHECK(chits == 1);
    const std::string tr = ReadFileOrEmpty(h.trace_path);
    CheckContainsAll(tr, {": PIKE_TRACE v1\n", "live gateway reply"});
    CheckLacks(tr, "/v1/models");

    h.SubmitLine("/login");
    REQUIRE(h.vt.Contains("localgw"));
    h.Type("\r");
    REQUIRE(h.vt.Contains("Provider: localgw"));
    h.Type("\x1b[B\x1b[B\r");
    REQUIRE(h.vt.Contains("Removed provider localgw"));
    CHECK_FALSE(
        h.channel->Models().Catalog().FindProvider("localgw").has_value());
    CHECK(h.channel->Models().Catalog().AvailableModels().empty());
  }

  SUBCASE("/login smart query, /logout picker + reactive /model") {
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

      // Multi-match query pre-fills the /login filter instead of failing.
      h.SubmitLine("/login open");
      Has(h.vt, {"Select a provider to sign in", "openai", "openrouter"});
      CHECK_FALSE(h.vt.Contains("Unknown provider"));
      h.Type("\x1b[27u");  // Clears filter.
      h.Type("\x1b[27u");  // Closes overlay.
      REQUIRE_FALSE(h.vt.Contains("Select a provider to sign in"));

      // Unique fuzzy match on OAuth+API-key preset jumps to auth method picker.
      h.SubmitLine("/login anth");
      Has(h.vt,
          {"Login: anthropic", "Sign in with Claude Pro/Max", "Enter API key"});
      h.Type("\x1b[27u");
      REQUIRE_FALSE(h.vt.Contains("Login: anthropic"));
      REQUIRE_FALSE(h.vt.Contains("Select a provider to sign in"));

      // Exact match on API-key-only provider enters masked API key input,
      // probes, and auto-selects model.
      h.SubmitLine("/login authgw");
      REQUIRE(h.vt.Contains("API Key: authgw"));
      h.Type("sk-tui-secret-123");
      CHECK_FALSE(h.vt.Contains("sk-tui-secret-123"));
      CHECK(h.vt.Contains("\u2022"));
      h.Type("\r");
      REQUIRE(h.WaitUntil([&] {
        return h.vt.Contains("Saved key for authgw") &&
               h.vt.Contains("ready \u00b7 1 model") &&
               h.vt.Contains("[api key]") && h.vt.Contains("selected");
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

      // /logout (no arg) opens Logout provider showing ONLY stored credentials.
      h.SubmitLine("/logout");
      Has(h.vt, {"Logout provider", "authgw"});
      CHECK_FALSE(h.vt.Contains("+ Add custom gateway"));
      CHECK_FALSE(h.vt.Contains("anthropic"));
      h.Type("\r");
      REQUIRE(h.vt.Contains("Logged out authgw"));
      REQUIRE_FALSE(h.vt.Contains("Logout provider"));
      const auto lo = h.channel->Models().Catalog().FindProvider("authgw");
      CHECK_FALSE(lo->ready);
      CHECK_FALSE(lo->has_stored_key);
    }
    {
      TuiHarness hr{
          TuiHarness::LiveTag{},
          R"({"providers":{"broken":{"protocol":"bogus_proto","base_url":"https://broken.example/v1"}}})"};
      hr.SubmitLine("/login");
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

  SUBCASE(
      "native TUI OAuth: PKCE callback, manual paste, Esc cancel, device "
      "code") {
    ScopedEnv hyperlinks{"PIKE_HYPERLINKS", "1"};
    TuiHarness h{TuiHarness::LiveTag{}};
    ScopedEnv no_browser{"PIKE_OAUTH_NO_BROWSER", "1"};
    ScopedEnv cb_port{"PIKE_OAUTH_CALLBACK_PORT", "0"};

    std::size_t anth_token_hits = 0;
    std::size_t or_key_hits = 0;
    std::size_t device_code_hits = 0;
    std::size_t device_poll_hits = 0;
    std::size_t openai_device_code_hits = 0;
    std::size_t openai_device_poll_hits = 0;
    std::size_t openai_token_hits = 0;
    std::size_t openai_models_hits = 0;
    testing::LoopbackHttpServer srv{h.channel->Loop(),
                                    [&](std::
                                            string_view req) -> testing::
                                                                 HttpResponseScript {
                                                                   const auto p =
                                                                       testing::
                                                                           ParseRecordedRequest(
                                                                               req);
                                                                   if (p.method ==
                                                                           "POS"
                                                                           "T" &&
                                                                       p.target ==
                                                                           "/oa"
                                                                           "uth"
                                                                           "/an"
                                                                           "th-"
                                                                           "tok"
                                                                           "e"
                                                                           "n") {
                                                                     ++anth_token_hits;
                                                                     if (p.body.find(
                                                                             "a"
                                                                             "n"
                                                                             "t"
                                                                             "h"
                                                                             "-"
                                                                             "m"
                                                                             "a"
                                                                             "n"
                                                                             "u"
                                                                             "a"
                                                                             "l"
                                                                             "-"
                                                                             "c"
                                                                             "o"
                                                                             "d"
                                                                             "e") !=
                                                                         std::string::
                                                                             npos) {
                                                                       return JsonResponse(
                                                                           R"({"access_token":"tok-anth-oauth","refresh_token":"ref-anth","expires_in":3600})");
                                                                     }
                                                                     return JsonResponse(
                                                                         R"({"error":"bad_code"})",
                                                                         400,
                                                                         {},
                                                                         "Bad "
                                                                         "Reque"
                                                                         "st");
                                                                   }
                                                                   if (p.method ==
                                                                           "GE"
                                                                           "T" &&
                                                                       p.target ==
                                                                           "/an"
                                                                           "th/"
                                                                           "v1/"
                                                                           "mod"
                                                                           "el"
                                                                           "s") {
                                                                     if (p.Header(
                                                                             "a"
                                                                             "u"
                                                                             "t"
                                                                             "h"
                                                                             "o"
                                                                             "r"
                                                                             "i"
                                                                             "z"
                                                                             "a"
                                                                             "t"
                                                                             "i"
                                                                             "o"
                                                                             "n") ==
                                                                         "Beare"
                                                                         "r "
                                                                         "tok-"
                                                                         "anth-"
                                                                         "oaut"
                                                                         "h") {
                                                                       return JsonResponse(
                                                                           R"({"data":[{"id":"claude-oauth-1","context_length":200000}]})");
                                                                     }
                                                                     return JsonResponse(
                                                                         R"({"error":"unauthorized"})",
                                                                         401,
                                                                         {},
                                                                         "Unaut"
                                                                         "horiz"
                                                                         "ed");
                                                                   }
                                                                   if (p.method ==
                                                                           "POS"
                                                                           "T" &&
                                                                       p.target ==
                                                                           "/oa"
                                                                           "uth"
                                                                           "/or"
                                                                           "-ke"
                                                                           "y"
                                                                           "s") {
                                                                     ++or_key_hits;
                                                                     if (p.body.find(
                                                                             "o"
                                                                             "r"
                                                                             "-"
                                                                             "c"
                                                                             "b"
                                                                             "-"
                                                                             "c"
                                                                             "o"
                                                                             "d"
                                                                             "e"
                                                                             "-"
                                                                             "7"
                                                                             "7") !=
                                                                         std::string::
                                                                             npos) {
                                                                       return JsonResponse(
                                                                           R"({"key":"sk-or-oauth-77"})");
                                                                     }
                                                                     return JsonResponse(
                                                                         R"({"error":"bad_code"})",
                                                                         400,
                                                                         {},
                                                                         "Bad "
                                                                         "Reque"
                                                                         "st");
                                                                   }
                                                                   if (p.method ==
                                                                           "GE"
                                                                           "T" &&
                                                                       p.target ==
                                                                           "/or"
                                                                           "/v1"
                                                                           "/mo"
                                                                           "del"
                                                                           "s") {
                                                                     if (p.Header(
                                                                             "a"
                                                                             "u"
                                                                             "t"
                                                                             "h"
                                                                             "o"
                                                                             "r"
                                                                             "i"
                                                                             "z"
                                                                             "a"
                                                                             "t"
                                                                             "i"
                                                                             "o"
                                                                             "n") ==
                                                                         "Beare"
                                                                         "r "
                                                                         "sk-"
                                                                         "or-"
                                                                         "oauth"
                                                                         "-7"
                                                                         "7") {
                                                                       return JsonResponse(
                                                                           R"({"data":[{"id":"or-oauth-model","context_length":128000}]})");
                                                                     }
                                                                     return JsonResponse(
                                                                         R"({"error":"unauthorized"})",
                                                                         401,
                                                                         {},
                                                                         "Unaut"
                                                                         "horiz"
                                                                         "ed");
                                                                   }
                                                                   if (p.method ==
                                                                           "POS"
                                                                           "T" &&
                                                                       p.target.ends_with(
                                                                           "/ap"
                                                                           "i/"
                                                                           "acc"
                                                                           "oun"
                                                                           "ts/"
                                                                           "dev"
                                                                           "ice"
                                                                           "aut"
                                                                           "h/"
                                                                           "use"
                                                                           "rco"
                                                                           "d"
                                                                           "e")) {
                                                                     ++openai_device_code_hits;
                                                                     CHECK(
                                                                         p.Header(
                                                                             "c"
                                                                             "o"
                                                                             "n"
                                                                             "t"
                                                                             "e"
                                                                             "n"
                                                                             "t"
                                                                             "-"
                                                                             "t"
                                                                             "y"
                                                                             "p"
                                                                             "e") ==
                                                                         "appli"
                                                                         "catio"
                                                                         "n/"
                                                                         "jso"
                                                                         "n");
                                                                     CHECK(
                                                                         p.body.find(
                                                                             "\"client_id\":\"app_EMoamEEZ73f0CkXaXp7hrann\"") !=
                                                                         std::string::
                                                                             npos);
                                                                     CHECK(
                                                                         p.body.find(
                                                                             "s"
                                                                             "c"
                                                                             "o"
                                                                             "p"
                                                                             "e") ==
                                                                         std::string::
                                                                             npos);
                                                                     return JsonResponse(
                                                                         R"({"device_auth_id":"openai-device-auth-1","user_code":"WXYZ-9876","interval":1,"expires_in":60})");
                                                                   }
                                                                   if (p.method ==
                                                                           "POS"
                                                                           "T" &&
                                                                       p.target.ends_with(
                                                                           "/ap"
                                                                           "i/"
                                                                           "acc"
                                                                           "oun"
                                                                           "ts/"
                                                                           "dev"
                                                                           "ice"
                                                                           "aut"
                                                                           "h/"
                                                                           "tok"
                                                                           "e"
                                                                           "n")) {
                                                                     ++openai_device_poll_hits;
                                                                     CHECK(
                                                                         p.Header(
                                                                             "c"
                                                                             "o"
                                                                             "n"
                                                                             "t"
                                                                             "e"
                                                                             "n"
                                                                             "t"
                                                                             "-"
                                                                             "t"
                                                                             "y"
                                                                             "p"
                                                                             "e") ==
                                                                         "appli"
                                                                         "catio"
                                                                         "n/"
                                                                         "jso"
                                                                         "n");
                                                                     CHECK(
                                                                         p.body.find(
                                                                             "o"
                                                                             "p"
                                                                             "e"
                                                                             "n"
                                                                             "a"
                                                                             "i"
                                                                             "-"
                                                                             "d"
                                                                             "e"
                                                                             "v"
                                                                             "i"
                                                                             "c"
                                                                             "e"
                                                                             "-"
                                                                             "a"
                                                                             "u"
                                                                             "t"
                                                                             "h"
                                                                             "-"
                                                                             "1") !=
                                                                         std::string::
                                                                             npos);
                                                                     CHECK(
                                                                         p.body.find(
                                                                             "W"
                                                                             "X"
                                                                             "Y"
                                                                             "Z"
                                                                             "-"
                                                                             "9"
                                                                             "8"
                                                                             "7"
                                                                             "6") !=
                                                                         std::string::
                                                                             npos);
                                                                     if (openai_device_poll_hits ==
                                                                         1) {
                                                                       return JsonResponse(
                                                                           R"({"error":"deviceauth_authorization_pending"})",
                                                                           403,
                                                                           {},
                                                                           "For"
                                                                           "bid"
                                                                           "de"
                                                                           "n");
                                                                     }
                                                                     return JsonResponse(
                                                                         R"({"authorization_code":"openai-auth-code","code_challenge":"openai-challenge","code_verifier":"openai-verifier"})");
                                                                   }
                                                                   if (p.method ==
                                                                           "POS"
                                                                           "T" &&
                                                                       p.target ==
                                                                           "/oa"
                                                                           "uth"
                                                                           "/op"
                                                                           "ena"
                                                                           "i-"
                                                                           "tok"
                                                                           "e"
                                                                           "n") {
                                                                     ++openai_token_hits;
                                                                     CHECK(
                                                                         p.body.find(
                                                                             "g"
                                                                             "r"
                                                                             "a"
                                                                             "n"
                                                                             "t"
                                                                             "_"
                                                                             "t"
                                                                             "y"
                                                                             "p"
                                                                             "e"
                                                                             "="
                                                                             "a"
                                                                             "u"
                                                                             "t"
                                                                             "h"
                                                                             "o"
                                                                             "r"
                                                                             "i"
                                                                             "z"
                                                                             "a"
                                                                             "t"
                                                                             "i"
                                                                             "o"
                                                                             "n"
                                                                             "_"
                                                                             "c"
                                                                             "o"
                                                                             "d"
                                                                             "e") !=
                                                                         std::string::
                                                                             npos);
                                                                     CHECK(
                                                                         p.body.find(
                                                                             "c"
                                                                             "l"
                                                                             "i"
                                                                             "e"
                                                                             "n"
                                                                             "t"
                                                                             "_"
                                                                             "i"
                                                                             "d"
                                                                             "="
                                                                             "a"
                                                                             "p"
                                                                             "p"
                                                                             "_"
                                                                             "E"
                                                                             "M"
                                                                             "o"
                                                                             "a"
                                                                             "m"
                                                                             "E"
                                                                             "E"
                                                                             "Z"
                                                                             "7"
                                                                             "3"
                                                                             "f"
                                                                             "0"
                                                                             "C"
                                                                             "k"
                                                                             "X"
                                                                             "a"
                                                                             "X"
                                                                             "p"
                                                                             "7"
                                                                             "h"
                                                                             "r"
                                                                             "a"
                                                                             "n"
                                                                             "n") !=
                                                                         std::string::
                                                                             npos);
                                                                     CHECK(
                                                                         p.body.find(
                                                                             "c"
                                                                             "o"
                                                                             "d"
                                                                             "e"
                                                                             "="
                                                                             "o"
                                                                             "p"
                                                                             "e"
                                                                             "n"
                                                                             "a"
                                                                             "i"
                                                                             "-"
                                                                             "a"
                                                                             "u"
                                                                             "t"
                                                                             "h"
                                                                             "-"
                                                                             "c"
                                                                             "o"
                                                                             "d"
                                                                             "e") !=
                                                                         std::string::
                                                                             npos);
                                                                     CHECK(
                                                                         p.body.find(
                                                                             "c"
                                                                             "o"
                                                                             "d"
                                                                             "e"
                                                                             "_"
                                                                             "v"
                                                                             "e"
                                                                             "r"
                                                                             "i"
                                                                             "f"
                                                                             "i"
                                                                             "e"
                                                                             "r"
                                                                             "="
                                                                             "o"
                                                                             "p"
                                                                             "e"
                                                                             "n"
                                                                             "a"
                                                                             "i"
                                                                             "-"
                                                                             "v"
                                                                             "e"
                                                                             "r"
                                                                             "i"
                                                                             "f"
                                                                             "i"
                                                                             "e"
                                                                             "r") !=
                                                                         std::string::
                                                                             npos);
                                                                     CHECK(
                                                                         p.body.find(
                                                                             "r"
                                                                             "e"
                                                                             "d"
                                                                             "i"
                                                                             "r"
                                                                             "e"
                                                                             "c"
                                                                             "t"
                                                                             "_"
                                                                             "u"
                                                                             "r"
                                                                             "i"
                                                                             "="
                                                                             "h"
                                                                             "t"
                                                                             "t"
                                                                             "p"
                                                                             "%"
                                                                             "3"
                                                                             "A"
                                                                             "%"
                                                                             "2"
                                                                             "F"
                                                                             "%"
                                                                             "2"
                                                                             "F") !=
                                                                         std::string::
                                                                             npos);
                                                                     CHECK(
                                                                         p.body.find(
                                                                             "d"
                                                                             "e"
                                                                             "v"
                                                                             "i"
                                                                             "c"
                                                                             "e"
                                                                             "a"
                                                                             "u"
                                                                             "t"
                                                                             "h"
                                                                             "%"
                                                                             "2"
                                                                             "F"
                                                                             "c"
                                                                             "a"
                                                                             "l"
                                                                             "l"
                                                                             "b"
                                                                             "a"
                                                                             "c"
                                                                             "k") !=
                                                                         std::string::
                                                                             npos);
                                                                     return JsonResponse(
                                                                         R"({"access_token":"eyJhbGciOiJub25lIn0.eyJodHRwczovL2FwaS5vcGVuYWkuY29tL2F1dGgiOnsiY2hhdGdwdF9hY2NvdW50X2lkIjoiYWNjdC1vcGVuYWkifX0.sig","refresh_token":"ref-openai","expires_in":3600})");
                                                                   }
                                                                   if (p.method ==
                                                                           "POS"
                                                                           "T" &&
                                                                       p.target ==
                                                                           "/oa"
                                                                           "uth"
                                                                           "/de"
                                                                           "vic"
                                                                           "e/"
                                                                           "cod"
                                                                           "e") {
                                                                     ++device_code_hits;
                                                                     return JsonResponse(
                                                                         R"({"device_code":"dev-code-1","user_code":"ABCD-1234","verification_uri":"https://github.example/device","expires_in":60,"interval":0})");
                                                                   }
                                                                   if (p.method ==
                                                                           "POS"
                                                                           "T" &&
                                                                       p.target ==
                                                                           "/oa"
                                                                           "uth"
                                                                           "/de"
                                                                           "vic"
                                                                           "e/"
                                                                           "tok"
                                                                           "e"
                                                                           "n") {
                                                                     ++device_poll_hits;
                                                                     if (device_poll_hits ==
                                                                         1) {
                                                                       return JsonResponse(
                                                                           R"({"error":"authorization_pending"})");
                                                                     }
                                                                     return JsonResponse(
                                                                         R"({"access_token":"tok-gh-copilot","token_type":"bearer","scope":"read:user"})");
                                                                   }
                                                                   if (p.method ==
                                                                           "GE"
                                                                           "T" &&
                                                                       p.target ==
                                                                           "/op"
                                                                           "ena"
                                                                           "i/"
                                                                           "v1/"
                                                                           "mod"
                                                                           "el"
                                                                           "s") {
                                                                     ++openai_models_hits;
                                                                     if (p.Header(
                                                                             "a"
                                                                             "u"
                                                                             "t"
                                                                             "h"
                                                                             "o"
                                                                             "r"
                                                                             "i"
                                                                             "z"
                                                                             "a"
                                                                             "t"
                                                                             "i"
                                                                             "o"
                                                                             "n") ==
                                                                         "Beare"
                                                                         "r "
                                                                         "eyJhb"
                                                                         "GciOi"
                                                                         "Jub25"
                                                                         "lIn0."
                                                                         "eyJod"
                                                                         "HRwcz"
                                                                         "ovL2F"
                                                                         "waS5v"
                                                                         "cGVuY"
                                                                         "WkuY2"
                                                                         "9tL2F"
                                                                         "1dGgi"
                                                                         "OnsiY"
                                                                         "2hhdG"
                                                                         "dwdF9"
                                                                         "hY2Nv"
                                                                         "dW50X"
                                                                         "2lkIj"
                                                                         "oiYWN"
                                                                         "jdC1v"
                                                                         "cGVuY"
                                                                         "WkifX"
                                                                         "0."
                                                                         "si"
                                                                         "g") {
                                                                       return JsonResponse(
                                                                           R"({"data":[{"id":"openai-oauth-model","context_length":128000}]})");
                                                                     }
                                                                     return JsonResponse(
                                                                         R"({"error":"unauthorized"})",
                                                                         401,
                                                                         {},
                                                                         "Unaut"
                                                                         "horiz"
                                                                         "ed");
                                                                   }
                                                                   if (p.method ==
                                                                           "GE"
                                                                           "T" &&
                                                                       p.target ==
                                                                           "/gh"
                                                                           "/v1"
                                                                           "/mo"
                                                                           "del"
                                                                           "s") {
                                                                     if (p.Header(
                                                                             "a"
                                                                             "u"
                                                                             "t"
                                                                             "h"
                                                                             "o"
                                                                             "r"
                                                                             "i"
                                                                             "z"
                                                                             "a"
                                                                             "t"
                                                                             "i"
                                                                             "o"
                                                                             "n") ==
                                                                         "Beare"
                                                                         "r "
                                                                         "tok-"
                                                                         "gh-"
                                                                         "copil"
                                                                         "ot") {
                                                                       return JsonResponse(
                                                                           R"({"data":[{"id":"copilot-chat","context_length":128000}]})");
                                                                     }
                                                                     return JsonResponse(
                                                                         R"({"error":"unauthorized"})",
                                                                         401,
                                                                         {},
                                                                         "Unaut"
                                                                         "horiz"
                                                                         "ed");
                                                                   }
                                                                   return {
                                                                       .status =
                                                                           404,
                                                                       .status_text =
                                                                           "Not"
                                                                           " Fo"
                                                                           "un"
                                                                           "d",
                                                                       .chunks = {
                                                                           "{"
                                                                           "}"}};
                                                                 }};
    REQUIRE(srv.ok());

    // Point providers at our loopback server (unconfigured until OAuth runs).
    REQUIRE(h.channel->Models()
                .Providers()
                .Add({.name = "anthropic",
                      .base_url = srv.BaseUrl() + "/anth",
                      .protocol = ai::ProviderProtocol::kAnthropicMessages,
                      .auth_mode = ai::ProviderAuthMode::kEnvVar,
                      .api_key_env = "PIKE_TUI_UNSET_ANTH_OAUTH_KEY",
                      .allow_insecure_http = true})
                .has_value());
    REQUIRE(h.channel->Models()
                .Providers()
                .Add({.name = "openrouter",
                      .base_url = srv.BaseUrl() + "/or/v1",
                      .protocol = ai::ProviderProtocol::kOpenAiChatCompletions,
                      .auth_mode = ai::ProviderAuthMode::kEnvVar,
                      .api_key_env = "PIKE_TUI_UNSET_OR_OAUTH_KEY",
                      .allow_insecure_http = true})
                .has_value());
    REQUIRE(h.channel->Models()
                .Providers()
                .Add({.name = "openai",
                      .base_url = srv.BaseUrl() + "/openai/v1",
                      .protocol = ai::ProviderProtocol::kOpenAiResponses,
                      .allow_insecure_http = true})
                .has_value());
    REQUIRE(h.channel->Models()
                .Providers()
                .Add({.name = "github-copilot",
                      .base_url = srv.BaseUrl() + "/gh/v1",
                      .protocol = ai::ProviderProtocol::kOpenAiChatCompletions,
                      .auth_mode = ai::ProviderAuthMode::kEnvVar,
                      .api_key_env = "PIKE_TUI_UNSET_GH_OAUTH_KEY",
                      .allow_insecure_http = true})
                .has_value());

    // 1. Anthropic PKCE: Esc cancel -> retry -> invalid manual paste keeps
    //    session alive -> valid manual paste completes OAuth & shows [oauth].
    {
      const std::string long_authorize_base =
          "https://claude.example/authorize/" + std::string(160, 'x');
      ScopedEnv auth_url{"PIKE_OAUTH_AUTHORIZE_URL", long_authorize_base};
      ScopedEnv tok_url{"PIKE_OAUTH_TOKEN_URL",
                        srv.BaseUrl() + "/oauth/anth-token"};
      h.SubmitLine("/login anth");
      Has(h.vt, {"Login: anthropic", "Sign in with Claude Pro/Max"});
      h.Type("\r");
      Has(h.vt, {"Sign in: anthropic", "Open in browser:", "Code/URL:"});
      const std::string auth_link_prefix = "\x1b]8;;" + long_authorize_base;
      const std::string raw_auth_output = h.vt.RawOutput();
      const std::size_t auth_link_pos = raw_auth_output.find(auth_link_prefix);
      REQUIRE(auth_link_pos != std::string::npos);
      const std::size_t auth_link_end =
          raw_auth_output.find('\x07', auth_link_pos);
      REQUIRE(auth_link_end != std::string::npos);
      const std::string auth_target = raw_auth_output.substr(
          auth_link_pos + 5, auth_link_end - auth_link_pos - 5);
      CHECK(auth_target.starts_with(long_authorize_base));
      CHECK(auth_target.find("response_type=code") != std::string::npos);
      CHECK(auth_target.find('\n') == std::string::npos);

      // Esc cancels OAuth and returns cleanly to auth method picker.
      h.Type("\x1b[27u");
      Has(h.vt, {"Login: anthropic", "Select authentication method:"});

      // Restart OAuth, submit an invalid callback error URL, verify inline
      // error while staying in kOAuthFlow, then paste a valid code.
      h.Type("\r");
      Has(h.vt, {"Sign in: anthropic", "Code/URL:"});
      h.Type("http://localhost/callback?error=access_denied\r");
      Has(h.vt, {"Sign in: anthropic", "access_denied"});
      h.Type(
          "\x15"
          "anth-manual-code\r");
      REQUIRE(h.WaitUntil([&] {
        return h.vt.Contains("Signed in to anthropic") &&
               h.vt.Contains("ready \u00b7 1 model") &&
               h.vt.Contains("[oauth]");
      }));
      CHECK(anth_token_hits == 1);
      const auto st = h.channel->Models().Catalog().FindProvider("anthropic");
      REQUIRE(st.has_value());
      CHECK(st->ready);
      CHECK(st->has_stored_key);
      CHECK(st->auth_mode == ai::RouteAuthMode::kOAuthBearer);
      h.Type("\x1b[27u");
    }

    // 2. OpenRouter PKCE via live loopback HTTP callback to the bound port.
    {
      ScopedEnv auth_url{"PIKE_OAUTH_AUTHORIZE_URL",
                         "https://openrouter.example/auth"};
      ScopedEnv tok_url{"PIKE_OAUTH_TOKEN_URL",
                        srv.BaseUrl() + "/oauth/or-keys"};
      h.SubmitLine("/login openrouter");
      Has(h.vt, {"Login: openrouter", "Sign in with OpenRouter"});
      h.Type("\r");
      Has(h.vt, {"Sign in: openrouter", "Waiting for browser callback on "});

      // Extract the bound loopback callback URL from the rendered screen
      // (stripping any box border/newline wrapping if the terminal is narrow).
      const std::string screen = h.vt.ScreenText();
      const std::string needle = "Waiting for browser callback on ";
      const std::size_t pos = screen.find(needle);
      REQUIRE(pos != std::string::npos);
      const std::size_t url_start = pos + needle.size();
      const std::size_t url_end = screen.find("...", url_start);
      REQUIRE(url_end != std::string::npos);
      std::string raw_cb = screen.substr(url_start, url_end - url_start);
      std::string cb_base;
      for (std::size_t i = 0; i < raw_cb.size();) {
        const unsigned char c = static_cast<unsigned char>(raw_cb[i]);
        if (c <= 0x20U) {
          ++i;
          continue;
        }
        if (raw_cb.compare(i, 3, "\xe2\x94\x82") == 0) {
          i += 3;
          continue;
        }
        cb_base.push_back(raw_cb[i]);
        ++i;
      }
      const std::string cb_url = cb_base + "?code=or-cb-code-77";

      pike::HttpRequest cb_req;
      cb_req.method = "GET";
      cb_req.url = cb_url;
      bool cb_done = false;
      long cb_status = 0;
      REQUIRE(h.channel->Http()
                  .StartBuffered(std::move(cb_req), 65536U,
                                 [&](pike::Result<pike::HttpResponse> resp) {
                                   cb_done = true;
                                   if (resp) cb_status = resp->http_status;
                                 })
                  .has_value());
      REQUIRE(h.WaitUntil([&] {
        return cb_done && h.vt.Contains("Signed in to openrouter") &&
               h.vt.Contains("[api key]");
      }));
      CHECK(cb_status == 200);
      CHECK(or_key_hits == 1);
      h.Type("\x1b[27u");
    }

    // 3. GitHub Copilot Device Code: /login github-copilot jumps straight into
    //    device flow, displays URI + user code, polls past pending -> ready.
    {
      ScopedEnv dc_url{"PIKE_OAUTH_DEVICE_CODE_URL",
                       srv.BaseUrl() + "/oauth/device/code"};
      ScopedEnv tok_url{"PIKE_OAUTH_TOKEN_URL",
                        srv.BaseUrl() + "/oauth/device/token"};
      h.SubmitLine("/login github-copilot");
      REQUIRE(h.WaitUntil([&] {
        return h.vt.Contains("Sign in: github-copilot") &&
               h.vt.Contains("ABCD-1234") &&
               h.vt.Contains("https://github.example/device");
      }));
      REQUIRE(h.WaitUntil([&] {
        return h.vt.Contains("Signed in to github-copilot") &&
               h.vt.Contains("ready \u00b7 1 model") &&
               h.vt.Contains("[oauth]");
      }));
      CHECK(device_code_hits == 1);
      CHECK(device_poll_hits >= 2);
      const auto st =
          h.channel->Models().Catalog().FindProvider("github-copilot");
      REQUIRE(st.has_value());
      CHECK(st->ready);
      CHECK(st->has_stored_key);
      CHECK(st->auth_mode == ai::RouteAuthMode::kOAuthBearer);
      h.Type("\x1b[27u");

      // 4. OpenAI's device flow uses JSON device endpoints, then exchanges
      // the returned authorization code through the OAuth token endpoint.
      {
        const std::string openai_auth_prefix =
            std::string{"/"} + std::string(96, 'x');
        ScopedEnv dc_url_openai{"PIKE_OAUTH_DEVICE_CODE_URL",
                                srv.BaseUrl() + openai_auth_prefix +
                                    "/api/accounts/deviceauth/usercode"};
        ScopedEnv tok_url_openai{"PIKE_OAUTH_TOKEN_URL",
                                 srv.BaseUrl() + "/oauth/openai-token"};
        h.vt.ClearRawOutput();
        h.SubmitLine("/login openai");
        h.Type("\x1b[B\r");
        REQUIRE(h.WaitUntil([&] {
          return h.vt.Contains("Sign in: openai") &&
                 h.vt.Contains("WXYZ-9876") && h.vt.Contains("/codex/device");
        }));
        const std::string expected_device_link = "\x1b]8;;" + srv.BaseUrl() +
                                                 openai_auth_prefix +
                                                 "/codex/device\x07";
        CHECK(h.vt.RawOutput().find(expected_device_link) != std::string::npos);
        REQUIRE(h.WaitUntil([&] {
          return h.vt.Contains("Signed in to openai") &&
                 h.vt.Contains("ready \u00b7 11 models") &&
                 h.vt.Contains("[oauth]");
        }));
        CHECK(openai_device_code_hits == 1);
        CHECK(openai_device_poll_hits >= 2);
        CHECK(openai_token_hits == 1);
        CHECK(openai_models_hits == 0);
        const auto openai_st =
            h.channel->Models().Catalog().FindProvider("openai");
        REQUIRE(openai_st.has_value());
        CHECK(openai_st->ready);
        CHECK(openai_st->has_stored_key);
        CHECK(openai_st->auth_mode == ai::RouteAuthMode::kOAuthBearer);
        CHECK(openai_st->model_count == 11);
        h.Type("\x1b[27u");
      }

      // /logout lists all four stored providers.
      h.SubmitLine("/logout");
      Has(h.vt, {"Logout provider", "anthropic", "github-copilot", "openai",
                 "openrouter"});
      h.Type("\x1b[27u");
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
      // A frame window longer than the whole run: with the default 16 ms, a
      // slow host spans more windows and correctly paints more often.
      tui::TuiOptions opts;
      opts.render_frame_interval_ms = 1000;
      TuiHarness h1{{b.ChatDelta({}, {}, "stop").ChatDone().Build()},
                    std::move(opts)};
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
      ko.runtime.spec.config_dir = kcfg.Path();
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
      to.runtime.spec.config_dir = c.Path();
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
      Has(he.vt, {"edit diff.txt:1", "+1", "-1"});
      Lacks(he.vt, {"alpha beta gamma", "alpha DELTA gamma"});
      he.vt.ClearRawOutput();
      he.Type("\x0f");
      Has(he.vt, {"edit diff.txt:1", "alpha beta gamma", "alpha DELTA gamma"});
      CheckHas(he.vt.RawOutput(), "\x1b[7m");
      he.Type("\x0f");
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
    TuiHarness h{{ChatTurn("reply one"), ChatTurn("reply two"),
                  ChatTurn("alpha reply"), ChatTurn("beta reply"),
                  ChatTurn("stats reply"), ChatTurn("path reply")},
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
    // L2 Q59 retires the HTML viewer.
    const std::string exp = h.workspace.Path() + "/exported.html";
    h.SubmitLine("/export " + exp + " ignored-trailing-token");
    std::error_code ec;
    REQUIRE(
        h.WaitUntil([&] { return std::filesystem::is_regular_file(exp, ec); }));
    CHECK_FALSE(ReadFile(exp).starts_with("<!DOCTYPE html>"));
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("exported jsonl: "); }));

    const std::string quoted_jsonl =
        h.workspace.Path() + "/quoted export.jsonl";
    h.SubmitLine("/export \"" + quoted_jsonl + "\"");
    REQUIRE(h.WaitUntil(
        [&] { return std::filesystem::is_regular_file(quoted_jsonl, ec); }));
    const std::string exported = ReadFile(quoted_jsonl);
    CHECK(exported.find("\"type\":\"session\"") != std::string::npos);
    CHECK(ReadFile(exp) == exported);

    const auto session = h.channel->Snapshot();
    h.SubmitLine("/export");
    const std::string prefix = h.workspace.Path() + "/pike-session-";
    const std::string output = prefix + session.session_id + ".jsonl";
    REQUIRE(h.channel->Snapshot().last_export_path == output);
    CHECK(ReadFile(output) == exported);
    const auto stem = std::filesystem::path{session.session_locator}.stem();
    CHECK_FALSE(std::filesystem::exists(prefix + stem.string() + ".html", ec));
    h.SubmitLine("/import");
    CHECK(h.vt.Contains("usage: /import"));
    h.SubmitLine("/reload");
    CHECK(h.vt.Contains("reloaded resources"));
    // Unmatched `/...` (including absolute paths) is sent as an ordinary
    // prompt rather than rejected as an unknown slash command.
    h.SubmitAndWait("/home/lansy/.ServiceHub/ ", "path reply");
    const auto path_reqs = h.channel->Models().Inference().RecordedRequests();
    REQUIRE_FALSE(path_reqs.empty());
    CHECK(path_reqs.back().messages.back().content.find(
              "/home/lansy/.ServiceHub/") != std::string::npos);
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

TEST_CASE(
    "TuiSession: settings cleanup, Ctrl+T persistence, Esc dequeue, !bash, "
    "clipboard") {
  SUBCASE("/settings says when the project config overrides a saved value") {
    TuiHarness h{{}, ModeOpts("fullscreen"), 140, 30};
    h.SubmitLine("/settings");
    h.Type("Auto retry\r");
    CHECK(h.vt.Contains("auto_retry=false"));
    CHECK_FALSE(h.vt.Contains("this project's config"));

    WriteFileWithParents(h.workspace.Path() + "/.pike/config.json",
                         R"({"retry":{"enabled":false}})");
    h.Type("\x1b[27u\x1b[27u");
    h.SubmitLine("/reload");
    REQUIRE(h.WaitUntil([&] {
      return !h.channel->Snapshot().resources.settings.retry.enabled;
    }));
    h.SubmitLine("/settings");
    h.Type("Auto retry\r");
    CHECK(h.channel->Snapshot().auto_retry_enabled);
    CHECK(StatusNames(h.vt, "auto_retry=true", {"project", "false"}));
  }
  SUBCASE("saving a default model says when the project config overrides it") {
    ScopedEnv models{"PIKE_MOCK_MODELS",
                     R"([{"id":"alpha","provider":"mock"},
                         {"id":"beta","provider":"mock"}])"};
    TuiHarness h{{}, ModeOpts("fullscreen"), 140, 30};
    WriteFileWithParents(h.workspace.Path() + "/.pike/config.json",
                         R"({"default_model":"alpha"})");
    h.SubmitLine("/reload");
    REQUIRE(h.WaitUntil([&] {
      return h.channel->Snapshot().resources.settings.default_model == "alpha";
    }));
    h.SubmitLine("/model");
    h.Type("beta\x13");
    CHECK(h.channel->Snapshot().model == "beta");
    CHECK(StatusNames(h.vt, "model=beta", {"project", "alpha"}));
  }
  SUBCASE(
      "/settings omits removed keys and Ctrl+T persists hide_thinking_block") {
    TuiHarness h{{StreamBuilder{}
                      .ChatDelta("visible answer", "secret reasoning trace")
                      .ChatDelta({}, {}, "stop")
                      .ChatDone()
                      .Build()},
                 ModeOpts("fullscreen"),
                 110,
                 30};

    h.SubmitLine("/settings");
    REQUIRE(h.vt.Contains("Settings"));
    h.Type("Mermaid");
    CHECK_FALSE(h.vt.Contains("Mermaid diagrams"));
    h.Type(
        "\x15"
        "HTTP idle");
    CHECK_FALSE(h.vt.Contains("Maximum idle gap"));
    h.Type(
        "\x15"
        "Cache miss");
    CHECK_FALSE(h.vt.Contains("Cache miss notices"));
    // First Escape clears the search filter; second closes /settings.
    h.Type("\x1b[27u\x1b[27u");
    CHECK_FALSE(h.vt.Contains("Settings"));

    h.SubmitAndWait("explain", "visible answer");
    // Thinking blocks are collapsed by default.
    CHECK(h.vt.Contains("Thinking"));
    CHECK_FALSE(h.vt.Contains("secret reasoning trace"));

    // Ctrl+T shows thinking blocks and persists tui.hide_thinking_block=false.
    h.Type("\x14");
    CHECK(h.vt.Contains("thinking blocks shown"));
    CHECK(h.vt.Contains("secret reasoning trace"));
    CHECK_FALSE(pike::config::LoadSettings(h.workspace.Path(),
                                           h.config_dir.Path(), false)
                    .merged.tui.hide_thinking_block);

    auto reopened = h.ReopenPersisted(110, 30);
    CHECK(reopened->vt.Contains("visible answer"));
    CHECK(reopened->vt.Contains("secret reasoning trace"));

    // Toggling back persists tui.hide_thinking_block=true.
    reopened->session->SendInputBytes("\x14");
    CHECK(reopened->vt.Contains("thinking blocks hidden"));
    CHECK_FALSE(reopened->vt.Contains("secret reasoning trace"));
    CHECK(pike::config::LoadSettings(h.workspace.Path(), h.config_dir.Path(),
                                     false)
              .merged.tui.hide_thinking_block);
  }

  SUBCASE(
      "Escape interrupts active run and restores queued steering and "
      "follow-up messages") {
    TuiHarness h{
        {BashTurn("slow", R"({"command":"sleep 10"})"), ChatTurn("never")},
        ModeOpts("fullscreen"),
        100,
        28};
    h.SubmitLine("start slow tool");
    REQUIRE(h.WaitUntil([&] {
      return h.channel->Snapshot().status ==
                 pike::session::SessionStatus::kRunning &&
             h.vt.Contains("sleep 10");
    }));

    // Queue a steering prompt (Enter) and a follow-up prompt (Alt+Enter),
    // plus leave an unsubmitted draft in the editor.
    h.SubmitLine("steer first");
    REQUIRE(h.WaitUntil(
        [&] { return h.channel->Snapshot().queued_prompts.size() == 1U; }));
    h.Type("follow second\x1b\r");
    REQUIRE(h.WaitUntil(
        [&] { return h.channel->Snapshot().queued_prompts.size() == 2U; }));
    h.Type("draft third");

    h.Type("\x1b[27u");
    REQUIRE(h.WaitUntil([&] {
      const auto snap = h.channel->Snapshot();
      return snap.queued_prompts.empty() && snap.turn_settled();
    }));
    Has(h.vt, {"steer first", "follow second", "draft third"});
    CHECK_FALSE(h.vt.Contains("Steering: steer first"));
    CHECK_FALSE(h.vt.Contains("Follow-up: follow second"));
  }

  SUBCASE(
      "leading whitespace enters !/!! bash mode and records commands in "
      "history") {
    TuiHarness h{{}, ModeOpts("fullscreen"), 100, 28};

    // Leading whitespace before '!' enters bash mode, so Escape clears it.
    h.Type(" !echo cancelled");
    CHECK(h.vt.Contains(" !echo cancelled"));
    h.Type("\x1b[27u");
    CHECK_FALSE(h.vt.Contains("echo cancelled"));

    // Leading whitespace before '!' and '!!' executes shell commands and
    // records both into prompt history for Up-arrow recall.
    const std::size_t before_one = h.channel->Snapshot().records.size();
    h.SubmitLine(" !printf 'WS_%s\\n' ONE");
    REQUIRE(h.WaitUntil([&] {
      return h.vt.Contains("WS_ONE") &&
             h.channel->Snapshot().records.size() > before_one;
    }));
    const std::size_t before_two = h.channel->Snapshot().records.size();
    h.SubmitLine("  !!printf 'WS_%s\\n' TWO");
    REQUIRE(h.WaitUntil([&] {
      return h.vt.Contains("WS_TWO") &&
             h.channel->Snapshot().records.size() > before_two;
    }));

    h.Type("\x1b[A");
    CHECK(h.vt.Contains("!!printf 'WS_%s\\n' TWO"));
    h.Type("\x1b[A");
    CHECK(h.vt.Contains("!printf 'WS_%s\\n' ONE"));
  }

  SUBCASE(
      "native clipboard write handles >100KB payloads, async completion, and "
      "OSC 52 fallback") {
    struct NativeClipTerminal final : pike::tui::TerminalPort {
      VirtualTerminal vt;
      std::function<void(std::string, std::function<void(pike::Status)>)>
          write_handler{};
      std::vector<std::string> native_writes{};

      NativeClipTerminal(int cols, int rows) : vt(cols, rows) {}

      void WriteOutput(std::string_view b) override { vt.WriteOutput(b); }
      std::optional<pike::tui::TerminalSize> QuerySize() const override {
        return vt.QuerySize();
      }
      void ReadClipboardAsync(
          std::function<void(pike::tui::ClipboardPaste)> cb) override {
        vt.ReadClipboardAsync(std::move(cb));
      }
      void WriteClipboardAsync(
          std::string text,
          std::function<void(pike::Status)> callback) override {
        native_writes.push_back(text);
        if (write_handler) {
          write_handler(std::move(text), std::move(callback));
          return;
        }
        vt.WriteClipboardAsync(std::move(text), std::move(callback));
      }
      Result<std::string> EditExternally(std::string_view cmd,
                                         std::string_view init) override {
        return vt.EditExternally(cmd, init);
      }
      void SetKeepAwake(bool a) override { vt.SetKeepAwake(a); }
      void Notify(std::string_view m) override { vt.Notify(m); }
      void SuspendProcess() override { vt.SuspendProcess(); }
      void RequestExit(int c) override { vt.RequestExit(c); }
    };

    const std::string big_text(110000, 'Z');

    // 1. Native clipboard succeeds for >100KB even with PIKE_CLIPBOARD_OSC52=0.
    {
      ScopedEnv e52{"PIKE_CLIPBOARD_OSC52", "0"};
      ScopedEnv essh{"SSH_CONNECTION", std::nullopt};
      TuiHarness h{{ChatTurn(big_text)}, ModeOpts("fullscreen"), 100, 24};
      h.session->Stop();
      h.session.reset();

      NativeClipTerminal nvt{100, 24};
      nvt.write_handler = [](std::string,
                             std::function<void(pike::Status)> cb) {
        cb(pike::Ok());
      };
      pike::tui::TuiSession sess{*h.channel, nvt, ModeOpts("fullscreen"), 100,
                                 24};
      sess.Start();
      sess.SendInputBytes("show big\r");
      REQUIRE(h.WaitUntil([&] {
        return h.channel->Snapshot().turn_settled() && nvt.vt.Contains("ZZZZ");
      }));
      sess.SendInputBytes("/copy\r");
      REQUIRE(nvt.native_writes.size() == 1U);
      CHECK(nvt.native_writes[0] == big_text);
      CHECK(nvt.vt.CountOscPrefix("52;c;") == 0U);
      CHECK(nvt.vt.Contains("copied last assistant message (110000 bytes)"));
      sess.Stop();
    }

    // 2. Async native clipboard completion renders status on EventLoop tick,
    // and remote SSH sessions also emit best-effort OSC 52 for small copies.
    {
      ScopedEnv e52{"PIKE_CLIPBOARD_OSC52", "1"};
      ScopedEnv essh{"SSH_CONNECTION", "10.0.0.1 54321 10.0.0.2 22"};
      TuiHarness h{
          {ChatTurn("async clip payload")}, ModeOpts("fullscreen"), 100, 24};
      h.session->Stop();
      h.session.reset();

      NativeClipTerminal nvt{100, 24};
      nvt.write_handler = [&loop = h.channel->Loop()](
                              std::string,
                              std::function<void(pike::Status)> cb) {
        (void)loop.ScheduleTimerAfter(
            pike::EventLoop::Milliseconds{5},
            [cb = std::move(cb)]() mutable { cb(pike::Ok()); });
      };
      pike::tui::TuiSession sess{*h.channel, nvt, ModeOpts("fullscreen"), 100,
                                 24};
      sess.Start();
      sess.SendInputBytes("say clip\r");
      REQUIRE(h.WaitUntil([&] {
        return h.channel->Snapshot().turn_settled() &&
               nvt.vt.Contains("async clip payload");
      }));
      sess.SendInputBytes("/copy\r");
      REQUIRE(h.WaitUntil([&] {
        return nvt.vt.Contains("copied last assistant message (18 bytes)");
      }));
      REQUIRE(nvt.native_writes.size() == 1U);
      CHECK(nvt.native_writes[0] == "async clip payload");
      CHECK(nvt.vt.HasOsc("52;c;YXN5bmMgY2xpcCBwYXlsb2Fk"));
      sess.Stop();
    }

    // 3. Native clipboard failure falls back to OSC 52, and surfaces size limit
    // error when >100KB also exceeds OSC 52.
    {
      ScopedEnv e52{"PIKE_CLIPBOARD_OSC52", "1"};
      TuiHarness h{{ChatTurn("fallback text"), ChatTurn(big_text)},
                   ModeOpts("fullscreen"),
                   100,
                   24};
      h.session->Stop();
      h.session.reset();

      NativeClipTerminal nvt{100, 24};
      nvt.write_handler = [](std::string,
                             std::function<void(pike::Status)> cb) {
        cb(pike::Fail(pike::ErrorCode::kNotFound, "wl-copy unavailable"));
      };
      pike::tui::TuiSession sess{*h.channel, nvt, ModeOpts("fullscreen"), 100,
                                 24};
      sess.Start();
      sess.SendInputBytes("turn 1\r");
      REQUIRE(h.WaitUntil([&] {
        return h.channel->Snapshot().turn_settled() &&
               nvt.vt.Contains("fallback text");
      }));
      sess.SendInputBytes("/copy\r");
      CHECK(nvt.vt.HasOsc("52;c;ZmFsbGJhY2sgdGV4dA=="));
      CHECK(nvt.vt.Contains("copied last assistant message (13 bytes)"));

      sess.SendInputBytes("turn 2\r");
      REQUIRE(h.WaitUntil([&] {
        return h.channel->Snapshot().prompt_runs == 2U &&
               h.channel->Snapshot().turn_settled();
      }));
      const auto osc_before = nvt.vt.CountOscPrefix("52;c;");
      sess.SendInputBytes("/copy\r");
      CHECK(nvt.vt.CountOscPrefix("52;c;") == osc_before);
      CHECK(nvt.vt.Contains("OSC 52 size limit"));
      sess.Stop();
    }
  }
}

TEST_CASE(
    "TuiSession: async @ completion, CLI @file startup, DEC 2031, CSI 16t, and "
    "theme hot-reload") {
  auto make_png_bytes = [](std::uint32_t w, std::uint32_t h) {
    std::string bytes;
    bytes.reserve(33);
    const char sig[] = "\x89PNG\r\n\x1a\n";
    bytes.append(sig, 8);
    // IHDR chunk length = 13
    bytes.push_back(0);
    bytes.push_back(0);
    bytes.push_back(0);
    bytes.push_back(13);
    bytes.append("IHDR", 4);
    auto push_be32 = [&](std::uint32_t v) {
      bytes.push_back(static_cast<char>((v >> 24U) & 0xFFU));
      bytes.push_back(static_cast<char>((v >> 16U) & 0xFFU));
      bytes.push_back(static_cast<char>((v >> 8U) & 0xFFU));
      bytes.push_back(static_cast<char>(v & 0xFFU));
    };
    push_be32(w);
    push_be32(h);
    // Bit depth, color type, compression, filter, interlace + 4-byte CRC
    bytes.append("\x08\x02\x00\x00\x00\x00\x00\x00\x00", 9);
    return bytes;
  };

  SUBCASE("async gitignore-aware @ completion preserves '@' prefix on insert") {
    TuiHarness h;
    const std::string ws = h.workspace.Path();
    CreateDirectories(ws + "/.git");
    WriteFileWithParents(ws + "/.gitignore", "secret.log\nignored_dir/\n");
    WriteFileWithParents(ws + "/readme.md", "hello");
    WriteFileWithParents(ws + "/secret.log", "secret");
    WriteFileWithParents(ws + "/ignored_dir/hidden.txt", "hidden");
    WriteFileWithParents(ws + "/!bang.txt", "bang");

    // Trigger async OffloadPool scan via `@re`, then accept with Tab.
    h.Type("@re");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("readme.md"); }));
    CHECK_FALSE(h.vt.Contains("secret.log"));
    h.Type("\t");
    // '@' trigger prefix must be preserved on insertion.
    CHECK(h.vt.Contains("@readme.md"));

    // Clear editor and verify gitignored files never appear.
    h.Type("\x15@sec");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("@sec"); }));
    CHECK_FALSE(h.vt.Contains("secret.log"));

    // Leading '!' filename from '@' completion stays inert behind '@'.
    h.Type("\x15@!ba");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("!bang.txt"); }));
    h.Type("\t");
    CHECK(h.vt.Contains("@!bang.txt"));
  }

  SUBCASE("CLI @file expansion and multi-message auto-submit on TUI launch") {
    TempDir files;
    const std::string txt_path = files.Path() + "/snippet.txt";
    const std::string img_path = files.Path() + "/diagram.png";
    WriteFile(txt_path, "const answer = 42;\n");
    WriteFile(img_path, make_png_bytes(180, 180));

    const std::vector<std::string> pos = {"@" + txt_path, "@" + img_path,
                                          "explain this", "now summarize"};
    const auto built = pike::cli::BuildPrintInput(pos, {});
    REQUIRE(built.has_value());
    REQUIRE(built->prompts.size() == 2U);
    REQUIRE(built->initial_attachments.size() == 1U);

    TuiOptions opts = ModeOpts("fullscreen");
    opts.initial_messages = built->prompts;
    opts.initial_attachments = built->initial_attachments;

    TuiHarness h{
        {ChatTurn("first reply"), ChatTurn("second reply")}, opts, 100, 28};
    REQUIRE(h.WaitUntil([&] {
      return h.channel->Snapshot().prompt_runs == 2U &&
             h.channel->Snapshot().turn_settled() &&
             h.vt.Contains("second reply");
    }));
    CHECK(h.vt.Contains("first reply"));

    const auto reqs = h.channel->Models().Inference().RecordedRequests();
    REQUIRE(reqs.size() == 2U);
    // First turn carries expanded `<file>` text + attached PNG image.
    bool saw_text = false, saw_image = false;
    for (const auto& msg : reqs[0].messages) {
      if (msg.role != ai::MessageRole::kUser) continue;
      auto check_text = [&](std::string_view text) {
        if (text.find("<file name=\"" + txt_path + "\">") !=
                std::string_view::npos &&
            text.find("const answer = 42;") != std::string_view::npos &&
            text.find("explain this") != std::string_view::npos) {
          saw_text = true;
        }
      };
      check_text(msg.content);
      for (const auto& blk : msg.content_blocks) {
        if (const auto* t = std::get_if<ai::TextBlock>(&blk)) {
          check_text(t->text);
        } else if (const auto* img = std::get_if<ai::ImageBlock>(&blk)) {
          if (img->mime_type == "image/png" && !img->data.empty()) {
            saw_image = true;
          }
        }
      }
    }
    CHECK(saw_text);
    CHECK(saw_image);

    // Second turn carries the follow-up CLI message.
    bool saw_second = false;
    for (const auto& msg : reqs[1].messages) {
      if (msg.role != ai::MessageRole::kUser) continue;
      if (msg.content.find("now summarize") != std::string::npos) {
        saw_second = true;
      }
      for (const auto& blk : msg.content_blocks) {
        if (const auto* t = std::get_if<ai::TextBlock>(&blk);
            t && t->text.find("now summarize") != std::string::npos) {
          saw_second = true;
        }
      }
    }
    CHECK(saw_second);
  }

  SUBCASE("DEC 2031 live dark/light switching and CSI 16t cell pixel size") {
    ScopedEnv env_tc{"PIKE_TRUE_COLOR", "1"};
    ScopedEnv env_img{"PIKE_IMAGE_PROTOCOL", "kitty"};

    // Dark theme accent (#A798D7 = 167;152;215) vs Light theme accent
    // (#7459B4 = 116;89;180), rendered on the startup header (`pike v...`).
    constexpr std::string_view kDarkAccent = "\x1b[38;2;167;152;215m";
    constexpr std::string_view kLightAccent = "\x1b[38;2;116;89;180m";

    const std::string png = make_png_bytes(180, 180);
    const std::string png_b64 =
        pike::Base64Encode(std::span<const std::uint8_t>{
            reinterpret_cast<const std::uint8_t*>(png.data()), png.size()});

    TuiOptions opts = ModeOpts("fullscreen");
    opts.use_theme = "light/dark";
    opts.initial_messages = {"show picture"};
    opts.initial_attachments = {pike::AttachmentInput{
        .data = png_b64, .mime_type = "image/png", .filename = "pic.png"}};

    TuiHarness h{{ChatTurn("nice pic")}, opts, 100, 30};
    // Startup emits DEC 2031 subscription and CSI 16t cell-size query.
    CheckContainsAll(h.vt.RawOutput(), {"\x1b[?2031h", "\x1b[16t"});
    REQUIRE(h.WaitUntil([&] {
      return h.channel->Snapshot().turn_settled() && h.vt.Contains("nice pic");
    }));

    // Default 9x18 cell size renders 180x180 PNG as 20x10 cells in Kitty.
    CheckHas(h.vt.RawOutput(), "c=20,r=10");

    // Feed CSI 6;30;15t (height=30px, width=15px) -> 180x180 renders as 12x6.
    h.vt.ClearRawOutput();
    h.Type("\x1b[6;30;15t");
    CheckHas(h.vt.RawOutput(), "c=12,r=6");

    // Zero cell-size reply is silently consumed without leaking into editor.
    h.vt.ClearRawOutput();
    h.Type("\x1b[6;0;0t");
    CHECK_FALSE(h.vt.Contains("6;0;0t"));

    // Populate initial dark OSC 11 background.
    h.vt.ClearRawOutput();
    h.Type("\x1b]11;rgb:1010/1010/1010\x07");
    CheckHas(h.vt.RawOutput(), kDarkAccent);

    // Live CSI ? 997;2n (light) must switch theme AND re-query OSC 10/11
    // even though OSC 11 was already populated.
    h.vt.ClearRawOutput();
    h.Type("\x1b[?997;2n");
    CheckContainsAll(h.vt.RawOutput(),
                     {kLightAccent, "\x1b]10;?\x07\x1b]11;?\x07"});

    // Populate light OSC 11, then switch back to dark via CSI ? 997;1n.
    h.Type("\x1b]11;rgb:f5f5/f5f5/f5f5\x07");
    h.vt.ClearRawOutput();
    h.Type("\x1b[?997;1n");
    CheckContainsAll(h.vt.RawOutput(),
                     {kDarkAccent, "\x1b]10;?\x07\x1b]11;?\x07"});

    // Teardown unsubscribes DEC 2031.
    h.vt.ClearRawOutput();
    h.session->Stop();
    CheckHas(h.vt.RawOutput(), "\x1b[?2031l");
  }

  SUBCASE("custom theme JSON hot-reloads via inotify on disk modification") {
    ScopedEnv env_tc{"PIKE_TRUE_COLOR", "1"};
    TempDir ws_dir;
    const std::string theme_path =
        ws_dir.Path() + "/.pike/themes/live-custom.json";
    WriteFileWithParents(
        theme_path,
        R"({"name":"live-custom","appearance":"dark","colors":{"thinking_off":"#112233"}})");

    TuiOptions opts = ModeOpts("fullscreen");
    opts.use_theme = "live-custom";
    opts.runtime.spec.cwd = ws_dir.Path();

    TuiHarness h{{}, opts, 90, 24};
    // Initial custom theme color #112233 -> RGB 17;34;51.
    CheckHas(h.vt.RawOutput(), "\x1b[38;2;17;34;51m");

    // In-place modification triggers automatic reload + redraw.
    h.vt.ClearRawOutput();
    WriteFile(
        theme_path,
        R"({"name":"live-custom","appearance":"dark","colors":{"thinking_off":"#445566"}})");
    REQUIRE(h.WaitUntil(
        [&] {
          return h.vt.RawOutput().find("\x1b[38;2;68;85;102m") !=
                 std::string::npos;
        },
        2s));

    // Atomic rename over the theme file also triggers hot-reload.
    h.vt.ClearRawOutput();
    const std::string tmp_path = theme_path + ".tmp";
    WriteFile(
        tmp_path,
        R"({"name":"live-custom","appearance":"dark","colors":{"thinking_off":"#778899"}})");
    REQUIRE(::rename(tmp_path.c_str(), theme_path.c_str()) == 0);
    REQUIRE(h.WaitUntil(
        [&] {
          return h.vt.RawOutput().find("\x1b[38;2;119;136;153m") !=
                 std::string::npos;
        },
        2s));
  }
}

TEST_CASE(
    "TuiSession: syntax highlight, live edit diff, bash timer, tree, missing "
    "cwd") {
  SUBCASE("multi-language markdown fence and read/write syntax highlighting") {
    ScopedEnv env_tc{"PIKE_TRUE_COLOR", "1"};
    constexpr std::string_view kSynComment = "\x1b[38;2;157;165;169m";
    constexpr std::string_view kSynKeyword = "\x1b[38;2;105;173;208m";
    constexpr std::string_view kSynString = "\x1b[38;2;222;141;90m";
    constexpr std::string_view kSynNumber = "\x1b[38;2;104;183;141m";
    constexpr std::string_view kSynType = "\x1b[38;2;167;152;215m";

    const std::string md_reply =
        "```cpp\n"
        "/* start comment\n"
        "   middle_comment_line\n"
        "   end comment */\n"
        "constexpr uint64_t val = (0x2A);\n"
        "```";
    const std::array<ScriptedToolCall, 1> write_call{{
        {.id = "w1",
         .name = "write",
         .arguments =
             R"({"path":"demo.py","content":"def greet(name: str) -> str:\n    return \"hello\"\n"})"},
    }};
    const std::array<ScriptedToolCall, 1> read_call{{
        {.id = "r1", .name = "read", .arguments = R"({"path":"demo.py"})"},
    }};

    TuiOptions opts = ModeOpts("fullscreen");
    opts.use_theme = "dark";
    TuiHarness h{
        {ChatTurn(md_reply), ChatTurn("", write_call, "tool_calls"),
         ChatTurn("", read_call, "tool_calls"), ChatTurn("all highlighted")},
        opts,
        100,
        32};

    h.vt.ClearRawOutput();
    h.SubmitAndWait("show cpp", "0x2A");
    const std::string md_raw = h.vt.RawOutput();
    CheckContainsAll(
        md_raw,
        {std::string{kSynComment} + "   middle_comment_line",
         std::string{kSynKeyword} + "constexpr",
         std::string{kSynType} + "uint64_t", std::string{kSynNumber} + "0x2A"});

    h.SubmitAndWait("write and read py", "all highlighted");
    Has(h.vt, {"write demo.py", "read demo.py"});
    CHECK_FALSE(h.vt.Contains("def greet"));
    h.vt.ClearRawOutput();
    h.Type("\x0f");
    const std::string tool_raw = h.vt.RawOutput();
    Has(h.vt, {"write demo.py", "read demo.py", "def greet"});
    CheckContainsAll(tool_raw, {std::string{kSynKeyword} + "def",
                                std::string{kSynString} + "\"hello\""});
  }

  SUBCASE("live pre-execution diff preview for streaming edit tool call") {
    ScopedEnv env_tc{"PIKE_TRUE_COLOR", "1"};
    constexpr std::string_view kDiffRemoved = "\x1b[38;2;234;127;129m";
    constexpr std::string_view kDiffAdded = "\x1b[38;2;104;183;141m";

    TuiHarness h{TuiHarness::LiveTag{},
                 R"({"tui":{"theme":"dark"},"providers":{}})", 100, 30};
    const std::string target_file = h.workspace.Path() + "/sample.cpp";
    WriteFile(target_file, "int alpha = 1;\nint beta = 2;\nint gamma = 3;\n");

    std::size_t chat_calls = 0;
    testing::LoopbackHttpServer srv{
        h.channel->Loop(),
        [&](std::string_view req) -> testing::HttpResponseScript {
          if (req.starts_with("GET /v1/models")) {
            return JsonResponse(
                R"({"data":[{"id":"stream-edit-model","context_length":64000}]})");
          }
          if (req.starts_with("POST /v1/chat/completions")) {
            ++chat_calls;
            if (chat_calls == 1U) {
              // Chunk 1 delivers a partial JSON `edit` call with path + old/new
              // text, then pauses 450ms before completing the JSON arguments.
              const std::string c1 = Frame(
                  R"({"choices":[{"index":0,"delta":{"role":"assistant","tool_calls":[{"index":0,"id":"tc_edit_1","type":"function","function":{"name":"edit","arguments":"{\"path\":\"sample.cpp\",\"edits\":[{\"old_text\":\"int beta = 2;\",\"new_text\":\"int beta = 99;"}}]}}]})");
              const std::string c2 =
                  Frame(
                      R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"\"}]}"}}]}}]})") +
                  Frame(
                      R"({"choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}]})") +
                  Frame("[DONE]");
              return SseResponse({c1, c2}, {0, 450});
            }
            return SseResponse({ChatTurn("edit applied")});
          }
          return {.status = 404, .status_text = "Not Found", .chunks = {"{}"}};
        }};
    REQUIRE(srv.ok());
    h.AddNoAuthProvider("localedit", srv.BaseUrl() + "/v1");
    h.RefreshCatalog();
    REQUIRE(h.channel->SwitchModel("localedit/stream-edit-model").has_value());

    h.vt.ClearRawOutput();
    h.SubmitLine("update beta");
    // While chunk 2 is delayed, the pending edit card must show a live colored
    // pre-execution diff preview with line numbers from sample.cpp!
    REQUIRE(h.WaitUntil(
        [&] {
          return !h.channel->Snapshot().turn_settled() &&
                 h.vt.Contains("edit sample.cpp:2") &&
                 h.vt.Contains("-2 int beta = 2;") &&
                 h.vt.Contains("+2 int beta = 99;");
        },
        3s));
    CheckContainsAll(h.vt.RawOutput(), {kDiffRemoved, kDiffAdded});

    h.WaitSettled("edit applied");
    CheckHas(ReadFileOrEmpty(target_file), "int beta = 99;");
  }

  SUBCASE("live elapsed timer on running bash tool card") {
    TuiHarness h{{BashTurn("b_timer",
                           R"({"command":"sleep 0.35 && echo bash-timer-ok"})"),
                  ChatTurn("bash timer done")},
                 ModeOpts("fullscreen"),
                 100,
                 28};
    h.SubmitLine("run slow bash");
    bool saw_live_timer = false;
    REQUIRE(h.WaitUntil(
        [&] {
          if (h.channel->Snapshot().turn_settled()) return saw_live_timer;
          const std::string screen = h.vt.ScreenText();
          if (screen.find("sleep 0.35") != std::string::npos &&
              (screen.find("(0.1s)") != std::string::npos ||
               screen.find("(0.2s)") != std::string::npos ||
               screen.find("(0.3s)") != std::string::npos ||
               screen.find("(0.4s)") != std::string::npos)) {
            saw_live_timer = true;
            return true;
          }
          return false;
        },
        3s));
    CHECK(saw_live_timer);
    h.WaitSettled("bash timer done");
    Has(h.vt, {"bash-timer-ok", "bash timer done"});
  }

  SUBCASE("/tree fold glyphs, horizontal panning, and summarizing indicator") {
    // Part A: Fold glyphs (⊟ / ⊞) + horizontal panning with `…` on deep tree.
    {
      std::vector<std::string> turns;
      for (int i = 0; i < 20; ++i) {
        turns.push_back(ChatTurn("reply-" + std::to_string(i)));
      }
      TuiHarness h{turns, ModeOpts("fullscreen"), 48, 22};
      h.SubmitAndWait("root-prompt", "reply-0");
      std::string branch_parent = h.channel->Snapshot().active_cursor;

      // Build 8 nested branch levels so the deepest leaf indentation exceeds
      // the 48-col modal viewport width and triggers horizontal panning.
      for (int lvl = 0; lvl < 8; ++lvl) {
        h.SubmitAndWait("side-" + std::to_string(lvl),
                        "reply-" + std::to_string(1 + lvl * 2));
        REQUIRE(
            h.channel->Submit(session::SwitchBranch{.record_id = branch_parent})
                .has_value());
        const std::string deep_prompt =
            lvl == 7 ? "DEEP_LEAF_MARKER" : ("deep-" + std::to_string(lvl));
        h.SubmitAndWait(deep_prompt, "reply-" + std::to_string(2 + lvl * 2));
        branch_parent = h.channel->Snapshot().active_cursor;
      }

      h.SubmitLine("/tree");
      REQUIRE(h.vt.Contains("Session tree"));
      // Selected deepest leaf triggers horizontal panning (`…`) while keeping
      // the leaf text readable.
      Has(h.vt, {"…", "reply-16"});

      // Navigate all the way to the top of the tree (index 0: `root-prompt`,
      // where horizontal scroll is 0) and step onto the first branch node.
      for (int k = 0; k < 40; ++k) h.Type("\x1b[A");
      // Index 0 = root-prompt, index 1 = reply-0, index 2 = deep-0 (`├⊟ `).
      h.Type("\x1b[B\x1b[B");
      CHECK(h.vt.Contains("⊟"));

      // Fold the selected branch (`Ctrl+Left` = \x1b[1;5D) -> shows ⊞ and [+N].
      h.Type("\x1b[1;5D");
      Has(h.vt, {"⊞", "[+"});

      // Unfold (`Ctrl+Right` = \x1b[1;5C) -> restores ⊟.
      h.Type("\x1b[1;5C");
      CHECK(h.vt.Contains("⊟"));
      h.Type("\x1b");
    }

    // Part B: "Summarizing branch..." spinner status indicator in top border.
    {
      TuiHarness h{TuiHarness::LiveTag{}, R"({"providers":{}})", 100, 28};
      std::size_t req_count = 0;
      testing::LoopbackHttpServer srv{
          h.channel->Loop(),
          [&](std::string_view req) -> testing::HttpResponseScript {
            if (req.starts_with("GET /v1/models")) {
              return JsonResponse(
                  R"({"data":[{"id":"sum-model","context_length":64000}]})");
            }
            if (req.starts_with("POST /v1/chat/completions")) {
              ++req_count;
              if (req_count <= 2U) {
                return SseResponse(
                    {ChatTurn("turn-" + std::to_string(req_count))});
              }
              // Delay the branch summary response so TUI displays the spinner.
              return SseResponse({ChatTurn("Summary of abandoned branch.")},
                                 {350});
            }
            return {
                .status = 404, .status_text = "Not Found", .chunks = {"{}"}};
          }};
      REQUIRE(srv.ok());
      h.AddNoAuthProvider("localsum", srv.BaseUrl() + "/v1");
      h.RefreshCatalog();
      REQUIRE(h.channel->SwitchModel("localsum/sum-model").has_value());

      h.SubmitAndWait("first turn", "turn-1");
      h.SubmitAndWait("second turn", "turn-2");
      const std::string pre_cursor = h.channel->Snapshot().active_cursor;

      h.SubmitLine("/tree");
      REQUIRE(h.vt.Contains("Session tree"));
      // Move up from `turn-2` to `turn-1` (or `first turn`), press Enter ->
      // "Summarize abandoned branch?", Down -> "Summarize branch", Enter.
      h.Type("\x1b[A\x1b[A\r");
      REQUIRE(h.vt.Contains("Summarize abandoned branch?"));
      h.Type("\x1b[B\r");

      REQUIRE(h.WaitUntil(
          [&] { return h.vt.Contains("Summarizing branch..."); }, 2s));
      REQUIRE(h.WaitUntil(
          [&] {
            return !h.vt.Contains("Summarizing branch...") &&
                   h.channel->Snapshot().active_cursor != pre_cursor;
          },
          4s));
      CHECK(h.vt.Contains("[branch]"));
    }
  }

  SUBCASE("missing session cwd interactive recovery: cancel, continue, fork") {
    TempDir shared_sessions{};
    TempDir old_ws{};
    const std::string old_ws_path = old_ws.Path();
    std::string old_session_id;
    std::string old_session_path;

    // 1. Create a persisted session rooted in `old_ws`, then delete `old_ws`.
    {
      TuiOptions opts = ModeOpts("fullscreen");
      opts.runtime.spec.cwd = old_ws_path;
      opts.runtime.spec.session_dir = shared_sessions.Path();
      opts.runtime.spec.model = "old-model";
      TuiHarness old_h{{ChatTurn("reply from deleted dir")}, opts, 90, 24};
      old_h.SubmitAndWait("remembered from deleted dir",
                          "reply from deleted dir");
      old_session_id = old_h.channel->Snapshot().session_id;
      old_session_path = old_h.channel->Snapshot().session_locator;
      REQUIRE(!old_session_id.empty());
      REQUIRE(!old_session_path.empty());
    }
    std::error_code rm_ec;
    std::filesystem::remove_all(old_ws_path, rm_ec);
    REQUIRE_FALSE(std::filesystem::is_directory(old_ws_path, rm_ec));

    // `pike --resume --model X`: the picked session keeps the launch model,
    // even through the missing-directory prompt.
    {
      TuiOptions pick = ModeOpts("fullscreen");
      pick.runtime.spec.session_dir = shared_sessions.Path();
      pick.runtime.spec.model = "launch-model";
      pick.open_resume_picker = true;
      TuiHarness h{{ChatTurn("reply")}, pick, 100, 28};
      h.Type("\x1b");
      h.SubmitLine("/resume " + old_session_path);
      h.Type("\r");
      CHECK(h.channel->Snapshot().session_id == old_session_id);
      CHECK(h.channel->Snapshot().model == "launch-model");
      h.SubmitLine("/new");
      h.SubmitLine("/resume " + old_session_path);
      h.Type("\r");
      CHECK(h.channel->Snapshot().session_id == old_session_id);
      CHECK(h.channel->Snapshot().model == "old-model");
    }

    // 2. Open TUI in a valid workspace sharing the session directory.
    TuiOptions cur_opts = ModeOpts("fullscreen");
    cur_opts.runtime.spec.session_dir = shared_sessions.Path();
    TuiHarness h{{ChatTurn("current reply")}, cur_opts, 100, 28};
    const std::string cur_ws = h.workspace.Path();
    const std::string initial_id = h.channel->Snapshot().session_id;

    // Option 3: Cancel keeps current session untouched.
    h.SubmitLine("/resume " + old_session_path);
    Has(h.vt, {"Session directory not found", "Session cwd does not exist:",
               "Continue in", "Fork into", "Cancel"});
    h.Type("\x1b[B\x1b[B\r");
    CHECK_FALSE(h.vt.Contains("Session directory not found"));
    CHECK(h.channel->Snapshot().session_id == initial_id);
    CHECK(h.vt.Contains("session resume cancelled"));

    // Option 1: Continue in current directory resumes original session ID and
    // keeps the current directory active in the TUI footer.
    h.SubmitLine("/resume " + old_session_path);
    REQUIRE(h.vt.Contains("Session directory not found"));
    h.Type("\r");
    CHECK_FALSE(h.vt.Contains("Session directory not found"));
    CHECK(h.channel->Snapshot().session_id == old_session_id);
    Has(h.vt, {"reply from deleted dir",
               std::filesystem::path{cur_ws}.filename().string()});

    // Option 2: Fork into current directory creates a new session with
    // `cwd == cur_ws`, preserves history, and leaves the original file intact.
    h.SubmitLine("/new");
    REQUIRE(h.channel->Snapshot().session_id != old_session_id);
    h.SubmitLine("/resume " + old_session_path);
    REQUIRE(h.vt.Contains("Session directory not found"));
    h.Type("\x1b[B\r");
    CHECK_FALSE(h.vt.Contains("Session directory not found"));
    CHECK(h.channel->Snapshot().session_id != old_session_id);
    CHECK(h.channel->Snapshot().cwd == cur_ws);
    CHECK(h.vt.Contains("reply from deleted dir"));
    CHECK(std::filesystem::is_regular_file(old_session_path, rm_ec));
  }

  SUBCASE("$ inline skill mentions stay in text and dispatch invoked_skills") {
    TuiOptions opts = ModeOpts("fullscreen");
    opts.runtime.spec.project_trust_override = true;
    opts.runtime.spec.disabled_skills = {"muted"};
    TuiHarness h{{ChatTurn("plain slash reply"), ChatTurn("skill applied")},
                 opts,
                 100,
                 28};
    WriteFileWithParents(
        h.workspace.Path() + "/.pike/skills/triage/SKILL.md",
        "---\nname: triage\ndescription: Triage helper\n---\nTRIAGE_BODY_99");
    WriteFileWithParents(
        h.workspace.Path() + "/.pike/skills/review/SKILL.md",
        "---\nname: review\ndescription: Review helper\n---\nREVIEW_BODY_42");
    WriteFileWithParents(
        h.workspace.Path() + "/.pike/skills/internal-only/SKILL.md",
        "---\nname: internal-only\ndescription: Hidden\n"
        "user-invocable: false\n---\nHIDDEN_BODY");
    WriteFileWithParents(
        h.workspace.Path() + "/.pike/skills/muted/SKILL.md",
        "---\nname: muted\ndescription: Disabled\n---\nMUTED_BODY");
    h.SubmitLine("/reload");
    REQUIRE(h.WaitUntil(
        [&] { return h.channel->Snapshot().resources.skills.size() == 3U; }));

    // Slash completion excludes skills, `/skills`, and `/skill:<name>`.
    h.Type("/sk");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("/sk"); }));
    CHECK_FALSE(h.vt.Contains("/skills"));
    CHECK_FALSE(h.vt.Contains("/skill:triage"));
    h.Type("\x15");

    // Legacy `/skill:triage` and removed `/skills` are not intercepted as
    // commands; they pass through as plain prompt text without skill blocks.
    h.SubmitAndWait("/skill:triage hi", "plain slash reply");
    const auto plain_reqs = h.channel->Models().Inference().RecordedRequests();
    REQUIRE_FALSE(plain_reqs.empty());
    bool saw_skill_block = false;
    for (const auto& msg : plain_reqs.back().messages) {
      if (msg.content.find("TRIAGE_BODY_99") != std::string::npos) {
        saw_skill_block = true;
      }
    }
    CHECK_FALSE(saw_skill_block);

    // `$` opens skill picker with only user-invocable enabled skills.
    h.Type("$");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("$triage"); }));
    CHECK(h.vt.Contains("$review"));
    CHECK_FALSE(h.vt.Contains("$internal-only"));
    CHECK_FALSE(h.vt.Contains("$muted"));
    h.Type("\x15");

    // Selecting a skill keeps `$skill` inline in the sentence without chips.
    h.Type("summarize $tri\t");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("summarize $triage"); }));

    // Multiple inline mentions compose in order, deduplicated.
    h.Type("& $rev");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("& $rev"); }));
    h.Type("\t");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("$triage & $review"); }));
    h.Type("& $rev and $PATH\r");
    REQUIRE(h.WaitUntil([&] {
      return h.channel->Snapshot().prompt_runs == 2U &&
             h.channel->Snapshot().turn_settled() &&
             h.vt.Contains("skill applied");
    }));
    CHECK(h.vt.Contains("[skills: triage, review]"));

    const auto snap = h.channel->Snapshot();
    const session::UserPromptRecord* prompt = nullptr;
    for (const auto& rec : snap.records) {
      if (const auto* up =
              std::get_if<session::UserPromptRecord>(rec.record.get())) {
        prompt = up;
      }
    }
    REQUIRE(prompt != nullptr);
    CHECK(prompt->invoked_skills ==
          std::vector<std::string>{"triage", "review"});
    CHECK(prompt->text == "summarize $triage & $review & $rev and $PATH");

    const auto reqs = h.channel->Models().Inference().RecordedRequests();
    REQUIRE(reqs.size() == 2U);
    bool saw_triage = false, saw_review = false, saw_raw = false;
    for (const auto& msg : reqs.back().messages) {
      if (msg.content.find("TRIAGE_BODY_99") != std::string::npos) {
        saw_triage = true;
      }
      if (msg.content.find("REVIEW_BODY_42") != std::string::npos) {
        saw_review = true;
      }
      if (msg.content.find("summarize $triage & $review & $rev and $PATH") !=
          std::string::npos) {
        saw_raw = true;
      }
    }
    CHECK(saw_triage);
    CHECK(saw_review);
    CHECK(saw_raw);
  }

  SUBCASE("submitted user prompt renders immediately while model is pending") {
    for (const char* mode : {"fullscreen", "regular"}) {
      CAPTURE(mode);
      const std::string cfg =
          std::string{R"({"providers":{},"tui":{"mode":")"} + mode + R"("}})";
      TuiHarness h{TuiHarness::LiveTag{}, cfg, 100, 28};
      testing::LoopbackHttpServer srv{
          h.channel->Loop(),
          [](std::string_view req) -> testing::HttpResponseScript {
            if (req.starts_with("GET /v1/models")) {
              return JsonResponse(
                  R"({"data":[{"id":"slow-model","context_length":64000}]})");
            }
            if (req.starts_with("POST /v1/chat/completions")) {
              return SseResponse({ChatTurn("delayed reply")}, {350});
            }
            return {
                .status = 404, .status_text = "Not Found", .chunks = {"{}"}};
          }};
      REQUIRE(srv.ok());
      h.AddNoAuthProvider("localslow", srv.BaseUrl() + "/v1");
      h.RefreshCatalog();
      REQUIRE(h.channel->SwitchModel("localslow/slow-model").has_value());

      h.SubmitLine("UNIQUE_IMMEDIATE_PROMPT");
      // Immediately after submit (before the delayed model reply arrives),
      // the run is active, no UserPromptRecord is committed yet, and the
      // submitted user message must already be visible in the transcript.
      REQUIRE(h.channel->Snapshot().status == session::SessionStatus::kRunning);
      CHECK(h.channel->Snapshot().records.empty());
      CHECK(h.vt.Contains("UNIQUE_IMMEDIATE_PROMPT"));
      CHECK_FALSE(h.vt.Contains("delayed reply"));

      h.WaitSettled("delayed reply");
      const std::string screen = h.vt.ScreenText();
      const auto first = screen.find("UNIQUE_IMMEDIATE_PROMPT");
      REQUIRE(first != std::string::npos);
      // Must not be duplicated once UserPromptRecord is committed.
      CHECK(screen.find("UNIQUE_IMMEDIATE_PROMPT", first + 1) ==
            std::string::npos);
      CHECK(screen.find("delayed reply") != std::string::npos);
    }
  }

  SUBCASE("compact tool/thinking timeline with fixed-height scrollable panes") {
    std::string file_body;
    for (int i = 1; i <= 40; ++i) {
      file_body += "FILE-LINE-" + (i < 10 ? std::string{"0"} : std::string{}) +
                   std::to_string(i) + "\\n";
    }
    std::string reasoning;
    for (int i = 1; i <= 30; ++i) {
      if (i > 1) reasoning += "\n\n";
      reasoning += "THINK-STEP-" + (i < 10 ? std::string{"0"} : std::string{}) +
                   std::to_string(i);
    }
    TuiHarness h{
        {sse::StreamBuilder{}
             .ChatDelta("Reading files now.", reasoning)
             .ChatToolCallDelta(
                 0, "w_a", "write",
                 R"({"path":"alpha.txt","content":")" + file_body + R"("})")
             .ChatToolCallDelta(1, "r_a", "read", R"({"path":"alpha.txt"})")
             .ChatDelta({}, {}, "tool_calls")
             .ChatDone()
             .Build(),
         ChatTurn("All done.")},
        ModeOpts("fullscreen"),
        100,
        42};
    h.SubmitAndWait("inspect files", "All done.");

    // Default state: compact single-line thinking & tool rows, no body spam.
    Has(h.vt, {"● ▸ Thinking", "Reading files now.", "● ▸ write alpha.txt",
               "● ▸ read alpha.txt", "All done."});
    Lacks(h.vt, {"THINK-STEP-01", "FILE-LINE-01", "FILE-LINE-40"});

    // Consecutive compact tool calls stack without blank lines between them.
    const auto w_pos = h.vt.FindCell("write alpha.txt");
    const auto r_pos = h.vt.FindCell("read alpha.txt");
    REQUIRE(w_pos.has_value());
    REQUIRE(r_pos.has_value());
    CHECK(r_pos->first == w_pos->first + 1);

    // Click the read tool row to expand it into a fixed-height scrollable pane.
    // Expanding must NOT insert a blank line above the header or shift it down.
    h.Type(VirtualTerminal::SgrClick(r_pos->second, r_pos->first));
    Has(h.vt, {"● ▾ read alpha.txt", "1–12/", "FILE-LINE-01"});
    CHECK_FALSE(h.vt.Contains("FILE-LINE-40"));

    // Verify inner vertical scrollbar is drawn on the 12 visible body rows,
    // and that the expanded header stays directly below the previous tool row.
    const auto w_pos_after = h.vt.FindCell("write alpha.txt");
    const auto exp_hdr = h.vt.FindCell("read alpha.txt");
    REQUIRE(w_pos_after.has_value());
    REQUIRE(exp_hdr.has_value());
    CHECK(exp_hdr->first == w_pos_after->first + 1);
    CHECK(exp_hdr->first == r_pos->first);
    const int body_top = exp_hdr->first + 1;
    const int body_bot = body_top + 11;
    int inner_sb_col = -1;
    {
      const std::string row = h.vt.Row(body_top);
      // Scan rightmost thumb/track inside the card (left of outer scrollbar).
      int col = 0;
      for (std::size_t pos = 0; pos < row.size();) {
        const auto ch = static_cast<unsigned char>(row[pos]);
        std::size_t len = 1;
        if ((ch & 0xE0) == 0xC0)
          len = 2;
        else if ((ch & 0xF0) == 0xE0)
          len = 3;
        else if ((ch & 0xF8) == 0xF0)
          len = 4;
        const std::string_view glyph{row.data() + pos,
                                     std::min(len, row.size() - pos)};
        if (col < 99 && (glyph == "┃" || glyph == "│")) inner_sb_col = col;
        col += 1;
        pos += len;
      }
    }
    REQUIRE(inner_sb_col > 20);

    // Clicking inside the expanded body does NOT collapse the card.
    h.Type(VirtualTerminal::SgrClick(10, body_top + 2));
    CHECK(h.vt.Contains("● ▾ read alpha.txt"));

    // Wheel events over the card body belong to the outer transcript; they
    // must not trap scrolling by advancing the card's internal offset.
    for (int i = 0; i < 40; ++i) {
      h.Type(VirtualTerminal::SgrMouse(65, 12, body_top + 2, 'M'));
    }
    CHECK(h.vt.Contains("FILE-LINE-01"));
    CHECK_FALSE(h.vt.Contains("FILE-LINE-40"));

    // Dragging the card's vertical scrollbar still scrolls the card itself.
    h.Type(VirtualTerminal::SgrDrag(inner_sb_col, body_top, inner_sb_col,
                                    body_bot));
    CHECK(h.vt.Contains("FILE-LINE-40"));
    CHECK_FALSE(h.vt.Contains("FILE-LINE-01"));

    h.Type(VirtualTerminal::SgrDrag(inner_sb_col, body_bot, inner_sb_col,
                                    body_top));
    CHECK(h.vt.Contains("FILE-LINE-01"));
    CHECK_FALSE(h.vt.Contains("FILE-LINE-40"));

    // Clicking the exact same header position collapses the read card back to 1
    // line.
    h.Type(VirtualTerminal::SgrClick(r_pos->second, r_pos->first));
    CHECK(h.vt.Contains("● ▸ read alpha.txt"));
    CHECK_FALSE(h.vt.Contains("FILE-LINE-40"));

    // Click Thinking header to expand it into a fixed-height scrollable pane.
    const auto t_pos = h.vt.FindCell("Thinking");
    REQUIRE(t_pos.has_value());
    h.Type(VirtualTerminal::SgrClick(t_pos->second, t_pos->first));
    Has(h.vt, {"● ▾ Thinking", "1–12/", "THINK-STEP-01"});
    CHECK_FALSE(h.vt.Contains("THINK-STEP-30"));

    // Thinking panes follow the same outer-transcript wheel behavior.
    const auto t_exp = h.vt.FindCell("Thinking");
    REQUIRE(t_exp.has_value());
    for (int i = 0; i < 60; ++i) {
      h.Type(VirtualTerminal::SgrMouse(65, 12, t_exp->first + 2, 'M'));
    }
    CHECK(h.vt.Contains("THINK-STEP-01"));
    CHECK_FALSE(h.vt.Contains("THINK-STEP-30"));

    // Click Thinking header to collapse it again.
    const auto t_hdr = h.vt.FindCell("Thinking");
    REQUIRE(t_hdr.has_value());
    h.Type(VirtualTerminal::SgrClick(t_hdr->second, t_hdr->first));
    CHECK(h.vt.Contains("● ▸ Thinking"));
    CHECK_FALSE(h.vt.Contains("THINK-STEP-30"));
  }
}

namespace {

using pike::ai::OAuthLoginCallbacks;
using pike::ai::OAuthLoginOptions;
using pike::ai::OAuthLoginOutcome;
using pike::ai::OAuthLoginSession;
using pike::test::PumpUntil;
using pike::test::sse::JsonResponse;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;
using pike::testing::ParseRecordedRequest;

OAuthLoginOptions OpenAiTestOptions(const std::string& base_url,
                                    std::chrono::milliseconds timeout = 2s) {
  OAuthLoginOptions options;
  options.no_browser = true;
  options.device_code = true;
  options.device_code_url = base_url + "/api/accounts/deviceauth/usercode";
  options.token_url = base_url + "/oauth/token";
  options.timeout = timeout;
  return options;
}

struct OAuthTestCompletion {
  bool done{false};
  std::optional<OAuthLoginOutcome> outcome{};
  std::optional<pike::Error> error{};

  void operator()(pike::Result<OAuthLoginOutcome> result) {
    if (result.has_value())
      outcome.emplace(std::move(*result));
    else
      error.emplace(std::move(result.error()));
    done = true;
  }
};

}  // namespace

TEST_CASE(
    "OAuthLoginSession: OpenAI device flow validates protocol responses") {
  SUBCASE("rejects a missing or malformed interval") {
    EventLoop loop;
    HttpClient http = HttpClient::CreateUntraced(loop);
    std::size_t poll_hits = 0;
    LoopbackHttpServer server{
        loop, [&](std::string_view raw) -> HttpResponseScript {
          const auto request = ParseRecordedRequest(raw);
          if (request.target == "/api/accounts/deviceauth/usercode") {
            return JsonResponse(
                R"({"device_auth_id":"device-1","user_code":"ABCD-1234","interval":"not-a-number"})");
          }
          if (request.target == "/api/accounts/deviceauth/token") {
            ++poll_hits;
            return JsonResponse(R"({"error":"unexpected"})", 500, {}, "Error");
          }
          return JsonResponse(R"({"error":"not found"})", 404, {}, "Not Found");
        }};
    REQUIRE(server.ok());

    OAuthLoginSession session{loop, http};
    OAuthTestCompletion completion;
    OAuthLoginCallbacks callbacks;
    callbacks.on_complete = [&completion](pike::Result<OAuthLoginOutcome> r) {
      completion(std::move(r));
    };
    session.Start("openai", OpenAiTestOptions(server.BaseUrl()),
                  std::move(callbacks));

    REQUIRE(PumpUntil(loop, [&] { return completion.done; }));
    REQUIRE(completion.error.has_value());
    CHECK(completion.error->code == pike::ErrorCode::kParseError);
    CHECK(poll_hits == 0);
  }

  SUBCASE("rejects malformed device code JSON") {
    EventLoop loop;
    HttpClient http = HttpClient::CreateUntraced(loop);
    std::size_t poll_hits = 0;
    LoopbackHttpServer server{
        loop, [&](std::string_view raw) -> HttpResponseScript {
          const auto request = ParseRecordedRequest(raw);
          if (request.target == "/api/accounts/deviceauth/usercode")
            return JsonResponse("{", 200, {}, "OK");
          if (request.target == "/api/accounts/deviceauth/token") {
            ++poll_hits;
            return JsonResponse(R"({"error":"unexpected"})", 500, {}, "Error");
          }
          return JsonResponse(R"({"error":"not found"})", 404, {}, "Not Found");
        }};
    REQUIRE(server.ok());

    OAuthLoginSession session{loop, http};
    OAuthTestCompletion completion;
    OAuthLoginCallbacks callbacks;
    callbacks.on_complete = [&completion](pike::Result<OAuthLoginOutcome> r) {
      completion(std::move(r));
    };
    session.Start("openai", OpenAiTestOptions(server.BaseUrl()),
                  std::move(callbacks));

    REQUIRE(PumpUntil(loop, [&] { return completion.done; }));
    REQUIRE(completion.error.has_value());
    CHECK(completion.error->code == pike::ErrorCode::kParseError);
    CHECK(poll_hits == 0);
  }

  SUBCASE("treats HTTP 404 device token responses as pending") {
    EventLoop loop;
    HttpClient http = HttpClient::CreateUntraced(loop);
    std::size_t poll_hits = 0;
    LoopbackHttpServer server{
        loop, [&](std::string_view raw) -> HttpResponseScript {
          const auto request = ParseRecordedRequest(raw);
          if (request.target == "/api/accounts/deviceauth/usercode") {
            return JsonResponse(
                R"({"device_auth_id":"device-1","user_code":"ABCD-1234","interval":0})");
          }
          if (request.target == "/api/accounts/deviceauth/token") {
            ++poll_hits;
            return JsonResponse(R"({"error":"not_found"})", 404, {},
                                "Not Found");
          }
          return JsonResponse(R"({"error":"not found"})", 404, {}, "Not Found");
        }};
    REQUIRE(server.ok());

    OAuthLoginSession session{loop, http};
    OAuthTestCompletion completion;
    OAuthLoginCallbacks callbacks;
    callbacks.on_complete = [&completion](pike::Result<OAuthLoginOutcome> r) {
      completion(std::move(r));
    };
    session.Start("openai", OpenAiTestOptions(server.BaseUrl(), 30ms),
                  std::move(callbacks));

    REQUIRE(PumpUntil(loop, [&] { return completion.done; }, 500ms));
    REQUIRE(completion.error.has_value());
    CHECK(completion.error->code == pike::ErrorCode::kTimeout);
    CHECK(poll_hits >= 1);
  }

  SUBCASE("reports when device code login is unavailable") {
    EventLoop loop;
    HttpClient http = HttpClient::CreateUntraced(loop);
    LoopbackHttpServer server{
        loop, [&](std::string_view raw) -> HttpResponseScript {
          const auto request = ParseRecordedRequest(raw);
          if (request.target == "/api/accounts/deviceauth/usercode") {
            return JsonResponse(R"({"error":"not_found"})", 404, {},
                                "Not Found");
          }
          return JsonResponse(R"({"error":"not found"})", 404, {}, "Not Found");
        }};
    REQUIRE(server.ok());

    OAuthLoginSession session{loop, http};
    OAuthTestCompletion completion;
    OAuthLoginCallbacks callbacks;
    callbacks.on_complete = [&completion](pike::Result<OAuthLoginOutcome> r) {
      completion(std::move(r));
    };
    session.Start("openai", OpenAiTestOptions(server.BaseUrl()),
                  std::move(callbacks));

    REQUIRE(PumpUntil(loop, [&] { return completion.done; }));
    REQUIRE(completion.error.has_value());
    CHECK(completion.error->code == pike::ErrorCode::kAuthError);
    CHECK(completion.error->message.find("not enabled") != std::string::npos);
  }

  SUBCASE("keeps error diagnostics to a safe error code") {
    EventLoop loop;
    HttpClient http = HttpClient::CreateUntraced(loop);
    LoopbackHttpServer server{
        loop, [&](std::string_view raw) -> HttpResponseScript {
          const auto request = ParseRecordedRequest(raw);
          if (request.target == "/api/accounts/deviceauth/usercode") {
            return JsonResponse(
                R"({"error":"invalid_client","error_description":"device_auth_id=secret-code"})",
                400, {}, "Bad Request");
          }
          return JsonResponse(R"({"error":"not found"})", 404, {}, "Not Found");
        }};
    REQUIRE(server.ok());

    OAuthLoginSession session{loop, http};
    OAuthTestCompletion completion;
    OAuthLoginCallbacks callbacks;
    callbacks.on_complete = [&completion](pike::Result<OAuthLoginOutcome> r) {
      completion(std::move(r));
    };
    session.Start("openai", OpenAiTestOptions(server.BaseUrl()),
                  std::move(callbacks));

    REQUIRE(PumpUntil(loop, [&] { return completion.done; }));
    REQUIRE(completion.error.has_value());
    CHECK(completion.error->code == pike::ErrorCode::kAuthError);
    CHECK(completion.error->message.find("invalid_client") !=
          std::string::npos);
    CHECK(completion.error->message.find("secret-code") == std::string::npos);
  }

  SUBCASE("does not treat a successful HTTP slow_down body as pending") {
    EventLoop loop;
    HttpClient http = HttpClient::CreateUntraced(loop);
    std::size_t poll_hits = 0;
    LoopbackHttpServer server{
        loop, [&](std::string_view raw) -> HttpResponseScript {
          const auto request = ParseRecordedRequest(raw);
          if (request.target == "/api/accounts/deviceauth/usercode") {
            return JsonResponse(
                R"({"device_auth_id":"device-1","user_code":"ABCD-1234","interval":0})");
          }
          if (request.target == "/api/accounts/deviceauth/token") {
            ++poll_hits;
            return JsonResponse(R"({"error":"slow_down"})");
          }
          return JsonResponse(R"({"error":"not found"})", 404, {}, "Not Found");
        }};
    REQUIRE(server.ok());

    OAuthLoginSession session{loop, http};
    OAuthTestCompletion completion;
    OAuthLoginCallbacks callbacks;
    callbacks.on_complete = [&completion](pike::Result<OAuthLoginOutcome> r) {
      completion(std::move(r));
    };
    session.Start("openai", OpenAiTestOptions(server.BaseUrl()),
                  std::move(callbacks));

    REQUIRE(PumpUntil(loop, [&] { return completion.done; }));
    REQUIRE(completion.error.has_value());
    CHECK(completion.error->code == pike::ErrorCode::kParseError);
    CHECK(poll_hits == 1);
  }

  SUBCASE("fails an explicit denial returned with HTTP 400") {
    EventLoop loop;
    HttpClient http = HttpClient::CreateUntraced(loop);
    std::size_t poll_hits = 0;
    LoopbackHttpServer server{
        loop, [&](std::string_view raw) -> HttpResponseScript {
          const auto request = ParseRecordedRequest(raw);
          if (request.target == "/api/accounts/deviceauth/usercode") {
            return JsonResponse(
                R"({"device_auth_id":"device-1","user_code":"ABCD-1234","interval":0})");
          }
          if (request.target == "/api/accounts/deviceauth/token") {
            ++poll_hits;
            return JsonResponse(R"({"error":"access_denied"})", 400, {},
                                "Forbidden");
          }
          return JsonResponse(R"({"error":"not found"})", 404, {}, "Not Found");
        }};
    REQUIRE(server.ok());

    OAuthLoginSession session{loop, http};
    OAuthTestCompletion completion;
    OAuthLoginCallbacks callbacks;
    callbacks.on_complete = [&completion](pike::Result<OAuthLoginOutcome> r) {
      completion(std::move(r));
    };
    session.Start("openai", OpenAiTestOptions(server.BaseUrl()),
                  std::move(callbacks));

    REQUIRE(PumpUntil(loop, [&] { return completion.done; }));
    REQUIRE(completion.error.has_value());
    CHECK(completion.error->code == pike::ErrorCode::kAuthError);
    CHECK(completion.error->message.find("access_denied") != std::string::npos);
    CHECK(poll_hits == 1);
  }

  SUBCASE("requires refresh token and expiry in the exchange response") {
    EventLoop loop;
    HttpClient http = HttpClient::CreateUntraced(loop);
    std::size_t exchange_hits = 0;
    LoopbackHttpServer server{
        loop, [&](std::string_view raw) -> HttpResponseScript {
          const auto request = ParseRecordedRequest(raw);
          if (request.target == "/api/accounts/deviceauth/usercode") {
            return JsonResponse(
                R"({"device_auth_id":"device-1","user_code":"ABCD-1234","interval":0})");
          }
          if (request.target == "/api/accounts/deviceauth/token") {
            return JsonResponse(
                R"({"authorization_code":"auth-code","code_verifier":"verifier"})");
          }
          if (request.target == "/oauth/token") {
            ++exchange_hits;
            return JsonResponse(R"({"access_token":"access-only"})");
          }
          return JsonResponse(R"({"error":"not found"})", 404, {}, "Not Found");
        }};
    REQUIRE(server.ok());

    OAuthLoginSession session{loop, http};
    OAuthTestCompletion completion;
    OAuthLoginCallbacks callbacks;
    callbacks.on_complete = [&completion](pike::Result<OAuthLoginOutcome> r) {
      completion(std::move(r));
    };
    session.Start("openai", OpenAiTestOptions(server.BaseUrl()),
                  std::move(callbacks));

    REQUIRE(PumpUntil(loop, [&] { return completion.done; }));
    REQUIRE(completion.error.has_value());
    CHECK(completion.error->code == pike::ErrorCode::kAuthError);
    CHECK(exchange_hits == 1);
  }
}

TEST_CASE(
    "OAuthLoginSession: OpenAI device flow handles callback cancellation") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  std::size_t poll_hits = 0;
  LoopbackHttpServer server{
      loop, [&](std::string_view raw) -> HttpResponseScript {
        const auto request = ParseRecordedRequest(raw);
        if (request.target == "/api/accounts/deviceauth/usercode") {
          return JsonResponse(
              R"({"device_auth_id":"device-1","user_code":"ABCD-1234","interval":1})");
        }
        if (request.target == "/api/accounts/deviceauth/token") {
          ++poll_hits;
          return JsonResponse(R"({"error":"unexpected"})", 500, {}, "Error");
        }
        return JsonResponse(R"({"error":"not found"})", 404, {}, "Not Found");
      }};
  REQUIRE(server.ok());

  OAuthLoginSession session{loop, http};
  bool device_code_seen = false;
  OAuthLoginCallbacks callbacks;
  callbacks.on_device_code = [&](std::string_view, std::string_view user_code) {
    CHECK(user_code == "ABCD-1234");
    device_code_seen = true;
    session.Cancel();
  };
  session.Start("openai", OpenAiTestOptions(server.BaseUrl()),
                std::move(callbacks));

  REQUIRE(PumpUntil(loop, [&] { return device_code_seen; }));
  CHECK_FALSE(session.Active());
  CHECK_FALSE(PumpUntil(loop, [&] { return poll_hits > 0; }, 100ms));
  CHECK(poll_hits == 0);
}

TEST_CASE(
    "OAuthLoginSession: OpenAI slow_down timeout is bounded and diagnosed") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  std::size_t poll_hits = 0;
  LoopbackHttpServer server{
      loop, [&](std::string_view raw) -> HttpResponseScript {
        const auto request = ParseRecordedRequest(raw);
        if (request.target == "/api/accounts/deviceauth/usercode") {
          return JsonResponse(
              R"({"device_auth_id":"device-1","user_code":"ABCD-1234","interval":0})");
        }
        if (request.target == "/api/accounts/deviceauth/token") {
          ++poll_hits;
          return JsonResponse(R"({"error":"slow_down"})", 400, {}, "Error");
        }
        return JsonResponse(R"({"error":"not found"})", 404, {}, "Not Found");
      }};
  REQUIRE(server.ok());

  OAuthLoginSession session{loop, http};
  OAuthTestCompletion completion;
  OAuthLoginCallbacks callbacks;
  callbacks.on_complete = [&completion](pike::Result<OAuthLoginOutcome> r) {
    completion(std::move(r));
  };
  session.Start("openai", OpenAiTestOptions(server.BaseUrl(), 50ms),
                std::move(callbacks));

  REQUIRE(PumpUntil(loop, [&] { return completion.done; }, 500ms));
  REQUIRE(completion.error.has_value());
  CHECK(completion.error->message.find("slow_down") != std::string::npos);
  CHECK(poll_hits >= 1);
  CHECK(poll_hits <= 2);
}
