// The operator answers Tool Approvals in the editor's place.
#include "HookTestHelpers.hpp"
#include "TestDsl.hpp"

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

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

}  // namespace

TEST_CASE("Tool Approval prompt: answers") {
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

TEST_CASE("Tool Approval prompt: what it asks") {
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
    TuiHarness h{{Bash("echo hooked"), ChatTurn("final answer")}, opts};
    h.SubmitLine("go");
    REQUIRE(h.WaitUntil([&] { return h.vt.Contains("touches prod"); }));
    CHECK_FALSE(h.vt.Contains("for this session"));
    h.Type(std::string{kUp} + "\r");
    h.WaitSettled("final answer");
    CHECK(h.vt.Contains("hooked"));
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

TEST_CASE("Tool Approval prompt: the rest of the TUI") {
  ApprovalHarness a{Bash("echo tool-$((40+2))")};
  SUBCASE("the draft and an open modal come back") {
    a.h.Type("draft text");
    a.h.Type("\x0c");
    REQUIRE(a.h.vt.Contains("Select model"));
    REQUIRE(a.h.channel->Submit(session::SubmitPrompt{"go"}).has_value());
    REQUIRE(a.h.WaitUntil([&] { return a.Open(); }));
    CHECK_FALSE(a.h.vt.Contains("draft text"));
    CHECK_FALSE(a.h.vt.Contains("Select model"));
    a.h.Type("typed while waiting");
    a.h.Type("\r");
    a.h.WaitSettled();
    CHECK(a.h.vt.Contains("Select model"));
    a.h.Type("\x1b");
    REQUIRE(a.h.WaitUntil([&] { return !a.h.vt.Contains("Select model"); }));
    CHECK(a.h.vt.Contains("draft text"));
    CHECK_FALSE(a.h.vt.Contains("typed while waiting"));
  }
  SUBCASE("it notifies once and blocks the program status") {
    a.Ask();
    CHECK(std::ranges::count(a.h.vt.Notifications(),
                             "pike: waiting for approval") == 1);
    const auto program = a.h.vt.LastOscPrefix("7501;state=");
    CheckContainsAll(program, {"state=blocked", "kind=permission"});
    CHECK(a.h.vt.KeepAwakeHistory().back() == false);
    a.h.Type(std::string{kUp} + std::string{kUp} + "\r");
    CheckHas(a.Result(), "tool-42");
    CHECK(std::ranges::count(a.h.vt.Notifications(),
                             "pike: waiting for approval") == 1);
  }
  SUBCASE("it closes when the request goes away") {
    a.Ask();
    REQUIRE(a.h.channel
                ->Submit(session::SetExecutionPolicy{
                    .policy = tools::ExecutionPolicy::FullAccess()})
                .has_value());
    CheckHas(a.Result(), "tool-42");
    CHECK_FALSE(a.Open());
  }
}
