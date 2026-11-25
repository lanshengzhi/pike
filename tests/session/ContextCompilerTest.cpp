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
