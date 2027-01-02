#include "TestDsl.hpp"

#include <fstream>
#include <cstddef>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace history_replay_test {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;

// One line per message, naming what the provider will see of it.
std::vector<std::string> Sent(const InferenceRequest& request) {
  std::vector<std::string> out;
  for (const ModelMessage& m : request.messages) {
    if (m.role == MessageRole::kTool) {
      out.push_back("result " + m.tool_call_id + ": " + m.content);
      continue;
    }
    std::string line = m.role == MessageRole::kUser ? "user" : "assistant";
    if (m.blocks.empty()) line += " text:" + m.content;
    for (const AssistantBlock& b : m.blocks) {
      if (const auto* text = std::get_if<TextBlock>(&b)) {
        line += " text:" + text->text;
        if (!text->signature.empty()) line += "+" + text->signature;
      } else if (const auto* th = std::get_if<ThinkingBlock>(&b)) {
        line += " thinking:" + th->thinking + "+" + th->signature;
      } else if (const auto* call = std::get_if<ToolUseBlock>(&b)) {
        line += " call:" + call->id;
        if (!call->item_id.empty()) line += "+" + call->item_id;
      }
    }
    out.push_back(line);
  }
  return out;
}

MockTurn ThinkThenCall() {
  return ToolTurn({ReasoningDelta{"plan"}, ThinkingSignature{"sig-a"},
                   ToolCall{.id = "functions.read:0",
                            .name = "read",
                            .arguments = R"({"path":"a.txt"})",
                            .item_id = "fc_1"}});
}

MockTurn SignedAnswer() {
  return {.events = {ReasoningDelta{"so"}, ThinkingSignature{"sig-b"},
                     TextDelta{"done"}, TextSignature{"sig-c"},
                     StreamFinished{.reason = FinishReason::kStop}}};
}

TEST_CASE("History replay: thinking stays with the model that produced it") {
  EventLoop loop;
  TempDir ws;
  WriteFile(ws.Path() + "/a.txt", "alpha\n");
  tools::ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  auto models = ModelRuntime::CreateMock(
      {.turns = {ThinkThenCall(), SignedAnswer(), TextTurn("b1"),
                 TextTurn("a2")},
       .models = {{.id = "m", .provider = "a"}, {.id = "m", .provider = "b"}}});
  auto c =
      OpenInMemorySession(loop, models, pipe, "s-switch", {.model = "a/m"});
  REQUIRE(PromptSync(loop, *c, "q1").has_value());

  REQUIRE(c->Submit(SwitchModel{.model = "b/m"}).has_value());
  REQUIRE(PromptSync(loop, *c, "q2").has_value());
  REQUIRE(c->Submit(SwitchModel{.model = "a/m"}).has_value());
  REQUIRE(PromptSync(loop, *c, "q3").has_value());

  const auto requests = models.Inference().RecordedRequests();
  REQUIRE(requests.size() == 4U);
  CHECK(Sent(requests[2]) ==
        std::vector<std::string>{"user text:q1",
                                 "assistant call:functions_read_0",
                                 "result functions_read_0: alpha\n",
                                 "assistant text:done", "user text:q2"});
  // Nothing is lost for the first model.
  CHECK(Sent(requests[3]) ==
        std::vector<std::string>{
            "user text:q1",
            "assistant thinking:plan+sig-a call:functions.read:0+fc_1",
            "result functions.read:0: alpha\n",
            "assistant thinking:so+sig-b text:done+sig-c", "user text:q2",
            "assistant text:b1", "user text:q3"});
}

TEST_CASE("History replay: a call that a crash left open gets a result") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  WriteFile(ws.Path() + "/a.txt", "alpha\n");
  tools::ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  std::string path;
  {
    auto models = ModelRuntime::CreateMock(
        {.turns = {ToolTurn({ToolCall{.id = "c1",
                                      .name = "read",
                                      .arguments = R"({"path":"a.txt"})"},
                             ToolCall{.id = "c2",
                                      .name = "read",
                                      .arguments = R"({"path":"a.txt"})"}}),
                   TextTurn("done")}});
    auto c = OpenDurableSession(loop, models, pipe,
                                SessionOpenSpec::New("cut", sdir.path()),
                                {.model = "mock-model"});
    REQUIRE(PromptSync(loop, *c, "q1").has_value());
    path = c->Snapshot().session_locator;
  }
  // The process died after it stored the first of the two results.
  const std::string whole = ReadFileToString(path).value_or("");
  const std::size_t second = whole.find(R"("tool_call_id":"c2")");
  REQUIRE(second != std::string::npos);
  std::ofstream{path, std::ios::trunc}
      << whole.substr(0, whole.rfind('\n', second) + 1);

  auto models = ModelRuntime::CreateMock(
      {.turns = {TextTurn("again"), TextTurn("more")}});
  auto c = OpenDurableSession(loop, models, pipe,
                              SessionOpenSpec::Open(path, sdir.path()),
                              {.model = "mock-model"});
  REQUIRE(PromptSync(loop, *c, "q2").has_value());
  REQUIRE(PromptSync(loop, *c, "q3").has_value());
  const std::vector<std::string> first{
      "user text:q1", "assistant call:c1 call:c2", "result c1: alpha\n",
      "result c2: Tool result missing; outcome unknown — the call may have "
      "taken effect.",
      "user text:q2"};
  const auto requests = models.Inference().RecordedRequests();
  REQUIRE(requests.size() == 2U);
  CHECK(Sent(requests[0]) == first);
  // Typed effect facts are preserved on both answered and missing results.
  CHECK(requests[0].messages[2].tool_effect ==
        std::optional<ToolEffect>{ToolEffect::kDefinitelyNoEffect});
  CHECK(requests[0].messages[3].tool_effect ==
        std::optional<ToolEffect>{ToolEffect::kUnknown});
  // The same prefix again, so the provider's cache still matches.
  std::vector<std::string> next = Sent(requests[1]);
  REQUIRE(next.size() > first.size());
  next.resize(first.size());
  CHECK(next == first);
}

}  // namespace history_replay_test
