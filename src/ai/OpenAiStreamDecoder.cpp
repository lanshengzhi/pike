#include "pike/ai/OpenAiStreamDecoder.hpp"

#include <glaze/glaze.hpp>

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pike::ai {

// Wire shapes (OpenAI chat.completion.chunk). Unknown JSON fields are ignored;
// nullable/missing fields map to std::optional.
namespace openai_stream_wire {

struct ChunkToolCallFunction {
  std::optional<std::string> name{};
  std::optional<std::string> arguments{};
};

struct ChunkToolCall {
  std::optional<std::size_t> index{};
  std::optional<std::string> id{};
  std::optional<std::string> type{};
  std::optional<ChunkToolCallFunction> function{};
};

struct ChunkDelta {
  std::optional<std::string> content{};
  std::optional<std::string> reasoning_content{};
  std::optional<std::string> reasoning{};
  std::optional<std::vector<ChunkToolCall>> tool_calls{};
};

struct ChunkChoice {
  std::optional<ChunkDelta> delta{};
  std::optional<std::string> finish_reason{};
};

struct ChunkUsage {
  std::optional<std::int64_t> prompt_tokens{};
  std::optional<std::int64_t> completion_tokens{};
  std::optional<std::int64_t> total_tokens{};
};

struct ErrorBody {
  std::optional<std::string> message{};
  std::optional<std::string> type{};
  std::optional<std::string> code{};
};

// Superset wire body: stream chunks carry choices/usage, terminal error
// envelopes carry error. A single parse classifies the payload.
struct WireBody {
  std::optional<ErrorBody> error{};
  std::optional<std::vector<ChunkChoice>> choices{};
  std::optional<ChunkUsage> usage{};
};

}  // namespace openai_stream_wire

using namespace openai_stream_wire;

namespace {

Result<FinishReason> MapFinishReason(std::string_view reason) {
  if (reason == "stop") {
    return FinishReason::kStop;
  }
  if (reason == "length") {
    return FinishReason::kLength;
  }
  if (reason == "tool_calls") {
    return FinishReason::kToolCalls;
  }
  if (reason == "content_filter") {
    return FinishReason::kContentFilter;
  }
  return Fail(ErrorCode::kProtocolError,
              std::string{"Unknown OpenAI finish_reason: '"} +
                  std::string{reason} + "'");
}

ErrorCode MapErrorCode(std::string_view code, std::string_view type) {
  // Classify by error.code first (error.type is unreliable per wire notes);
  // fall back to error.type for known families.
  if (code == "context_length_exceeded") {
    return ErrorCode::kContextLengthExceeded;
  }
  if (code == "invalid_api_key") {
    return ErrorCode::kAuthError;
  }
  if (code == "rate_limit_exceeded" || code == "slow_down") {
    return ErrorCode::kRateLimited;
  }
  if (code == "insufficient_quota" || code == "credit_balance_exhausted") {
    return ErrorCode::kUpstreamBadRequest;  // Non-retryable billing failure.
  }
  if (type == "server_error") {
    return ErrorCode::kUpstreamServerError;
  }
  return ErrorCode::kUpstreamBadRequest;
}

[[nodiscard]] bool IsValidJson(std::string_view text) {
  glz::generic value{};
  return !static_cast<bool>(glz::read_json(value, text));
}

void ApplyToolCallDeltas(const auto& tool_calls, auto& pending_tool_calls,
                         const auto& emit) {
  for (const auto& tool_call : tool_calls) {
    const std::size_t index = tool_call.index.value_or(0);
    auto& pending = pending_tool_calls[index];
    ToolCallDelta delta{.index = index};
    if (tool_call.id.has_value()) {
      pending.id = *tool_call.id;
      delta.id = *tool_call.id;
    }
    if (tool_call.function.has_value()) {
      if (tool_call.function->name.has_value()) {
        pending.name = *tool_call.function->name;
        delta.name = *tool_call.function->name;
      }
      if (tool_call.function->arguments.has_value()) {
        pending.arguments += *tool_call.function->arguments;
        delta.arguments_fragment = *tool_call.function->arguments;
      }
    }
    emit(delta);
  }
}

void ApplyChoiceDelta(const auto& delta, auto& pending_tool_calls,
                      const auto& emit) {
  if (delta.content.has_value()) {
    emit(TextDelta{.text = *delta.content});
  }
  if (delta.reasoning_content.has_value()) {
    emit(ReasoningDelta{.text = *delta.reasoning_content});
  } else if (delta.reasoning.has_value()) {
    emit(ReasoningDelta{.text = *delta.reasoning});
  }
  if (delta.tool_calls.has_value()) {
    ApplyToolCallDeltas(*delta.tool_calls, pending_tool_calls, emit);
  }
}

Status FlushPendingToolCalls(auto& pending_tool_calls, const auto& emit) {
  // Reassemble every pending tool call (ascending stream index) before
  // the finish event so consumers never join JSON fragments.
  for (auto& [index, pending] : pending_tool_calls) {
    (void)index;
    if (pending.arguments.empty()) {
      pending.arguments = "{}";
    }
    if (!IsValidJson(pending.arguments)) {
      return Fail(ErrorCode::kParseError,
                  "Tool call '" + pending.name +
                      "' arguments are not valid JSON: " + pending.arguments)
          .WithPartialOutputEmitted(true);
    }
  }
  for (const auto& [index, pending] : pending_tool_calls) {
    emit(ToolCall{
        .index = index,
        .id = pending.id,
        .name = pending.name,
        .arguments = pending.arguments,
    });
  }
  pending_tool_calls.clear();
  return Ok();
}

}  // namespace

OpenAiStreamDecoder::OpenAiStreamDecoder(EventCallback on_event)
    : on_event_(std::move(on_event)) {}

void OpenAiStreamDecoder::Emit(const StreamEvent& event) {
  emitted_any_ = true;
  on_event_(event);
}

Result<void> OpenAiStreamDecoder::FeedSseEvent(const SseParser::Event& event) {
  if (event.data.empty() || event.data == "[DONE]") {
    return Ok();
  }

  constexpr auto kWireOpts = glz::opts{.error_on_unknown_keys = false};
  WireBody body;
  if (const auto err_ctx = glz::read<kWireOpts>(body, event.data); err_ctx) {
    return Fail(ErrorCode::kParseError,
                "Malformed OpenAI stream chunk: " +
                    glz::format_error(err_ctx, event.data));
  }

  if (body.error) {
    Error err = Fail(MapErrorCode(body.error->code.value_or(""),
                                  body.error->type.value_or("")),
                     body.error->message.value_or("upstream error"))
                    .WithPartialOutputEmitted(emitted_any_);
    return std::unexpected(std::move(err));
  }

  const auto emit = [this](const StreamEvent& ev) { Emit(ev); };
  if (body.choices) {
    for (const auto& choice : *body.choices) {
      if (choice.delta) {
        ApplyChoiceDelta(*choice.delta, pending_tool_calls_, emit);
      }
      if (const std::optional<std::string>& finish_reason =
              choice.finish_reason;
          finish_reason.has_value()) {
        PIKE_ASSIGN_OR_RETURN(FinishReason reason,
                              MapFinishReason(*finish_reason));
        PIKE_TRY(FlushPendingToolCalls(pending_tool_calls_, emit));
        Emit(StreamFinished{.reason = reason});
      }
    }
  }

  if (body.usage) {
    Emit(Usage{
        .prompt_tokens = body.usage->prompt_tokens.value_or(0),
        .completion_tokens = body.usage->completion_tokens.value_or(0),
        .total_tokens = body.usage->total_tokens.value_or(0),
    });
  }

  return Ok();
}

}  // namespace pike::ai
