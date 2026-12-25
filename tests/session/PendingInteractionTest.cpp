// An Interaction Request leaves the Read Model when it is resolved, and not
// because a Prompt Run started or ended: the queue behind it still waits for
// the answer.
#include "PropertyTest.hpp"
#include "TestDsl.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;
using namespace std::chrono_literals;

}  // namespace

TEST_CASE("Interaction Request: an MCP question outlives the Prompt Run") {
  TempDir ws;
  EventLoop loop;
  ToolPipeline pipeline{loop, {.workspace_root = ws.Path()}};
  const auto ask_later = [](std::string id) {
    return ToolTurn({ToolCall{.id = std::move(id),
                              .name = "mcp__srv__ask_later",
                              .arguments = "{}"}});
  };
  auto models = ModelRuntime::CreateMock(
      {.turns = {ask_later("a"), TextTurn("one"), TextTurn("two"),
                 ask_later("b"), TextTurn("three")}});
  auto spec = SessionOpenSpec::InMemory("questions");
  spec.cwd = ws.Path();
  auto opened = SessionCoordinator::Open(
      loop, models, pipeline,
      {.model = "mock-model",
       .provider = "mock",
       .mcp = {.mode = SessionMcpMode::kExplicitOnly,
               .explicit_servers = {MakeFakeStdioMcpServer("srv",
                                                           "questions")}},
       .execution_policy = ExecutionPolicy::FullAccess(),
       .allow_interactions = true},
      spec);
  REQUIRE(opened.has_value());
  SessionCoordinator& session = **opened;
  REQUIRE(WaitForMcpStartup(loop, session, 5s).has_value());
  int asked = 0;
  const auto watch = OnPatch<InteractionOpened>(
      session, [&](const InteractionOpened&) { ++asked; });
  const auto pending = [&]() {
    return session.Snapshot().pending_interactions;
  };
  // The server may ask just before or just after the run ends.
  const auto run = [&](std::string prompt, int asked_by_then) {
    REQUIRE(session.Submit(SubmitPrompt{std::move(prompt)}).has_value());
    REQUIRE(PumpUntil(
        loop,
        [&]() { return session.turn_settled() && asked == asked_by_then; },
        5s));
  };
  const auto answer = [&]() {
    return session
        .Submit(ResolveInteraction{
            .interaction_id = pending().at(0).interaction_id,
            .resolution =
                McpElicitationResolution{
                    .response = {.action = McpElicitationAction::kDecline}}})
        .has_value();
  };

  run("one", 1);  // The run ends with the question open.
  REQUIRE(pending().size() == 1U);
  const std::string first = pending()[0].interaction_id;
  run("two", 1);  // Another one starts and ends.
  REQUIRE(pending().size() == 1U);
  CHECK(pending()[0].interaction_id == first);
  CHECK(answer());
  CHECK(pending().empty());

  run("three", 2);  // The next question gets its turn.
  REQUIRE(pending().size() == 1U);
  CHECK(pending()[0].interaction_id != first);
  // Nothing runs, and still InterruptRun takes the question away.
  REQUIRE(session.Submit(InterruptRun{}).has_value());
  CHECK(pending().empty());
}

TEST_CASE("Property: only its resolution closes an Interaction Request") {
  enum class Op : std::uint8_t { kAdmit = 0, kFinish, kOpen, kResolve };
  constexpr std::array<std::string_view, 4> kNames = {"admit", "finish", "open",
                                                      "resolve"};
  property::Property<Op> property;
  property.print = [&](Op op) {
    return std::string{kNames[static_cast<std::size_t>(op)]};
  };
  property.run = [](const std::vector<Op>& ops) -> std::optional<std::string> {
    ReadModelBase base;
    int opened = 0;
    bool open = false;  // The model: the queue opens one at a time.
    const auto apply = [&](ReadModelPatchPayload payload) {
      base = ApplyReadModelPatch(
          base, {.revision = base.revision + 1, .payload = std::move(payload)});
    };
    for (const Op op : ops) {
      const std::string current = "int_" + std::to_string(opened);
      if (op == Op::kAdmit) {
        apply(PromptAdmitted{.prompt = "p", .turn_id = "t"});
      } else if (op == Op::kFinish) {
        apply(RunFinished{.turn_id = "t"});
      } else if (op == Op::kOpen && !open) {
        open = true;
        apply(InteractionOpened{
            .interaction = {.interaction_id =
                                "int_" + std::to_string(++opened)}});
      } else if (op == Op::kResolve && open) {
        open = false;
        apply(InteractionResolved{.interaction_id = current});
      }
      if (base.pending_interactions.size() != (open ? 1U : 0U)) {
        return "shows " + std::to_string(base.pending_interactions.size()) +
               " requests, " + (open ? "one is" : "none is") + " open";
      }
    }
    return std::nullopt;
  };
  property::CheckExhaustive<Op>(
      property, {Op::kAdmit, Op::kFinish, Op::kOpen, Op::kResolve},
      {.depth = 5});
}
