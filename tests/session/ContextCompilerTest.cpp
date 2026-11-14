#include <doctest/doctest.h>

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/session/ContextCompiler.hpp"
#include "pike/session/ConversationRecord.hpp"

#include <string>
#include <vector>

namespace {

using pike::ai::InferenceRequest;
using pike::ai::MessageRole;
using pike::session::AssistantTurnRecord;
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

TEST_CASE("ContextCompiler: edge inputs compile deterministically") {
  const ContextCompiler compiler;

  SUBCASE("empty records yield a system-only request") {
    const InferenceRequest request = compiler.Compile("sys only", {}, "m");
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
