// The real TUI process, on a real terminal, never waits for an operator it
// does not ask.
#include "HookTestHelpers.hpp"
#include "PikeE2ERunner.hpp"
#include "PtyHarness.hpp"
#include "TestDsl.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::test::sse;

struct TuiProcess {
  TempDir home, workspace, turns;
  std::optional<PtyProcess> process{};
  VirtualTerminal vt{100, 30};
  std::size_t consumed{0};

  std::string AskHook() {
    const auto script = WriteHookTestScript(
        home.Path(), "ask.sh",
        "cat >/dev/null\n"
        "echo '{\"decision\":\"ask\",\"reason\":\"touches prod\"}'\n");
    const auto hooks = home.Path() + "/h.json";
    WriteFile(hooks,
              HookConfigFileBody({BuildHookJsonConfig("guard", script)}));
    return hooks;
  }

  void Start(const std::vector<std::string>& sse_turns,
             const std::vector<std::string>& args) {
    WriteTurns(turns.Path(), sse_turns);
    process.emplace(
        OpenPtySession(args,
                       {"PIKE_PROVIDER=mock", "TERM=xterm-256color",
                        "PATH=/usr/local/bin:/usr/bin:/bin",
                        "HOME=" + home.Path(), "PIKE_CONFIG_DIR=" + home.Path(),
                        "PIKE_DATA_DIR=" + home.Path() + "/data",
                        "PIKE_WORKSPACE=" + workspace.Path(),
                        "PIKE_MOCK_SSE_DIR=" + turns.Path()},
                       workspace.Path(), 100, 30));
    REQUIRE(Shows("type a prompt"));
  }
  bool Shows(std::string_view needle, int timeout_ms = 10'000) {
    return process->WaitUntil(
        [&](const std::string& out) {
          vt.WriteOutput(std::string_view{out}.substr(consumed));
          consumed = out.size();
          return vt.Contains(needle);
        },
        timeout_ms);
  }
  void Quit() {
    REQUIRE(process->Write("\x04"));
    CHECK(process->WaitExit(5000));
  }
};

}  // namespace

TEST_CASE("TUI process: early keys stay in the draft until approval is safe") {
  TuiProcess tui;
  std::string mode;
  SUBCASE("fullscreen") { mode = "fullscreen"; }
  SUBCASE("regular") { mode = "regular"; }
  tui.Start({BashTurn("c1", R"json({"command":"echo allowed > receipt"})json"),
             ChatTurn("final answer")},
            {"--hooks", tui.AskHook(), "--tui-mode", mode});
  REQUIRE(tui.process->Write("go\rbefore"));
  REQUIRE(tui.Shows("Decline with feedback"));
  REQUIRE(tui.process->Write("during\x1b[A\r"));
  CHECK_FALSE(tui.Shows("final answer", 550));
  const std::string receipt = tui.workspace.Path() + "/receipt";
  CHECK(ReadFileOrEmpty(receipt).empty());
  REQUIRE(tui.process->Write("\x1b[A\r"));
  REQUIRE(tui.Shows("final answer"));
  CHECK(ReadFileOrEmpty(receipt) == "allowed\n");
  CHECK(tui.vt.Contains("beforeduring"));
  REQUIRE(tui.process->Write("\x03\x04"));
  CHECK(tui.process->WaitExit(5000));
  CHECK(tui.process->exit_code() == 0);
}

TEST_CASE("TUI process: each approval waits for a fresh answer") {
  TuiProcess tui;
  std::string mode, answer;
  SUBCASE("fullscreen with Kitty keys") {
    mode = "fullscreen";
    answer = "\x1b[1;1:1A\x1b[13;1:1u";
  }
  SUBCASE("regular with legacy keys") {
    mode = "regular";
    answer = "\x1b[A\r";
  }
  tui.Start(
      {ToolCallTurn({{.id = "c1",
                      .name = "bash",
                      .arguments = R"({"command":"echo first > receipt"})"},
                     {.id = "c2",
                      .name = "bash",
                      .arguments = R"({"command":"echo next >> receipt"})"}}),
       ChatTurn("final answer")},
      {"--hooks", tui.AskHook(), "--tui-mode", mode});
  if (mode == "fullscreen") REQUIRE(tui.process->Write("\x1b[?5u"));
  REQUIRE(tui.process->Write("go\r"));
  REQUIRE(tui.Shows("$ echo first > receipt"));
  CHECK_FALSE(tui.Shows("final answer", 550));
  REQUIRE(tui.process->Write(answer));
  REQUIRE(tui.Shows("$ echo next >> receipt"));
  REQUIRE(tui.process->Write(answer));
  CHECK_FALSE(tui.Shows("final answer", 550));
  const auto receipt = tui.workspace.Path() + "/receipt";
  CHECK(ReadFileOrEmpty(receipt) == "first\n");
  REQUIRE(tui.process->Write(answer));
  REQUIRE(tui.Shows("final answer"));
  CHECK(ReadFileOrEmpty(receipt) == "first\nnext\n");
}

TEST_CASE("TUI process: a paste cannot confirm an approval") {
  TuiProcess tui;
  tui.Start({BashTurn("c1", R"json({"command":"echo allowed > receipt"})json"),
             ChatTurn("final answer")},
            {"--hooks", tui.AskHook()});
  REQUIRE(tui.process->Write("go\r"));
  REQUIRE(tui.Shows("Decline with feedback"));
  CHECK_FALSE(tui.Shows("final answer", 550));
  REQUIRE(tui.process->Write("\x1b[200~\x1b[A\r\x1b[201~"));
  CHECK_FALSE(tui.Shows("final answer", 100));
  REQUIRE(tui.process->Write("\r"));
  REQUIRE(tui.Shows("final answer"));
  CHECK(ReadFileOrEmpty(tui.workspace.Path() + "/receipt").empty());
  tui.Quit();
}

TEST_CASE("TUI process: the operator allows what a hook asks about") {
  TuiProcess tui;
  tui.Start({BashTurn("c1", R"json({"command":"echo ran-$((40+2))"})json"),
             ChatTurn("final answer")},
            {"--hooks", tui.AskHook()});
  REQUIRE(tui.process->Write("go\r"));
  REQUIRE(tui.Shows("Waiting for approval"));
  CHECK(tui.vt.Contains("touches prod"));
  CHECK_FALSE(tui.vt.Contains("ran-42"));
  CHECK_FALSE(tui.Shows("final answer", 550));
  REQUIRE(tui.process->Write("\x1b[A\r"));
  REQUIRE(tui.Shows("final answer"));
  REQUIRE(tui.process->Write("\x0f"));  // expands the tool card
  CHECK(tui.Shows("ran-42"));
  tui.Quit();
}

TEST_CASE("TUI process: the operator answers an MCP server's question") {
  TuiProcess tui;
  WriteFile(tui.home.Path() + "/mcp.json",
            MakeFakeProjectMcpJson("demo", "elicitation"));
  tui.Start({ToolCallTurn({{.id = "c1",
                            .name = "mcp__demo__protected_action",
                            .arguments = "{}"}}),
             ChatTurn("final answer")},
            {});
  REQUIRE(tui.process->Write("go\r"));
  REQUIRE(tui.Shows("Waiting for an answer"));
  CHECK(tui.vt.Contains("Confirm protected action?"));
  CHECK_FALSE(tui.Shows("final answer", 550));
  // Space sets `confirm` to true, then a note, then Submit.
  REQUIRE(tui.process->Write(" \rfine by me\r"));
  REQUIRE(tui.Shows("fine by me"));
  REQUIRE(tui.process->Write("\r"));
  REQUIRE(tui.Shows("final answer"));
  REQUIRE(tui.process->Write("\x0f"));  // expands the tool card
  CHECK(tui.Shows(R"("action":"accept","content":{"confirm":true)"));
  CHECK(tui.vt.Contains(R"(fine by me"}})"));
  tui.Quit();
}
