#include "LoopbackHttpServer.hpp"
#include "TestDsl.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/tui/TuiApp.hpp"

#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The operator's place in the fullscreen transcript: what is on screen, what is
// selected, and which prompt was jumped to stay on the same text while the
// transcript around them is laid out again.

namespace {

using namespace pike::test;
using namespace pike::test::sse;
using namespace std::chrono_literals;

constexpr std::string_view kPageUpKey = "\x1b[5~";
constexpr std::string_view kWheelUp = "\x1b[<64;10;4M";
constexpr std::string_view kPageDownKey = "\x1b[6~";
constexpr std::string_view kPreviousPromptKey = "\x1b[1;5A";
constexpr std::string_view kNextPromptKey = "\x1b[1;5B";
constexpr std::string_view kFoldToolsKey = "\x0f";
constexpr std::string_view kCopyKey = "\x03";
constexpr std::string_view kSearchKey = "\x1b[102;6u";
constexpr std::string_view kEscapeKey = "\x1b[27u";
constexpr std::string_view kThinkingKey = "\x14";

pike::tui::TuiOptions Fullscreen() {
  pike::tui::TuiOptions options;
  options.tui_mode = "fullscreen";
  return options;
}

// Rows such as "- t3x12 tail": each names its turn and its line.
std::string List(const std::string& tag, int lines) {
  std::string body;
  for (int i = 1; i <= lines; ++i) {
    if (i > 1) body += "\n";
    body += "- " + tag + "x" + std::to_string(i) + " tail";
  }
  return body;
}

std::string Words(const std::string& tag, int count) {
  std::string body;
  for (int i = 1; i <= count; ++i) body += tag + std::to_string(i) + " ";
  return body;
}

// A bash call that prints 30 rows, 12 of which its unfolded card shows.
std::string SeqTurn() { return BashTurn("c1", R"({"command":"seq 1 30"})"); }

struct FullscreenSession {
  ScopedEnv osc52{"PIKE_CLIPBOARD_OSC52", "1"};
  TuiHarness h;

  explicit FullscreenSession(const std::vector<std::string>& script,
                             int columns = 90, int rows = 20)
      : h{script, Fullscreen(), columns, rows} {}
};

// One question and one answer of `lines` rows per turn.
std::vector<std::string> ListAnswers(int turns, int lines) {
  std::vector<std::string> script;
  for (int t = 1; t <= turns; ++t) {
    script.push_back(ChatTurn(List("t" + std::to_string(t), lines)));
  }
  return script;
}

void RunListTurns(TuiHarness& h, int turns, int lines) {
  for (int t = 1; t <= turns; ++t) {
    h.SubmitAndWait("question " + std::to_string(t),
                    "t" + std::to_string(t) + "x" + std::to_string(lines));
  }
}

std::string LastCopied(const VirtualTerminal& vt) {
  const std::string osc = vt.LastOscPrefix("52;c;");
  if (osc.empty()) return "(nothing copied)";
  const auto text = pike::Base64Decode(osc.substr(5));
  REQUIRE(text.has_value());
  return *text;
}

// Drags over `text` where it is on screen.
template <typename Tui>
void DragOver(Tui& tui, std::string_view text) {
  const auto cell = tui.vt.FindCell(text);
  REQUIRE(cell.has_value());
  const auto [row, column] = *cell;
  tui.session->SendInputBytes(VirtualTerminal::SgrDrag(
      column, row, column + static_cast<int>(text.size()), row));
}

// What the copy key takes from the selection, or "(no selection)".
template <typename Tui>
std::string CopySelection(Tui& tui) {
  const std::size_t before = tui.vt.CountOscPrefix("52;c;");
  tui.session->SendInputBytes(kCopyKey);
  return tui.vt.CountOscPrefix("52;c;") == before ? "(no selection)"
                                                  : LastCopied(tui.vt);
}

void Resize(TuiHarness& h, int columns, int rows) {
  h.vt.Resize(columns, rows);
  h.vt.ClearRawOutput();
  h.session->Resize(columns, rows);
  // The second of two quick resizes waits for its frame.
  REQUIRE(h.WaitUntil([&] { return !h.vt.RawOutput().empty(); }));
}

// A session whose answers stop before their last row, "- done", for a while.
struct LiveSession {
  ScopedEnv osc52{"PIKE_CLIPBOARD_OSC52", "1"};
  TuiHarness h;
  pike::testing::LoopbackHttpServer server;

  LiveSession(std::string thinking, int lines, int rows)
      : h{TuiHarness::LiveTag{}, R"({"providers":{}})", 90, rows},
        server{h.channel->Loop(),
               [thinking = std::move(thinking), lines](std::string_view request)
                   -> pike::testing::HttpResponseScript {
                 if (request.starts_with("GET /v1/models")) {
                   return JsonResponse(
                       R"({"data":[{"id":"slow","context_window":128000}]})");
                 }
                 return {.status = 200,
                         .headers = {{"Content-Type", "text/event-stream"}},
                         .chunks = {StreamBuilder{}
                                        .ChatDelta({}, thinking)
                                        .ChatDelta(List("live", lines) + "\n")
                                        .Build(),
                                    StreamBuilder{}
                                        .ChatDelta("- done")
                                        .ChatDelta({}, {}, "stop")
                                        .ChatDone()
                                        .Build()},
                         .chunk_delays_ms = {0, 500}};
               }} {
    REQUIRE(server.ok());
    h.AddNoAuthProvider("slowly", server.BaseUrl() + "/v1");
    h.RefreshCatalog(false);
    REQUIRE(h.channel
                ->Submit(pike::session::SessionCommand{
                    pike::session::SwitchModel{.model = "slowly/slow"}})
                .has_value());
  }

  // Returns while the answer is still being written.
  void Ask(std::string_view question, std::string_view last_line) {
    h.SubmitLine(question);
    REQUIRE(h.WaitUntil(
        [&] {
          return !h.channel->Snapshot().streaming_text.empty() &&
                 h.vt.Contains(last_line);
        },
        5000ms));
  }
};

}  // namespace

TEST_CASE("Transcript position: a drag copies what it covers at any length") {
  for (const int turns : {5, 12, 30}) {
    for (const int lines : {3, 40}) {
      CAPTURE(turns);
      CAPTURE(lines);
      FullscreenSession s{ListAnswers(turns, lines)};
      RunListTurns(s.h, turns, lines);
      const std::string word =
          "t" + std::to_string(turns) + "x" + std::to_string(lines);
      DragOver(s.h, word);
      CHECK(LastCopied(s.h.vt) == word);
    }
  }
}

TEST_CASE("Transcript position: the prompt jump reaches every prompt") {
  constexpr int kTurns = 14;
  FullscreenSession s{ListAnswers(kTurns, 25)};
  RunListTurns(s.h, kTurns, 25);
  for (int t = kTurns; t >= 1; --t) {
    CAPTURE(t);
    s.h.Type(kPreviousPromptKey);
    CHECK(s.h.vt.Contains("Prompt " + std::to_string(t) + "/" +
                          std::to_string(kTurns)));
    CHECK(s.h.vt.Contains("question " + std::to_string(t)));
  }
  s.h.Type(kPreviousPromptKey);
  CHECK(s.h.vt.Contains("No previous prompt"));
  s.h.Type(kNextPromptKey);
  CHECK(s.h.vt.Contains("Prompt 2/" + std::to_string(kTurns)));
}

TEST_CASE("Transcript position: a selection stays on its text") {
  SUBCASE("while cards above it unfold") {
    FullscreenSession s{{SeqTurn(), ChatTurn(List("a", 6))}, 90, 30};
    s.h.SubmitAndWait("go", "ax6");
    DragOver(s.h, "ax4");
    s.h.Type(kFoldToolsKey);
    REQUIRE(s.h.vt.Contains("1–12/30"));
    CHECK(CopySelection(s.h) == "ax4");
  }
  SUBCASE("while an answer is still being written") {
    FullscreenSession s{{ChatTurn(List("a", 6)), ChatTurn(List("b", 3))}};
    s.h.SubmitAndWait("first", "ax6");
    DragOver(s.h, "ax4");
    s.h.SubmitAndWait("second", "bx3");
    CHECK(CopySelection(s.h) == "ax4");
  }
  SUBCASE("when the terminal gets narrower without breaking its line") {
    FullscreenSession s{
        {ChatTurn(Words("word", 60) + "\n\n" + List("a", 6))}, 90, 30};
    s.h.SubmitAndWait("go", "ax6");
    DragOver(s.h, "ax4");
    Resize(s.h, 60, 30);
    CHECK(CopySelection(s.h) == "ax4");
  }
  SUBCASE("when a narrower terminal breaks its line") {
    FullscreenSession s{{ChatTurn(Words("word", 60))}, 90, 30};
    s.h.SubmitAndWait("go", "word60");
    const std::string_view words = "word3 word4 word5 word6 word7 word8";
    DragOver(s.h, words);
    Resize(s.h, 40, 30);
    SUBCASE("and stays there") {
      // The second row begins at the margin.
      CHECK(CopySelection(s.h) == "word3 word4 word5 word6\n word7 word8");
    }
    SUBCASE("and is wide again") {
      Resize(s.h, 90, 30);
      CHECK(CopySelection(s.h) == words);
    }
  }
}

TEST_CASE("Transcript position: a resize in the middle of a drag") {
  FullscreenSession s{{ChatTurn(Words("word", 60))}, 90, 30};
  s.h.SubmitAndWait("go", "word60");
  SUBCASE("keeps where it began") {
    const auto cell = s.h.vt.FindCell("word10 ");
    REQUIRE(cell.has_value());
    s.h.Type(VirtualTerminal::SgrMouse(0, cell->second, cell->first, 'M'));
    s.h.Type(VirtualTerminal::SgrMouse(32, cell->second + 2, cell->first, 'M'));
    Resize(s.h, 40, 30);
    const auto end = s.h.vt.FindCell("word12 ");
    REQUIRE(end.has_value());
    s.h.Type(VirtualTerminal::SgrMouse(32, end->second + 6, end->first, 'M'));
    s.h.Type(VirtualTerminal::SgrMouse(0, end->second + 6, end->first, 'm'));
    CHECK(LastCopied(s.h.vt).starts_with("word10"));
    CHECK(LastCopied(s.h.vt).ends_with("word12"));
  }
  SUBCASE("beyond the new right edge") {
    const auto cell = s.h.vt.FindCell("word1 ");
    REQUIRE(cell.has_value());
    s.h.Type(VirtualTerminal::SgrMouse(0, 70, cell->first, 'M'));
    s.h.Type(VirtualTerminal::SgrMouse(32, 80, cell->first, 'M'));
    Resize(s.h, 50, 30);
    CHECK(s.h.vt.Contains("word1 "));
  }
}

TEST_CASE("Transcript position: older history loads above the operator") {
  // Big enough that reopening the session leaves the compacted part on disk.
  constexpr int kTurns = 42;
  std::vector<std::string> script;
  for (int t = 1; t <= kTurns; ++t) {
    const std::size_t padding = t <= 4 ? 256U * 1024U : t >= 25 ? 16384U : 0U;
    script.push_back(
        StreamBuilder{}
            .ChatDelta(List("t" + std::to_string(t), 10),
                       padding > 0 ? std::string(padding, 'x') : std::string{})
            .ChatDelta({}, {}, "stop")
            .ChatDone()
            .Build());
  }
  script.push_back(ChatTurn("compaction summary"));
  script.push_back(ChatTurn(List("last", 30)));
  FullscreenSession s{script, 80, 16};
  RunListTurns(s.h, kTurns, 10);
  s.h.SubmitLine("/compact");
  REQUIRE(s.h.WaitUntil([&] {
    const auto base = s.h.channel->Snapshot();
    return base.turn_settled() && base.recovery.compaction_count > 0;
  }));
  s.h.SubmitAndWait("one more", "lastx30");
  const auto reopened = s.h.ReopenPersisted(80, 16);
  auto& tui = *reopened;
  REQUIRE(tui.channel->Snapshot().has_deferred_prefix);
  const std::string top = tui.vt.Row(1);
  REQUIRE(top.contains("lastx"));

  DragOver(tui, "lastx28");
  tui.session->SendInputBytes(kWheelUp);
  REQUIRE_FALSE(tui.channel->Snapshot().has_deferred_prefix);
  // One notch is one row.
  CHECK(tui.vt.Row(2).starts_with(top.substr(0, top.find(" tail"))));
  CHECK(CopySelection(tui) == "lastx28");
}

TEST_CASE("Transcript position: the top row stays where the operator put it") {
  SUBCASE("while the terminal width changes") {
    FullscreenSession s{
        {ChatTurn(Words("word", 400)), ChatTurn(List("b", 40))}};
    s.h.SubmitAndWait("go", "word400");
    s.h.SubmitAndWait("go on", "bx40");
    for (int i = 0; i < 5; ++i) s.h.Type(kPageUpKey);
    const std::string wide = s.h.vt.Row(0);
    const std::string first_word = wide.substr(1, wide.find(' ', 1) - 1);
    REQUIRE(first_word.starts_with("word"));
    for (const int columns : {70, 55, 47, 38, 52}) {
      CAPTURE(columns);
      Resize(s.h, columns, 20);
      CHECK(s.h.vt.Row(0).contains(first_word + " "));
    }
    // Back at the first width, no row further up.
    Resize(s.h, 90, 20);
    CHECK(s.h.vt.Row(0) == wide);
  }
  SUBCASE("while cards above it unfold") {
    std::string same;
    for (int i = 0; i < 60; ++i) same += "- same line\n";
    FullscreenSession s{{SeqTurn(), ChatTurn(same + "- LAST")}};
    s.h.SubmitAndWait("go", "LAST");
    s.h.Type(kPageUpKey);
    s.h.Type(kPageUpKey);
    s.h.Type(kFoldToolsKey);
    CHECK_FALSE(s.h.vt.Contains("LAST"));
    s.h.Type(kPageDownKey);
    CHECK_FALSE(s.h.vt.Contains("LAST"));
    s.h.Type(kPageDownKey);
    CHECK(s.h.vt.Contains("LAST"));
  }
}

TEST_CASE("Transcript position: a notice stays where it came up") {
  FullscreenSession s{ListAnswers(2, 3), 90, 40};
  const auto row = [&](std::string_view text) {
    const auto cell = s.h.vt.FindCell(text);
    REQUIRE_MESSAGE(cell.has_value(), text);
    return cell->first;
  };
  SUBCASE("between two turns") {
    s.h.SubmitAndWait("question 1", "t1x3");
    s.h.SubmitLine("/session");
    s.h.SubmitAndWait("question 2", "t2x3");
    CHECK(row("t1x3") < row("Session statistics"));
    CHECK(row("Session statistics") < row("question 2"));
  }
  SUBCASE("before the first one") {
    s.h.SubmitLine("/session");
    s.h.SubmitAndWait("question 1", "t1x3");
    CHECK(row("Session statistics") < row("question 1"));
  }
}

TEST_CASE("Transcript position: another session opens at its end") {
  FullscreenSession s{{ChatTurn(List("a", 60)), ChatTurn(List("b", 60))}};
  s.h.SubmitAndWait("first", "ax60");
  const std::string first = s.h.channel->Snapshot().session_locator;
  s.h.SubmitLine("/new");
  s.h.SubmitAndWait("second", "bx60");
  s.h.Type(kPageUpKey);
  s.h.Type(kPageUpKey);
  REQUIRE_FALSE(s.h.vt.Contains("bx60"));
  REQUIRE(s.h.channel
              ->Submit(pike::session::SessionCommand{
                  pike::session::ResumeSession{.session_path_or_id = first}})
              .has_value());
  REQUIRE(s.h.WaitUntil([&] { return s.h.vt.Contains("ax"); }));
  CHECK(s.h.vt.Contains("ax60"));
}

TEST_CASE("Transcript position: quitting prints every turn") {
  constexpr std::size_t kTurns = 20;
  FullscreenSession s{ListAnswers(kTurns, 5)};
  RunListTurns(s.h, kTurns, 5);
  s.h.vt.ClearRawOutput();
  s.h.SubmitLine("/quit");
  s.h.session->Stop();
  CHECK(CountSubstr(s.h.vt.RawOutput(), "question ") == kTurns);
  CHECK(CountSubstr(s.h.vt.RawOutput(), "x1 tail") == kTurns);
}

TEST_CASE("Transcript position: an answer keeps its place once it is written") {
  // Written, the thinking wraps two columns further right.
  std::string paragraph = "think";
  while (paragraph.size() < 82) paragraph += " abcde";
  std::string thinking = paragraph;
  for (int i = 0; i < 4; ++i) thinking += "\n\n" + paragraph;
  LiveSession s{thinking, 40, 24};
  SUBCASE("below hidden thinking") {}
  SUBCASE("below open thinking") { s.h.Type(kThinkingKey); }
  s.Ask("go", "livex40");
  s.h.Type(kPageUpKey);
  const std::string top = s.h.vt.Row(0);
  REQUIRE(top.contains("livex"));
  DragOver(s.h, "livex20");
  REQUIRE_FALSE(s.h.channel->Snapshot().turn_settled());
  s.h.WaitSettled();
  CHECK(s.h.vt.Row(0).substr(0, 14) == top.substr(0, 14));
  CHECK(CopySelection(s.h) == "livex20");
}

TEST_CASE("Transcript position: a notice stays below what it came up under") {
  LiveSession s{"", 5, 50};
  SUBCASE("in the first turn") {}
  SUBCASE("in a later one") {
    s.h.SubmitLine("an earlier one");
    s.h.WaitSettled("done");
  }
  s.Ask("the question", "livex5");
  s.h.SubmitLine("/session");
  REQUIRE(s.h.vt.Contains("Session statistics"));
  REQUIRE_FALSE(s.h.channel->Snapshot().turn_settled());
  const auto notice_is_last = [&] {
    std::string last;
    for (int y = 0; y < s.h.vt.Rows(); ++y) {
      const std::string row = s.h.vt.Row(y);
      if (row.contains("the question") || row.contains("livex5") ||
          row.contains("done") || row.contains("Session statistics")) {
        last = row;
      }
    }
    return last.contains("Session statistics");
  };
  CHECK(notice_is_last());
  s.h.WaitSettled("done");
  CHECK(notice_is_last());
  // What comes next goes below it.
  s.Ask("one more", "livex5");
  s.h.WaitSettled();
  const auto notice = s.h.vt.FindCell("Session statistics");
  const auto next = s.h.vt.FindCell("one more");
  REQUIRE(notice.has_value());
  REQUIRE(next.has_value());
  CHECK(notice->first < next->first);
}

TEST_CASE("Transcript position: new answers are followed") {
  SUBCASE("after a search at the end is closed") {
    FullscreenSession s{ListAnswers(3, 25)};
    RunListTurns(s.h, 2, 25);
    s.h.Type(kSearchKey);
    s.h.Type("t2x20");
    REQUIRE(s.h.vt.Contains("1/1"));
    s.h.Type(kEscapeKey);
    CHECK_FALSE(s.h.vt.Contains("Jump to latest"));
    s.h.SubmitLine("question 3");
    s.h.WaitSettled();
    CHECK(s.h.vt.Contains("t3x25"));
  }
  SUBCASE("after a resize shows the whole transcript") {
    FullscreenSession s{
        {ChatTurn(Words("word", 200)), ChatTurn(List("b", 60))}, 60, 24};
    s.h.SubmitAndWait("go", "word200");
    s.h.Type(kPageUpKey);
    REQUIRE_FALSE(s.h.vt.Contains("word200"));
    Resize(s.h, 200, 40);
    REQUIRE(s.h.vt.Contains("word1 "));
    REQUIRE(s.h.vt.Contains("word200"));
    CHECK_FALSE(s.h.vt.Contains("Jump to latest"));
    s.h.SubmitLine("go on");
    s.h.WaitSettled();
    CHECK(s.h.vt.Contains("bx60"));
  }
}

TEST_CASE("Transcript position: a wide terminal does not lose the place") {
  FullscreenSession s{{ChatTurn(Words("word", 200))}, 60, 24};
  s.h.SubmitAndWait("go", "word200");
  s.h.Type(kWheelUp);
  s.h.Type(kWheelUp);
  const std::string top = s.h.vt.Row(0);
  Resize(s.h, 200, 40);
  REQUIRE(s.h.vt.Contains("word1 "));
  REQUIRE(s.h.vt.Contains("word200"));
  Resize(s.h, 60, 24);
  CHECK(s.h.vt.Row(0) == top);
}

TEST_CASE("Transcript position: a resize to the end does not follow it") {
  FullscreenSession s{
      {ChatTurn(List("a", 60)), ChatTurn(List("b", 60))}, 90, 20};
  s.h.SubmitAndWait("go", "ax60");
  s.h.Type(kWheelUp);
  REQUIRE_FALSE(s.h.vt.Contains("ax60"));
  Resize(s.h, 91, 30);
  REQUIRE(s.h.vt.Contains("ax60"));
  s.h.SubmitLine("go on");
  s.h.WaitSettled();
  CHECK(s.h.vt.Contains("ax60"));
  CHECK_FALSE(s.h.vt.Contains("bx60"));
}
