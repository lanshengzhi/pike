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
using pike::session::CompactionBoundaryRecord;
using pike::session::ContextCompiler;
using pike::session::ContextEditRecord;
using pike::session::ConversationHistory;
using pike::session::ConversationRecord;
using pike::session::CustomEntryRecord;
using pike::session::CustomMessageRecord;
using pike::session::LabelRecord;
using pike::session::ModelChangeRecord;
using pike::session::SystemMessageRecord;
using pike::session::SystemSectionDelta;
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
      .stop_reason = "toolUse",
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
    "ContextCompiler: replays pi system deltas, context_edit, custom_message, "
    "and excluded bashExecution") {
  ConversationHistory history{"s-pi-projection"};
  REQUIRE(
      history
          .Append(SystemMessageRecord{
              .content = "Base system.",
              .sections = {SystemSectionDelta{.name = "a", .value = "SecA"},
                           SystemSectionDelta{.name = "b", .value = "SecB"}},
              .tools_added = {pike::ai::ToolSchema{.name = "read",
                                                   .description = "r",
                                                   .parameters_json = "{}"},
                              pike::ai::ToolSchema{.name = "bash",
                                                   .description = "b",
                                                   .parameters_json = "{}"}},
          })
          .has_value());
  const auto u1 = history.Append(UserPromptRecord{.text = "omit me"});
  REQUIRE(u1.has_value());
  const auto u2 = history.Append(UserPromptRecord{.text = "original prompt"});
  REQUIRE(u2.has_value());
  REQUIRE(history
              .Append(UserBashRecord{.command = "secret",
                                     .output = "hidden",
                                     .exclude_from_context = true})
              .has_value());
  REQUIRE(history
              .Append(UserBashRecord{.command = "visible",
                                     .output = "shown",
                                     .exclude_from_context = false})
              .has_value());
  REQUIRE(history
              .Append(CustomEntryRecord{.custom_type = "extension-state",
                                        .data_json = R"({"k":1})"})
              .has_value());
  REQUIRE(history
              .Append(CustomMessageRecord{.custom_type = "hook",
                                          .content_text = "custom note",
                                          .display = true})
              .has_value());
  REQUIRE(
      history
          .Append(SystemMessageRecord{
              .content = "Appendment.",
              .sections = {SystemSectionDelta{.name = "a",
                                              .value = std::nullopt},
                           SystemSectionDelta{.name = "b", .value = "SecB-v2"}},
              .tools_added = {pike::ai::ToolSchema{
                  .name = "grep", .description = "g", .parameters_json = "{}"}},
              .tools_removed = {"bash"},
          })
          .has_value());
  REQUIRE(history.Append(ContextEditRecord{.target_id = *u1, .omit = true})
              .has_value());
  REQUIRE(history
              .Append(ContextEditRecord{.target_id = *u2,
                                        .omit = false,
                                        .replacement_text = "edited prompt"})
              .has_value());
  REQUIRE(
      history.Append(ModelChangeRecord{.provider = "magpie", .model_id = "m2"})
          .has_value());
  REQUIRE(history.Append(LabelRecord{.target_id = *u2, .label = "mark"})
              .has_value());

  const ContextCompiler compiler;
  const InferenceRequest req = compiler.Compile("ignored", history, "m2");
  CHECK(req.system == "Base system.\n\nAppendment.\n\nSecB-v2");
  REQUIRE(req.tools.size() == 2);
  CHECK(req.tools[0].name == "read");
  CHECK(req.tools[1].name == "grep");

  REQUIRE(req.messages.size() == 3);
  CHECK(req.messages[0].content == "edited prompt");
  CHECK(req.messages[1].content.find("visible") != std::string::npos);
  CHECK(req.messages[2].content == "custom note");
}

TEST_CASE(
    "ContextCompiler: compaction without embedded systemMessage retains prior "
    "system deltas and assistant context_edit preserves structured blocks") {
  ConversationHistory history{"s-comp-no-sys"};
  REQUIRE(
      history
          .Append(SystemMessageRecord{
              .content = "Base system.",
              .sections = {SystemSectionDelta{.name = "s1", .value = "KeepMe"}},
              .tools_added = {pike::ai::ToolSchema{
                  .name = "read", .description = "r", .parameters_json = "{}"}},
          })
          .has_value());
  REQUIRE(history.Append(UserPromptRecord{.text = "old"}).has_value());
  REQUIRE(history
              .Append(CompactionBoundaryRecord{
                  .summary = "prior summary",
                  .first_kept_record_id = "",
                  .kept_record_count = 0,
              })
              .has_value());
  const auto ast_id =
      history.Append(AssistantTurnRecord{.text = "original reply"});
  REQUIRE(ast_id.has_value());
  REQUIRE(history
              .Append(ContextEditRecord{
                  .target_id = *ast_id,
                  .omit = false,
                  .replacement_text = "edited reply",
                  .replacement_assistant_blocks =
                      {pike::ai::ThinkingBlock{.thinking = "edited thought",
                                               .signature = "tsig"},
                       pike::ai::TextBlock{.text = "edited reply",
                                           .signature = "xsig"},
                       pike::ai::ToolUseBlock{.id = "c1",
                                              .name = "read",
                                              .input_json = R"({"path":"a"})"}},
                  .replacement_is_array = true,
              })
              .has_value());

  const ContextCompiler compiler;
  const InferenceRequest req = compiler.Compile("fallback", history, "m1");
  CHECK(req.system == "Base system.\n\nKeepMe");
  REQUIRE(req.tools.size() == 1);
  CHECK(req.tools[0].name == "read");

  REQUIRE(req.messages.size() == 2);
  CHECK(req.messages[0].content == "[Compaction summary] prior summary");
  CHECK(req.messages[1].content == "edited reply");
  REQUIRE(req.messages[1].blocks.size() == 3);
  if (req.messages[1].blocks.size() == 3) {
    const auto* edited_call =
        std::get_if<pike::ai::ToolUseBlock>(&req.messages[1].blocks[2]);
    REQUIRE(edited_call != nullptr);
    if (edited_call != nullptr) {
      CHECK(edited_call->id == "c1");
    }
  }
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
