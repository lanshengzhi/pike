#include <doctest/doctest.h>

#include "ContextCompiler.hpp"
#include "ConversationHistory.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/session/ConversationRecord.hpp"

#include <span>
#include <string>
#include <variant>
#include <vector>

namespace {

using pike::ai::InferenceRequest;
using pike::ai::MessageRole;
using pike::session::AssistantTurnRecord;
using pike::session::CompactionBoundaryRecord;
using pike::session::ContextCompiler;
using pike::session::ConversationHistory;
using pike::session::ConversationRecord;
using pike::session::LabelRecord;
using pike::session::ModelChangeRecord;
using pike::session::RuntimeContextDeltaRecord;
using pike::session::SessionGenesisRecord;
using pike::session::ToolCallRecord;
using pike::session::ToolExecutionRecord;
using pike::session::UserBashRecord;
using pike::session::UserPromptRecord;

}  // namespace

TEST_CASE(
    "ContextCompiler: basic compilation, compaction boundaries, orphan tool "
    "guard, and edge inputs") {
  const ContextCompiler compiler;

  // Empty, stateless, and basic records.
  CHECK(compiler.Compile("sys", std::span<const ConversationRecord>{}, "m")
            .messages.empty());
  const std::vector<ConversationRecord> basic{
      UserPromptRecord{.text = "p1"},
      AssistantTurnRecord{.text = "a1"},
      UserPromptRecord{.text = "p2"},
  };
  const auto req = compiler.Compile("sys", basic, "m");
  CHECK(req.system == "sys");
  REQUIRE(req.messages.size() == 3);
  CHECK(req.messages[1].role == MessageRole::kAssistant);

  // Latest compaction boundary elides earlier records, honors kept_record_count
  // & first_kept_record_id, and handles missing id / repeated boundaries
  // safely.
  const std::vector<ConversationRecord> repeated{
      UserPromptRecord{.text = "first"},
      CompactionBoundaryRecord{.summary = "s1", .compacted_record_count = 1},
      UserPromptRecord{.text = "second"},
      AssistantTurnRecord{.text = "second ans"},
      CompactionBoundaryRecord{
          .summary = "s2", .compacted_record_count = 3, .kept_record_count = 2},
  };
  const auto r_rep = compiler.Compile("", repeated);
  REQUIRE(r_rep.messages.size() == 3);
  CHECK(r_rep.messages[0].content == "[Compaction summary] s2");
  CHECK(r_rep.messages[1].content == "second");

  const std::vector<ConversationRecord> missing_id{
      UserPromptRecord{.text = "old"},
      CompactionBoundaryRecord{.summary = "sum",
                               .compacted_record_count = 1,
                               .first_kept_record_id = "r-missing"},
  };
  CHECK(compiler.Compile("", missing_id).messages.size() == 1);

  // Boundary pointing at ToolExecutionRecord backs up to include pairing
  // AssistantTurnRecord while filtering error/aborted assistant turns.
  ConversationHistory h{"s-win"};
  REQUIRE(h.Append(UserPromptRecord{.text = "old"}).has_value());
  REQUIRE(h.Append(AssistantTurnRecord{
                       .text = "calling",
                       .tool_calls = {{.id = "c1",
                                       .name = "read",
                                       .arguments = R"({"path":"a"})"}},
                       .stop_reason = "tool_calls"})
              .has_value());
  const auto res_id = h.Append(ToolExecutionRecord{.tool_call_id = "c1",
                                                   .tool_name = "read",
                                                   .success = true,
                                                   .content = "body"});
  REQUIRE(h.Append(AssistantTurnRecord{.stop_reason = "error",
                                       .error_message = "boom"})
              .has_value());
  REQUIRE(h.Append(CompactionBoundaryRecord{.summary = "earlier",
                                            .compacted_record_count = 2,
                                            .first_kept_record_id = *res_id,
                                            .kept_record_count = 2})
              .has_value());
  REQUIRE(h.Append(UserPromptRecord{.text = "next"}).has_value());
  REQUIRE(h.Append(AssistantTurnRecord{.stop_reason = "aborted"}).has_value());

  const auto r_win = compiler.Compile("sys", h, "m");
  REQUIRE(r_win.messages.size() == 4);
  CHECK(r_win.messages[0].content == "[Compaction summary] earlier");
  CHECK(r_win.messages[1].role == MessageRole::kAssistant);
  CHECK(r_win.messages[2].tool_call_id == "c1");
  CHECK(r_win.messages[3].content == "next");
}

TEST_CASE(
    "ContextCompiler: prefix monotonicity, CachePlan, blocks/signatures, and "
    "user coalescing") {
  const ContextCompiler compiler;

  SUBCASE(
      "SessionGenesisRecord + RuntimeContextDeltaRecord preserve prefix "
      "monotonicity and removed_tools") {
    ContextCompiler::Options opts;
    opts.session_id = "sess-123";
    opts.cache_retention = pike::ai::CacheRetention::kLong;

    ConversationHistory h{"sess-123"};
    REQUIRE(
        h
            .Append(SessionGenesisRecord{
                .frozen_system_prompt = "Frozen Sys.",
                .frozen_tools = {{.name = "read", .parameters_json = "{}"},
                                 {.name = "mcp__a", .parameters_json = "{}"},
                                 {.name = "bash", .parameters_json = "{}"}}})
            .has_value());
    const auto u1 = h.Append(UserPromptRecord{.text = "t1"});
    REQUIRE(h.Append(AssistantTurnRecord{.text = "r1"}).has_value());
    REQUIRE(h.Append(UserBashRecord{.command = "secret",
                                    .exclude_from_context = true})
                .has_value());
    const auto req1 = compiler.Compile("Ignored!", h, "m", opts);
    CHECK(req1.system == "Frozen Sys.");
    CHECK(req1.cache.cache_system);
    CHECK(req1.cache.cache_tools);
    REQUIRE(req1.messages.size() == 2);

    REQUIRE(h.Append(RuntimeContextDeltaRecord{
                         .kind = "resources_reload",
                         .content = "Updated AGENTS.md",
                         .added_tools = {{.name = "mcp__b",
                                          .parameters_json = "{}"}},
                         .removed_tools = {"mcp__a"}})
                .has_value());
    REQUIRE(h.Append(UserPromptRecord{.text = "t2"}).has_value());
    REQUIRE(h.Append(ModelChangeRecord{.provider = "a", .model_id = "m2"})
                .has_value());
    REQUIRE(
        h.Append(LabelRecord{.target_id = *u1, .label = "mark"}).has_value());

    const auto req2 = compiler.Compile("Ignored2!", h, "m2", opts);
    CHECK(req2.system == req1.system);
    REQUIRE(req2.tools.size() == 3);
    CHECK(req2.tools[0].name == "read");
    CHECK(req2.tools[1].name == "bash");
    CHECK(req2.tools[2].name == "mcp__b");
    REQUIRE(req2.messages.size() == 4);
    CHECK(req2.messages[0] == req1.messages[0]);
    CHECK(req2.messages[1] == req1.messages[1]);
    CHECK(req2.messages[2].content.find("<system_reminder>") !=
          std::string::npos);
    CHECK(req2.cache.message_breakpoints.back() == 3);
  }

  SUBCASE(
      "preserves interleaved blocks, thinking/text/thought signatures, and "
      "coalesces multimodal users") {
    const std::vector<pike::ai::AssistantBlock> interleaved{
        pike::ai::ThinkingBlock{.thinking = "t1", .signature = "s1"},
        pike::ai::TextBlock{.text = "A.", .signature = "ts1"},
        pike::ai::ToolUseBlock{.id = "c1", .name = "read", .input_json = "{}"},
        pike::ai::ThinkingBlock{.thinking = "", .signature = "redacted"},
    };
    const std::vector<ConversationRecord> recs{
        UserPromptRecord{
            .text = "u1",
            .content_blocks = {pike::ai::TextBlock{"u1"},
                               pike::ai::ImageBlock{"AAAA", "image/png"}}},
        AssistantTurnRecord{.stop_reason = "aborted"},
        RuntimeContextDeltaRecord{.kind = "reload", .content = "Reloaded."},
        UserPromptRecord{
            .text = "u2",
            .content_blocks = {pike::ai::TextBlock{"u2"},
                               pike::ai::ImageBlock{"BBBB", "image/jpeg"}}},
        AssistantTurnRecord{.stop_reason = "tool_calls", .blocks = interleaved},
        ToolExecutionRecord{
            .tool_call_id = "c1", .tool_name = "read", .content = "ok"},
        AssistantTurnRecord{.tool_calls = {{.id = "cg",
                                            .name = "read",
                                            .thought_signature = "gem-sig"}},
                            .stop_reason = "tool_calls"},
        ToolExecutionRecord{
            .tool_call_id = "cg", .tool_name = "read", .content = "ok2"},
    };
    const auto req = compiler.Compile("sys", recs, "m");
    REQUIRE(req.messages.size() == 5);
    // Consecutive user records + delta across aborted assistant coalesced with
    // both images.
    CHECK(req.messages[0].role == MessageRole::kUser);
    int imgs = 0;
    for (const auto& b : req.messages[0].content_blocks) {
      if (std::holds_alternative<pike::ai::ImageBlock>(b)) ++imgs;
    }
    CHECK(imgs == 2);
    CHECK(req.messages[1].blocks == interleaved);
    // Fallback thought_signature reconstructed as ThinkingBlock before
    // ToolUseBlock.
    REQUIRE(req.messages[3].blocks.size() == 2);
    CHECK(std::get<pike::ai::ThinkingBlock>(req.messages[3].blocks[0])
              .signature == "gem-sig");
  }
}

TEST_CASE(
    "ContextCompiler: quantized observation masking keeps historical prefix "
    "stable across steps") {
  const ContextCompiler compiler;
  ContextCompiler::Options opts;
  opts.mask_stale_tool_outputs = true;
  opts.keep_recent_tokens = 2000;
  opts.observation_mask_step_tokens = 1000;
  opts.token_estimator = [](std::string_view t) { return t.size(); };

  std::vector<ConversationRecord> recs{
      UserPromptRecord{.text = std::string(100, 'u')},
      AssistantTurnRecord{.tool_calls = {{.id = "t1", .name = "bash"}},
                          .stop_reason = "tool_calls"},
      ToolExecutionRecord{.tool_call_id = "t1",
                          .tool_name = "bash",
                          .content = std::string(2100, 'a'),
                          .spilled_output_path = "/tmp/spill.log"},
      AssistantTurnRecord{.tool_calls = {{.id = "t_small", .name = "ls"},
                                         {.id = "t2", .name = "read"}},
                          .stop_reason = "tool_calls"},
      ToolExecutionRecord{
          .tool_call_id = "t_small", .tool_name = "ls", .content = "short\n"},
      ToolExecutionRecord{.tool_call_id = "t2",
                          .tool_name = "read",
                          .content = std::string(2100, 'b')},
      AssistantTurnRecord{.text = std::string(40, 'r')},
  };

  const auto base = compiler.Compile("sys", recs, "m", opts);
  CHECK(base.messages[2].content.find("[Output masked") != std::string::npos);
  CHECK(base.messages[2].content.find("/tmp/spill.log") != std::string::npos);
  CHECK(base.messages[4].content == "short\n");
  CHECK(base.messages[5].content == std::string(2100, 'b'));

  // Small turns within the step keep historical prefix byte-identical.
  for (int i = 0; i < 4; ++i) {
    recs.push_back(UserPromptRecord{.text = std::string(50, 'q')});
    recs.push_back(AssistantTurnRecord{.text = std::string(50, 'p')});
    const auto next = compiler.Compile("sys", recs, "m", opts);
    for (std::size_t k = 0; k < base.messages.size(); ++k) {
      CHECK(next.messages[k] == base.messages[k]);
    }
  }

  // Crossing the 5000-token step boundary transitions t2 to masked.
  recs.push_back(UserPromptRecord{.text = std::string(300, 'q')});
  recs.push_back(AssistantTurnRecord{.text = std::string(200, 'p')});
  CHECK(compiler.Compile("sys", recs, "m", opts)
            .messages[5]
            .content.find("[Output masked") != std::string::npos);
}
