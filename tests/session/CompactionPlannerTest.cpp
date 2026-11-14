#include <doctest/doctest.h>

#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/ProviderAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/CompactionPlanner.hpp>
#include <pike/session/ConversationRecord.hpp>
#include <pike/support/EventLoop.hpp>

#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::session::AssistantTurnRecord;
using pike::session::CompactionBoundaryRecord;
using pike::session::CompactionPlanner;
using pike::session::ConversationRecord;
using pike::session::ToolCallRecord;
using pike::session::ToolExecutionRecord;
using pike::session::UserPromptRecord;

}  // namespace

TEST_CASE("CompactionPlanner: a plan counts every compacted record and keeps recent context") {
  CompactionPlanner::Config config;
  config.max_record_bytes = 64;
  config.max_digest_bytes = 180;
  config.max_summary_bytes = 200;
  const CompactionPlanner planner{config};

  const std::vector<ConversationRecord> records{
      UserPromptRecord{.text = "ancient request that should fall out"},
      AssistantTurnRecord{.text = "ancient answer"},
      UserPromptRecord{.text = "recent request"},
      AssistantTurnRecord{
          .text = "recent answer",
          .tool_calls = {ToolCallRecord{.id = "c1",
                                        .name = "read_file",
                                        .arguments = R"({"path":"a.txt"})"}},
      },
      ToolExecutionRecord{.tool_call_id = "c1",
                          .tool_name = "read_file",
                          .arguments_json = R"({"path":"a.txt"})",
                          .success = true,
                          .content = "file contents"},
  };

  const auto plan = planner.Plan(records);
  REQUIRE(plan.has_value());
  CHECK(plan->compacted_record_count == records.size());
  CHECK(plan->transcript_digest.find("recent request") != std::string::npos);
  CHECK(plan->transcript_digest.find("file contents") != std::string::npos);
  CHECK(plan->transcript_digest.find("ancient request") == std::string::npos);
  CHECK(plan->transcript_digest.find("[Earlier records omitted]") !=
        std::string::npos);
  CHECK(!plan->fallback_summary.empty());
  CHECK(plan->fallback_summary.size() <= config.max_summary_bytes);
  CHECK(plan->fallback_summary.find("recent request") != std::string::npos);
}

TEST_CASE("CompactionPlanner: a prior compaction summary is itself compactable") {
  const CompactionPlanner planner;
  const std::vector<ConversationRecord> records{
      CompactionBoundaryRecord{.summary = "previous summary",
                               .compacted_record_count = 10},
      UserPromptRecord{.text = "continue"},
      AssistantTurnRecord{.text = "working"},
  };

  const auto plan = planner.Plan(records);
  REQUIRE(plan.has_value());
  CHECK(plan->compacted_record_count == 3);
  CHECK(plan->transcript_digest.find("previous summary") != std::string::npos);
  CHECK(plan->transcript_digest.find("continue") != std::string::npos);
}

TEST_CASE("CompactionPlanner: empty input is rejected") {
  const CompactionPlanner planner;
  const std::vector<ConversationRecord> records;
  const auto plan = planner.Plan(records);
  REQUIRE(!plan.has_value());
  CHECK(plan.error().code == pike::ErrorCode::kInvalidArgument);
}

TEST_CASE("CompactionPlanner: provider summarizer reuses the Provider Adapter") {
  pike::EventLoop loop;
  MockScript script;
  script.turns = {MockTurn{
      .events = {TextDelta{.text = "Compacted summary. "},
                 TextDelta{.text = "Next step is to edit a.txt."},
                 StreamFinished{.reason = FinishReason::kStop}}}};
  MockAdapter adapter{std::move(script)};

  const CompactionPlanner planner;
  const std::vector<ConversationRecord> records{
      UserPromptRecord{.text = "please edit the file"},
      AssistantTurnRecord{.text = "reading it"},
  };
  const auto plan = planner.Plan(records);
  REQUIRE(plan.has_value());

  const auto summary = pike::session::SummarizeWithProvider(
      adapter, *plan, "mock-model");
  REQUIRE(summary.has_value());
  CHECK(*summary == "Compacted summary. Next step is to edit a.txt.");

  REQUIRE(adapter.Requests().size() == 1);
  CHECK(adapter.Requests()[0].model == "mock-model");
  CHECK(adapter.Requests()[0].tools.empty());
  CHECK(adapter.Requests()[0].system.find("summar") != std::string::npos);
  REQUIRE(adapter.Requests()[0].messages.size() == 1);
  CHECK(adapter.Requests()[0].messages[0].content.find("please edit the file") !=
        std::string::npos);
}

TEST_CASE("CompactionPlanner: provider summarizer propagates structured failures") {
  pike::EventLoop loop;
  MockTurn failing;
  failing.terminal_error =
      pike::MakeError(pike::ErrorCode::kUpstreamServerError, "summarizer down")
          .WithSysOrHttpCode(503);
  MockScript script;
  script.turns = {std::move(failing)};
  MockAdapter adapter{std::move(script)};

  const CompactionPlanner planner;
  const std::vector<ConversationRecord> records{
      UserPromptRecord{.text = "context"}};
  const auto plan = planner.Plan(records);
  REQUIRE(plan.has_value());

  const auto summary = pike::session::SummarizeWithProvider(
      adapter, *plan, "mock-model");
  REQUIRE(!summary.has_value());
  CHECK(summary.error().code == pike::ErrorCode::kUpstreamServerError);
}
