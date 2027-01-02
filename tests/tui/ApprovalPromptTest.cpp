// The operator answers Tool Approvals in the editor's place.
#include "HookTestHelpers.hpp"
#include "PropertyTest.hpp"
#include "pike/tui/internal/QuestionFocus.hpp"
#include "TestDsl.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace approval_prompt_test {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;
using namespace pike::test::sse;

constexpr std::string_view kDown = "\x1b[B";
constexpr std::string_view kUp = "\x1b[A";
constexpr std::string_view kPageDown = "\x1b[6~";
constexpr std::string_view kPageUp = "\x1b[5~";

// A TUI whose session asks before every edit, command and dynamic tool.
struct ApprovalHarness {
  ScopedEnv program_status{"PIKE_PROGRAM_STATUS", "1"};
  TuiHarness h;

  explicit ApprovalHarness(std::string tool_turn, int cols = 100, int rows = 30)
      : h{{std::move(tool_turn), ChatTurn("final answer")}, {}, cols, rows} {
    REQUIRE(h.channel
                ->Submit(session::SetExecutionPolicy{
                    .policy = tools::ExecutionPolicy::ApprovalRequired()})
                .has_value());
  }
  void Ask(std::string_view needle = "Decline with feedback") {
    h.SubmitLine("go");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains(needle); }));
    REQUIRE(PumpLoopFor(h.channel->Loop(), 510ms).has_value());
  }
  // The result the model got for the only tool call.
  std::string Result() {
    h.WaitSettled("final answer");
    const auto snap = h.channel->Snapshot();
    const auto* rec = FindToolRecord(snap, "c1");
    REQUIRE(rec != nullptr);
    return rec->content;
  }
  [[nodiscard]] bool Selected(std::string_view option) const {
    for (int r = 0; r < h.vt.Rows(); ++r) {
      const auto row = h.vt.Row(r);
      if (row.contains("→ ")) return row.contains(option);
    }
    return false;
  }
  [[nodiscard]] bool Open() const {
    return h.vt.Contains("Decline with feedback");
  }
};

std::string Bash(std::string_view command) {
  return BashTurn("c1", R"({"command":")" + std::string{command} + R"("})");
}

TEST_CASE("Startup Session choice: delete requires a fresh answer") {
  TempDir sessions, workspace;
  tui::TuiOptions opts;
  opts.runtime.spec.cwd = workspace.Path();
  opts.runtime.spec.session_dir = sessions.Path();
  opts.runtime.spec.session_name = "previous";
  {
    TuiHarness previous{{}, opts};
    previous.SubmitAndWait("keep this");
  }
  opts.runtime.spec.session_name = "current";
  opts.open_resume_picker = true;
  TuiHarness h{{}, opts};
  REQUIRE(h.vt.Contains("Select session"));
  REQUIRE(h.vt.Contains("previous"));
  REQUIRE(PumpLoopFor(h.channel->Loop(), 510ms).has_value());
  h.Type("previous\x04\x04");
  CHECK(h.vt.Contains("Confirm delete?"));
  h.Type("\x1b[27u");
  h.SubmitLine("/resume");
  CHECK(h.vt.Contains("previous"));
}

TEST_CASE("Project Trust: a clipped question cannot take an answer") {
  tui::TuiOptions opts;
  opts.prompt_project_trust_on_startup = true;
  TuiHarness h{{}, opts, 100, 10};
  REQUIRE(h.vt.Contains("Trust this project?"));
  CHECK_FALSE(h.vt.Contains("Trust (save to trust.json)"));
  REQUIRE(PumpLoopFor(h.channel->Loop(), 510ms).has_value());
  h.Type("\r");
  CHECK(h.vt.Contains("Trust this project?"));
  h.vt.Resize(100, 30);
  h.session->Resize(100, 30);
  REQUIRE(
      h.WaitUntil([&] { return h.vt.Contains("Trust (save to trust.json)"); }));
  REQUIRE(PumpLoopFor(h.channel->Loop(), 510ms).has_value());
  h.Type("\r");
  CHECK_FALSE(h.vt.Contains("Trust this project?"));
}

TEST_CASE("Project Trust: closing and interrupting are immediate") {
  TempDir cfg;
  WriteFile(cfg.Path() + "/keybindings.json", R"({"app.interrupt":"enter"})");
  tui::TuiOptions opts;
  opts.runtime.spec.config_dir = cfg.Path();
  opts.prompt_project_trust_on_startup = true;
  TuiHarness h{{}, opts};
  REQUIRE(h.vt.Contains("Trust this project?"));
  SUBCASE("close") {
    h.Type("\x04");
    CHECK(h.session->ExitRequested());
  }
  SUBCASE("interrupt bound to Enter") {
    h.Type("\r");
    CHECK_FALSE(h.vt.Contains("Trust this project?"));
    CHECK(ReadFileOrEmpty(cfg.Path() + "/trust.json").empty());
  }
}

TEST_CASE("Tool Approval prompt: a key resets the quiet time") {
  ApprovalHarness a{Bash("echo tool-$((40+2))")};
  a.h.SubmitLine("go");
  REQUIRE(a.h.WaitUntil([&] { return a.Open(); }));
  a.h.Type("first");
  REQUIRE(PumpLoopFor(a.h.channel->Loop(), 300ms).has_value());
  a.h.Type("second");
  REQUIRE(PumpLoopFor(a.h.channel->Loop(), 250ms).has_value());
  a.h.Type("\x1b[A\r");
  CHECK(a.Selected("Decline"));
  CHECK(a.h.channel->Snapshot().pending_interactions.size() == 1U);
  REQUIRE(PumpLoopFor(a.h.channel->Loop(), 510ms).has_value());
  a.h.Type("\r");
  CheckLacks(a.Result(), "tool-42");
  CHECK(a.h.vt.Contains("firstsecond"));
}

TEST_CASE("Tool Approval prompt: pasted keys cannot confirm") {
  ApprovalHarness a{Bash("echo tool-$((40+2))")};
  a.Ask();
  a.h.Type("\x1b[200~\x1b[A\r\x1b[201~");
  CHECK(a.Selected("Decline"));
  CHECK(a.h.channel->Snapshot().pending_interactions.size() == 1U);
}

TEST_CASE(
    "Tool Approval prompt: clipboard text stays in the draft before focus") {
  ApprovalHarness a{Bash("echo tool-$((40+2))")};
  a.h.vt.SetNextPaste(
      {.kind = tui::ClipboardPaste::Kind::kText, .text = "clipboard draft"});
  a.h.SubmitLine("go");
  REQUIRE(a.h.WaitUntil([&] { return a.Open(); }));
  a.h.Type("\x16");
  REQUIRE(PumpLoopFor(a.h.channel->Loop(), 510ms).has_value());
  a.h.Type("\r");
  CheckLacks(a.Result(), "tool-42");
  CHECK(a.h.vt.Contains("clipboard draft"));
}

TEST_CASE("Tool Approval prompt: a split key keeps its original arrival time") {
  ApprovalHarness a{Bash("echo tool-$((40+2))")};
  a.h.SubmitLine("go");
  REQUIRE(a.h.WaitUntil([&] { return a.Open(); }));
  a.h.Type("\x1b[");
  REQUIRE(PumpLoopFor(a.h.channel->Loop(), 510ms).has_value());
  a.h.Type("A\r");
  CHECK(a.Selected("Decline"));
  CHECK(a.h.channel->Snapshot().pending_interactions.size() == 1U);
}

TEST_CASE("Tool Approval prompt: each request must earn focus") {
  ApprovalHarness a{ToolCallTurn(
      {{.id = "c0", .name = "bash", .arguments = R"({"command":"echo first"})"},
       {.id = "c1",
        .name = "bash",
        .arguments = R"({"command":"echo second"})"}})};
  a.Ask();
  a.h.Type("\x1b[A\x1b[A\r");
  REQUIRE(a.h.WaitUntil([&] { return a.h.vt.Contains("$ echo second"); }));
  a.h.Type("\x1b[A\x1b[A\r");
  CHECK(a.Selected("Decline"));
  REQUIRE(PumpLoopFor(a.h.channel->Loop(), 510ms).has_value());
  a.h.Type("\r");
  CheckLacks(a.Result(), "second");
  const auto snap = a.h.channel->Snapshot();
  const auto* first = FindToolRecord(snap, "c0");
  REQUIRE(first != nullptr);
  CheckHas(first->content, "first");
}

TEST_CASE("Tool Approval prompt: interrupt and exit work before focus") {
  ApprovalHarness a{Bash("echo tool-$((40+2))")};
  a.h.SubmitLine("go");
  REQUIRE(a.h.WaitUntil([&] { return a.Open(); }));
  SUBCASE("interrupt") {
    a.h.Type("\x03");
    CHECK((a.h.channel->Snapshot().interrupt_requested || !a.Open()));
  }
  SUBCASE("exit") {
    a.h.Type("\x04");
    CHECK(a.h.session->ExitRequested());
  }
}

TEST_CASE("Tool Approval prompt: each key gives its answer") {
  ApprovalHarness a{Bash("echo tool-$((40+2))")};
  a.Ask();
  CHECK(a.h.vt.Contains("bash"));
  CHECK(a.h.vt.Contains("echo tool-$((40+2))"));
  CHECK(a.h.vt.Contains("Waiting for approval"));
  CHECK(a.Selected("Decline"));
  CHECK_FALSE(a.Selected("Decline with feedback"));

  SUBCASE("Enter declines, because Decline is selected") {
    a.h.Type("\r");
    CheckLacks(a.Result(), "tool-42");
  }
  SUBCASE("Esc declines and the run goes on") {
    a.h.Type("\x1b");
    CheckLacks(a.Result(), "tool-42");
  }
  SUBCASE("allow once") {
    a.h.Type(std::string{kUp} + std::string{kUp} + "\r");
    CheckHas(a.Result(), "tool-42");
    CHECK(a.h.channel->Snapshot().execution_policy ==
          tools::ExecutionPolicy::ApprovalRequired());
  }
  SUBCASE("decline with feedback") {
    a.h.Type(std::string{kDown} + "\r");
    a.h.Type("use printf");
    CHECK(a.h.vt.Contains("use printf"));
    a.h.Type("\r");
    CheckHas(a.Result(), "use printf");
  }
  SUBCASE("Esc leaves the feedback line without answering") {
    a.h.Type(std::string{kDown} + "\r");
    a.h.Type("never mind");
    a.h.Type("\x1b");
    REQUIRE(a.h.WaitUntil([&] { return !a.h.vt.Contains("never mind"); }));
    CHECK(a.Open());
    CHECK(a.h.channel->Snapshot().pending_interactions.size() == 1U);
  }
  SUBCASE("empty feedback is a plain decline") {
    a.h.Type(std::string{kDown} + "\r\r");
    CheckLacks(a.Result(), "tool-42");
  }
  SUBCASE("Ctrl+C interrupts the run") {
    a.h.Type("\x03");
    REQUIRE(a.h.WaitUntil([&] {
      const auto s = a.h.channel->Snapshot();
      return s.turn_settled() &&
             s.last_outcome == session::RunOutcome::kAborted;
    }));
    CHECK_FALSE(a.Open());
  }
  SUBCASE("letters do nothing") {
    a.h.Type("yYaAjk ");
    CHECK(a.Open());
    CHECK(a.Selected("Decline"));
  }
}

TEST_CASE("Tool Approval prompt: it shows everything the answer depends on") {
  SUBCASE("many session scopes are listed with the request, not the options") {
    std::vector<TempDir> dirs(12);
    std::string reads;
    for (const auto& d : dirs) {
      WriteFile(d.Path() + "/f", "x");
      if (!reads.empty()) reads += ",";
      reads += "'" + d.Path() + "/f'";
    }
    ApprovalHarness a{
        CodemodeTurn("c1", "await tools.read_many({paths: [" + reads + "]});"),
        100, 24};
    a.Ask();
    CHECK(a.h.vt.Contains("Allow read_many (called by a script)?"));
    CHECK(a.h.vt.Contains("Allow for this session (12 scopes, see above)"));
    for (int i = 0; i < 9; ++i) a.h.Type(kPageDown);
    CHECK(a.h.vt.Contains("session scope: Allow reads under " +
                          dirs.back().Path()));
  }
  SUBCASE("allow for the session names the scope and stops asking for it") {
    ApprovalHarness a{ToolCallTurn(
        {{.id = "c0", .name = "bash", .arguments = R"({"command":"true"})"},
         {.id = "c1",
          .name = "bash",
          .arguments = R"({"command":"echo second"})"}})};
    a.Ask();
    CHECK(a.h.vt.Contains("Allow bash commands for this session"));
    a.h.Type(std::string{kUp} + "\r");
    CheckHas(a.Result(), "second");
  }
  SUBCASE("a hook's ask has its reason and no session option") {
    TempDir hooks;
    const std::string script = WriteHookTestScript(
        hooks.Path(), "ask.sh",
        "cat >/dev/null\n"
        "echo '{\"decision\":\"ask\",\"reason\":\"touches prod\"}'\n");
    const std::string file = hooks.Path() + "/h.json";
    WriteFile(file, HookConfigFileBody({BuildHookJsonConfig("guard", script)}));
    tui::TuiOptions opts;
    opts.runtime.spec.hooks_config_path = file;
    TuiHarness h{{Bash("echo hooked-$((40+2))"), ChatTurn("final answer")},
                 opts};
    h.SubmitLine("go");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("touches prod"); }));
    CHECK_FALSE(h.vt.Contains("for this session"));
    REQUIRE(PumpLoopFor(h.channel->Loop(), 510ms).has_value());
    h.Type(std::string{kUp} + "\r");
    h.WaitSettled("final answer");
    const auto snap = h.channel->Snapshot();
    const auto* rec = FindToolRecord(snap, "c1");
    REQUIRE(rec != nullptr);
    CheckHas(rec->content, "hooked-42");
  }
  SUBCASE("a path outside the workspace is marked") {
    TempDir other;
    ApprovalHarness a{
        ToolCallTurn({{.id = "c1",
                       .name = "write",
                       .arguments = R"({"path":")" + other.Path() +
                                    R"(/note.txt","content":"hi"})"}})};
    a.Ask();
    CHECK(a.h.vt.Contains("outside the workspace: "));
    CHECK(a.h.vt.Contains("note.txt"));
  }
  SUBCASE("a script's write shows its arguments") {
    ApprovalHarness a{CodemodeTurn(
        "c1", "await tools.write({path: 'a.txt', content: 'from a script'});")};
    a.Ask();
    CHECK(a.h.vt.Contains("Allow write (called by a script)?"));
    CHECK(a.h.vt.Contains("a.txt"));
    CHECK(a.h.vt.Contains("content: from a script"));
  }
  SUBCASE("nothing in the command is hidden from the operator") {
    // A shell runs what follows the ESC; a terminal would swallow it.
    ApprovalHarness a{
        Bash(R"(echo ok \u001b]; echo sneaky\u202e\u200b\rdone)")};
    a.Ask();
    CHECK(a.h.vt.Contains(
        R"($ echo ok \x1b]; echo sneaky\u{202e}\u{200b}\x0ddone)"));
  }
  SUBCASE("an argument cannot pass for the hook's reason") {
    ApprovalHarness a{CodemodeTurn(
        "c1",
        "await tools.write({path: 'a.txt', content: 'x\\nreason: fine'});")};
    a.Ask();
    CHECK(a.h.vt.Contains("\n    reason: fine"));
  }
  SUBCASE("control characters and forged lines stay inside the command") {
    ApprovalHarness a{
        Bash(R"(echo a\u001b[2J\u001b]52;c;ZXZpbA==\u0007\n→ Allow)")};
    a.Ask();
    CHECK(a.h.vt.Contains("$ echo a"));
    CHECK(a.h.vt.Contains("  → Allow"));
    for (const auto& osc : a.h.vt.OscPayloads()) CheckLacks(osc, "ZXZpbA==");
  }
}

TEST_CASE("Tool Approval prompt: a long command scrolls in half the screen") {
  std::string command = "echo first";
  for (int i = 1; i < 40; ++i) command += "\\necho line-" + std::to_string(i);
  ApprovalHarness a{Bash(command), 100, 30};
  a.Ask();
  CHECK(a.h.vt.Contains("\n$ echo first\n"));
  CHECK(a.h.vt.Contains("34 lines hidden (0 above, 34 below)"));
  const auto top = a.h.vt.FindCell("Waiting for approval");
  REQUIRE(top.has_value());
  CHECK(top->first >= 30 - 15 - 2);  // two footer lines below the prompt
  a.h.Type(kPageDown);
  CHECK(a.h.vt.Contains("(7 above, 27 below)"));
  CHECK_FALSE(a.h.vt.Contains("\n$ echo first\n"));
  for (int i = 0; i < 9; ++i) a.h.Type(kPageDown);
  CHECK(a.h.vt.Contains("(34 above, 0 below)"));
  CHECK(a.h.vt.Contains("echo line-39"));
  a.h.Type(kPageUp);
  CHECK(a.h.vt.Contains("(27 above, 7 below)"));
  CHECK(a.Selected("Decline"));
}

TEST_CASE("Tool Approval prompt: the draft and an open modal come back") {
  ApprovalHarness a{Bash("echo tool-$((40+2))")};
  a.h.Type("draft text");
  a.h.Type("\x0c");
  REQUIRE(a.h.vt.Contains("Select model"));
  REQUIRE(a.h.channel->Submit(session::SubmitPrompt{"go"}).has_value());
  REQUIRE(a.h.WaitUntil([&] { return a.Open(); }));
  CHECK_FALSE(a.h.vt.Contains("draft text"));
  CHECK_FALSE(a.h.vt.Contains("Select model"));
  REQUIRE(PumpLoopFor(a.h.channel->Loop(), 510ms).has_value());
  a.h.Type("typed while waiting");
  a.h.Type("\r");
  a.h.WaitSettled();
  CHECK(a.h.vt.Contains("Select model"));
  a.h.Type("\x1b");
  REQUIRE(a.h.WaitUntil([&] { return !a.h.vt.Contains("Select model"); }));
  CHECK(a.h.vt.Contains("draft text"));
  CHECK_FALSE(a.h.vt.Contains("typed while waiting"));
}

TEST_CASE("Tool Approval prompt: the operator is notified once") {
  ApprovalHarness a{Bash("echo tool-$((40+2))")};
  const auto notified = [&] {
    return std::ranges::count(a.h.vt.Notifications(),
                              "pike: waiting for approval");
  };
  a.Ask();
  CHECK(notified() == 1);
  CheckContainsAll(a.h.vt.LastOscPrefix("7501;state="),
                   {"state=blocked", "kind=permission"});
  CHECK(a.h.vt.KeepAwakeHistory().back() == false);
  a.h.Type(std::string{kUp} + std::string{kUp} + "\r");
  CheckHas(a.Result(), "tool-42");
  CHECK(notified() == 1);
}

TEST_CASE("Tool Approval prompt: it closes when the request goes away") {
  ApprovalHarness a{Bash("echo tool-$((40+2))")};
  a.Ask();
  REQUIRE(a.h.channel
              ->Submit(session::SetExecutionPolicy{
                  .policy = tools::ExecutionPolicy::FullAccess()})
              .has_value());
  CheckHas(a.Result(), "tool-42");
  CHECK_FALSE(a.Open());
}

enum class FocusOp : std::uint8_t {
  kOpen,
  kDraw,
  kKey,
  kWithdraw,
  kReplace,
  kWait,
  kAlmost
};

TEST_CASE(
    "Question focus: the first complete frame and every early key count") {
  using tui::detail::QuestionFocus;
  const std::vector<FocusOp> alphabet{
      FocusOp::kOpen,    FocusOp::kDraw, FocusOp::kKey,   FocusOp::kWithdraw,
      FocusOp::kReplace, FocusOp::kWait, FocusOp::kAlmost};
  const property::Property<FocusOp> checks{
      .generate = [&](property::Rng& rng) { return alphabet[rng.Below(7)]; },
      .run = [](const std::vector<FocusOp>& ops) -> std::optional<std::string> {
        QuestionFocus focus;
        QuestionFocus::Time now{};
        bool open = false;
        std::optional<QuestionFocus::Time> first_draw;
        std::optional<QuestionFocus::Time> previous_key;
        for (const auto op : ops) {
          switch (op) {
            case FocusOp::kOpen:
            case FocusOp::kReplace:
              if (!open || op == FocusOp::kReplace) {
                first_draw.reset();
                previous_key.reset();
              }
              open = true;
              if (op == FocusOp::kReplace) focus.Reset();
              focus.Track(QuestionFocus::Target::kInteraction);
              break;
            case FocusOp::kWithdraw:
              open = false;
              focus.Track(QuestionFocus::Target::kNone);
              break;
            case FocusOp::kDraw:
              if (open && !first_draw) first_draw = now;
              focus.Drawn(focus.Generation(), now);
              break;
            case FocusOp::kWait:
              now += 500ms;
              break;
            case FocusOp::kAlmost:
              now += 499ms;
              break;
            case FocusOp::kKey: {
              const bool expected =
                  open && first_draw && now - *first_draw >= 500ms &&
                  (!previous_key || now - *previous_key >= 500ms);
              if (focus.RouteToQuestion(now, now) != expected)
                return "wrong keyboard owner";
              if (!expected) previous_key = now;
              break;
            }
          }
        }
        return std::nullopt;
      },
      .print =
          [](FocusOp op) {
            constexpr std::string_view names[]{"open",     "draw",    "key",
                                               "withdraw", "replace", "500 ms",
                                               "499 ms"};
            return std::string{names[static_cast<std::size_t>(op)]};
          }};
  property::Check(checks);
  property::CheckExhaustive(checks, alphabet, {.depth = 5});
}

}  // namespace approval_prompt_test
