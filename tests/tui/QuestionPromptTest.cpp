// The operator answers an MCP server's question in the editor's place.
#include "TestDsl.hpp"

#include <algorithm>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace question_prompt_test {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;
using namespace pike::test::sse;

constexpr std::string_view kDown = "\x1b[B";
constexpr std::string_view kUp = "\x1b[A";
constexpr std::string_view kLeft = "\x1b[D";
constexpr std::string_view kRight = "\x1b[C";
constexpr std::string_view kPageDown = "\x1b[6~";

// A TUI whose only tool call makes the MCP server `demo` ask something.
struct QuestionHarness {
  ScopedEnv program_status{"PIKE_PROGRAM_STATUS", "1"};
  TuiHarness h;

  static tui::TuiOptions Options(std::string_view message, std::string schema) {
    // A frame of the stdio transport is one line.
    std::ranges::replace(schema, '\n', ' ');
    std::string params = R"({"message":)" + json::QuoteString(message);
    if (!schema.empty()) {
      params += R"(,"requestedSchema":)" + schema;
    }
    tui::TuiOptions opts;
    opts.runtime.spec.mcp_mode = session::SessionMcpMode::kExplicitOnly;
    opts.runtime.spec.explicit_mcp_servers = {MakeFakeStdioMcpServer(
        "demo", "questions", tools::ToolExposure::kDirect, {params + "}"})};
    return opts;
  }

  explicit QuestionHarness(std::string_view schema,
                           std::string_view message = "What now?",
                           int cols = 100, int rows = 40,
                           std::string_view tool = "mcp__demo__ask")
      : h{{ToolCallTurn(
               {{.id = "c1", .name = std::string{tool}, .arguments = "{}"}}),
           ChatTurn("final answer")},
          Options(message, std::string{schema}),
          cols,
          rows} {}
  void Ask() {
    h.SubmitLine("go");
    REQUIRE(h.WaitUntil([&] { return Open(); }));
    REQUIRE(PumpLoopFor(h.channel->Loop(), 510ms).has_value());
  }
  [[nodiscard]] bool Open() const { return h.vt.Contains("demo asks:"); }
  [[nodiscard]] bool Selected(std::string_view row_text) const {
    for (int r = 0; r < h.vt.Rows(); ++r) {
      const auto row = h.vt.Row(r);
      if (row.contains("→ ")) return row.contains(row_text);
    }
    return false;
  }
  // What the server got: the action, and the content if any, sorted by name.
  std::string Reply() {
    h.WaitSettled("final answer");
    CHECK_FALSE(Open());
    const auto snap = h.channel->Snapshot();
    const auto* rec = FindToolRecord(snap, "c1");
    REQUIRE(rec != nullptr);
    const auto reply = ParseJson(rec->content);
    const auto* result = reply.Find("result");
    REQUIRE(result != nullptr);
    std::string out{result->GetString("action").value_or("")};
    if (const auto* content = result->Find("content")) {
      out += " " + json::Write(*content);
    }
    return out;
  }
};

constexpr std::string_view kTwoFields = R"({"type":"object","properties":{
  "name":{"type":"string","description":"Who it is for"},
  "sure":{"type":"boolean"}},"required":["name"]})";

TEST_CASE("Question prompt: the operator fills in a form") {
  QuestionHarness q{R"({"type":"object","properties":{
    "name":{"type":"string","title":"Your name"},
    "count":{"type":"integer","default":3},
    "sure":{"type":"boolean"},
    "level":{"type":"string","enum":["low","mid","high"],"default":"mid"},
    "tags":{"type":"array","items":{"type":"string","enum":["a","b","c"]}}
  },"required":["name"]})"};
  q.Ask();
  CHECK(q.h.vt.Contains("Waiting for an answer"));
  CHECK(q.h.vt.Contains("What now?"));
  CHECK(q.h.vt.Contains("Your name *"));
  CHECK(q.Selected("Your name"));
  q.h.Type("Ada\r");
  CHECK(q.Selected("count"));
  q.h.Type(
      "\x7f"
      "12\r");  // replaces the default 3
  CHECK(q.Selected("sure"));
  q.h.Type(" \r");
  CHECK(q.h.vt.Contains("true"));
  CHECK(q.Selected("level"));
  q.h.Type(std::string{kRight} + "\r");
  CHECK(q.Selected("tags"));
  q.h.Type(" " + std::string{kRight} + std::string{kRight} + " \r");
  CHECK(q.h.vt.Contains("a, c"));
  CHECK(q.Selected("Submit"));
  CHECK(q.Open());  // Nothing is sent before the operator could look it over.
  q.h.Type("\r");
  CHECK(
      q.Reply() ==
      R"(accept {"count":12,"level":"high","name":"Ada","sure":true,"tags":["a","c"]})");
}

TEST_CASE("Question prompt: answers can be changed before they are sent") {
  QuestionHarness q{kTwoFields};
  q.Ask();
  q.h.Type("Adaa\r");
  q.h.Type(std::string{kUp} + "\x7f");
  q.h.Type(std::string{kDown} + std::string{kLeft} + std::string{kDown});
  CHECK(q.Selected("Submit"));
  q.h.Type("\r");
  CHECK(q.Reply() == R"(accept {"name":"Ada","sure":false})");
}

TEST_CASE("Question prompt: each way out gives its answer") {
  QuestionHarness q{kTwoFields};
  q.Ask();
  q.h.Type("half an ans");
  SUBCASE("Esc cancels") {
    q.h.Type("\x1b");
    CHECK(q.Reply() == "cancel");
  }
  SUBCASE("Decline declines") {
    q.h.Type(std::string{kUp});  // wraps around to the last row
    CHECK(q.Selected("Decline"));
    q.h.Type("\r");
    CHECK(q.Reply() == "decline");
  }
  SUBCASE("Ctrl+C interrupts the run") {
    q.h.Type("\x03");
    REQUIRE(q.h.WaitUntil([&] {
      const auto s = q.h.channel->Snapshot();
      return s.turn_settled() &&
             s.last_outcome == session::RunOutcome::kAborted;
    }));
    CHECK_FALSE(q.Open());
  }
}

TEST_CASE("Question prompt: a wrong answer is not sent") {
  QuestionHarness q{R"({"type":"object","properties":{
    "name":{"type":"string"},
    "count":{"type":"integer","minimum":1}},"required":["name"]})"};
  q.Ask();
  q.h.Type(std::string{kDown} + "0" + std::string{kDown} + "\r");
  CHECK(q.Selected("name"));
  CHECK(q.h.vt.Contains("needs an answer"));
  q.h.Type("x");
  CHECK_FALSE(q.h.vt.Contains("needs an answer"));
  q.h.Type(std::string{kDown} + std::string{kDown} + "\r");
  CHECK(q.Selected("count"));
  CHECK(q.h.vt.Contains("must be at least 1"));
  q.h.Type(
      "\x7f"
      "5\r\r");
  CHECK(q.Reply() == R"(accept {"count":5,"name":"x"})");
}

TEST_CASE("Question prompt: a question without fields is a yes or no") {
  std::string_view schema;
  SUBCASE("no schema") {}
  SUBCASE("no properties") { schema = R"({"type":"object","properties":{}})"; }
  QuestionHarness q{schema, "Really delete it?"};
  q.Ask();
  CHECK(q.h.vt.Contains("Really delete it?"));
  CHECK(q.Selected("Decline"));
  q.h.Type(std::string{kUp});
  CHECK(q.Selected("Accept"));
  q.h.Type("\r");
  CHECK(q.Reply() == "accept {}");
}

TEST_CASE("Question prompt: a form it cannot show can still be refused") {
  QuestionHarness q{
      R"({"type":"object","properties":{"where":{"type":"object"}}})"};
  q.Ask();
  CHECK(q.h.vt.Contains("cannot be answered here"));
  CHECK(q.h.vt.Contains("where"));
  CHECK_FALSE(q.h.vt.Contains("Submit"));
  CHECK_FALSE(q.h.vt.Contains("Accept"));
  q.h.Type("\r");
  CHECK(q.Reply() == "decline");
}

TEST_CASE("Question prompt: the selected field explains itself") {
  QuestionHarness q{R"({"type":"object","properties":{
    "mail":{"type":"string","format":"email","description":"For the receipt"},
    "code":{"type":"string","pattern":"^[A-Z]+$","maxLength":4},
    "level":{"type":"string","enum":["low","mid","high"]}}})"};
  q.Ask();
  CHECK(q.h.vt.Contains("For the receipt"));
  CHECK(q.h.vt.Contains("email"));
  CHECK_FALSE(q.h.vt.Contains("^[A-Z]+$"));
  q.h.Type(kDown);
  CHECK_FALSE(q.h.vt.Contains("For the receipt"));
  CHECK(q.h.vt.Contains("^[A-Z]+$"));
  CHECK(q.h.vt.Contains("at most 4"));
  q.h.Type(kDown);
  CHECK(q.h.vt.Contains("low  mid  high"));
}

TEST_CASE("Question prompt: what the server wrote cannot pass for the prompt") {
  QuestionHarness q{
      R"({"type":"object","properties":{
        "a\nb":{"type":"string","title":"two\nlines\u001b[2J"}}})",
      "Hello\x1b]52;c;ZXZpbA==\x07\n→ Submit\nDecline\na\tb"};
  q.Ask();
  // The message stands behind a bar, which no text of the server can leave.
  CHECK(q.h.vt.Contains("\n│ → Submit"));
  CHECK(q.h.vt.Contains("\n│ Decline"));
  CHECK(q.h.vt.Contains("\n│ a   b"));  // the terminal gets no tab
  CHECK(q.h.vt.Contains(R"(two\x0alines\x1b[2J)"));
  for (const auto& osc : q.h.vt.OscPayloads()) CheckLacks(osc, "ZXZpbA==");
}

TEST_CASE("Question prompt: a long question and a long form fit the screen") {
  std::string message = "line-0";
  for (int i = 1; i < 40; ++i) message += "\nline-" + std::to_string(i);
  std::string properties;
  for (int i = 0; i < 30; ++i) {
    if (i > 0) properties += ",";
    properties += R"("field-)" + std::to_string(i) + R"(":{"type":"string"})";
  }
  QuestionHarness q{R"({"type":"object","properties":{)" + properties + "}}",
                    message, 80, 24};
  q.Ask();
  CHECK(q.h.vt.Contains("line-0"));
  CHECK(q.h.vt.Contains("lines hidden (0 above"));
  CHECK(q.Selected("field-0"));
  CHECK(q.h.vt.Contains("(1/30)"));
  CHECK(q.h.vt.Contains("Submit"));
  const auto top = q.h.vt.FindCell("Waiting for an answer");
  REQUIRE(top.has_value());
  CHECK(top->first >= 24 - 18);  // the transcript stays in sight
  for (int i = 0; i < 40; ++i) q.h.Type(kPageDown);
  CHECK(q.h.vt.Contains("line-39"));
  for (int i = 0; i < 20; ++i) q.h.Type(kDown);
  CHECK(q.Selected("field-20"));
  CHECK(q.h.vt.Contains("(21/30)"));
}

TEST_CASE("Question prompt: nothing the server wrote is out of reach") {
  // Each of them is longer than its place in the form.
  const std::string wide(28, 'w');
  std::string about = "about-0";
  for (int i = 1; i < 12; ++i) about += "\nabout-" + std::to_string(i);
  std::string options;
  for (int i = 0; i < 12; ++i) {
    if (i > 0) options += ",";
    options += json::QuoteString(wide + "-option-" + std::to_string(i));
  }
  std::string text = "start-";
  for (int i = 0; i < 30; ++i) text += "part" + std::to_string(i) + "-";
  QuestionHarness q{
      R"({"type":"object","properties":{"text":{"type":"string","title":)" +
          json::QuoteString("title " + wide + wide + " ends") +
          R"(,"default":)" + json::QuoteString(text) +
          R"(},"tags":{"type":"array","description":)" +
          json::QuoteString(about) + R"(,"items":{"type":"string","enum":[)" +
          options + R"(]}},"x":{"type":"string"},"y":{"type":"string"}}})",
      "What now?", 80, 24};
  q.Ask();
  // Pages through all the prompt has to say about the selected row.
  const auto read = [&] {
    std::string seen = q.h.vt.ScreenText();
    for (int i = 0; i < 30; ++i) {
      q.h.Type(kPageDown);
      seen += q.h.vt.ScreenText();
      CHECK(q.Open());
      CHECK(q.h.vt.Contains("Waiting for an answer"));
      CHECK(q.h.vt.Contains("What now?"));
      CHECK(q.h.vt.Contains("Decline"));
    }
    return seen;
  };
  CheckContainsAll(read(), {"ends", "start-part0-", "part14-", "part29-"});
  q.h.Type(kDown);
  CheckContainsAll(read(), {"about-0", "about-6", "about-11", "-option-0"});
  for (int i = 0; i < 11; ++i) q.h.Type(kRight);
  CheckContainsAll(read(), {"-option-11"});
}

TEST_CASE("Question prompt: presses that arrive together all count") {
  QuestionHarness q{kTwoFields};
  q.Ask();
  q.h.Type("x\r");
  q.h.Type("  ");  // true, then false
  q.h.Type("\r\r");
  CHECK(q.Reply() == R"(accept {"name":"x","sure":false})");
}

TEST_CASE(
    "Question prompt: it closes when the server takes the question back") {
  QuestionHarness q{kTwoFields, "What now?", 100, 40,
                    "mcp__demo__ask_and_withdraw"};
  q.h.SubmitLine("go");
  q.h.WaitSettled("final answer");
  CHECK_FALSE(q.Open());
  q.h.Type("back in the editor");
  CHECK(q.h.vt.Contains("back in the editor"));
}

TEST_CASE(
    "Question prompt: the draft comes back and the operator is told once") {
  QuestionHarness q{kTwoFields};
  const auto notified = [&] {
    return std::ranges::count(q.h.vt.Notifications(),
                              "pike: waiting for an answer");
  };
  q.h.Type("draft text");
  REQUIRE(q.h.channel->Submit(session::SubmitPrompt{"go"}).has_value());
  REQUIRE(q.h.WaitUntil([&] { return q.Open(); }));
  CHECK_FALSE(q.h.vt.Contains("draft text"));
  CHECK(notified() == 1);
  CheckContainsAll(q.h.vt.LastOscPrefix("7501;state="),
                   {"state=blocked", "kind=question"});
  REQUIRE(PumpLoopFor(q.h.channel->Loop(), 510ms).has_value());
  q.h.Type("typed into the form");
  q.h.Type("\x1b");
  CHECK(q.Reply() == "cancel");
  CHECK(q.h.vt.Contains("draft text"));
  CHECK_FALSE(q.h.vt.Contains("typed into the form"));
  CHECK(notified() == 1);
}

}  // namespace question_prompt_test
