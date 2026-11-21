#include "pike/ai/OpenAiStreamDecoder.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::ai {

// Wire shapes (OpenAI chat.completion.chunk + gateway extensions per ADR-0011).
// Unknown JSON fields are ignored; nullable/missing fields map to
// std::optional. Named namespace (not anonymous) for glaze reflection linkage.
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

struct WireReasoningDetail {
  std::optional<std::string> type{};
  std::optional<std::string> id{};
  std::optional<std::string> format{};
  std::optional<std::int64_t> index{};
  std::optional<std::string> text{};
  std::optional<std::string> summary{};
  std::optional<std::string> data{};
  std::optional<std::string> signature{};
};

struct ChunkDelta {
  std::optional<std::string> content{};
  std::optional<std::string> text_signature{};
  std::optional<std::string> reasoning_content{};
  std::optional<std::string> reasoning{};
  std::optional<std::string> reasoning_text{};
  std::optional<std::string> reasoning_signature{};
  std::optional<std::string> thinking_signature{};
  std::optional<std::string> signature{};
  std::optional<std::vector<WireReasoningDetail>> reasoning_details{};
  std::optional<std::vector<ChunkToolCall>> tool_calls{};
};

struct ChunkPromptTokensDetails {
  std::optional<std::int64_t> cached_tokens{};
  std::optional<std::int64_t> cache_write_tokens{};
  std::optional<std::int64_t> cache_write_1h_tokens{};
};

struct ChunkCacheCreation {
  std::optional<std::int64_t> ephemeral_1h_input_tokens{};
};

struct ChunkCompletionTokensDetails {
  std::optional<std::int64_t> reasoning_tokens{};
};

struct ChunkUsageCostObject {
  std::optional<double> input{};
  std::optional<double> output{};
  std::optional<double> cache_read{};
  std::optional<double> cacheRead{};
  std::optional<double> cache_write{};
  std::optional<double> cacheWrite{};
  std::optional<double> total{};
  std::optional<bool> total_from_provider{};
  std::optional<bool> totalFromProvider{};
};

struct ChunkUsageCostDetails {
  std::optional<double> input{};
  std::optional<double> output{};
  std::optional<double> cache_read{};
  std::optional<double> cacheRead{};
  std::optional<double> cache_write{};
  std::optional<double> cacheWrite{};
  std::optional<double> upstream_inference_cost{};
  std::optional<double> upstream_inference_prompt_cost{};
  std::optional<double> upstream_inference_completions_cost{};
};

struct ChunkUsage {
  std::optional<std::int64_t> prompt_tokens{};
  std::optional<std::int64_t> completion_tokens{};
  std::optional<std::int64_t> total_tokens{};
  std::optional<std::int64_t> totalTokens{};
  std::optional<std::int64_t> input{};
  std::optional<std::int64_t> output{};
  std::optional<std::int64_t> cache_read{};
  std::optional<std::int64_t> cacheRead{};
  std::optional<std::int64_t> cache_write{};
  std::optional<std::int64_t> cacheWrite{};
  std::optional<std::int64_t> cache_write_1h{};
  std::optional<std::int64_t> cacheWrite1h{};
  std::optional<std::int64_t> reasoning{};
  std::optional<std::int64_t> reasoning_tokens{};
  std::optional<ChunkPromptTokensDetails> prompt_tokens_details{};
  std::optional<ChunkCompletionTokensDetails> completion_tokens_details{};
  std::optional<std::int64_t> prompt_cache_hit_tokens{};
  std::optional<std::int64_t> cached_tokens{};
  std::optional<std::int64_t> num_cached_tokens{};
  std::optional<std::int64_t> cache_read_input_tokens{};
  std::optional<std::int64_t> cache_creation_input_tokens{};
  std::optional<ChunkCacheCreation> cache_creation{};
  // Gateway/provider cost: either a structured object or a scalar USD total.
  std::optional<glz::raw_json> cost{};
  std::optional<ChunkUsageCostDetails> cost_details{};
};

struct ChunkChoice {
  std::optional<ChunkDelta> delta{};
  std::optional<std::string> finish_reason{};
  std::optional<ChunkUsage> usage{};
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

constexpr auto kWireOpts = glz::opts{.error_on_unknown_keys = false};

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

template <typename T>
std::optional<T> FirstPresent(std::initializer_list<std::optional<T>> list) {
  for (const auto& item : list) {
    if (item.has_value()) {
      return item;
    }
  }
  return std::nullopt;
}

template <typename Target>
void MergeReasoningDetailCommon(Target& target,
                                const WireReasoningDetail& source) {
  if (!target.id.has_value() && source.id.has_value()) {
    target.id = source.id;
  }
  if ((!target.format.has_value() || target.format->empty()) &&
      source.format.has_value() && !source.format->empty()) {
    target.format = source.format;
  }
  if (!target.index.has_value() && source.index.has_value()) {
    target.index = source.index;
  }
}

std::optional<TokenCost> DecodeUsageCost(const ChunkUsage& usage) {
  std::optional<TokenCost> result{};

  if (usage.cost.has_value() && !usage.cost->str.empty() &&
      usage.cost->str != "null") {
    double scalar_cost = 0.0;
    if (!static_cast<bool>(glz::read_json(scalar_cost, usage.cost->str))) {
      TokenCost cost{};
      cost.total = scalar_cost;
      cost.total_from_provider = true;
      result = cost;
    } else {
      ChunkUsageCostObject obj{};
      if (!static_cast<bool>(glz::read<kWireOpts>(obj, usage.cost->str))) {
        TokenCost cost{};
        cost.input = obj.input.value_or(0.0);
        cost.output = obj.output.value_or(0.0);
        cost.cache_read =
            FirstPresent({obj.cache_read, obj.cacheRead}).value_or(0.0);
        cost.cache_write =
            FirstPresent({obj.cache_write, obj.cacheWrite}).value_or(0.0);
        cost.total = obj.total.value_or(cost.input + cost.output +
                                        cost.cache_read + cost.cache_write);
        cost.total_from_provider =
            FirstPresent({obj.total_from_provider, obj.totalFromProvider})
                .value_or(obj.total.has_value());
        result = cost;
      }
    }
  }

  if (usage.cost_details.has_value()) {
    const auto& details = *usage.cost_details;
    const bool has_any =
        details.input.has_value() || details.output.has_value() ||
        details.cache_read.has_value() || details.cacheRead.has_value() ||
        details.cache_write.has_value() || details.cacheWrite.has_value() ||
        details.upstream_inference_cost.has_value() ||
        details.upstream_inference_prompt_cost.has_value() ||
        details.upstream_inference_completions_cost.has_value();
    if (has_any) {
      if (!result.has_value()) {
        result.emplace();
      }
      if (details.input.has_value()) {
        result->input = *details.input;
      } else if (details.upstream_inference_prompt_cost.has_value()) {
        result->input = *details.upstream_inference_prompt_cost;
      }
      if (details.output.has_value()) {
        result->output = *details.output;
      } else if (details.upstream_inference_completions_cost.has_value()) {
        result->output = *details.upstream_inference_completions_cost;
      }
      if (const auto cr = FirstPresent({details.cache_read, details.cacheRead});
          cr.has_value()) {
        result->cache_read = *cr;
      }
      if (const auto cw =
              FirstPresent({details.cache_write, details.cacheWrite});
          cw.has_value()) {
        result->cache_write = *cw;
      }
      if (!result->total_from_provider &&
          details.upstream_inference_cost.has_value()) {
        result->total = *details.upstream_inference_cost;
        result->total_from_provider = true;
      } else if (!result->total_from_provider && result->total == 0.0) {
        result->total = result->input + result->output + result->cache_read +
                        result->cache_write;
      }
    }
  }

  return result;
}

TokenUsage DecodeUsage(const ChunkUsage& raw) {
  const std::optional<std::int64_t> details_cache_read =
      raw.prompt_tokens_details.has_value()
          ? raw.prompt_tokens_details->cached_tokens
          : std::nullopt;
  const std::optional<std::int64_t> details_cache_write =
      raw.prompt_tokens_details.has_value()
          ? raw.prompt_tokens_details->cache_write_tokens
          : std::nullopt;
  const std::optional<std::int64_t> details_cache_write_1h =
      raw.prompt_tokens_details.has_value()
          ? raw.prompt_tokens_details->cache_write_1h_tokens
          : std::nullopt;
  const std::optional<std::int64_t> creation_1h =
      raw.cache_creation.has_value()
          ? raw.cache_creation->ephemeral_1h_input_tokens
          : std::nullopt;
  const std::optional<std::int64_t> details_reasoning =
      raw.completion_tokens_details.has_value()
          ? raw.completion_tokens_details->reasoning_tokens
          : std::nullopt;

  const std::optional<std::int64_t> openai_cache_read = FirstPresent(
      {details_cache_read, raw.prompt_cache_hit_tokens, raw.cached_tokens,
       raw.num_cached_tokens, raw.cache_read, raw.cacheRead});
  const std::optional<std::int64_t> openai_cache_write =
      FirstPresent({details_cache_write, raw.cache_write, raw.cacheWrite});

  const bool split_cache_fields_only =
      !openai_cache_read.has_value() && !openai_cache_write.has_value() &&
      (raw.cache_read_input_tokens.has_value() ||
       raw.cache_creation_input_tokens.has_value());

  const std::int64_t cache_read = std::max<std::int64_t>(
      0, FirstPresent({openai_cache_read, raw.cache_read_input_tokens})
             .value_or(0));
  const std::int64_t cache_write = std::max<std::int64_t>(
      0, FirstPresent({openai_cache_write, raw.cache_creation_input_tokens})
             .value_or(0));
  const std::optional<std::int64_t> cache_write_1h =
      FirstPresent({details_cache_write_1h, creation_1h, raw.cache_write_1h,
                    raw.cacheWrite1h});
  const std::optional<std::int64_t> reasoning =
      FirstPresent({details_reasoning, raw.reasoning_tokens, raw.reasoning});

  const std::int64_t output = std::max<std::int64_t>(
      0, FirstPresent({raw.completion_tokens, raw.output}).value_or(0));
  const std::optional<std::int64_t> wire_total =
      FirstPresent({raw.total_tokens, raw.totalTokens});

  std::int64_t input = 0;
  if (raw.prompt_tokens.has_value()) {
    const std::int64_t prompt = *raw.prompt_tokens;
    // OpenAI-compatible prompt_tokens generally includes cached tokens. When
    // only separate cache_*_input_tokens fields are reported, prompt_tokens
    // may already exclude cached tokens (detectable when prompt < cache sum or
    // when wire total_tokens equals prompt + output + cache_read +
    // cache_write).
    bool prompt_includes_cache = true;
    if (split_cache_fields_only && (cache_read > 0 || cache_write > 0)) {
      if (prompt < cache_read + cache_write) {
        prompt_includes_cache = false;
      } else if (wire_total.has_value() &&
                 *wire_total == prompt + output + cache_read + cache_write) {
        prompt_includes_cache = false;
      }
    }
    input = prompt_includes_cache
                ? std::max<std::int64_t>(0, prompt - cache_read - cache_write)
                : std::max<std::int64_t>(0, prompt);
  } else if (raw.input.has_value()) {
    input = std::max<std::int64_t>(0, *raw.input);
  }

  const std::int64_t computed_total = input + output + cache_read + cache_write;
  const std::int64_t total_tokens = (wire_total.has_value() && *wire_total > 0)
                                        ? *wire_total
                                        : computed_total;

  return TokenUsage{
      .input = input,
      .output = output,
      .cache_read = cache_read,
      .cache_write = cache_write,
      .cache_write_1h = cache_write_1h,
      .reasoning = reasoning,
      .total_tokens = total_tokens,
      .cost = DecodeUsageCost(raw),
  };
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

void OpenAiStreamDecoder::FlushPendingReasoningDetails() {
  if (pending_reasoning_details_.empty()) {
    return;
  }
  if (emitted_direct_thinking_signature_) {
    pending_reasoning_details_.clear();
    return;
  }
  std::vector<WireReasoningDetail> wire;
  wire.reserve(pending_reasoning_details_.size());
  for (const PendingReasoningDetail& item : pending_reasoning_details_) {
    wire.push_back(WireReasoningDetail{
        .type = item.type,
        .id = item.id,
        .format = item.format,
        .index = item.index,
        .text = item.text,
        .summary = item.summary,
        .data = item.data,
        .signature = item.signature,
    });
  }
  pending_reasoning_details_.clear();
  if (const auto json = glz::write_json(wire);
      json.has_value() && !json->empty()) {
    Emit(ThinkingSignature{.signature = *json});
  }
}

Result<void> OpenAiStreamDecoder::FeedSseEvent(const SseParser::Event& event) {
  if (event.data.empty()) {
    return Ok();
  }
  if (event.data == "[DONE]") {
    FlushPendingReasoningDetails();
    return Ok();
  }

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
  bool emitted_usage = false;
  if (body.choices) {
    for (const auto& choice : *body.choices) {
      if (choice.delta) {
        const ChunkDelta& delta = *choice.delta;
        // Process reasoning fields before content/tool calls so thinking blocks
        // and their signatures stay grouped ahead of answer blocks.
        if (delta.reasoning_content.has_value() &&
            !delta.reasoning_content->empty()) {
          Emit(ReasoningDelta{.text = *delta.reasoning_content});
        } else if (delta.reasoning.has_value() && !delta.reasoning->empty()) {
          Emit(ReasoningDelta{.text = *delta.reasoning});
        } else if (delta.reasoning_text.has_value() &&
                   !delta.reasoning_text->empty()) {
          Emit(ReasoningDelta{.text = *delta.reasoning_text});
        }
        if (delta.reasoning_signature.has_value() &&
            !delta.reasoning_signature->empty()) {
          emitted_direct_thinking_signature_ = true;
          Emit(ThinkingSignature{.signature = *delta.reasoning_signature});
        } else if (delta.thinking_signature.has_value() &&
                   !delta.thinking_signature->empty()) {
          emitted_direct_thinking_signature_ = true;
          Emit(ThinkingSignature{.signature = *delta.thinking_signature});
        } else if (delta.signature.has_value() && !delta.signature->empty()) {
          emitted_direct_thinking_signature_ = true;
          Emit(ThinkingSignature{.signature = *delta.signature});
        }
        if (delta.reasoning_details.has_value()) {
          for (const WireReasoningDetail& detail : *delta.reasoning_details) {
            if (!detail.type.has_value()) {
              continue;
            }
            const std::string& type = *detail.type;
            if (type == "reasoning.text" &&
                (detail.text.has_value() || detail.signature.has_value())) {
              if (!pending_reasoning_details_.empty() &&
                  pending_reasoning_details_.back().type == "reasoning.text") {
                auto& last = pending_reasoning_details_.back();
                if (detail.text.has_value()) {
                  if (!last.text.has_value()) {
                    last.text.emplace();
                  }
                  *last.text += *detail.text;
                }
                if (detail.signature.has_value() &&
                    !detail.signature->empty()) {
                  if (!last.signature.has_value()) {
                    last.signature.emplace();
                  }
                  *last.signature += *detail.signature;
                }
                MergeReasoningDetailCommon(last, detail);
              } else {
                pending_reasoning_details_.push_back(PendingReasoningDetail{
                    .type = type,
                    .id = detail.id,
                    .format = detail.format,
                    .index = detail.index,
                    .text = detail.text.value_or(std::string{}),
                    .signature = detail.signature,
                });
              }
            } else if (type == "reasoning.summary" &&
                       detail.summary.has_value()) {
              if (!pending_reasoning_details_.empty() &&
                  pending_reasoning_details_.back().type ==
                      "reasoning.summary") {
                auto& last = pending_reasoning_details_.back();
                if (!last.summary.has_value()) {
                  last.summary.emplace();
                }
                *last.summary += *detail.summary;
                MergeReasoningDetailCommon(last, detail);
              } else {
                pending_reasoning_details_.push_back(PendingReasoningDetail{
                    .type = type,
                    .id = detail.id,
                    .format = detail.format,
                    .index = detail.index,
                    .summary = detail.summary,
                });
              }
            } else if (type == "reasoning.encrypted" &&
                       detail.data.has_value()) {
              pending_reasoning_details_.push_back(PendingReasoningDetail{
                  .type = type,
                  .id = detail.id,
                  .format = detail.format,
                  .index = detail.index,
                  .data = detail.data,
              });
            }
          }
        }
        if (delta.content.has_value()) {
          FlushPendingReasoningDetails();
          Emit(TextDelta{.text = *delta.content});
        }
        if (delta.text_signature.has_value() &&
            !delta.text_signature->empty()) {
          FlushPendingReasoningDetails();
          Emit(TextSignature{.signature = *delta.text_signature});
        }
        if (delta.tool_calls.has_value()) {
          FlushPendingReasoningDetails();
          ApplyToolCallDeltas(*delta.tool_calls, pending_tool_calls_, emit);
        }
      }
      if (!body.usage.has_value() && choice.usage.has_value()) {
        Emit(DecodeUsage(*choice.usage));
        emitted_usage = true;
      }
      if (const std::optional<std::string>& finish_reason =
              choice.finish_reason;
          finish_reason.has_value()) {
        PIKE_ASSIGN_OR_RETURN(FinishReason reason,
                              MapFinishReason(*finish_reason));
        FlushPendingReasoningDetails();
        PIKE_TRY(FlushPendingToolCalls(pending_tool_calls_, emit));
        Emit(StreamFinished{.reason = reason});
      }
    }
  }

  if (body.usage && !emitted_usage) {
    Emit(DecodeUsage(*body.usage));
  }

  return Ok();
}

}  // namespace pike::ai
