#include <doctest/doctest.h>

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "ContextCompiler.hpp"
#include "ConversationHistory.hpp"
#include "pike/session/ConversationRecord.hpp"

#include <span>
#include <string>
#include <vector>

namespace {

using pike::ai::InferenceRequest;
using pike::ai::MessageRole;
using pike::session::AssistantTurnRecord;
using pike::session::CheckpointRecord;
using pike::session::CompactionBoundaryRecord;
using pike::session::ContextCompiler;
using pike::session::ConversationHistory;
using pike::session::ConversationRecord;
using pike::session::LabelRecord;
using pike::session::ModelChangeRecord;
using pike::session::RuntimeContextDeltaRecord;
using pike::session::SessionGenesisRecord;
using pike::session::SubagentExecutionRecord;
using pike::session::ToolCallRecord;
using pike::session::ToolExecutionRecord;
using pike::session::UserBashRecord;
using pike::session::UserPromptRecord;

}  // namespace

TEST_CASE(
    "ContextCompiler: records and system prompt become a product-neutral "
    "request") {
  const ContextCompiler compiler;
  const std::vector<ConversationRecord> records{
      UserPromptRecord{.text = "first prompt"},
      AssistantTurnRecord{.text = "first answer"},
      UserPromptRecord{.text = "follow-up"},
  };

  const InferenceRequest request =
      compiler.Compile("You are pike.", records, "mock-model");

  CHECK(request.system == "You are pike.");
  CHECK(request.model == "mock-model");
  REQUIRE(request.messages.size() == 3);
  CHECK(request.messages[0].role == MessageRole::kUser);
  CHECK(request.messages[0].content == "first prompt");
  CHECK(request.messages[1].role == MessageRole::kAssistant);
  CHECK(request.messages[1].content == "first answer");
  CHECK(request.messages[2].role == MessageRole::kUser);
  CHECK(request.messages[2].content == "follow-up");
}

TEST_CASE(
    "ContextCompiler: the latest compaction boundary elides earlier records") {
  const ContextCompiler compiler;
  const std::vector<ConversationRecord> records{
      UserPromptRecord{.text = "old prompt"},
      AssistantTurnRecord{.text = "old answer"},
      CompactionBoundaryRecord{.summary = "summary of the old branch",
                               .compacted_record_count = 2},
      UserPromptRecord{.text = "new prompt"},
      AssistantTurnRecord{.text = "new answer"},
  };

  const InferenceRequest request = compiler.Compile("sys", records, "m");
  REQUIRE(request.messages.size() == 3);
  CHECK(request.messages[0].role == MessageRole::kUser);
  CHECK(request.messages[0].content ==
        "[Compaction summary] summary of the old branch");
  CHECK(request.messages[1].content == "new prompt");
  CHECK(request.messages[2].content == "new answer");
}

TEST_CASE(
    "ContextCompiler: a lone compaction boundary is the model-visible start") {
  const ContextCompiler compiler;
  const std::vector<ConversationRecord> records{
      UserPromptRecord{.text = "first"},
      CompactionBoundaryRecord{.summary = "replaces everything before it",
                               .compacted_record_count = 1},
  };
  const InferenceRequest request = compiler.Compile("", records);
  REQUIRE(request.messages.size() == 1);
  CHECK(request.messages[0].content ==
        "[Compaction summary] replaces everything before it");
}

TEST_CASE(
    "ContextCompiler: a boundary keeps its recent records before the summary") {
  const ContextCompiler compiler;
  const std::vector<ConversationRecord> records{
      UserPromptRecord{.text = "old prompt"},
      AssistantTurnRecord{.text = "old answer"},
      UserPromptRecord{.text = "kept prompt"},
      AssistantTurnRecord{.text = "kept answer"},
      CompactionBoundaryRecord{.summary = "summary of the old branch",
                               .compacted_record_count = 2,
                               .kept_record_count = 2},
  };

  const InferenceRequest request = compiler.Compile("sys", records, "m");
  REQUIRE(request.messages.size() == 3);
  CHECK(request.messages[0].content ==
        "[Compaction summary] summary of the old branch");
  CHECK(request.messages[1].content == "kept prompt");
  CHECK(request.messages[2].content == "kept answer");
}

TEST_CASE("ContextCompiler: a boundary resolves its first kept record by id") {
  ConversationHistory history{"s-compile-boundary"};
  const auto id0 = history.Append(
      ConversationRecord{UserPromptRecord{.text = "old prompt"}});
  REQUIRE(id0.has_value());
  const auto id1 = history.Append(
      ConversationRecord{AssistantTurnRecord{.text = "old answer"}});
  REQUIRE(id1.has_value());
  const auto id2 = history.Append(
      ConversationRecord{UserPromptRecord{.text = "kept prompt"}});
  REQUIRE(id2.has_value());
  const auto id3 = history.Append(
      ConversationRecord{AssistantTurnRecord{.text = "kept answer"}});
  REQUIRE(id3.has_value());
  REQUIRE(history
              .Append(ConversationRecord{CompactionBoundaryRecord{
                  .summary = "summary",
                  .compacted_record_count = 2,
                  .first_kept_record_id = *id2,
                  .kept_record_count = 0,
              }})
              .has_value());

  const ContextCompiler compiler;
  const InferenceRequest request = compiler.Compile("sys", history, "m");
  REQUIRE(request.messages.size() == 3);
  CHECK(request.messages[0].content == "[Compaction summary] summary");
  CHECK(request.messages[1].content == "kept prompt");
  CHECK(request.messages[2].content == "kept answer");
}

TEST_CASE(
    "ContextCompiler: repeated boundaries never duplicate an older summary") {
  const ContextCompiler compiler;
  const std::vector<ConversationRecord> records{
      UserPromptRecord{.text = "first"},
      CompactionBoundaryRecord{.summary = "first summary",
                               .compacted_record_count = 1,
                               .kept_record_count = 0},
      UserPromptRecord{.text = "second"},
      AssistantTurnRecord{.text = "second answer"},
      CompactionBoundaryRecord{.summary = "second summary",
                               .compacted_record_count = 3,
                               .kept_record_count = 2},
  };
  const InferenceRequest request = compiler.Compile("", records);
  REQUIRE(request.messages.size() == 3);
  CHECK(request.messages[0].content == "[Compaction summary] second summary");
  CHECK(request.messages[1].content == "second");
  CHECK(request.messages[2].content == "second answer");
}

TEST_CASE("ContextCompiler: a missing first-kept id falls back safely") {
  const ContextCompiler compiler;
  const std::vector<ConversationRecord> records{
      UserPromptRecord{.text = "old"},
      AssistantTurnRecord{.text = "old answer"},
      CompactionBoundaryRecord{.summary = "summary",
                               .compacted_record_count = 1,
                               .first_kept_record_id = "r-missing",
                               .kept_record_count = 0},
  };
  const InferenceRequest request = compiler.Compile("", records);
  REQUIRE(request.messages.size() == 1);
  CHECK(request.messages[0].content == "[Compaction summary] summary");
}

TEST_CASE("ContextCompiler: edge inputs compile deterministically") {
  const ContextCompiler compiler;

  SUBCASE("empty records yield a system-only request") {
    const InferenceRequest request = compiler.Compile(
        "sys only", std::span<const ConversationRecord>{}, "m");
    CHECK(request.system == "sys only");
    CHECK(request.messages.empty());
  }

  SUBCASE("empty system prompt is preserved as-is") {
    const std::vector<ConversationRecord> records{
        UserPromptRecord{.text = "hi"}};
    const InferenceRequest request = compiler.Compile("", records);
    CHECK(request.system.empty());
    CHECK(request.model.empty());
    REQUIRE(request.messages.size() == 1);
    CHECK(request.messages[0].content == "hi");
  }

  SUBCASE("compiler is stateless: repeated compiles are independent") {
    const std::vector<ConversationRecord> records{
        UserPromptRecord{.text = "one"}};
    const InferenceRequest first = compiler.Compile("A", records);
    const InferenceRequest second = compiler.Compile("B", records);
    CHECK(first.system == "A");
    CHECK(second.system == "B");
    CHECK(first.messages.size() == 1);
    CHECK(second.messages.size() == 1);
  }
}

TEST_CASE(
    "ContextCompiler: filters aborted/error assistant turns and protects "
    "orphan tool results at compaction boundaries") {
  ConversationHistory history{"s-window-invariants"};
  REQUIRE(history.Append(UserPromptRecord{.text = "old prompt"}).has_value());
  const auto call_id = history.Append(AssistantTurnRecord{
      .text = "calling",
      .tool_calls = {ToolCallRecord{
          .id = "c1", .name = "read", .arguments = R"({"path":"a.txt"})"}},
      .stop_reason = "tool_calls",
  });
  REQUIRE(call_id.has_value());
  const auto result_id = history.Append(ToolExecutionRecord{
      .tool_call_id = "c1",
      .tool_name = "read",
      .arguments_json = R"({"path":"a.txt"})",
      .success = true,
      .content = "file body",
  });
  REQUIRE(result_id.has_value());
  REQUIRE(history
              .Append(AssistantTurnRecord{.stop_reason = "error",
                                          .error_message = "boom"})
              .has_value());
  // Boundary mistakenly names the tool result as first_kept_record_id: the
  // shared active-window resolver must back up to include the pairing call.
  REQUIRE(history
              .Append(CompactionBoundaryRecord{
                  .summary = "earlier summary",
                  .compacted_record_count = 2,
                  .first_kept_record_id = *result_id,
                  .kept_record_count = 2,
              })
              .has_value());
  REQUIRE(history.Append(UserPromptRecord{.text = "next"}).has_value());
  REQUIRE(history
              .Append(AssistantTurnRecord{.stop_reason = "aborted",
                                          .error_message = "Request aborted"})
              .has_value());

  const ContextCompiler compiler;
  const InferenceRequest request = compiler.Compile("sys", history, "m");
  REQUIRE(request.messages.size() == 4);
  CHECK(request.messages[0].content == "[Compaction summary] earlier summary");
  CHECK(request.messages[1].role == MessageRole::kAssistant);
  REQUIRE(request.messages[1].blocks.size() == 2);
  if (request.messages[1].blocks.size() == 2) {
    const auto* tool_use =
        std::get_if<pike::ai::ToolUseBlock>(&request.messages[1].blocks[1]);
    REQUIRE(tool_use != nullptr);
    if (tool_use != nullptr) {
      CHECK(tool_use->id == "c1");
    }
  }
  CHECK(request.messages[2].role == MessageRole::kTool);
  CHECK(request.messages[2].tool_call_id == "c1");
  CHECK(request.messages[3].role == MessageRole::kUser);
  CHECK(request.messages[3].content == "next");
}

TEST_CASE(
    "ContextCompiler: SessionGenesisRecord + RuntimeContextDeltaRecord "
    "guarantee strict prefix monotonicity and CachePlan breakpoints") {
  const ContextCompiler compiler;
  ContextCompiler::Options opts;
  opts.session_id = "sess-cache-123";
  opts.cache_retention = pike::ai::CacheRetention::kLong;

  ConversationHistory history{"sess-cache-123"};
  REQUIRE(
      history
          .Append(SessionGenesisRecord{
              .frozen_system_prompt = "Frozen Turn 1 System Prompt.",
              .frozen_tools = {pike::ai::ToolSchema{.name = "read",
                                                    .description = "read file",
                                                    .parameters_json = "{}"},
                               pike::ai::ToolSchema{.name = "bash",
                                                    .description = "run bash",
                                                    .parameters_json = "{}"}},
          })
          .has_value());
  REQUIRE(
      history.Append(UserPromptRecord{.text = "turn 1 prompt"}).has_value());
  REQUIRE(
      history.Append(AssistantTurnRecord{.text = "turn 1 reply"}).has_value());
  REQUIRE(history
              .Append(UserBashRecord{.command = "secret",
                                     .output = "hidden",
                                     .exclude_from_context = true})
              .has_value());

  const InferenceRequest req1 = compiler.Compile(
      "Different Live System!", history, "claude-sonnet-4-5", opts);
  CHECK(req1.system == "Frozen Turn 1 System Prompt.");
  CHECK(req1.session_id == "sess-cache-123");
  CHECK(req1.cache.retention == pike::ai::CacheRetention::kLong);
  CHECK(req1.cache.cache_system);
  CHECK(req1.cache.cache_tools);
  REQUIRE(req1.tools.size() == 2);
  CHECK(req1.tools[0].name == "read");
  CHECK(req1.tools[1].name == "bash");
  REQUIRE(req1.messages.size() == 2);
  CHECK(!req1.cache.message_breakpoints.empty());

  // Mid-session `/reload` + `tool_search` appends RuntimeContextDeltaRecord +
  // CheckpointRecord + SubagentExecutionRecord + Turn 2 prompt.
  REQUIRE(
      history
          .Append(RuntimeContextDeltaRecord{
              .kind = "resources_reload",
              .content = "Updated AGENTS.md instructions.",
              .added_tools = {pike::ai::ToolSchema{.name = "mcp__db__query",
                                                   .description = "query db",
                                                   .parameters_json = "{}"}},
          })
          .has_value());
  REQUIRE(
      history.Append(CheckpointRecord{.git_tree_sha = "deadbeef"}).has_value());
  REQUIRE(history
              .Append(SubagentExecutionRecord{
                  .child_session_id = "sub-1",
                  .agent_role = "researcher",
                  .task_summary = "check schema",
                  .result_summary = "3 tables found",
                  .success = true,
              })
              .has_value());
  const auto u2 = history.Append(UserPromptRecord{.text = "turn 2 prompt"});
  REQUIRE(u2.has_value());
  REQUIRE(history
              .Append(ModelChangeRecord{.provider = "anthropic",
                                        .model_id = "claude-opus-4-6"})
              .has_value());
  REQUIRE(history.Append(LabelRecord{.target_id = *u2, .label = "mark"})
              .has_value());

  const InferenceRequest req2 =
      compiler.Compile("Yet Another System!", history, "claude-opus-4-6", opts);

  // Prefix monotonicity invariant: system prompt is byte-identical, tools[0..1]
  // are unchanged with newly added tool strictly appended at index 2, and
  // messages[0..1] are 100% identical to req1.messages[0..1]!
  CHECK(req2.system == req1.system);
  REQUIRE(req2.tools.size() == 3);
  CHECK(req2.tools[0] == req1.tools[0]);
  CHECK(req2.tools[1] == req1.tools[1]);
  CHECK(req2.tools[2].name == "mcp__db__query");

  REQUIRE(req2.messages.size() == 5);
  CHECK(req2.messages[0] == req1.messages[0]);
  CHECK(req2.messages[1] == req1.messages[1]);
  CHECK(req2.messages[2].role == MessageRole::kUser);
  CHECK(req2.messages[2].content.find("<system_reminder>") !=
        std::string::npos);
  CHECK(req2.messages[2].content.find("Updated AGENTS.md instructions.") !=
        std::string::npos);
  CHECK(req2.messages[3].content.find("Subagent 'researcher'") !=
        std::string::npos);
  CHECK(req2.messages[4].content == "turn 2 prompt");
  CHECK(req2.cache.message_breakpoints.size() >= 1);
  CHECK(req2.cache.message_breakpoints.back() == 4);
}

TEST_CASE(
    "ContextCompiler: MaskStaleToolOutputs masks large stale tool outputs "
    "while keeping recent and small outputs verbatim") {
  const ContextCompiler compiler;
  std::string big_old_output;
  for (int i = 0; i < 120; ++i) {
    big_old_output += "line " + std::to_string(i) +
                      ": verbose compiler diagnostic payload padding text\n";
  }
  REQUIRE(big_old_output.size() > 2048);

  const std::string small_old_output = "short output (1 line)\n";
  std::string big_recent_output;
  for (int i = 0; i < 90; ++i) {
    big_recent_output +=
        "recent line " + std::to_string(i) + ": fresh file content padding\n";
  }
  REQUIRE(big_recent_output.size() > 2048);

  const std::vector<ConversationRecord> records{
      SessionGenesisRecord{.frozen_system_prompt = "sys"},
      UserPromptRecord{.text = "step 1"},
      AssistantTurnRecord{
          .tool_calls = {ToolCallRecord{.id = "call_old_big", .name = "bash"},
                         ToolCallRecord{.id = "call_old_small", .name = "ls"}},
          .stop_reason = "tool_calls",
      },
      ToolExecutionRecord{
          .tool_call_id = "call_old_big",
          .tool_name = "bash",
          .success = true,
          .content = big_old_output,
          .spilled_output_path = "/tmp/spill-old-big.log",
          .raw_byte_size = big_old_output.size(),
      },
      ToolExecutionRecord{
          .tool_call_id = "call_old_small",
          .tool_name = "ls",
          .success = true,
          .content = small_old_output,
          .raw_byte_size = small_old_output.size(),
      },
      UserPromptRecord{.text = "step 2"},
      AssistantTurnRecord{
          .tool_calls = {ToolCallRecord{.id = "call_recent_big",
                                        .name = "read"}},
          .stop_reason = "tool_calls",
      },
      ToolExecutionRecord{
          .tool_call_id = "call_recent_big",
          .tool_name = "read",
          .success = true,
          .content = big_recent_output,
          .raw_byte_size = big_recent_output.size(),
      },
      AssistantTurnRecord{.text = "all done"},
  };

  ContextCompiler::Options opts;
  opts.mask_stale_tool_outputs = true;
  // Keep only ~1500 tokens at the tail so call_recent_big stays inside the
  // recent window while call_old_big falls outside it.
  opts.keep_recent_tokens = 1500;

  const InferenceRequest req = compiler.Compile("sys", records, "m", opts);
  const pike::ai::ModelMessage* old_big_msg = nullptr;
  const pike::ai::ModelMessage* old_small_msg = nullptr;
  const pike::ai::ModelMessage* recent_big_msg = nullptr;
  for (const auto& m : req.messages) {
    if (m.tool_call_id == "call_old_big") old_big_msg = &m;
    if (m.tool_call_id == "call_old_small") old_small_msg = &m;
    if (m.tool_call_id == "call_recent_big") recent_big_msg = &m;
  }
  REQUIRE(old_big_msg != nullptr);
  REQUIRE(old_small_msg != nullptr);
  REQUIRE(recent_big_msg != nullptr);

  CHECK(old_big_msg->content.find("[Output masked") != std::string::npos);
  CHECK(old_big_msg->content.find("from bash") != std::string::npos);
  CHECK(old_big_msg->content.find("/tmp/spill-old-big.log") !=
        std::string::npos);
  CHECK(old_small_msg->content == small_old_output);
  CHECK(recent_big_msg->content == big_recent_output);
}

TEST_CASE(
    "ContextCompiler: preserves ThinkingBlock and TextBlock signatures across "
    "compilation") {
  const ContextCompiler compiler;
  const std::vector<ConversationRecord> records{
      UserPromptRecord{.text = "hello"},
      AssistantTurnRecord{
          .text = "signed reply",
          .text_signature = "text-sig-42",
          .reasoning = "deep thought",
          .reasoning_signature = "think-sig-99",
      },
      AssistantTurnRecord{
          .text = "text-only signed",
          .text_signature = "text-sig-only",
      },
      AssistantTurnRecord{
          .text = "redacted thinking",
          .reasoning_signature = "redacted-think-sig",
      },
  };

  const InferenceRequest request = compiler.Compile("sys", records, "m");
  REQUIRE(request.messages.size() == 4);

  REQUIRE(request.messages[1].blocks.size() == 2);
  const auto* think1 =
      std::get_if<pike::ai::ThinkingBlock>(&request.messages[1].blocks[0]);
  REQUIRE(think1 != nullptr);
  CHECK(think1->thinking == "deep thought");
  CHECK(think1->signature == "think-sig-99");
  const auto* text1 =
      std::get_if<pike::ai::TextBlock>(&request.messages[1].blocks[1]);
  REQUIRE(text1 != nullptr);
  CHECK(text1->text == "signed reply");
  CHECK(text1->signature == "text-sig-42");

  REQUIRE(request.messages[2].blocks.size() == 1);
  const auto* text2 =
      std::get_if<pike::ai::TextBlock>(&request.messages[2].blocks[0]);
  REQUIRE(text2 != nullptr);
  CHECK(text2->text == "text-only signed");
  CHECK(text2->signature == "text-sig-only");

  REQUIRE(request.messages[3].blocks.size() == 2);
  const auto* think3 =
      std::get_if<pike::ai::ThinkingBlock>(&request.messages[3].blocks[0]);
  REQUIRE(think3 != nullptr);
  CHECK(think3->thinking.empty());
  CHECK(think3->signature == "redacted-think-sig");
}

TEST_CASE(
    "ContextCompiler: preserves interleaved AssistantTurnRecord blocks, "
    "thought_signature fallback, and RuntimeContextDeltaRecord removed_tools") {
  const ContextCompiler compiler;

  const std::vector<pike::ai::AssistantBlock> interleaved{
      pike::ai::ThinkingBlock{.thinking = "step 1 thought", .signature = "s1"},
      pike::ai::TextBlock{.text = "Reading file first.", .signature = "ts1"},
      pike::ai::ToolUseBlock{
          .id = "call_1", .name = "read", .input_json = R"({"path":"a.hpp"})"},
      pike::ai::ThinkingBlock{.thinking = "step 2 thought", .signature = "s2"},
      pike::ai::TextBlock{.text = "Also grepping."},
      pike::ai::ToolUseBlock{
          .id = "call_2", .name = "grep", .input_json = R"({"pattern":"Foo"})"},
  };

  const std::vector<ConversationRecord> records{
      SessionGenesisRecord{
          .frozen_system_prompt = "Frozen system.",
          .frozen_tools =
              {
                  pike::ai::ToolSchema{.name = "read", .parameters_json = "{}"},
                  pike::ai::ToolSchema{.name = "mcp__srv__alpha",
                                       .parameters_json = "{}"},
                  pike::ai::ToolSchema{.name = "grep", .parameters_json = "{}"},
                  pike::ai::ToolSchema{.name = "mcp__srv__beta",
                                       .parameters_json = "{}"},
              },
      },
      UserPromptRecord{.text = "inspect codebase"},
      AssistantTurnRecord{
          .stop_reason = "tool_calls",
          .blocks = interleaved,
      },
      ToolExecutionRecord{
          .tool_call_id = "call_1", .tool_name = "read", .content = "ok1"},
      ToolExecutionRecord{
          .tool_call_id = "call_2", .tool_name = "grep", .content = "ok2"},
      RuntimeContextDeltaRecord{
          .kind = "mcp_update",
          .added_tools = {pike::ai::ToolSchema{.name = "mcp__srv__gamma",
                                               .parameters_json = "{}"}},
          .removed_tools = {"mcp__srv__alpha", "mcp__srv__beta"},
      },
      AssistantTurnRecord{
          .tool_calls = {ToolCallRecord{.id = "call_gem",
                                        .name = "read",
                                        .arguments = R"({"path":"b.hpp"})",
                                        .thought_signature = "gem-fc-sig-77"}},
          .stop_reason = "tool_calls",
      },
      ToolExecutionRecord{
          .tool_call_id = "call_gem", .tool_name = "read", .content = "ok3"},
      RuntimeContextDeltaRecord{
          .kind = "mcp_reenable",
          .added_tools = {pike::ai::ToolSchema{.name = "mcp__srv__alpha",
                                               .parameters_json = "{}"}},
      },
  };

  const InferenceRequest req = compiler.Compile("ignored", records, "m");
  REQUIRE(req.tools.size() == 4);
  CHECK(req.tools[0].name == "read");
  CHECK(req.tools[1].name == "grep");
  CHECK(req.tools[2].name == "mcp__srv__gamma");
  CHECK(req.tools[3].name == "mcp__srv__alpha");

  REQUIRE(req.messages.size() == 6);
  CHECK(req.messages[1].blocks == interleaved);
  CHECK(req.messages[1].content == "Reading file first.Also grepping.");

  // Fallback reconstruction preserves ToolCallRecord::thought_signature.
  REQUIRE(req.messages[4].blocks.size() == 2);
  const auto* gem_sig =
      std::get_if<pike::ai::ThinkingBlock>(&req.messages[4].blocks[0]);
  REQUIRE(gem_sig != nullptr);
  CHECK(gem_sig->signature == "gem-fc-sig-77");
  const auto* gem_call =
      std::get_if<pike::ai::ToolUseBlock>(&req.messages[4].blocks[1]);
  REQUIRE(gem_call != nullptr);
  CHECK(gem_call->id == "call_gem");
}

TEST_CASE(
    "ContextCompiler: quantized observation masking keeps historical prefix "
    "byte-identical across small turns within a step") {
  const ContextCompiler compiler;
  ContextCompiler::Options opts;
  opts.mask_stale_tool_outputs = true;
  opts.keep_recent_tokens = 2000;
  opts.observation_mask_step_tokens = 1000;

  // Fixed 1-char-per-token estimator makes step math exact and transparent.
  opts.token_estimator = [](std::string_view text) { return text.size(); };

  const std::string tool_payload_2200(2200, 'x');  // > 2048 bytes, 2200 tokens
  std::vector<ConversationRecord> records{
      UserPromptRecord{.text = std::string(100, 'u')},  // cum_before = 0
      AssistantTurnRecord{
          .tool_calls = {ToolCallRecord{.id = "t1", .name = "read"}},
          .stop_reason = "tool_calls",
      },  // cum_before = 100, +4 = 104
      ToolExecutionRecord{
          .tool_call_id = "t1",
          .tool_name = "read",
          .content = tool_payload_2200,
      },  // cum_before = 104, +2200 = 2304
      AssistantTurnRecord{
          .tool_calls = {ToolCallRecord{.id = "t2", .name = "read"}},
          .stop_reason = "tool_calls",
      },  // cum_before = 2304, +4 = 2308
      ToolExecutionRecord{
          .tool_call_id = "t2",
          .tool_name = "read",
          .content = std::string(900, 'y'),
      },  // cum_before = 2308, +900 = 3208 (total > 3000 -> cutoff = 1000)
      AssistantTurnRecord{.text = std::string(50, 'a')},  // total = 3258
  };

  const InferenceRequest turn_a = compiler.Compile("sys", records, "m", opts);
  REQUIRE(turn_a.messages.size() == 6);
  CHECK(turn_a.messages[2].content.find("[Output masked") != std::string::npos);

  // Append several small turns (staying below 4000 total tokens so the 1000-tok
  // quantized cutoff stays fixed at 1000, then even with another >2048B tool at
  // cum_before >= 1000).
  std::vector<ConversationRecord> with_mid_big{
      UserPromptRecord{.text = std::string(100, 'u')},  // [0..100)
      AssistantTurnRecord{
          .tool_calls = {ToolCallRecord{.id = "t_first", .name = "read"}},
          .stop_reason = "tool_calls",
      },  // [100..107)
      ToolExecutionRecord{
          .tool_call_id = "t_first",
          .tool_name = "read",
          .content = std::string(2100, 'a'),
      },  // cum_before = 107 < 1000 -> MASKED once total >= 3000
      AssistantTurnRecord{
          .tool_calls = {ToolCallRecord{.id = "t_second", .name = "read"}},
          .stop_reason = "tool_calls",
      },  // cum_before = 2207 >= 1000 -> STAYS UNMASKED until total >= 5000!
      ToolExecutionRecord{
          .tool_call_id = "t_second",
          .tool_name = "read",
          .content = std::string(2100, 'b'),
      },  // cum_before = 2215 (total = 4315 -> excess = 2315 -> cutoff = 2000)
      AssistantTurnRecord{.text = std::string(40, 'r')},  // total = 4355
  };

  const InferenceRequest baseline =
      compiler.Compile("sys", with_mid_big, "m", opts);
  REQUIRE(baseline.messages.size() == 6);
  CHECK(baseline.messages[2].content.find("[Output masked") !=
        std::string::npos);
  // Under sliding-window masking, t_second (at cum_before = 2215 with 2140
  // tokens from the end > keep_recent 2000) would have flipped to masked as
  // soon as a 60-token turn arrived! With step=1000, cutoff=2000 < 2215 keeps
  // the entire prefix byte-for-byte identical across consecutive small turns!
  CHECK(baseline.messages[4].content == std::string(2100, 'b'));

  for (int turn = 0; turn < 5; ++turn) {
    with_mid_big.push_back(UserPromptRecord{.text = std::string(50, 'q')});
    with_mid_big.push_back(AssistantTurnRecord{.text = std::string(50, 'p')});
    const InferenceRequest next =
        compiler.Compile("sys", with_mid_big, "m", opts);
    REQUIRE(next.messages.size() ==
            baseline.messages.size() +
                static_cast<std::size_t>((turn + 1) * 2));
    for (std::size_t i = 0; i < baseline.messages.size(); ++i) {
      CAPTURE(turn);
      CAPTURE(i);
      CHECK(next.messages[i] == baseline.messages[i]);
    }
    CHECK(next.cache.message_breakpoints.front() ==
          baseline.cache.message_breakpoints.front());
  }

  // Once total visible tokens cross 5000 (excess >= 3000 -> cutoff steps to
  // 3000 > 2215), t_second cleanly transitions to masked on the step boundary.
  with_mid_big.push_back(UserPromptRecord{.text = std::string(200, 'q')});
  with_mid_big.push_back(AssistantTurnRecord{.text = std::string(100, 'p')});
  const InferenceRequest stepped =
      compiler.Compile("sys", with_mid_big, "m", opts);
  CHECK(stepped.messages[4].content.find("[Output masked") !=
        std::string::npos);
}

TEST_CASE(
    "ContextCompiler: coalesces consecutive user messages across aborted and "
    "errored assistant turns while preserving multimodal content_blocks") {
  const ContextCompiler compiler;
  const pike::ai::ImageBlock img1{.data = "AAAA", .mime_type = "image/png"};
  const pike::ai::ImageBlock img2{.data = "BBBB", .mime_type = "image/jpeg"};

  const std::vector<ConversationRecord> records{
      UserPromptRecord{
          .text = "first attempt",
          .content_blocks = {pike::ai::TextBlock{.text = "first attempt"},
                             img1},
      },
      AssistantTurnRecord{
          .text = "partial",
          .stop_reason = "aborted",
      },
      RuntimeContextDeltaRecord{
          .kind = "reload",
          .content = "Reloaded rules.",
      },
      UserPromptRecord{
          .text = "second attempt",
      },
      AssistantTurnRecord{
          .stop_reason = "error",
          .error_message = "503 upstream",
      },
      UserPromptRecord{
          .text = "third attempt",
          .content_blocks = {pike::ai::TextBlock{.text = "third attempt"},
                             img2},
      },
      AssistantTurnRecord{
          .text = "succeeded!",
          .stop_reason = "stop",
      },
      UserPromptRecord{
          .text = "follow-up question",
      },
  };

  const InferenceRequest req = compiler.Compile("sys", records, "m");
  // Strictly alternating roles: [0] kUser, [1] kAssistant, [2] kUser.
  REQUIRE(req.messages.size() == 3);
  CHECK(req.messages[0].role == MessageRole::kUser);
  CHECK(req.messages[1].role == MessageRole::kAssistant);
  CHECK(req.messages[2].role == MessageRole::kUser);

  CHECK(req.messages[0].content.find("first attempt") != std::string::npos);
  CHECK(req.messages[0].content.find("Reloaded rules.") != std::string::npos);
  CHECK(req.messages[0].content.find("second attempt") != std::string::npos);
  CHECK(req.messages[0].content.find("third attempt") != std::string::npos);

  std::size_t image_count = 0;
  std::string combined_block_text;
  for (const pike::ai::ContentBlock& blk : req.messages[0].content_blocks) {
    if (const auto* tb = std::get_if<pike::ai::TextBlock>(&blk)) {
      combined_block_text += tb->text;
    } else if (std::holds_alternative<pike::ai::ImageBlock>(blk)) {
      ++image_count;
    }
  }
  CHECK(image_count == 2);
  CHECK(combined_block_text.find("first attempt") != std::string::npos);
  CHECK(combined_block_text.find("second attempt") != std::string::npos);
  CHECK(combined_block_text.find("third attempt") != std::string::npos);

  REQUIRE(req.cache.message_breakpoints.size() == 2);
  CHECK(req.cache.message_breakpoints[0] == 1);
  CHECK(req.cache.message_breakpoints[1] == 2);
}
