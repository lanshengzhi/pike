#include <doctest/doctest.h>

#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/ProviderAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/CompactionPlanner.hpp>
#include <pike/session/ConversationRecord.hpp>
#include <pike/support/EventLoop.hpp>

#include <chrono>
#include <cstddef>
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
using pike::session::CompactionEntry;
using pike::session::CompactionPlanner;
using pike::session::CompactionPlanOptions;
using pike::session::ConversationRecord;
using pike::session::ToolCallRecord;
using pike::session::ToolExecutionRecord;
using pike::session::UserPromptRecord;

struct Identified {
  std::string id{};
  ConversationRecord record{};
};

std::vector<CompactionEntry> Entries(const std::vector<Identified>& records) {
  std::vector<CompactionEntry> entries;
  entries.reserve(records.size());
  for (const Identified& record : records) {
    entries.push_back(CompactionEntry{
        .record_id = record.id,
        .record = &record.record,
    });
  }
  return entries;
}

}  // namespace

TEST_CASE(
    "CompactionPlanner: keeps recent records and counts the replaced prefix") {
  CompactionPlanner::Config config;
  config.keep_recent_tokens = 20;
  config.max_record_bytes = 64;
  config.max_digest_bytes = 60;
  config.max_summary_bytes = 200;
  const CompactionPlanner planner{config};

  const std::vector<Identified> records{
      {"r0", UserPromptRecord{.text = "ancient request that should fall out"}},
      {"r1", AssistantTurnRecord{.text = "ancient answer"}},
      {"r2", UserPromptRecord{.text = "recent request"}},
      {"r3",
       AssistantTurnRecord{
           .text = "recent answer",
           .tool_calls = {ToolCallRecord{
               .id = "c1", .name = "read", .arguments = R"({"path":"a.txt"})"}},
       }},
      {"r4", ToolExecutionRecord{.tool_call_id = "c1",
                                 .tool_name = "read",
                                 .arguments_json = R"({"path":"a.txt"})",
                                 .success = true,
                                 .content = "file contents"}},
  };
  const std::vector<CompactionEntry> entries = Entries(records);

  const auto plan = planner.Plan(entries);
  REQUIRE(plan.has_value());
  CHECK(plan->has_candidates());
  CHECK(plan->compacted_record_count == 3);
  CHECK(plan->kept_record_count == 2);
  CHECK(plan->first_kept_record_id == "r3");
  CHECK(plan->transcript_digest.find("recent request") != std::string::npos);
  CHECK(plan->transcript_digest.find("ancient request") == std::string::npos);
  CHECK(!plan->fallback_summary.empty());
  CHECK(plan->fallback_summary.size() <= config.max_summary_bytes);
  CHECK(plan->fallback_summary.find("recent request") != std::string::npos);
  CHECK(plan->max_summary_tokens >= 256);
}

TEST_CASE("CompactionPlanner: the cut never lands on a tool result") {
  CompactionPlanner::Config config;
  config.keep_recent_tokens = 12;
  const CompactionPlanner planner{config};

  const std::vector<Identified> records{
      {"r0", UserPromptRecord{.text = "run the tool"}},
      {"r1",
       AssistantTurnRecord{
           .text = "calling",
           .tool_calls = {ToolCallRecord{
               .id = "c1", .name = "bash", .arguments = "{}"}},
       }},
      {"r2", ToolExecutionRecord{.tool_call_id = "c1",
                                 .tool_name = "bash",
                                 .arguments_json = "{}",
                                 .success = true,
                                 .content = "a very large tool result body"}},
      {"r3", AssistantTurnRecord{.text = "done"}},
  };
  const std::vector<CompactionEntry> entries = Entries(records);

  const auto plan = planner.Plan(entries);
  REQUIRE(plan.has_value());
  REQUIRE(plan->has_candidates());
  REQUIRE(!plan->first_kept_record_id.empty());
  CHECK(plan->first_kept_record_id != "r2");
  // When the retained suffix starts at the assistant answer its tool call and
  // result were summarized together with the earlier prefix.
  if (plan->first_kept_record_id == "r3") {
    CHECK(plan->compacted_record_count == 3);
  }
}

TEST_CASE(
    "CompactionPlanner: an oversized user span is marked as a split turn") {
  CompactionPlanner::Config config;
  config.keep_recent_tokens = 10;
  const CompactionPlanner planner{config};

  const std::vector<Identified> records{
      {"r0", UserPromptRecord{.text = "one very large request body"}},
      {"r1",
       AssistantTurnRecord{
           .text = "first step",
           .tool_calls = {ToolCallRecord{
               .id = "c1", .name = "bash", .arguments = "{}"}},
       }},
      {"r2", ToolExecutionRecord{.tool_call_id = "c1",
                                 .tool_name = "bash",
                                 .arguments_json = "{}",
                                 .success = true,
                                 .content = "a very large tool result body"}},
      {"r3", AssistantTurnRecord{.text = "second step"}},
  };
  const std::vector<CompactionEntry> entries = Entries(records);

  const auto plan = planner.Plan(entries);
  REQUIRE(plan.has_value());
  REQUIRE(plan->has_candidates());
  CHECK(plan->is_split_turn);
  CHECK(plan->first_kept_record_id == "r3");
  CHECK(plan->transcript_digest.find("one very large request body") !=
        std::string::npos);
  CHECK(plan->transcript_digest.find("a very large tool result body") !=
        std::string::npos);
}

TEST_CASE(
    "CompactionPlanner: repeated compaction updates the previous summary") {
  CompactionPlanner::Config config;
  config.keep_recent_tokens = 0;
  const CompactionPlanner planner{config};

  const std::vector<Identified> records{
      {"r0", UserPromptRecord{.text = "old goal"}},
      {"r1", AssistantTurnRecord{.text = "working"}},
      {"r2", CompactionBoundaryRecord{.summary = "prior summary",
                                      .compacted_record_count = 1,
                                      .first_kept_record_id = "r1",
                                      .kept_record_count = 1}},
      {"r3", UserPromptRecord{.text = "continue"}},
      {"r4", AssistantTurnRecord{.text = "new progress"}},
  };
  const std::vector<CompactionEntry> entries = Entries(records);

  const auto plan = planner.Plan(entries);
  REQUIRE(plan.has_value());
  REQUIRE(plan->has_candidates());
  CHECK(plan->previous_summary == "prior summary");
  CHECK(plan->transcript_digest.find("prior summary") == std::string::npos);
  CHECK(plan->transcript_digest.find("working") != std::string::npos);
  CHECK(plan->transcript_digest.find("continue") != std::string::npos);
  CHECK(plan->first_kept_record_id == "r4");
  CHECK(plan->kept_record_count == 1);
}

TEST_CASE("CompactionPlanner: a short context has nothing to replace") {
  CompactionPlanner::Config config;
  config.keep_recent_tokens = 20000;
  const CompactionPlanner planner{config};

  const std::vector<ConversationRecord> records{
      UserPromptRecord{.text = "small"},
      AssistantTurnRecord{.text = "small answer"},
  };
  const auto plan = planner.Plan(records);
  REQUIRE(plan.has_value());
  CHECK(!plan->has_candidates());
  CHECK(plan->transcript_digest.empty());
}

TEST_CASE(
    "CompactionPlanner: overflow force summarizes everything under the keep "
    "budget") {
  CompactionPlanner::Config config;
  config.keep_recent_tokens = 20000;
  const CompactionPlanner planner{config};

  const std::vector<Identified> records{
      {"r0", UserPromptRecord{.text = "prompt"}},
      {"r1", AssistantTurnRecord{.text = "answer"}},
  };
  const std::vector<CompactionEntry> entries = Entries(records);

  const auto plan = planner.Plan(entries, CompactionPlanOptions{.force = true});
  REQUIRE(plan.has_value());
  REQUIRE(plan->has_candidates());
  CHECK(plan->compacted_record_count == 2);
  CHECK(plan->kept_record_count == 0);
  CHECK(plan->first_kept_record_id.empty());
}

TEST_CASE("CompactionPlanner: empty input is rejected") {
  const CompactionPlanner planner;
  const std::vector<ConversationRecord> records;
  const auto plan = planner.Plan(records);
  REQUIRE(!plan.has_value());
  CHECK(plan.error().code == pike::ErrorCode::kInvalidArgument);
}

TEST_CASE(
    "CompactionPlanner: proactive threshold needs a known context window") {
  CompactionPlanner::Config config;
  config.context_window_tokens = 0;
  config.reserve_tokens = 16384;
  CompactionPlanner unknown{config};
  CHECK(!unknown.ProactiveEnabled());
  CHECK(unknown.ContextTokenLimit() == 0);
  CHECK(!unknown.ShouldCompact(1'000'000));

  config.context_window_tokens = 1000;
  config.reserve_tokens = 200;
  CompactionPlanner known{config};
  CHECK(known.ProactiveEnabled());
  CHECK(known.ContextTokenLimit() == 800);
  CHECK(!known.ShouldCompact(800));
  CHECK(known.ShouldCompact(801));

  config.enabled = false;
  CompactionPlanner disabled{config};
  CHECK(!disabled.ProactiveEnabled());
  CHECK(!disabled.ShouldCompact(10'000));

  config.enabled = true;
  config.context_window_tokens = 200;
  config.reserve_tokens = 200;
  CompactionPlanner misconfigured{config};
  CHECK(!misconfigured.ProactiveEnabled());
  CHECK(!misconfigured.ShouldCompact(1'000'000));
}

TEST_CASE(
    "CompactionPlanner: token estimation follows the chars/4 default and is "
    "injectable") {
  CompactionPlanner::Config config;
  CompactionPlanner::Config chars{config};
  CompactionPlanner default_planner{chars};
  CHECK(pike::session::DefaultTokenEstimate("") == 0);
  CHECK(pike::session::DefaultTokenEstimate("abcd") == 1);
  CHECK(pike::session::DefaultTokenEstimate("abcde") == 2);

  CompactionPlanner::Config doubled = chars;
  doubled.token_estimator = [](std::string_view text) {
    return text.size() * 2;
  };
  CompactionPlanner custom{doubled};
  CHECK(custom.EstimateTextTokens("abcd") == 8);
}

TEST_CASE(
    "CompactionPlanner: provider summarizer reuses the Provider Adapter") {
  pike::EventLoop loop;
  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "Compacted summary. "},
                          TextDelta{.text = "Next step is to edit a.txt."},
                          StreamFinished{.reason = FinishReason::kStop}}}};
  MockAdapter adapter{std::move(script)};

  CompactionPlanner::Config config;
  config.keep_recent_tokens = 0;
  const CompactionPlanner planner{config};
  const std::vector<ConversationRecord> records{
      UserPromptRecord{.text = "please edit the file"},
      AssistantTurnRecord{.text = "reading it"},
  };
  auto plan = planner.Plan(records);
  REQUIRE(plan.has_value());
  REQUIRE(plan->has_candidates());
  plan->custom_instructions = "focus on the file path";
  plan->previous_summary = "Earlier summary";

  const auto summary =
      pike::session::SummarizeWithProvider(adapter, *plan, "mock-model");
  REQUIRE(summary.has_value());
  CHECK(*summary == "Compacted summary. Next step is to edit a.txt.");

  REQUIRE(adapter.Requests().size() == 1);
  const pike::ai::InferenceRequest& request = adapter.Requests()[0];
  CHECK(request.model == "mock-model");
  CHECK(request.tools.empty());
  CHECK(request.system.find("compaction summarizer") != std::string::npos);
  CHECK(request.sampling.max_tokens.has_value());
  CHECK(*request.sampling.max_tokens >= 256);
  REQUIRE(request.messages.size() == 1);
  const std::string& prompt = request.messages[0].content;
  CHECK(prompt.find("please edit the file") != std::string::npos);
  CHECK(prompt.find("<previous-summary>") != std::string::npos);
  CHECK(prompt.find("Earlier summary") != std::string::npos);
  CHECK(prompt.find(
            "Additional focus for this summary: focus on the file path") !=
        std::string::npos);
  CHECK(prompt.find("## Goal") != std::string::npos);
  CHECK(prompt.find("## Progress") != std::string::npos);
  CHECK(prompt.find("## Next Steps") != std::string::npos);
  CHECK(prompt.find("## Critical Context") != std::string::npos);
}

TEST_CASE(
    "CompactionPlanner: provider summarizer propagates structured failures") {
  pike::EventLoop loop;
  MockTurn failing;
  failing.terminal_error =
      pike::MakeError(pike::ErrorCode::kUpstreamServerError, "summarizer down")
          .WithSysOrHttpCode(503);
  MockScript script;
  script.turns = {std::move(failing)};
  MockAdapter adapter{std::move(script)};

  CompactionPlanner::Config config;
  config.keep_recent_tokens = 0;
  const CompactionPlanner planner{config};
  const std::vector<ConversationRecord> records{
      UserPromptRecord{.text = "context"}};
  const auto plan = planner.Plan(records, CompactionPlanOptions{.force = true});
  REQUIRE(plan.has_value());
  REQUIRE(plan->has_candidates());

  const auto summary =
      pike::session::SummarizeWithProvider(adapter, *plan, "mock-model");
  REQUIRE(!summary.has_value());
  CHECK(summary.error().code == pike::ErrorCode::kUpstreamServerError);
}

TEST_CASE(
    "CompactionPlanner: TruncateUtf8 never leaves incomplete multibyte "
    "sequences across all byte offsets") {
  // Verify valid UTF-8 for every possible byte cut across 1-, 2-, 3-, and
  // 4-byte UTF-8 code points.
  auto is_valid_utf8 = [](std::string_view s) {
    std::size_t i = 0;
    while (i < s.size()) {
      const unsigned char c = static_cast<unsigned char>(s[i]);
      std::size_t len = 0;
      if ((c & 0x80U) == 0x00U) {
        len = 1;
      } else if ((c & 0xE0U) == 0xC0U) {
        len = 2;
      } else if ((c & 0xF0U) == 0xE0U) {
        len = 3;
      } else if ((c & 0xF8U) == 0xF0U) {
        len = 4;
      } else {
        return false;
      }
      if (i + len > s.size()) {
        return false;
      }
      for (std::size_t k = 1; k < len; ++k) {
        if ((static_cast<unsigned char>(s[i + k]) & 0xC0U) != 0x80U) {
          return false;
        }
      }
      i += len;
    }
    return true;
  };

  // "a" (1B) + "é" (2B) + "中" (3B) + "😀" (4B) + "!" (1B) = 11 bytes.
  const std::string mixed = "a\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80!";
  REQUIRE(mixed.size() == 11);
  REQUIRE(is_valid_utf8(mixed));

  const std::size_t expected_lengths[] = {
      0,   // 0
      1,   // 1: "a"
      1,   // 2: mid-"é" -> "a"
      3,   // 3: "aé"
      3,   // 4: lead of "中" -> "aé"
      3,   // 5: mid-"中" -> "aé"
      6,   // 6: "aé中"
      6,   // 7: lead of "😀" -> "aé中"
      6,   // 8: mid-"😀" -> "aé中"
      6,   // 9: mid-"😀" -> "aé中"
      10,  // 10: "aé中😀"
      11,  // 11: full string
      11,  // 12: beyond end
  };
  for (std::size_t max_bytes = 0; max_bytes <= mixed.size() + 1; ++max_bytes) {
    const std::string truncated = pike::session::TruncateUtf8(mixed, max_bytes);
    CAPTURE(max_bytes);
    CHECK(truncated.size() == expected_lengths[max_bytes]);
    CHECK(truncated.size() <= max_bytes);
    CHECK(mixed.starts_with(truncated));
    CHECK(is_valid_utf8(truncated));
  }
}
