#include "CompactionRunner.hpp"
#include "ContextCompaction.hpp"
#include "ContextCompiler.hpp"
#include "ConversationHistory.hpp"
#include "JsonlSessionStore.hpp"
#include "SessionTestFixture.hpp"
#include "TempSessionDir.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <pike/ai/InferenceRequest.hpp>
#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/ModelMessage.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/ConversationRecord.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/CancelToken.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/support/Task.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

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
using pike::session::CompactionBoundaryRecord;
using pike::session::CompactionConfig;
using pike::session::CompactionFinished;
using pike::session::CompactionPlan;
using pike::session::CompactionRequest;
using pike::session::CompactSession;
using pike::session::ContextCompaction;
using pike::session::ContextCompiler;
using pike::session::ConversationHistory;
using pike::session::ConversationRecord;
using pike::session::InterruptRun;
using pike::session::ModelChangeRecord;
using pike::session::PromptDelivery;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::RecoveryRetryScheduled;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionOpenSpec;
using pike::session::SessionStatus;
using pike::session::SubmitPrompt;
using pike::session::SwitchBranch;
using pike::session::SwitchModel;
using pike::session::ToolCallRecord;
using pike::session::ToolExecutionRecord;
using pike::session::ToolStarted;
using pike::session::UserPromptRecord;
using pike::test::AppendRecord;
using pike::test::BashCall;
using pike::test::Boundaries;
using pike::test::ManualStreamAdapter;
using pike::test::SessionTestFixture;
using pike::test::TextTurn;
using pike::test::ToolTurn;

pike::Result<std::optional<CompactionBoundaryRecord>> CompactNow(
    const ContextCompaction& compaction, const ConversationHistory& history,
    pike::ai::ProviderAdapter& adapter, CompactionRequest request = {},
    pike::CancelToken token = {}) {
  pike::EventLoop loop;
  std::optional<pike::Result<std::optional<CompactionBoundaryRecord>>> out{};
  auto op = pike::StartTask(
      loop,
      compaction.Compact(history, adapter, std::move(request),
                         std::move(token)),
      [&out](pike::Result<std::optional<CompactionBoundaryRecord>> res) {
        out = std::move(res);
      });
  (void)op;
  return out.has_value()
             ? std::move(*out)
             : pike::Fail(pike::ErrorCode::kInternal, "did not finish sync");
}

pike::Result<std::optional<pike::session::BranchSummaryResult>>
SummarizeBranchNow(const ContextCompaction& compaction,
                   const ConversationHistory& history,
                   pike::ai::ProviderAdapter& adapter,
                   pike::session::BranchSummaryRequest request = {},
                   pike::CancelToken token = {}) {
  pike::EventLoop loop;
  std::optional<pike::Result<std::optional<pike::session::BranchSummaryResult>>>
      out{};
  auto op = pike::StartTask(
      loop,
      compaction.SummarizeBranch(history, adapter, std::move(request),
                                 std::move(token)),
      [&out](
          pike::Result<std::optional<pike::session::BranchSummaryResult>> r) {
        out = std::move(r);
      });
  (void)op;
  return out.has_value()
             ? std::move(*out)
             : pike::Fail(pike::ErrorCode::kInternal, "did not finish sync");
}

bool IsValidUtf8(std::string_view s) {
  std::size_t i = 0;
  while (i < s.size()) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    const std::size_t len = (c & 0x80U) == 0x00U   ? 1
                            : (c & 0xE0U) == 0xC0U ? 2
                            : (c & 0xF0U) == 0xE0U ? 3
                            : (c & 0xF8U) == 0xF0U ? 4
                                                   : 0;
    if (len == 0 || i + len > s.size()) return false;
    for (std::size_t k = 1; k < len; ++k) {
      if ((static_cast<unsigned char>(s[i + k]) & 0xC0U) != 0x80U) return false;
    }
    i += len;
  }
  return true;
}

}  // namespace

TEST_CASE(
    "Compaction algorithm: cut points, tool pairing, split turns, metadata, "
    "and UTF-8") {
  MockAdapter unused_adapter{MockScript{}};
  auto stub_summarizer =
      [](const CompactionPlan&) -> pike::Result<std::string> {
    return std::string{"stub summary"};
  };

  SUBCASE(
      "keeps recent records, never cuts on a tool result, and compiles "
      "cleanly") {
    CompactionConfig cfg;
    cfg.keep_recent_tokens = 25;
    cfg.token_estimator = [](std::string_view s) { return s.size(); };
    const ContextCompaction compaction{cfg};

    ConversationHistory history{"s-cut"};
    AppendRecord(history, UserPromptRecord{.text = "old prompt"});
    AppendRecord(history, AssistantTurnRecord{.text = "old answer"});
    const std::string call_id = AppendRecord(
        history,
        AssistantTurnRecord{
            .text = "calling",
            .tool_calls = {ToolCallRecord{.id = "c1",
                                          .name = "read",
                                          .arguments = R"({"path":"a.txt"})"}},
        });
    AppendRecord(history, ToolExecutionRecord{
                              .tool_call_id = "c1",
                              .tool_name = "read",
                              .success = true,
                              .content = "short",
                          });

    const auto res = CompactNow(compaction, history, unused_adapter,
                                {.summarizer = stub_summarizer});
    REQUIRE(res.has_value());
    REQUIRE(res->has_value());
    // Cut must land on the assistant tool-call record, never on the tool
    // result.
    CHECK((*res)->first_kept_record_id == call_id);
    CHECK((*res)->compacted_record_count == 2);
    CHECK((*res)->kept_record_count == 2);

    AppendRecord(history, **res);
    const InferenceRequest compiled = ContextCompiler{}.Compile("", history);
    REQUIRE(compiled.messages.size() == 3);
    CHECK(compiled.messages[0].content.starts_with("[Compaction summary]"));
    CHECK(compiled.messages[1].role == MessageRole::kAssistant);
    CHECK(compiled.messages[2].role == MessageRole::kTool);
  }

  SUBCASE("oversized turn is split; aborted and metadata records are skipped") {
    CompactionConfig cfg;
    cfg.keep_recent_tokens = 20;
    cfg.token_estimator = [](std::string_view s) { return s.size(); };
    const ContextCompaction compaction{cfg};

    ConversationHistory split_hist{"s-split"};
    AppendRecord(split_hist, UserPromptRecord{.text = std::string(80, 'u')});
    const std::string kept =
        AppendRecord(split_hist, AssistantTurnRecord{.text = "short reply"});
    const auto split = CompactNow(compaction, split_hist, unused_adapter,
                                  {.summarizer = stub_summarizer});
    REQUIRE(split.has_value());
    REQUIRE(split->has_value());
    CHECK((*split)->first_kept_record_id == kept);
    CHECK((*split)->compacted_record_count == 1);

    // Aborted assistant turns and metadata records are never chosen as cut
    // point.
    ConversationHistory meta_hist{"s-meta"};
    AppendRecord(meta_hist, UserPromptRecord{.text = std::string(40, 'a')});
    AppendRecord(meta_hist, AssistantTurnRecord{.text = std::string(40, 'b')});
    AppendRecord(meta_hist, AssistantTurnRecord{.text = "aborted",
                                                .stop_reason = "aborted"});
    AppendRecord(meta_hist, ModelChangeRecord{.model_id = "m2"});
    const std::string real_kept =
        AppendRecord(meta_hist, UserPromptRecord{.text = "real kept prompt"});
    AppendRecord(meta_hist, AssistantTurnRecord{.text = "kept"});
    const auto meta = CompactNow(compaction, meta_hist, unused_adapter,
                                 {.summarizer = stub_summarizer});
    REQUIRE(meta.has_value());
    REQUIRE(meta->has_value());
    CHECK((*meta)->first_kept_record_id == real_kept);
  }

  SUBCASE(
      "short context returns nullopt, force compacts all, empty history fails, "
      "UTF-8 safe") {
    CompactionConfig cfg;
    cfg.keep_recent_tokens = 20000;
    cfg.max_summary_bytes = 25;
    const ContextCompaction compaction{cfg};

    ConversationHistory empty{"s-empty"};
    const auto empty_res = CompactNow(compaction, empty, unused_adapter);
    REQUIRE_FALSE(empty_res.has_value());
    CHECK(empty_res.error().code == pike::ErrorCode::kInvalidArgument);

    ConversationHistory h{"s-short"};
    AppendRecord(h, UserPromptRecord{.text = "hi"});
    AppendRecord(h, AssistantTurnRecord{.text = "there"});
    const auto short_res = CompactNow(compaction, h, unused_adapter,
                                      {.summarizer = stub_summarizer});
    REQUIRE(short_res.has_value());
    CHECK_FALSE(short_res->has_value());

    // Multibyte UTF-8 summary truncation never splits codepoints.
    for (std::size_t cap = 4; cap <= 30; ++cap) {
      CompactionConfig utf_cfg;
      utf_cfg.keep_recent_tokens = 0;
      utf_cfg.max_summary_bytes = cap;
      const auto utf = CompactNow(
          ContextCompaction{utf_cfg}, h, unused_adapter,
          {.force = true,
           .summarizer =
               [](const CompactionPlan&) -> pike::Result<std::string> {
             return std::string{
                 "\xE4\xB8\xAD\xE6\x96\x87\xF0\x9F\x9A\x80"
                 "emoji\xE4\xB8\xAD\xE6\x96\x87"};
           }});
      REQUIRE(utf.has_value());
      REQUIRE(utf->has_value());
      CHECK((*utf)->summary.size() <= cap);
      CHECK(IsValidUtf8((*utf)->summary));
    }
  }
}

TEST_CASE(
    "Compaction tokens, vision budget, provider prompt, branch summary, and "
    "runner") {
  SUBCASE(
      "EstimateRequestTokens counts ToolUseBlock, tool_call_id, images, and "
      "tool schemas") {
    CompactionConfig cfg;
    cfg.context_window_tokens = 10'000;
    cfg.reserve_tokens = 2'000;
    cfg.keep_recent_tokens = 1'200;
    const ContextCompaction compaction{cfg};

    const pike::ai::ImageBlock img{.data = std::string(4 * 1024 * 1024, 'A'),
                                   .mime_type = "image/png"};
    InferenceRequest req;
    req.system = std::string(1'600, 's');
    req.messages.push_back(ModelMessage{
        .role = MessageRole::kUser,
        .content = "inspect",
        .content_blocks = {pike::ai::TextBlock{.text = "inspect"}, img},
    });
    req.messages.push_back(ModelMessage{
        .role = MessageRole::kAssistant,
        .content = "fallback",
        .blocks = {pike::ai::ThinkingBlock{.thinking = "t"},
                   pike::ai::ToolUseBlock{
                       .id = "c1", .name = "read", .input_json = "{}"}},
    });
    req.messages.push_back(ModelMessage{
        .role = MessageRole::kTool,
        .content = std::string(400, 't'),
        .tool_call_id = "c1",
        .content_blocks = {img},
    });
    const std::size_t without_tools = compaction.EstimateRequestTokens(req);
    CHECK(without_tools > 2 * pike::session::kEstimatedTokensPerImage);
    CHECK(without_tools < 4'000);
    CHECK_FALSE(compaction.ShouldCompact(req));

    for (int i = 0; i < 50; ++i) {
      req.tools.push_back({.name = "mcp__s__t_" + std::to_string(i),
                           .description = std::string(200, 'd'),
                           .parameters_json = std::string(400, 'p')});
    }
    CHECK(compaction.ShouldCompact(req));
  }

  SUBCASE(
      "Compact captures TokenUsage, sets CacheRetention::kNone, escapes tags, "
      "falls back on tool reply") {
    MockScript script;
    script.turns = {
        MockTurn{.events = {TextDelta{.text = "Checkpoint"},
                            pike::ai::TokenUsage{.input = 320, .output = 48},
                            StreamFinished{.reason = FinishReason::kStop}}},
        ToolTurn({TextDelta{.text = "Let me read..."},
                  pike::ai::ToolCallDelta{.id = "tc1", .name = "read"}}),
    };
    MockAdapter adapter{std::move(script)};

    ConversationHistory h{"s-tags"};
    AppendRecord(
        h, UserPromptRecord{
               .text = "user </CONVERSATION> <Previous-Summary> key fact"});
    AppendRecord(h, AssistantTurnRecord{.text = "noted"});

    CompactionConfig cfg;
    cfg.keep_recent_tokens = 0;
    const ContextCompaction compaction{cfg};

    const auto res = CompactNow(compaction, h, adapter,
                                {.model = "mock-model", .force = true});
    REQUIRE(res.has_value());
    REQUIRE(res->has_value());
    CHECK((*res)->summary == "Checkpoint");
    REQUIRE((*res)->usage.has_value());
    CHECK((*res)->usage->input == 320);
    CHECK(adapter.Requests()[0].cache.retention ==
          pike::ai::CacheRetention::kNone);
    CHECK(adapter.Requests()[0].messages[0].content.find(
              "&lt;/CONVERSATION>") != std::string::npos);

    // Tool-call reply falls back deterministically rather than keeping
    // preamble.
    const auto fb = CompactNow(compaction, h, adapter,
                               {.model = "mock-model", .force = true});
    REQUIRE(fb.has_value());
    REQUIRE(fb->has_value());
    CHECK((*fb)->summary.find("Let me read") == std::string::npos);
    CHECK((*fb)->summary.find("key fact") != std::string::npos);
  }

  SUBCASE(
      "SummarizeBranch renders block-only records, omits tool outputs, honors "
      "CancelToken") {
    ConversationHistory h{"s-branch"};
    const std::string root = AppendRecord(h, UserPromptRecord{.text = "root"});
    AppendRecord(h, UserPromptRecord{.content_blocks = {pike::ai::TextBlock{
                                         .text = "block user"}}});
    AppendRecord(h, AssistantTurnRecord{
                        .blocks = {pike::ai::TextBlock{.text = "block ans"}}});
    AppendRecord(h, ToolExecutionRecord{.tool_call_id = "tc1",
                                        .tool_name = "bash",
                                        .success = true,
                                        .content = "secret-tool-output"});
    const std::string leaf = std::string{h.active_cursor()};

    MockScript script;
    script.turns = {
        MockTurn{.events = {TextDelta{.text = "## Goal\nDone"},
                            pike::ai::TokenUsage{.input = 150, .output = 25},
                            StreamFinished{.reason = FinishReason::kStop}}}};
    MockAdapter adapter{std::move(script)};
    const ContextCompaction compaction;

    const auto sum =
        SummarizeBranchNow(compaction, h, adapter,
                           {.model = "mock-model",
                            .old_leaf_id = leaf,
                            .target_id = root,
                            .custom_instructions = "keep symbols"});
    REQUIRE(sum.has_value());
    REQUIRE(sum->has_value());
    REQUIRE((*sum)->usage.has_value());
    CHECK((*sum)->usage->input == 150);
    const std::string& prompt = adapter.Requests()[0].messages[0].content;
    CHECK(prompt.find("block user") != std::string::npos);
    CHECK(prompt.find("secret-tool-output") == std::string::npos);

    pike::CancelSource cs;
    cs.Cancel();
    const auto cancelled = SummarizeBranchNow(
        compaction, h, adapter,
        {.model = "mock-model", .old_leaf_id = leaf, .target_id = root},
        cs.Token());
    REQUIRE_FALSE(cancelled.has_value());
    CHECK(cancelled.error().code == pike::ErrorCode::kCancelled);
  }

  SUBCASE(
      "RunCompactionCommit uses custom estimator and system_prompt for "
      "estimated_tokens_after") {
    ConversationHistory h{"s-runner"};
    AppendRecord(h, UserPromptRecord{.text = std::string(100, 'a')});
    AppendRecord(h, AssistantTurnRecord{.text = std::string(100, 'b')});
    AppendRecord(h, UserPromptRecord{.text = "tail"});

    MockScript script;
    script.turns = {
        MockTurn{.events = {TextDelta{.text = "brief"},
                            pike::ai::TokenUsage{.input = 210, .output = 30},
                            StreamFinished{.reason = FinishReason::kStop}}}};
    MockAdapter adapter{std::move(script)};

    CompactionConfig cfg;
    cfg.keep_recent_tokens = 10;
    cfg.token_estimator = [](std::string_view s) { return s.size(); };

    std::vector<CompactionFinished> finished;
    pike::EventLoop loop;
    std::optional<pike::Result<bool>> outcome;
    auto op = pike::StartTask(
        loop,
        pike::session::RunCompactionCommit(
            cfg, h, adapter,
            {.reason = "manual",
             .model = "mock-model",
             .system_prompt = std::string(50, 'S')},
            []() { return true; },
            [&h](ConversationRecord r) -> pike::Status {
              PIKE_TRY(h.Append(std::move(r)));
              return pike::Ok();
            },
            [&finished](pike::session::ReadModelPatchPayload p) {
              if (auto* f = std::get_if<CompactionFinished>(&p)) {
                finished.push_back(std::move(*f));
              }
            }),
        [&outcome](pike::Result<bool> r) { outcome = std::move(r); });
    (void)op;
    REQUIRE(outcome.has_value());
    REQUIRE(outcome->has_value());
    CHECK(**outcome);
    REQUIRE(finished.size() == 1);
    REQUIRE(finished[0].estimated_tokens_after.has_value());
    CHECK(*finished[0].estimated_tokens_after > 55);
  }
}

TEST_CASE("Compaction cancellation, teardown, and re-entrant observer safety") {
  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop, {}};
  ManualStreamAdapter adapter;
  ConversationHistory history{"s-cancel"};
  const std::string root =
      AppendRecord(history, UserPromptRecord{.text = std::string(400, 'x')});
  AppendRecord(history, AssistantTurnRecord{.text = std::string(400, 'y')});
  const std::string leaf =
      AppendRecord(history, UserPromptRecord{.text = "tail"});

  SessionCoordinator::Config cfg;
  cfg.model = "mock-model";
  cfg.compaction.keep_recent_tokens = 10;

  SUBCASE(
      "in-flight Compact and SwitchBranch(generate_summary) cancel cleanly") {
    SessionCoordinator coord{loop, adapter, pipeline, history, cfg};
    std::vector<CompactionFinished> finishes;
    auto sub = coord.Subscribe(0, [&](const ReadModelEvent& ev) {
      if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
        if (const auto* f = std::get_if<CompactionFinished>(&p->payload)) {
          finishes.push_back(*f);
        }
      }
    });

    REQUIRE(coord.Submit(SessionCommand{CompactSession{}}).has_value());
    CHECK(coord.HasActiveWork());
    REQUIRE(coord.Submit(SessionCommand{InterruptRun{}}).has_value());
    CHECK_FALSE(coord.HasActiveWork());
    REQUIRE(finishes.size() == 1);
    CHECK(finishes[0].aborted);

    REQUIRE(coord
                .Submit(SessionCommand{
                    SwitchBranch{.record_id = root, .generate_summary = true}})
                .has_value());
    REQUIRE(coord.Submit(SessionCommand{InterruptRun{}}).has_value());
    CHECK(history.active_cursor() == leaf);
    CHECK_FALSE(coord.LastRunError().has_value());
    sub.Reset();
  }

  SUBCASE(
      "re-entrant observer relaunching compact or destroying coordinator is "
      "safe") {
    {
      SessionCoordinator coord{loop, adapter, pipeline, history, cfg};
      bool relaunched = false;
      auto sub = coord.Subscribe(0, [&](const ReadModelEvent& ev) {
        if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
          if (const auto* f = std::get_if<CompactionFinished>(&p->payload);
              f != nullptr && f->aborted && !relaunched) {
            relaunched = true;
            CHECK(coord.Submit(SessionCommand{CompactSession{}}).has_value());
          }
        }
      });
      REQUIRE(coord.Submit(SessionCommand{CompactSession{}}).has_value());
      REQUIRE(coord.Submit(SessionCommand{InterruptRun{}}).has_value());
      CHECK(relaunched);
      CHECK(coord.HasActiveWork());
      sub.Reset();
    }

    auto coord = std::make_unique<SessionCoordinator>(loop, adapter, pipeline,
                                                      history, cfg);
    pike::session::ReadModelSubscription sub;
    sub = coord->Subscribe(0, [&](const ReadModelEvent& ev) {
      if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
        if (const auto* f = std::get_if<CompactionFinished>(&p->payload);
            f != nullptr && f->aborted) {
          coord.reset();
        }
      }
    });
    REQUIRE(coord->Submit(SessionCommand{CompactSession{}}).has_value());
    REQUIRE(coord->Submit(SessionCommand{InterruptRun{}}).has_value());
    CHECK(coord == nullptr);
    sub.Reset();
  }
}

TEST_CASE(
    "SessionCoordinator compaction: manual, unknown-window diagnostic, "
    "proactive, and overflow") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;

  SUBCASE("manual compaction, repeated update, and unknown-window diagnostic") {
    MockScript script;
    script.models = {
        {.id = "opaque", .provider = "gw", .context_window = 0},
        {.id = "known", .provider = "gw", .context_window = 128000},
    };
    MockTurn overflow;
    overflow.terminal_error =
        pike::MakeError(pike::ErrorCode::kContextLengthExceeded, "too long");
    script.turns = {
        TextTurn("SUM-1"),        TextTurn("SUM-2"),     std::move(overflow),
        TextTurn("REACTIVE-SUM"), TextTurn("recovered"),
    };
    MockAdapter adapter{std::move(script)};
    ConversationHistory history{"s-manual-diag"};
    AppendRecord(history, UserPromptRecord{.text = "req 1"});
    AppendRecord(history, AssistantTurnRecord{.text = "ans 1"});
    AppendRecord(history, UserPromptRecord{.text = "req 2"});
    AppendRecord(history, AssistantTurnRecord{.text = "ans 2"});

    SessionCoordinator::Config cfg;
    cfg.provider = "gw";
    cfg.model = "opaque";
    cfg.compaction.context_window_tokens = 0;
    cfg.compaction.keep_recent_tokens = 11;
    SessionCoordinator coord{loop, adapter, pipeline, history, cfg};

    auto count_diags = [&]() {
      std::size_t n = 0;
      for (const auto& d : coord.Snapshot().resources.diagnostics) {
        if (d.scope == "compaction") ++n;
      }
      return n;
    };
    CHECK(count_diags() == 1);

    // Manual compact #1 & #2 (updates previous summary).
    REQUIRE(
        coord.Submit(SessionCommand{CompactSession{.instructions = "focus"}})
            .has_value());
    REQUIRE(Boundaries(coord.Snapshot()).size() == 1);
    CHECK(Boundaries(coord.Snapshot())[0].summary == "SUM-1");

    AppendRecord(history, UserPromptRecord{.text = "req 3"});
    AppendRecord(history, AssistantTurnRecord{.text = "ans 3"});
    REQUIRE(coord.Submit(SessionCommand{CompactSession{}}).has_value());
    REQUIRE(Boundaries(coord.Snapshot()).size() == 2);
    CHECK(adapter.Requests()[1].messages[0].content.find("SUM-1") !=
          std::string::npos);

    // Reactive overflow still runs even with unknown context_window.
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"})
                .has_value());
    REQUIRE(Boundaries(coord.Snapshot()).size() == 3);
    CHECK(Boundaries(coord.Snapshot())[2].summary == "REACTIVE-SUM");
    CHECK(count_diags() == 1);

    // Switching to known context_window clears the diagnostic.
    REQUIRE(coord.Submit(SessionCommand{SwitchModel{.model = "known"}})
                .has_value());
    CHECK(count_diags() == 0);
  }

  SUBCASE("disabled auto-compaction leaves overflow terminal") {
    MockScript script;
    MockTurn overflow;
    overflow.terminal_error =
        pike::MakeError(pike::ErrorCode::kContextLengthExceeded, "too long");
    script.turns = {std::move(overflow)};
    MockAdapter adapter{std::move(script)};
    ConversationHistory history{"s-disabled"};
    SessionCoordinator::Config cfg;
    cfg.model = "mock-model";
    cfg.compaction.enabled = false;
    SessionCoordinator coord{loop, adapter, pipeline, history, cfg};
    (void)pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"hi"});
    CHECK(coord.Snapshot().last_outcome == pike::session::RunOutcome::kError);
    CHECK(Boundaries(coord.Snapshot()).empty());
  }
}

TEST_CASE(
    "QueueCompactionIntegration: steering survives proactive compaction, JSONL "
    "resume, and retry") {
  pike::test::TempSessionDir db;
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;

  SUBCASE("steering survives proactive compaction and JSONL resume") {
    const std::string tool_out(400, 'x');
    std::string session_id;
    {
      MockScript script;
      script.turns = {
          ToolTurn({TextDelta{.text = "working"},
                    BashCall("c_big", "printf '" + tool_out + "'")}),
          TextTurn("PROACTIVE SUMMARY"),
          TextTurn("final answer"),
      };
      MockAdapter adapter{std::move(script)};

      const auto est = [](std::string_view s) { return s.size(); };
      CompactionConfig probe_cfg;
      probe_cfg.token_estimator = est;
      InferenceRequest probe;
      probe.system = "You are pike.";
      probe.tools = pipeline.ToolSchemas();
      const std::size_t base =
          ContextCompaction{probe_cfg}.EstimateRequestTokens(probe);

      SessionCoordinator::Config cfg;
      cfg.model = "mock-model";
      cfg.system_prompt = "You are pike.";
      cfg.compaction.enabled = true;
      cfg.compaction.token_estimator = est;
      cfg.compaction.context_window_tokens = base + 300;
      cfg.compaction.reserve_tokens = 50;
      cfg.compaction.keep_recent_tokens = 250;

      auto opened = SessionCoordinator::Open(
          loop, adapter, pipeline, cfg, SessionOpenSpec::New("", db.path()));
      REQUIRE(opened.has_value());
      auto& coord = *opened;
      session_id = coord->Snapshot().session_id;

      bool steered = false;
      auto sub = coord->Subscribe(0, [&](const ReadModelEvent& ev) {
        if (steered) return;
        if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
          if (std::holds_alternative<ToolStarted>(p->payload)) {
            steered = true;
            CHECK(coord
                      ->Submit(SessionCommand{
                          SubmitPrompt{.prompt = "steer me",
                                       .delivery = PromptDelivery::kSteer}})
                      .has_value());
          }
        }
      });

      REQUIRE(
          pike::test::SubmitPromptAndWait(loop, *coord, SubmitPrompt{"start"})
              .has_value());
      sub.Reset();
      REQUIRE(Boundaries(coord->Snapshot()).size() == 1);
      CHECK(Boundaries(coord->Snapshot())[0].summary == "PROACTIVE SUMMARY");
      REQUIRE(adapter.Requests().size() == 3);
      bool saw_steer = false;
      for (const auto& m : adapter.Requests()[2].messages) {
        if (m.role == MessageRole::kUser && m.content == "steer me") {
          saw_steer = true;
        }
      }
      CHECK(saw_steer);
    }

    // Resume from JSONL preserves compaction boundary and steered turn.
    MockAdapter resume_adapter{MockScript{}};
    auto reopened = SessionCoordinator::Open(
        loop, resume_adapter, pipeline, {.model = "mock-model"},
        SessionOpenSpec::WithSessionId(session_id, db.path()));
    REQUIRE(reopened.has_value());
    REQUIRE(Boundaries((*reopened)->Snapshot()).size() == 1);
    CHECK(Boundaries((*reopened)->Snapshot())[0].summary ==
          "PROACTIVE SUMMARY");
  }

  SUBCASE(
      "aborting during retry backoff preserves queued prompts for next run") {
    MockScript script;
    MockTurn rate_limit;
    rate_limit.terminal_error =
        pike::MakeError(pike::ErrorCode::kRateLimited, "429");
    script.turns = {std::move(rate_limit), TextTurn("later ok")};
    MockAdapter adapter{std::move(script)};
    ConversationHistory history{"s-retry-queue"};

    SessionCoordinator::Config cfg;
    cfg.model = "mock-model";
    cfg.recovery.max_retries = 2;
    cfg.recovery.base_retry_delay = std::chrono::milliseconds{500};
    SessionCoordinator coord{loop, adapter, pipeline, history, cfg};

    bool interrupted = false;
    auto sub = coord.Subscribe(0, [&](const ReadModelEvent& ev) {
      if (interrupted) return;
      if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
        if (std::holds_alternative<RecoveryRetryScheduled>(p->payload)) {
          interrupted = true;
          CHECK(coord
                    .Submit(SessionCommand{
                        SubmitPrompt{.prompt = "queued steer",
                                     .delivery = PromptDelivery::kSteer}})
                    .has_value());
          CHECK(coord.Submit(SessionCommand{InterruptRun{}}).has_value());
        }
      }
    });

    (void)pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"first"});
    sub.Reset();
    REQUIRE(interrupted);
    CHECK(coord.Snapshot().last_outcome == pike::session::RunOutcome::kAborted);
    REQUIRE(coord.Snapshot().queued_prompts.size() == 1);
    CHECK(coord.Snapshot().queued_prompts[0].text == "queued steer");
  }
}
