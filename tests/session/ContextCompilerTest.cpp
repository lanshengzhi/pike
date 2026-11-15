#include <doctest/doctest.h>

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/session/ContextCompiler.hpp"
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
using pike::session::ConversationRecord;
using pike::session::UserPromptRecord;

}  // namespace

TEST_CASE("ContextCompiler: records and system prompt become a product-neutral request") {
  const ContextCompiler compiler;
  const std::vector<ConversationRecord> records{
      UserPromptRecord{.text = "first prompt"},
      AssistantTurnRecord{.text = "first answer"},
      UserPromptRecord{.text = "follow-up"},
  };

  const InferenceRequest request = compiler.Compile("You are pike.", records, "mock-model");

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

TEST_CASE("ContextCompiler: the latest compaction boundary elides earlier records") {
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

TEST_CASE("ContextCompiler: a lone compaction boundary is the model-visible start") {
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

TEST_CASE("ContextCompiler: edge inputs compile deterministically") {
  const ContextCompiler compiler;

  SUBCASE("empty records yield a system-only request") {
    const InferenceRequest request = compiler.Compile(
        "sys only", std::span<const ConversationRecord>{}, "m");
    CHECK(request.system == "sys only");
    CHECK(request.messages.empty());
  }

  SUBCASE("empty system prompt is preserved as-is") {
    const std::vector<ConversationRecord> records{UserPromptRecord{.text = "hi"}};
    const InferenceRequest request = compiler.Compile("", records);
    CHECK(request.system.empty());
    CHECK(request.model.empty());
    REQUIRE(request.messages.size() == 1);
    CHECK(request.messages[0].content == "hi");
  }

  SUBCASE("compiler is stateless: repeated compiles are independent") {
    const std::vector<ConversationRecord> records{UserPromptRecord{.text = "one"}};
    const InferenceRequest first = compiler.Compile("A", records);
    const InferenceRequest second = compiler.Compile("B", records);
    CHECK(first.system == "A");
    CHECK(second.system == "B");
    CHECK(first.messages.size() == 1);
    CHECK(second.messages.size() == 1);
  }
}
