#include <doctest/doctest.h>

#include <pike/ai/InferenceRequest.hpp>
#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/ModelMessage.hpp>
#include <pike/ai/ProviderAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include "ContextCompaction.hpp"
#include "ContextCompiler.hpp"
#include "ConversationHistory.hpp"
#include <pike/session/ConversationRecord.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

pike::Result<std::optional<pike::session::CompactionBoundaryRecord>> CompactNow(
    const pike::session::ContextCompaction& compaction,
    const pike::session::ConversationHistory& history,
    pike::ai::ProviderAdapter& adapter,
    const pike::session::CompactionRequest& request = {}) {
  std::optional<
      pike::Result<std::optional<pike::session::CompactionBoundaryRecord>>>
      out{};
  (void)compaction.StartCompact(
      history, adapter,
      [&out](
          pike::Result<std::optional<pike::session::CompactionBoundaryRecord>>
              res) { out = std::move(res); },
      request);
  return out.has_value()
             ? std::move(*out)
             : pike::Fail(pike::ErrorCode::kInternal,
                          "compaction did not complete synchronously");
}

using pike::ai::FinishReason;
using pike::ai::InferenceRequest;
using pike::ai::MessageRole;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::ModelMessage;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::session::AssistantTurnRecord;
using pike::session::CheckpointRecord;
using pike::session::CompactionBoundaryRecord;
using pike::session::CompactionConfig;
using pike::session::CompactionPlan;
using pike::session::CompactionRequest;
using pike::session::ContextCompaction;
using pike::session::ContextCompiler;
using pike::session::ConversationHistory;
using pike::session::ConversationRecord;
using pike::session::ModelChangeRecord;
using pike::session::ToolCallRecord;
using pike::session::ToolExecutionRecord;
using pike::session::UserPromptRecord;

std::string Append(ConversationHistory& history, ConversationRecord record) {
  auto id = history.Append(std::move(record));
  REQUIRE(id.has_value());
  return *id;
}

MockTurn TextTurn(std::string text) {
  return MockTurn{.events = {TextDelta{.text = std::move(text)},
                             StreamFinished{.reason = FinishReason::kStop}}};
}

bool IsValidUtf8(std::string_view s) {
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
}

}  // namespace

TEST_CASE(
    "ContextCompaction: keeps recent records, bounds digest, and produces a "
    "resumable boundary") {
  CompactionConfig config;
  config.keep_recent_tokens = 20;
  config.max_record_bytes = 64;
  config.max_digest_bytes = 60;
  config.max_summary_bytes = 200;
  const ContextCompaction compaction{config};

  ConversationHistory history{"s-compact-keep"};
  Append(history,
         UserPromptRecord{.text = "ancient request that should fall out"});
  Append(history, AssistantTurnRecord{.text = "ancient answer"});
  Append(history, UserPromptRecord{.text = "recent request"});
  const std::string r3 = Append(
      history,
      AssistantTurnRecord{
          .text = "recent answer",
          .tool_calls = {ToolCallRecord{
              .id = "c1", .name = "read", .arguments = R"({"path":"a.txt"})"}},
      });
  Append(history, ToolExecutionRecord{.tool_call_id = "c1",
                                      .tool_name = "read",
                                      .arguments_json = R"({"path":"a.txt"})",
                                      .success = true,
                                      .content = "file contents"});

  CompactionPlan observed{};
  MockAdapter adapter{MockScript{}};
  const auto result =
      CompactNow(compaction, history, adapter,
                 CompactionRequest{
                     .model = "mock-model",
                     .summarizer = [&observed](const CompactionPlan& plan)
                         -> pike::Result<std::string> {
                       observed = plan;
                       // Returning empty exercises the deterministic fallback
                       // summary.
                       return std::string{};
                     },
                 });
  REQUIRE(result.has_value());
  REQUIRE(result->has_value());

  const CompactionBoundaryRecord& boundary = **result;
  CHECK(boundary.compacted_record_count == 3);
  CHECK(boundary.kept_record_count == 2);
  CHECK(boundary.first_kept_record_id == r3);
  CHECK(observed.transcript_digest.find("recent request") != std::string::npos);
  CHECK(observed.transcript_digest.find("ancient request") ==
        std::string::npos);
  CHECK(!boundary.summary.empty());
  CHECK(boundary.summary.size() <= config.max_summary_bytes);
  CHECK(boundary.summary.find("recent request") != std::string::npos);
  CHECK(observed.max_summary_tokens >= 256);
}

TEST_CASE("ContextCompaction: the cut never lands on a tool result") {
  CompactionConfig config;
  config.keep_recent_tokens = 12;
  const ContextCompaction compaction{config};

  ConversationHistory history{"s-compact-tool-pair"};
  Append(history, UserPromptRecord{.text = "run the tool"});
  Append(history, AssistantTurnRecord{
                      .text = "calling",
                      .tool_calls = {ToolCallRecord{
                          .id = "c1", .name = "bash", .arguments = "{}"}},
                  });
  const std::string r2 = Append(
      history, ToolExecutionRecord{.tool_call_id = "c1",
                                   .tool_name = "bash",
                                   .arguments_json = "{}",
                                   .success = true,
                                   .content = "a very large tool result body"});
  const std::string r3 = Append(history, AssistantTurnRecord{.text = "done"});

  MockAdapter adapter{MockScript{}};
  const auto result = CompactNow(
      compaction, history, adapter,
      CompactionRequest{
          .summarizer = [](const CompactionPlan&) -> pike::Result<std::string> {
            return std::string{"summary"};
          },
      });
  REQUIRE(result.has_value());
  REQUIRE(result->has_value());
  CHECK(!(*result)->first_kept_record_id.empty());
  CHECK((*result)->first_kept_record_id != r2);
  if ((*result)->first_kept_record_id == r3) {
    CHECK((*result)->compacted_record_count == 3);
  }
}

TEST_CASE("ContextCompaction: an oversized user span is marked as split turn") {
  CompactionConfig config;
  config.keep_recent_tokens = 10;
  const ContextCompaction compaction{config};

  ConversationHistory history{"s-compact-split"};
  Append(history, UserPromptRecord{.text = "one very large request body"});
  Append(history, AssistantTurnRecord{
                      .text = "first step",
                      .tool_calls = {ToolCallRecord{
                          .id = "c1", .name = "bash", .arguments = "{}"}},
                  });
  Append(history,
         ToolExecutionRecord{.tool_call_id = "c1",
                             .tool_name = "bash",
                             .arguments_json = "{}",
                             .success = true,
                             .content = "a very large tool result body"});
  const std::string r3 =
      Append(history, AssistantTurnRecord{.text = "second step"});

  CompactionPlan observed{};
  MockAdapter adapter{MockScript{}};
  const auto result =
      CompactNow(compaction, history, adapter,
                 CompactionRequest{
                     .summarizer = [&observed](const CompactionPlan& plan)
                         -> pike::Result<std::string> {
                       observed = plan;
                       return std::string{"split summary"};
                     },
                 });
  REQUIRE(result.has_value());
  REQUIRE(result->has_value());
  CHECK(observed.is_split_turn);
  CHECK((*result)->first_kept_record_id == r3);
  CHECK(observed.transcript_digest.find("one very large request body") !=
        std::string::npos);
  CHECK(observed.transcript_digest.find("a very large tool result body") !=
        std::string::npos);
}

TEST_CASE("ContextCompaction: repeated compaction updates previous summary") {
  CompactionConfig config;
  config.keep_recent_tokens = 0;
  const ContextCompaction compaction{config};

  ConversationHistory history{"s-compact-repeat"};
  Append(history, UserPromptRecord{.text = "old goal"});
  const std::string r1 =
      Append(history, AssistantTurnRecord{.text = "working"});
  Append(history, CompactionBoundaryRecord{.summary = "prior summary",
                                           .compacted_record_count = 1,
                                           .first_kept_record_id = r1,
                                           .kept_record_count = 1});
  Append(history, UserPromptRecord{.text = "continue"});
  const std::string r4 =
      Append(history, AssistantTurnRecord{.text = "new progress"});

  CompactionPlan observed{};
  MockAdapter adapter{MockScript{}};
  const auto result =
      CompactNow(compaction, history, adapter,
                 CompactionRequest{
                     .summarizer = [&observed](const CompactionPlan& plan)
                         -> pike::Result<std::string> {
                       observed = plan;
                       return std::string{"updated summary"};
                     },
                 });
  REQUIRE(result.has_value());
  REQUIRE(result->has_value());
  CHECK(observed.previous_summary == "prior summary");
  CHECK(observed.transcript_digest.find("prior summary") == std::string::npos);
  CHECK(observed.transcript_digest.find("working") != std::string::npos);
  CHECK(observed.transcript_digest.find("continue") != std::string::npos);
  CHECK((*result)->first_kept_record_id == r4);
  CHECK((*result)->kept_record_count == 1);
  CHECK((*result)->compacted_record_count == 2);
}

TEST_CASE(
    "ContextCompaction: aborted/error assistant turns and metadata entries are "
    "skipped for cuts, budgets, and content checks") {
  SUBCASE(
      "never chosen as first_kept_record_id or counted toward keep budget") {
    CompactionConfig config;
    config.keep_recent_tokens = 0;
    const ContextCompaction compaction{config};

    ConversationHistory history{"s-aborted-cut"};
    Append(history, UserPromptRecord{.text = "first prompt"});
    const std::string answer_id =
        Append(history, AssistantTurnRecord{.text = "first answer"});
    const std::string aborted_id = Append(
        history, AssistantTurnRecord{.stop_reason = "aborted",
                                     .error_message = "Request aborted"});

    MockAdapter adapter{MockScript{}};
    const auto result = CompactNow(
        compaction, history, adapter,
        CompactionRequest{
            .summarizer = [](const CompactionPlan&)
                -> pike::Result<std::string> { return std::string{"summary"}; },
        });
    REQUIRE(result.has_value());
    REQUIRE(result->has_value());
    CHECK((*result)->first_kept_record_id != aborted_id);
    CHECK((*result)->first_kept_record_id == answer_id);
    CHECK((*result)->compacted_record_count == 1);
    CHECK((*result)->kept_record_count == 2);
    CHECK((*result)->tokens_before > 0);

    // Committing the boundary and compiling with ContextCompiler agrees on the
    // retained visible suffix (skipping aborted assistant turn).
    Append(history, **result);
    const ContextCompiler compiler;
    const InferenceRequest compiled = compiler.Compile("", history);
    REQUIRE(compiled.messages.size() == 2);
    CHECK(compiled.messages[0].content == "[Compaction summary] summary");
    CHECK(compiled.messages[1].content == "first answer");
  }

  SUBCASE(
      "boundary followed only by aborted/metadata entries has nothing to "
      "compact") {
    CompactionConfig config;
    config.keep_recent_tokens = 0;
    const ContextCompaction compaction{config};

    ConversationHistory history{"s-boundary-then-meta"};
    Append(history, UserPromptRecord{.text = "old"});
    Append(history, CompactionBoundaryRecord{.summary = "existing summary",
                                             .compacted_record_count = 1,
                                             .kept_record_count = 0});
    Append(history, AssistantTurnRecord{.stop_reason = "aborted",
                                        .error_message = "Cancelled"});
    Append(history, CheckpointRecord{.git_tree_sha = "abc123", .label = "cp1"});

    MockAdapter adapter{MockScript{}};
    const auto normal = CompactNow(compaction, history, adapter);
    REQUIRE(normal.has_value());
    CHECK(!normal->has_value());
    CHECK(adapter.Requests().empty());

    const auto forced = CompactNow(compaction, history, adapter,
                                   CompactionRequest{.force = true});
    REQUIRE(forced.has_value());
    CHECK(!forced->has_value());
    CHECK(adapter.Requests().empty());
  }

  SUBCASE(
      "clamping past a prior boundary advances past trailing metadata "
      "entries") {
    CompactionConfig config;
    config.keep_recent_tokens = 15;
    const ContextCompaction compaction{config};

    ConversationHistory history{"s-clamp-skip-meta"};
    Append(history, UserPromptRecord{.text = "ancient"});
    const std::string kept_prior_1 =
        Append(history, UserPromptRecord{.text = "first kept prior prompt"});
    Append(history, AssistantTurnRecord{.text = "second kept prior work"});
    Append(history,
           CompactionBoundaryRecord{.summary = "first summary",
                                    .compacted_record_count = 1,
                                    .first_kept_record_id = kept_prior_1,
                                    .kept_record_count = 2});
    const std::string meta_after = Append(
        history, ModelChangeRecord{.provider = "anthropic", .model_id = "m2"});
    const std::string next_prompt =
        Append(history, UserPromptRecord{.text = "next prompt"});
    Append(history, AssistantTurnRecord{.text = "next answer"});

    MockAdapter adapter{MockScript{}};
    const auto result = CompactNow(
        compaction, history, adapter,
        CompactionRequest{
            .summarizer =
                [](const CompactionPlan&) -> pike::Result<std::string> {
              return std::string{"second summary"};
            },
        });
    REQUIRE(result.has_value());
    REQUIRE(result->has_value());
    if (result->has_value()) {
      CHECK((*result)->first_kept_record_id != meta_after);
      CHECK((*result)->first_kept_record_id == next_prompt);
      CHECK((*result)->compacted_record_count == 2);
      CHECK((*result)->kept_record_count == 2);
    }
  }
}

TEST_CASE("ContextCompaction: short context, force overflow, and empty input") {
  SUBCASE("short context returns nullopt") {
    CompactionConfig config;
    config.keep_recent_tokens = 20000;
    const ContextCompaction compaction{config};

    ConversationHistory history{"s-short"};
    Append(history, UserPromptRecord{.text = "small"});
    Append(history, AssistantTurnRecord{.text = "small answer"});

    MockAdapter adapter{MockScript{}};
    const auto result = CompactNow(compaction, history, adapter);
    REQUIRE(result.has_value());
    CHECK(!result->has_value());
    CHECK(adapter.Requests().empty());
  }

  SUBCASE("overflow force summarizes everything under the keep budget") {
    CompactionConfig config;
    config.keep_recent_tokens = 20000;
    const ContextCompaction compaction{config};

    ConversationHistory history{"s-force"};
    Append(history, UserPromptRecord{.text = "prompt"});
    Append(history, AssistantTurnRecord{.text = "answer"});

    MockAdapter adapter{MockScript{}};
    const auto result = CompactNow(
        compaction, history, adapter,
        CompactionRequest{
            .force = true,
            .summarizer =
                [](const CompactionPlan&) -> pike::Result<std::string> {
              return std::string{"forced summary"};
            },
        });
    REQUIRE(result.has_value());
    REQUIRE(result->has_value());
    CHECK((*result)->compacted_record_count == 2);
    CHECK((*result)->kept_record_count == 0);
    CHECK((*result)->first_kept_record_id.empty());
  }

  SUBCASE("empty history is rejected with kInvalidArgument") {
    const ContextCompaction compaction;
    ConversationHistory history{"s-empty"};
    MockAdapter adapter{MockScript{}};
    const auto result = CompactNow(compaction, history, adapter);
    REQUIRE(!result.has_value());
    CHECK(result.error().code == pike::ErrorCode::kInvalidArgument);
  }
}

TEST_CASE(
    "ContextCompaction: proactive threshold and injectable token estimator") {
  CompactionConfig config;
  config.context_window_tokens = 0;
  config.reserve_tokens = 16384;
  const ContextCompaction unknown{config};
  CHECK(!unknown.ProactiveEnabled());
  CHECK(unknown.ContextTokenLimit() == 0);
  CHECK(!unknown.ShouldCompact(1'000'000));

  config.context_window_tokens = 1000;
  config.reserve_tokens = 200;
  const ContextCompaction known{config};
  CHECK(known.ProactiveEnabled());
  CHECK(known.ContextTokenLimit() == 800);
  CHECK(!known.ShouldCompact(800));
  CHECK(known.ShouldCompact(801));

  InferenceRequest req;
  req.system = "abcd";
  CHECK(known.EstimateRequestTokens(req) == 1);
  req.system = "abcde";
  CHECK(known.EstimateRequestTokens(req) == 2);
  req.system = "";
  CHECK(known.EstimateRequestTokens(req) == 0);

  CompactionConfig custom_cfg = config;
  custom_cfg.token_estimator = [](std::string_view text) {
    return text.size() * 2;
  };
  const ContextCompaction custom{custom_cfg};
  req.system = "abcd";
  CHECK(custom.EstimateRequestTokens(req) == 8);

  config.enabled = false;
  const ContextCompaction disabled{config};
  CHECK(!disabled.ProactiveEnabled());
  CHECK(!disabled.ShouldCompact(10'000));

  config.enabled = true;
  config.context_window_tokens = 200;
  config.reserve_tokens = 200;
  const ContextCompaction misconfigured{config};
  CHECK(!misconfigured.ProactiveEnabled());
  CHECK(!misconfigured.ShouldCompact(1'000'000));
}

TEST_CASE(
    "ContextCompaction: provider summarization sends structured prompt and "
    "propagates failures") {
  SUBCASE("reuses ProviderAdapter with previous summary and custom focus") {
    MockScript script;
    script.turns = {
        MockTurn{.events = {TextDelta{.text = "Compacted summary. "},
                            TextDelta{.text = "Next step is to edit a.txt."},
                            StreamFinished{.reason = FinishReason::kStop}}}};
    MockAdapter adapter{std::move(script)};

    ConversationHistory history{"s-provider-summary"};
    Append(history, UserPromptRecord{.text = "ancient"});
    Append(history, CompactionBoundaryRecord{.summary = "Earlier summary",
                                             .compacted_record_count = 1,
                                             .kept_record_count = 0});
    Append(history, UserPromptRecord{.text = "please edit the file"});
    Append(history, AssistantTurnRecord{.text = "reading it"});

    CompactionConfig config;
    config.keep_recent_tokens = 0;
    const ContextCompaction compaction{config};
    const auto boundary =
        CompactNow(compaction, history, adapter,
                   CompactionRequest{
                       .model = "mock-model",
                       .custom_instructions = "focus on the file path",
                   });
    REQUIRE(boundary.has_value());
    REQUIRE(boundary->has_value());
    CHECK((*boundary)->summary ==
          "Compacted summary. Next step is to edit a.txt.");

    REQUIRE(adapter.Requests().size() == 1);
    const InferenceRequest& request = adapter.Requests()[0];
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

  SUBCASE("propagates structured provider failures unchanged") {
    MockTurn failing;
    failing.terminal_error =
        pike::MakeError(pike::ErrorCode::kUpstreamServerError,
                        "summarizer down")
            .WithSysOrHttpCode(503);
    MockScript script;
    script.turns = {std::move(failing)};
    MockAdapter adapter{std::move(script)};

    ConversationHistory history{"s-provider-fail"};
    Append(history, UserPromptRecord{.text = "context"});

    CompactionConfig config;
    config.keep_recent_tokens = 0;
    const ContextCompaction compaction{config};
    const auto boundary =
        CompactNow(compaction, history, adapter,
                   CompactionRequest{.model = "mock-model", .force = true});
    REQUIRE(!boundary.has_value());
    CHECK(boundary.error().code == pike::ErrorCode::kUpstreamServerError);
  }
}

TEST_CASE(
    "ContextCompaction: summary truncation preserves valid UTF-8 across all "
    "multibyte cut offsets") {
  // "a" (1B) + "é" (2B) + "中" (3B) + "😀" (4B) + "!" (1B) = 11 bytes.
  const std::string mixed = "a\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80!";
  REQUIRE(mixed.size() == 11);
  REQUIRE(IsValidUtf8(mixed));

  const std::size_t expected_lengths[] = {
      1,   // max_summary_bytes=1: "a"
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

  ConversationHistory history{"s-utf8"};
  Append(history, UserPromptRecord{.text = "prompt"});

  for (std::size_t max_bytes = 1; max_bytes <= mixed.size() + 1; ++max_bytes) {
    CompactionConfig config;
    config.keep_recent_tokens = 0;
    config.max_summary_bytes = max_bytes;
    const ContextCompaction compaction{config};

    MockScript script;
    script.turns = {TextTurn(mixed)};
    MockAdapter adapter{std::move(script)};

    const auto boundary =
        CompactNow(compaction, history, adapter,
                   CompactionRequest{.model = "mock-model", .force = true});
    REQUIRE(boundary.has_value());
    REQUIRE(boundary->has_value());
    const std::string& summary = (*boundary)->summary;
    CAPTURE(max_bytes);
    CHECK(summary.size() == expected_lengths[max_bytes - 1]);
    CHECK(summary.size() <= max_bytes);
    CHECK(mixed.starts_with(summary));
    CHECK(IsValidUtf8(summary));
  }
}

TEST_CASE(
    "ContextCompaction: EstimateRequestTokens counts ToolUseBlock, "
    "tool_call_id, and assistant content without TextBlock") {
  CompactionConfig config;
  config.token_estimator = [](std::string_view text) { return text.size(); };
  const ContextCompaction compaction{config};

  // Assistant turn carrying ToolUseBlock (e.g. from ContextEditRecord) +
  // matching kTool response carrying tool_call_id.
  InferenceRequest req;
  req.messages.push_back(pike::ai::ModelMessage{
      .role = pike::ai::MessageRole::kAssistant,
      .content = "plain fallback",
      .blocks = {pike::ai::ThinkingBlock{.thinking = "thought"},
                 pike::ai::ToolUseBlock{.id = "c1",
                                        .name = "read",
                                        .input_json = R"({"path":"foo.txt"})"}},
  });
  req.messages.push_back(pike::ai::ModelMessage{
      .role = pike::ai::MessageRole::kTool,
      .content = "file-data",
      .tool_call_id = "c1",
  });

  const std::size_t expected =
      std::string_view{"thought"}.size() + std::string_view{"read"}.size() +
      std::string_view{R"({"path":"foo.txt"})"}.size() +
      std::string_view{"plain fallback"}.size() +
      std::string_view{"c1"}.size() + std::string_view{"file-data"}.size();
  CHECK(compaction.EstimateRequestTokens(req) == expected);

  // When a TextBlock is present in blocks, message.content is not
  // double-counted.
  req.messages[0].blocks.push_back(
      pike::ai::TextBlock{.text = "plain fallback"});
  CHECK(compaction.EstimateRequestTokens(req) == expected);
}

TEST_CASE(
    "ContextCompaction: fixed vision budget per ImageBlock and full tool "
    "schema accounting in ShouldCompact and StartCompact") {
  CompactionConfig config;
  config.context_window_tokens = 10'000;
  config.reserve_tokens = 2'000;  // ContextTokenLimit() == 8,000
  config.keep_recent_tokens = 1'200;
  const ContextCompaction compaction{config};
  REQUIRE(compaction.ContextTokenLimit() == 8'000);

  // A 4 MiB base64 PNG must cost kEstimatedTokensPerImage (1,200), NOT 0 and
  // NOT 1,048,576 (base64.size() / 4)!
  const std::string huge_base64(4 * 1024 * 1024, 'A');
  const pike::ai::ImageBlock screenshot{.data = huge_base64,
                                        .mime_type = "image/png"};

  InferenceRequest req;
  req.system = std::string(1'600, 's');  // 400 tokens
  req.messages.push_back(ModelMessage{
      .role = MessageRole::kUser,
      .content = "inspect screenshot",
      .content_blocks = {pike::ai::TextBlock{.text = "inspect screenshot"},
                         screenshot},
  });
  // Tool result with text in `.content` and image-only `.content_blocks`:
  // both `.content` AND the image must be counted!
  req.messages.push_back(ModelMessage{
      .role = MessageRole::kTool,
      .content = std::string(400, 't'),  // 100 tokens
      .tool_call_id = "tc1",
      .content_blocks = {screenshot},
  });

  const std::size_t without_tools = compaction.EstimateRequestTokens(req);
  CHECK(without_tools > 2 * pike::session::kEstimatedTokensPerImage);
  CHECK(without_tools < 4'000);
  CHECK(!compaction.ShouldCompact(req));

  // Adding 50 MCP tool schemas pushes total request tokens past 8,000 so
  // ShouldCompact(request) triggers proactive compaction before overflow!
  for (int i = 0; i < 50; ++i) {
    req.tools.push_back(pike::ai::ToolSchema{
        .name = "mcp__server__tool_" + std::to_string(i),
        .description = std::string(200, 'd'),
        .parameters_json = std::string(400, 'p'),
    });
  }
  CHECK(compaction.EstimateRequestTokens(req) > 8'000);
  CHECK(compaction.ShouldCompact(req));

  // Verify StartCompact also counts ImageBlocks as kEstimatedTokensPerImage
  // (1,200) when computing cut points and tokens_before.
  ConversationHistory history{"s-vision-compact"};
  Append(history,
         UserPromptRecord{
             .text = "first screenshot",
             .content_blocks = {pike::ai::TextBlock{.text = "first screenshot"},
                                screenshot},
         });
  Append(history, AssistantTurnRecord{.text = "analyzed first"});
  const std::string kept_id = Append(
      history,
      UserPromptRecord{
          .text = "second screenshot",
          .content_blocks = {pike::ai::TextBlock{.text = "second screenshot"},
                             screenshot},
      });
  Append(history, AssistantTurnRecord{.text = "analyzed second"});

  MockAdapter adapter{MockScript{}};
  const auto res = CompactNow(
      compaction, history, adapter,
      CompactionRequest{
          .summarizer = [](const CompactionPlan&) -> pike::Result<std::string> {
            return std::string{"vision summary"};
          },
      });
  REQUIRE(res.has_value());
  if (res.has_value()) {
    REQUIRE(res->has_value());
    if (res->has_value()) {
      CHECK((*res)->first_kept_record_id == kept_id);
      CHECK((*res)->tokens_before >=
            static_cast<std::int64_t>(2 *
                                      pike::session::kEstimatedTokensPerImage));
      CHECK((*res)->tokens_before < 10'000);
    }
  }
}
