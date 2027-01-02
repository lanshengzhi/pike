// The editor border, spinner, progress bar, program status and keep-awake all
// show the same Session Activity.
#include "TestDsl.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;
using namespace pike::test::sse;

constexpr std::string_view kConfig =
    R"({"compaction":{"keep_recent_tokens":10},)"
    R"("tui":{"terminal":{"show_terminal_progress":true}}})";

// The five status indicators, as the terminal shows them.
struct Indicators {
  bool spinner{false};
  bool progress{false};
  bool awake{false};
  std::string program{};
  bool operator==(const Indicators&) const = default;
};

doctest::String toString(const Indicators& i) {
  return ("{spinner=" + std::to_string(i.spinner) +
          " progress=" + std::to_string(i.progress) +
          " awake=" + std::to_string(i.awake) + " program=" + i.program + "}")
      .c_str();
}

// The row holding the editor's top border, which is the last row that starts
// with a rule and has the editor below it.
std::string TopBorder(const VirtualTerminal& vt) {
  std::vector<std::string> rules;
  for (int r = 0; r < vt.Rows(); ++r) {
    if (const auto row = vt.Row(r); row.starts_with("──")) rules.push_back(row);
  }
  return rules.size() < 2U ? std::string{} : rules[rules.size() - 2U];
}

Indicators Shown(const VirtualTerminal& vt) {
  constexpr std::array<std::string_view, 10> kFrames = {
      "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};
  const std::string border = TopBorder(vt);
  std::string program = vt.LastOscPrefix("7501;state=");
  program = program.substr(std::min(program.size(), std::size_t{11}));
  return {
      .spinner = std::ranges::any_of(
          kFrames, [&](std::string_view f) { return border.contains(f); }),
      .progress = vt.LastOscPrefix("9;4;") == "9;4;3",
      .awake = !vt.KeepAwakeHistory().empty() && vt.KeepAwakeHistory().back(),
      .program = program.substr(0, program.find(':'))};
}

const Indicators kWorking{
    .spinner = true, .progress = true, .awake = true, .program = "working"};
const Indicators kWaiting{.program = "blocked"};

bool Resting(const VirtualTerminal& vt) {
  const Indicators i = Shown(vt);
  return !i.spinner && !i.progress && !i.awake && i.program != "working" &&
         i.program != "blocked";
}

// A TUI talking to a model that answers at once until `hold` is set, and then
// not before the test is over.
struct ActivityHarness {
  ScopedEnv program_status{"PIKE_PROGRAM_STATUS", "1"};
  TuiHarness h{TuiHarness::LiveTag{}, kConfig, 100, 30};
  bool hold{false};
  bool fail{false};
  testing::LoopbackHttpServer srv{
      h.channel->Loop(),
      [this](std::string_view req) -> testing::HttpResponseScript {
        if (req.starts_with("GET /v1/models")) {
          return JsonResponse(
              R"({"data":[{"id":"m","context_length":64000}]})");
        }
        if (fail) {
          return JsonResponse(R"({"error":{"message":"bad api key"}})", 401, {},
                              "Unauthorized");
        }
        if (hold) return SseResponse({ChatTurn("late")}, {60'000});
        return SseResponse({ChatTurn("reply")});
      }};

  ActivityHarness() {
    REQUIRE(srv.ok());
    h.AddNoAuthProvider("local", srv.BaseUrl() + "/v1");
    h.RefreshCatalog();
    REQUIRE(h.channel->SwitchModel("local/m").has_value());
  }
  void TwoTurns() {
    h.SubmitAndWait(std::string(400, 'x'), "reply");
    h.SubmitAndWait("second");
    REQUIRE(Resting(h.vt));
  }
  void SummarizeToFirstTurn() {
    h.SubmitLine("/tree");
    h.Type("\x1b[A\x1b[A\r");
    REQUIRE(h.vt.Contains("Summarize abandoned branch?"));
    REQUIRE(PumpLoopFor(h.channel->Loop(), std::chrono::milliseconds{510})
                .has_value());
    h.Type("\x1b[B\r");
  }
  void ExpectWorking(std::string_view border) {
    REQUIRE(h.WaitUntil([&] { return TopBorder(h.vt).contains(border); }));
    CHECK(Shown(h.vt) == kWorking);
  }
  void ExpectInterruptible() {
    h.Type("\x1b");
    REQUIRE(h.WaitUntil([&] { return Resting(h.vt); }));
  }
};

}  // namespace

TEST_CASE("Session Activity: all five indicators show the same work") {
  ActivityHarness a;
  SUBCASE("a Prompt Run") {
    a.hold = true;
    a.h.SubmitLine("go");
    a.ExpectWorking("Working...");
    a.ExpectInterruptible();
  }
  SUBCASE("a manual compaction") {
    a.TwoTurns();
    a.hold = true;
    a.h.SubmitLine("/compact");
    a.ExpectWorking("Compacting context...");
    a.ExpectInterruptible();
  }
  SUBCASE("a branch summary") {
    a.TwoTurns();
    a.hold = true;
    a.SummarizeToFirstTurn();
    a.ExpectWorking("Summarizing branch...");
    a.ExpectInterruptible();
    CHECK(a.h.vt.Contains("branch summarization cancelled"));
  }
  SUBCASE("a ! command that is interrupted") {
    a.h.SubmitLine("!sleep 20");
    a.ExpectWorking("Running shell command...");
    a.ExpectInterruptible();
  }
  SUBCASE("a ! command that ends") {
    a.h.SubmitLine("!sleep 0.2; echo over-$((40+2))");
    a.ExpectWorking("Running shell command...");
    REQUIRE(a.h.WaitUntil([&] { return Resting(a.h.vt); }));
    CHECK(a.h.vt.Contains("over-42"));
  }
}

TEST_CASE("Session Activity: a failed branch summary says why") {
  ActivityHarness a;
  a.TwoTurns();
  a.h.vt.Resize(160, 30);
  a.h.session->Resize(160, 30);
  a.fail = true;
  a.SummarizeToFirstTurn();
  REQUIRE(
      a.h.WaitUntil([&] { return a.h.vt.Contains("branch summary failed"); }));
  CHECK(a.h.vt.Contains("AuthError"));
  CHECK(a.h.vt.Contains("HTTP 401"));
  CHECK_FALSE(a.h.vt.Contains("bad api key"));
  CHECK(Resting(a.h.vt));
}

TEST_CASE("Session Activity: MCP authorization waits only while idle") {
  ActivityHarness a;
  const std::string url = "https://example.test/oauth";
  SUBCASE("idle") {
    a.h.session->ShowOAuthPrompt("demo", url);
    CHECK(TopBorder(a.h.vt).contains("Waiting for authorization"));
    CHECK(Shown(a.h.vt) == kWaiting);
    CHECK(a.h.vt.LastOscPrefix("7501;state=").contains("kind=auth"));
  }
  SUBCASE("during a Prompt Run") {
    a.hold = true;
    a.h.SubmitLine("go");
    a.ExpectWorking("Working...");
    a.h.session->ShowOAuthPrompt("demo", url);
    CHECK(TopBorder(a.h.vt).contains("Working..."));
    CHECK(Shown(a.h.vt) == kWorking);
    CHECK(a.h.vt.Contains("MCP OAuth required for 'demo'"));
    a.h.Type("\x1b");
    REQUIRE(a.h.WaitUntil([&] { return Shown(a.h.vt) == kWaiting; }));
    // "aborted" shows for a while, and then the link again.
    REQUIRE(a.h.WaitUntil(
        [&] { return a.h.vt.Contains("MCP OAuth required for 'demo'"); }));
  }
}
