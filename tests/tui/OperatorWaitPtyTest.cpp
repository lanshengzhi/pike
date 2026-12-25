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

TEST_CASE("TUI process: the operator allows what a hook asks about") {
  TuiProcess tui;
  const std::string script = WriteHookTestScript(
      tui.home.Path(), "ask.sh",
      "cat >/dev/null\n"
      "echo '{\"decision\":\"ask\",\"reason\":\"touches prod\"}'\n");
  const std::string hooks = tui.home.Path() + "/h.json";
  WriteFile(hooks, HookConfigFileBody({BuildHookJsonConfig("guard", script)}));
  tui.Start({BashTurn("c1", R"json({"command":"echo ran-$((40+2))"})json"),
             ChatTurn("final answer")},
            {"--hooks", hooks});
  REQUIRE(tui.process->Write("go\r"));
  REQUIRE(tui.Shows("Waiting for approval"));
  CHECK(tui.vt.Contains("touches prod"));
  CHECK_FALSE(tui.vt.Contains("ran-42"));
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
