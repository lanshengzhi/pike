#include "pike/ai/AnthropicStreamDecoder.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace pike::ai {

// Wire shapes (Anthropic Messages SSE). Unknown JSON fields are ignored;
// nullable/missing fields map to std::optional.
//
// These types are named (not in an anonymous namespace) because glaze's
// reflection instantiates cross-TU templates over them; anonymous-namespace
// types have no linkage and fail under clang.
namespace anthropic_stream_wire {

struct WireUsage {
  std::optional<std::int64_t> input_tokens{};
  std::optional<std::int64_t> output_tokens{};
};

struct WireMessageHead {
  std::optional<WireUsage> usage{};
};

struct WireContentBlock {
  std::optional<std::string> type{};
  std::optional<std::string> text{};
  std::optional<std::string> thinking{};
  std::optional<std::string> id{};
  std::optional<std::string> name{};
};

// Delta envelope covers both content_block_delta (type/text/thinking/
// partial_json) and message_delta (stop_reason); unused keys stay disengaged.
struct WireDelta {
  std::optional<std::string> type{};
  std::optional<std::string> text{};
  std::optional<std::string> thinking{};
  std::optional<std::string> signature{};
  std::optional<std::string> partial_json{};
  std::optional<std::string> stop_reason{};
};

struct WireError {
  std::optional<std::string> type{};
  std::optional<std::string> message{};
};

// Superset envelope: every event variant's fields are optional; the "type"
// tag selects the interpretation.
struct WireBody {
  std::optional<std::string> type{};
  std::optional<WireMessageHead> message{};
  std::optional<std::int64_t> index{};
  std::optional<WireContentBlock> content_block{};
  std::optional<WireDelta> delta{};
  std::optional<WireUsage> usage{};
  std::optional<WireError> error{};
};

}

using namespace anthropic_stream_wire;

namespace {

Result<FinishReason> MapStopReason(std::string_view reason) {
  if (reason == "end_turn" || reason == "stop_sequence") {
    return FinishReason::kStop;
  }
  if (reason == "max_tokens") {
    return FinishReason::kLength;
  }
  if (reason == "tool_use") {
    return FinishReason::kToolCalls;
  }
  return Fail(ErrorCode::kProtocolError,
              std::string{"Unknown Anthropic stop_reason: '"} + std::string{reason} +
                  "'");
}

}  // namespace

Error ClassifyAnthropicError(const std::string_view type,
                             const std::string_view message,
                             const bool partial_output_emitted) {
  ErrorCode code = ErrorCode::kUpstreamBadRequest;
  if (type == "authentication_error") {
    code = ErrorCode::kAuthError;
  } else if (type == "rate_limit_error") {
    code = ErrorCode::kRateLimited;
  } else if (type == "overloaded_error" || type == "api_error" ||
             type == "timeout_error") {
    code = ErrorCode::kUpstreamServerError;
  } else if (type == "invalid_request_error") {
    // Anthropic reports prompt overflow as invalid_request_error; the only
    // structured discriminator is the canonical message prefix.
    code = message.contains("prompt is too long")
               ? ErrorCode::kContextLengthExceeded
               : ErrorCode::kUpstreamBadRequest;
  } else if (type == "permission_error") {
    code = ErrorCode::kPermissionDenied;
  } else if (type == "not_found_error") {
    code = ErrorCode::kNotFound;
  }
  std::string text{message};
  if (text.empty()) {
    text = "anthropic error: ";
    text += type;
  }
  return Fail(code, std::move(text)).WithPartialOutputEmitted(partial_output_emitted);
}

AnthropicStreamDecoder::AnthropicStreamDecoder(EventCallback on_event)
    : on_event_(std::move(on_event)) {}

void AnthropicStreamDecoder::Emit(const StreamEvent& event) {
  ++emitted_;
  on_event_(event);
}

Result<void> AnthropicStreamDecoder::FeedSseEvent(
    const SseParser::Event& event) {
  if (event.data.empty()) {
    return Ok();
  }

  constexpr auto kWireOpts = glz::opts{.error_on_unknown_keys = false};
  WireBody body;
  if (const auto err_ctx = glz::read<kWireOpts>(body, event.data); err_ctx) {
    return Fail(ErrorCode::kParseError,
                "Malformed Anthropic stream event: " +
                    glz::format_error(err_ctx, event.data));
  }

  if (!body.type.has_value()) {
    return Ok();  // No envelope tag: nothing to normalize.
  }
  const std::string& type = *body.type;

  if (type == "message_start") {
    if (body.message && body.message->usage) {
      const WireUsage& usage = *body.message->usage;
      input_tokens_ = usage.input_tokens.value_or(0);
      const std::int64_t output = usage.output_tokens.value_or(0);
      Emit(Usage{.prompt_tokens = input_tokens_,
                 .completion_tokens = output,
                 .total_tokens = input_tokens_ + output});
    }
    return Ok();
  }

  if (type == "content_block_start") {
    const std::int64_t index = body.index.value_or(0);
    if (!body.content_block) {
      return Ok();
    }
    const WireContentBlock& block = *body.content_block;
    const std::string& block_type = block.type.value_or("");
    if (block_type == "text") {
      if (block.text.has_value() && !block.text->empty()) {
        Emit(TextDelta{.text = *block.text});
      }
    } else if (block_type == "thinking") {
      if (block.thinking.has_value() && !block.thinking->empty()) {
        Emit(ReasoningDelta{.text = *block.thinking});
      }
    } else if (block_type == "tool_use") {
      const std::size_t call_index = static_cast<std::size_t>(std::max<std::int64_t>(index, 0));
      ToolCall call{.index = call_index,
                    .id = block.id.value_or(""),
                    .name = block.name.value_or("")};
      tool_calls_[call_index] = call;
      Emit(ToolCallDelta{.index = call_index, .id = call.id, .name = call.name});
    }
    return Ok();  // Unknown block types open nothing but are not fatal.
  }

  if (type == "content_block_delta") {
    const std::int64_t index = body.index.value_or(0);
    if (!body.delta) {
      return Ok();
    }
    const WireDelta& delta = *body.delta;
    const std::string& delta_type = delta.type.value_or("");
    if (delta_type == "text_delta") {
      if (delta.text.has_value()) {
        Emit(TextDelta{.text = *delta.text});
      }
    } else if (delta_type == "thinking_delta") {
      if (delta.thinking.has_value()) {
        Emit(ReasoningDelta{.text = *delta.thinking});
      }
    } else if (delta_type == "signature_delta") {
      if (delta.signature.has_value()) {
        Emit(ThinkingSignature{.signature = *delta.signature});
      }
    } else if (delta_type == "input_json_delta") {
      if (delta.partial_json.has_value()) {
        const std::size_t call_index = static_cast<std::size_t>(std::max<std::int64_t>(index, 0));
        tool_calls_[call_index].arguments += *delta.partial_json;
        Emit(ToolCallDelta{.index = call_index, .arguments_fragment = *delta.partial_json});
      }
    }
    // Unknown delta types carry no normalized event.
    return Ok();
  }

  if (type == "message_delta") {
    if (body.delta.has_value() && body.delta->stop_reason.has_value()) {
      for (auto& [index, call] : tool_calls_) {
        if (call.arguments.empty()) call.arguments = "{}";
        Emit(call);
      }
      tool_calls_.clear();
      PIKE_ASSIGN_OR_RETURN(FinishReason reason,
                            MapStopReason(*body.delta->stop_reason));
      Emit(StreamFinished{.reason = reason});
    }
    if (body.usage) {
      const std::int64_t output = body.usage->output_tokens.value_or(0);
      Emit(Usage{.prompt_tokens = input_tokens_,
                 .completion_tokens = output,
                 .total_tokens = input_tokens_ + output});
    }
    return Ok();
  }

  if (type == "error") {
    const std::string error_type =
        body.error ? body.error->type.value_or("") : "";
    const std::string error_message =
        body.error ? body.error->message.value_or("") : "";
    return std::unexpected(
        ClassifyAnthropicError(error_type, error_message, emitted_ > 0));
  }

  // content_block_stop, message_stop, ping, and any future event types carry
  // no normalized payload.
  return Ok();
}

}  // namespace pike::ai
