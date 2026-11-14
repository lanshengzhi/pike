#include "pike/session/TurnEngine.hpp"

#include <pike/ai/ProviderAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/support/Result.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

// Model-facing text for one ToolOutcome: successes pass the normalized
// content through; failures prepend a deterministic one-line error summary.
std::string NormalizeOutcome(const pike::tools::ToolOutcome& outcome) {
  if (outcome.success) {
    return outcome.content;
  }
  std::string text =
      "Error[" + std::string{pike::ErrorCodeName(outcome.error.code)} + "]: " +
      outcome.error.message;
  if (!outcome.content.empty()) {
    text += '\n';
    text += outcome.content;
  }
  return text;
}

}  // namespace

TurnEngine::TurnEngine(pike::EventLoop& loop, pike::ai::ProviderAdapter& adapter,
                       pike::tools::ToolPipeline& pipeline, Config config)
    : loop_(loop),
      adapter_(adapter),
      pipeline_(pipeline),
      config_(std::move(config)) {}

TurnEngine::~TurnEngine() = default;

pike::Result<TurnResult> TurnEngine::Run(std::string_view user_prompt,
                                         EventObserver observer) {
  std::vector<pike::ai::ModelMessage> transcript;
  transcript.push_back(pike::ai::ModelMessage{
      .role = pike::ai::MessageRole::kUser,
      .content = std::string{user_prompt},
  });

  for (std::size_t turn = 1;; ++turn) {
    if (turn > config_.max_turns) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "turn engine exceeded max_turns without the model "
                        "completing the run");
    }

    pike::ai::InferenceRequest request;
    request.model = config_.model;
    request.system = config_.system_prompt;
    request.messages = transcript;
    request.tools = pipeline_.ToolSchemas();

    std::string turn_text;
    std::vector<pike::ai::AssistantBlock> turn_blocks;
    std::vector<pike::ai::ToolCall> tool_calls;
    const auto stream =
        adapter_.Stream(request, [&](const pike::ai::StreamEvent& event) {
          if (observer) {
            observer(event);
          }
          if (const auto* delta = std::get_if<pike::ai::TextDelta>(&event)) {
            turn_text += delta->text;
            if (turn_blocks.empty() ||
                !std::holds_alternative<pike::ai::TextBlock>(turn_blocks.back())) {
              turn_blocks.emplace_back(pike::ai::TextBlock{});
            }
            std::get<pike::ai::TextBlock>(turn_blocks.back()).text += delta->text;
          } else if (const auto* reasoning =
                         std::get_if<pike::ai::ReasoningDelta>(&event)) {
            if (turn_blocks.empty() ||
                !std::holds_alternative<pike::ai::ThinkingBlock>(
                    turn_blocks.back())) {
              turn_blocks.emplace_back(pike::ai::ThinkingBlock{});
            }
            std::get<pike::ai::ThinkingBlock>(turn_blocks.back()).thinking +=
                reasoning->text;
          } else if (const auto* signature =
                         std::get_if<pike::ai::ThinkingSignature>(&event)) {
            if (turn_blocks.empty() ||
                !std::holds_alternative<pike::ai::ThinkingBlock>(
                    turn_blocks.back())) {
              turn_blocks.emplace_back(pike::ai::ThinkingBlock{});
            }
            std::get<pike::ai::ThinkingBlock>(turn_blocks.back()).signature +=
                signature->signature;
          } else if (const auto* call = std::get_if<pike::ai::ToolCall>(&event)) {
            // The decoder emits fully reassembled calls before StreamFinished.
            tool_calls.push_back(*call);
          }
        });
    if (!stream.has_value()) {
      return std::unexpected(stream.error());
    }

    pike::ai::ModelMessage assistant{
        .role = pike::ai::MessageRole::kAssistant,
        .content = turn_text,
    };
    assistant.tool_calls.reserve(tool_calls.size());
    turn_blocks.reserve(turn_blocks.size() + tool_calls.size());
    for (const pike::ai::ToolCall& call : tool_calls) {
      assistant.tool_calls.push_back(pike::ai::ToolCallRef{
          .id = call.id,
          .name = call.name,
          .arguments = call.arguments,
      });
      turn_blocks.push_back(pike::ai::ToolUseBlock{
          .id = call.id,
          .name = call.name,
          .input_json = call.arguments,
      });
    }
    assistant.blocks = std::move(turn_blocks);
    transcript.push_back(std::move(assistant));

    if (tool_calls.empty()) {
      return TurnResult{
          .assistant_text = turn_text,
          .turns = turn,
          .transcript = std::move(transcript),
      };
    }

    std::vector<pike::tools::ToolCallRequest> batch;
    batch.reserve(tool_calls.size());
    for (const pike::ai::ToolCall& call : tool_calls) {
      batch.push_back(pike::tools::ToolCallRequest{
          .id = call.id,
          .name = call.name,
          .arguments = call.arguments,
      });
    }
    const std::vector<pike::tools::ToolOutcome> outcomes = pipeline_.Execute(batch);
    for (const pike::tools::ToolOutcome& outcome : outcomes) {
      transcript.push_back(pike::ai::ModelMessage{
          .role = pike::ai::MessageRole::kTool,
          .content = NormalizeOutcome(outcome),
          .tool_use_id = outcome.tool_call_id,
          .tool_call_id = outcome.tool_call_id,
      });
    }
  }
}

}  // namespace pike::session
