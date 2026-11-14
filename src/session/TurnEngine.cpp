#include "pike/session/TurnEngine.hpp"

#include <pike/ai/ProviderAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/ContextCompiler.hpp>
#include <pike/session/ConversationHistory.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/support/Result.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <span>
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
                                         EventObserver observer,
                                         RecordObserver record_observer) {
  return RunImpl({}, user_prompt, std::move(observer),
                 std::move(record_observer));
}

pike::Result<TurnResult> TurnEngine::RunWithHistory(
    std::span<const ConversationRecord> history, std::string_view user_prompt,
    EventObserver observer, RecordObserver record_observer) {
  std::vector<pike::ai::ModelMessage> transcript;
  if (!history.empty()) {
    const ContextCompiler compiler;
    transcript = compiler.Compile("", history).messages;
  }
  return RunImpl(std::move(transcript), user_prompt, std::move(observer),
                 std::move(record_observer));
}

pike::Result<TurnResult> TurnEngine::RunWithHistory(
    const ConversationHistory& history, std::string_view user_prompt,
    EventObserver observer, RecordObserver record_observer) {
  const ContextCompiler compiler;
  std::vector<pike::ai::ModelMessage> transcript =
      compiler.Compile("", history).messages;
  return RunImpl(std::move(transcript), user_prompt, std::move(observer),
                 std::move(record_observer));
}

pike::Result<TurnResult> TurnEngine::RunImpl(
    std::vector<pike::ai::ModelMessage> transcript, std::string_view user_prompt,
    EventObserver observer, RecordObserver record_observer) {
  transcript.push_back(pike::ai::ModelMessage{
      .role = pike::ai::MessageRole::kUser,
      .content = std::string{user_prompt},
  });

  std::vector<ConversationRecord> new_records;
  new_records.push_back(
      ConversationRecord{UserPromptRecord{.text = std::string{user_prompt}}});
  // The opening UserPromptRecord stays in `new_records` but is journaled
  // lazily, together with the first record that follows it (or at the end of a
  // successful run). Journaling the prompt by itself would make a run that
  // aborts before the model answers leave an empty, listable session behind
  // (T09); every later record still commits as soon as it is produced, so a
  // crash mid-run never loses completed work (T13).
  bool prompt_pending = true;
  const auto publish = [&record_observer](const ConversationRecord& record)
      -> pike::Status {
    if (record_observer) {
      return record_observer(record);
    }
    return pike::Ok();
  };
  const auto commit_prompt = [&new_records, &prompt_pending, &publish]()
      -> pike::Status {
    if (!prompt_pending) {
      return pike::Ok();
    }
    prompt_pending = false;
    return publish(new_records.front());
  };
  const auto commit = [&new_records, &commit_prompt, &publish](
                          ConversationRecord record) -> pike::Status {
    new_records.push_back(std::move(record));
    PIKE_TRY(commit_prompt());
    return publish(new_records.back());
  };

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
    std::string turn_reasoning;
    std::string turn_signature;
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
            turn_reasoning += reasoning->text;
            if (turn_blocks.empty() ||
                !std::holds_alternative<pike::ai::ThinkingBlock>(
                    turn_blocks.back())) {
              turn_blocks.emplace_back(pike::ai::ThinkingBlock{});
            }
            std::get<pike::ai::ThinkingBlock>(turn_blocks.back()).thinking +=
                reasoning->text;
          } else if (const auto* signature =
                         std::get_if<pike::ai::ThinkingSignature>(&event)) {
            turn_signature += signature->signature;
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
    AssistantTurnRecord assistant_record{
        .text = turn_text,
        .reasoning = turn_reasoning,
        .reasoning_signature = turn_signature,
    };
    assistant_record.tool_calls.reserve(tool_calls.size());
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
      assistant_record.tool_calls.push_back(ToolCallRecord{
          .id = call.id,
          .name = call.name,
          .arguments = call.arguments,
      });
    }
    assistant.blocks = std::move(turn_blocks);
    transcript.push_back(std::move(assistant));
    PIKE_TRY(commit(std::move(assistant_record)));

    if (tool_calls.empty()) {
      PIKE_TRY(commit_prompt());
      return TurnResult{
          .assistant_text = turn_text,
          .turns = turn,
          .transcript = std::move(transcript),
          .new_records = std::move(new_records),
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
    for (std::size_t i = 0; i < outcomes.size(); ++i) {
      const pike::tools::ToolOutcome& outcome = outcomes[i];
      const std::string normalized = NormalizeOutcome(outcome);
      transcript.push_back(pike::ai::ModelMessage{
          .role = pike::ai::MessageRole::kTool,
          .content = normalized,
          .tool_use_id = outcome.tool_call_id,
          .tool_call_id = outcome.tool_call_id,
      });
      ToolExecutionRecord record{
          .tool_call_id = outcome.tool_call_id,
          .tool_name = outcome.name,
          .arguments_json = i < batch.size() ? batch[i].arguments : std::string{},
          .success = outcome.success,
          .content = normalized,
      };
      if (!outcome.success) {
        record.error_code =
            std::string{pike::ErrorCodeName(outcome.error.code)};
        record.error_message = outcome.error.message;
      }
      PIKE_TRY(commit(std::move(record)));
    }
  }
}

}  // namespace pike::session
