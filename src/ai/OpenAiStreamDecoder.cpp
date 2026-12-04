#include "OpenAiStreamDecoder.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace pike::json {

template <>
struct JsonStruct<pike::ai::OpenAiStreamDecoder::ReasoningDetail> {
  static constexpr auto Fields() noexcept {
    using T = pike::ai::OpenAiStreamDecoder::ReasoningDetail;
    return std::make_tuple(
        Field("type", &T::type), Field("id", &T::id),
        Field("format", &T::format), Field("index", &T::index),
        Field("text", &T::text), Field("summary", &T::summary),
        Field("data", &T::data), Field("signature", &T::signature));
  }
};

}  // namespace pike::json

namespace pike::ai {

// Wire shapes for OpenAI chat.completion.chunk SSE frames.
// Unknown JSON fields are ignored; nullable/missing fields map to
// std::optional.
namespace openai_stream_wire {

using pike::json::Field;
using WireReasoningDetail = OpenAiStreamDecoder::ReasoningDetail;

struct ChunkToolCallFunction {
  std::optional<std::string> name{};
  std::optional<std::string> arguments{};

  static constexpr auto JsonFields() noexcept {
    return std::make_tuple(
        Field("name", &ChunkToolCallFunction::name),
        Field("arguments", &ChunkToolCallFunction::arguments));
  }
};

struct ChunkToolCall {
  std::optional<std::size_t> index{};
  std::optional<std::string> id{};
  std::optional<std::string> type{};
  std::optional<ChunkToolCallFunction> function{};

  static constexpr auto JsonFields() noexcept {
    return std::make_tuple(Field("index", &ChunkToolCall::index),
                           Field("id", &ChunkToolCall::id),
                           Field("type", &ChunkToolCall::type),
                           Field("function", &ChunkToolCall::function));
  }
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

  static constexpr auto JsonFields() noexcept {
    return std::make_tuple(
        Field("content", &ChunkDelta::content),
        Field("text_signature", &ChunkDelta::text_signature),
        Field("reasoning_content", &ChunkDelta::reasoning_content),
        Field("reasoning", &ChunkDelta::reasoning),
        Field("reasoning_text", &ChunkDelta::reasoning_text),
        Field("reasoning_signature", &ChunkDelta::reasoning_signature),
        Field("thinking_signature", &ChunkDelta::thinking_signature),
        Field("signature", &ChunkDelta::signature),
        Field("reasoning_details", &ChunkDelta::reasoning_details),
        Field("tool_calls", &ChunkDelta::tool_calls));
  }
};

struct ChunkPromptTokensDetails {
  std::optional<std::int64_t> cached_tokens{};
  std::optional<std::int64_t> cache_write_tokens{};
  std::optional<std::int64_t> cache_write_1h_tokens{};

  static constexpr auto JsonFields() noexcept {
    return std::make_tuple(
        Field("cached_tokens", &ChunkPromptTokensDetails::cached_tokens),
        Field("cache_write_tokens",
              &ChunkPromptTokensDetails::cache_write_tokens),
        Field("cache_write_1h_tokens",
              &ChunkPromptTokensDetails::cache_write_1h_tokens));
  }
};

struct ChunkCacheCreation {
  std::optional<std::int64_t> ephemeral_1h_input_tokens{};

  static constexpr auto JsonFields() noexcept {
    return std::make_tuple(
        Field("ephemeral_1h_input_tokens",
              &ChunkCacheCreation::ephemeral_1h_input_tokens));
  }
};

struct ChunkCompletionTokensDetails {
  std::optional<std::int64_t> reasoning_tokens{};

  static constexpr auto JsonFields() noexcept {
    return std::make_tuple(Field(
        "reasoning_tokens", &ChunkCompletionTokensDetails::reasoning_tokens));
  }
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

  static constexpr auto JsonFields() noexcept {
    return std::make_tuple(
        Field("input", &ChunkUsageCostObject::input),
        Field("output", &ChunkUsageCostObject::output),
        Field("cache_read", &ChunkUsageCostObject::cache_read),
        Field("cacheRead", &ChunkUsageCostObject::cacheRead),
        Field("cache_write", &ChunkUsageCostObject::cache_write),
        Field("cacheWrite", &ChunkUsageCostObject::cacheWrite),
        Field("total", &ChunkUsageCostObject::total),
        Field("total_from_provider",
              &ChunkUsageCostObject::total_from_provider),
        Field("totalFromProvider", &ChunkUsageCostObject::totalFromProvider));
  }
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

  static constexpr auto JsonFields() noexcept {
    return std::make_tuple(
        Field("input", &ChunkUsageCostDetails::input),
        Field("output", &ChunkUsageCostDetails::output),
        Field("cache_read", &ChunkUsageCostDetails::cache_read),
        Field("cacheRead", &ChunkUsageCostDetails::cacheRead),
        Field("cache_write", &ChunkUsageCostDetails::cache_write),
        Field("cacheWrite", &ChunkUsageCostDetails::cacheWrite),
        Field("upstream_inference_cost",
              &ChunkUsageCostDetails::upstream_inference_cost),
        Field("upstream_inference_prompt_cost",
              &ChunkUsageCostDetails::upstream_inference_prompt_cost),
        Field("upstream_inference_completions_cost",
              &ChunkUsageCostDetails::upstream_inference_completions_cost));
  }
};

// Gateway/provider `cost` field may arrive as a scalar USD number or an object.
struct WireCostField {
  std::optional<double> scalar{};
  std::optional<ChunkUsageCostObject> object{};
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
  WireCostField cost{};
  std::optional<ChunkUsageCostDetails> cost_details{};

  static constexpr auto JsonFields() noexcept {
    return std::make_tuple(
        Field("prompt_tokens", &ChunkUsage::prompt_tokens),
        Field("completion_tokens", &ChunkUsage::completion_tokens),
        Field("total_tokens", &ChunkUsage::total_tokens),
        Field("totalTokens", &ChunkUsage::totalTokens),
        Field("input", &ChunkUsage::input),
        Field("output", &ChunkUsage::output),
        Field("cache_read", &ChunkUsage::cache_read),
        Field("cacheRead", &ChunkUsage::cacheRead),
        Field("cache_write", &ChunkUsage::cache_write),
        Field("cacheWrite", &ChunkUsage::cacheWrite),
        Field("cache_write_1h", &ChunkUsage::cache_write_1h),
        Field("cacheWrite1h", &ChunkUsage::cacheWrite1h),
        Field("reasoning", &ChunkUsage::reasoning),
        Field("reasoning_tokens", &ChunkUsage::reasoning_tokens),
        Field("prompt_tokens_details", &ChunkUsage::prompt_tokens_details),
        Field("completion_tokens_details",
              &ChunkUsage::completion_tokens_details),
        Field("prompt_cache_hit_tokens", &ChunkUsage::prompt_cache_hit_tokens),
        Field("cached_tokens", &ChunkUsage::cached_tokens),
        Field("num_cached_tokens", &ChunkUsage::num_cached_tokens),
        Field("cache_read_input_tokens", &ChunkUsage::cache_read_input_tokens),
        Field("cache_creation_input_tokens",
              &ChunkUsage::cache_creation_input_tokens),
        Field("cache_creation", &ChunkUsage::cache_creation),
        Field("cost", &ChunkUsage::cost, {.nullable = true}),
        Field("cost_details", &ChunkUsage::cost_details));
  }
};

struct ChunkChoice {
  std::optional<ChunkDelta> delta{};
  std::optional<std::string> finish_reason{};
  std::optional<ChunkUsage> usage{};

  static constexpr auto JsonFields() noexcept {
    return std::make_tuple(Field("delta", &ChunkChoice::delta),
                           Field("finish_reason", &ChunkChoice::finish_reason),
                           Field("usage", &ChunkChoice::usage));
  }
};

struct ErrorBody {
  std::optional<std::string> message{};
  std::optional<std::string> type{};
  std::optional<std::string> code{};

  static constexpr auto JsonFields() noexcept {
    return std::make_tuple(Field("message", &ErrorBody::message),
                           Field("type", &ErrorBody::type),
                           Field("code", &ErrorBody::code));
  }
};

struct WireBody {
  std::optional<ErrorBody> error{};
  std::optional<std::vector<ChunkChoice>> choices{};
  std::optional<ChunkUsage> usage{};

  static constexpr auto JsonFields() noexcept {
    return std::make_tuple(Field("error", &WireBody::error),
                           Field("choices", &WireBody::choices),
                           Field("usage", &WireBody::usage));
  }
};

}  // namespace openai_stream_wire
}  // namespace pike::ai

namespace pike::json {

template <>
struct JsonValueCodec<pike::ai::openai_stream_wire::WireCostField> {
  static Status Decode(View v,
                       pike::ai::openai_stream_wire::WireCostField& out) {
    if (v.IsNull()) {
      return Ok();
    }
    if (const auto d = v.AsDouble(); d.has_value()) {
      out.scalar = d;
    } else if (v.IsObject()) {
      pike::ai::openai_stream_wire::ChunkUsageCostObject obj{};
      if (FromJson(v, obj, {.unknown_keys = UnknownKeyPolicy::kIgnore})
              .has_value()) {
        out.object = obj;
      }
    }
    return Ok();
  }

  static void Encode(Writer& writer,
                     const pike::ai::openai_stream_wire::WireCostField& val) {
    if (val.scalar.has_value()) {
      writer.Elem(*val.scalar);
    } else if (val.object.has_value()) {
      ToJson(writer, *val.object);
    } else {
      writer.NullElem();
    }
  }
};

}  // namespace pike::json

namespace pike::ai {

using namespace openai_stream_wire;

namespace {

constexpr std::array<std::pair<std::string_view, FinishReason>, 4>
    kFinishReasons = {{
        {"stop", FinishReason::kStop},
        {"length", FinishReason::kLength},
        {"tool_calls", FinishReason::kToolCalls},
        {"content_filter", FinishReason::kContentFilter},
    }};

constexpr std::array<std::pair<std::string_view, ErrorCode>, 6>
    kWireErrorCodes = {{
        {"context_length_exceeded", ErrorCode::kContextLengthExceeded},
        {"invalid_api_key", ErrorCode::kAuthError},
        {"rate_limit_exceeded", ErrorCode::kRateLimited},
        {"slow_down", ErrorCode::kRateLimited},
        {"insufficient_quota", ErrorCode::kUpstreamBadRequest},
        {"credit_balance_exhausted", ErrorCode::kUpstreamBadRequest},
    }};

Result<FinishReason> MapFinishReason(std::string_view reason) {
  for (const auto& [name, mapped] : kFinishReasons) {
    if (reason == name) {
      return mapped;
    }
  }
  return Fail(ErrorCode::kProtocolError,
              std::string{"Unknown OpenAI finish_reason: '"} +
                  std::string{reason} + "'");
}

ErrorCode MapErrorCode(std::string_view code, std::string_view type) {
  for (const auto& [wire, mapped] : kWireErrorCodes) {
    if (code == wire) {
      return mapped;
    }
  }
  return type == "server_error" ? ErrorCode::kUpstreamServerError
                                : ErrorCode::kUpstreamBadRequest;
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

void MergeReasoningDetailCommon(WireReasoningDetail& target,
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

  if (usage.cost.scalar.has_value()) {
    result = TokenCost{
        .total = *usage.cost.scalar,
        .total_from_provider = true,
    };
  } else if (usage.cost.object.has_value()) {
    const auto& obj = *usage.cost.object;
    TokenCost cost{};
    cost.input = obj.input.value_or(0.0);
    cost.output = obj.output.value_or(0.0);
    cost.cache_read =
        FirstPresent({obj.cache_read, obj.cacheRead}).value_or(0.0);
    cost.cache_write =
        FirstPresent({obj.cache_write, obj.cacheWrite}).value_or(0.0);
    cost.total = obj.total.value_or(cost.input + cost.output + cost.cache_read +
                                    cost.cache_write);
    cost.total_from_provider =
        FirstPresent({obj.total_from_provider, obj.totalFromProvider})
            .value_or(obj.total.has_value());
    result = cost;
  }

  if (usage.cost_details.has_value()) {
    const auto& d = *usage.cost_details;
    const bool has_any = d.input.has_value() || d.output.has_value() ||
                         d.cache_read.has_value() || d.cacheRead.has_value() ||
                         d.cache_write.has_value() ||
                         d.cacheWrite.has_value() ||
                         d.upstream_inference_cost.has_value() ||
                         d.upstream_inference_prompt_cost.has_value() ||
                         d.upstream_inference_completions_cost.has_value();
    if (has_any) {
      if (!result.has_value()) {
        result.emplace();
      }
      if (const auto v =
              FirstPresent({d.input, d.upstream_inference_prompt_cost})) {
        result->input = *v;
      }
      if (const auto v =
              FirstPresent({d.output, d.upstream_inference_completions_cost})) {
        result->output = *v;
      }
      if (const auto cr = FirstPresent({d.cache_read, d.cacheRead})) {
        result->cache_read = *cr;
      }
      if (const auto cw = FirstPresent({d.cache_write, d.cacheWrite})) {
        result->cache_write = *cw;
      }
      if (!result->total_from_provider &&
          d.upstream_inference_cost.has_value()) {
        result->total = *d.upstream_inference_cost;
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
  const auto ptd = raw.prompt_tokens_details;
  const std::optional<std::int64_t> openai_cache_read =
      FirstPresent({ptd ? ptd->cached_tokens : std::nullopt,
                    raw.prompt_cache_hit_tokens, raw.cached_tokens,
                    raw.num_cached_tokens, raw.cache_read, raw.cacheRead});
  const std::optional<std::int64_t> openai_cache_write =
      FirstPresent({ptd ? ptd->cache_write_tokens : std::nullopt,
                    raw.cache_write, raw.cacheWrite});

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
  const std::optional<std::int64_t> cache_write_1h = FirstPresent(
      {ptd ? ptd->cache_write_1h_tokens : std::nullopt,
       raw.cache_creation ? raw.cache_creation->ephemeral_1h_input_tokens
                          : std::nullopt,
       raw.cache_write_1h, raw.cacheWrite1h});
  const std::optional<std::int64_t> reasoning =
      FirstPresent({raw.completion_tokens_details
                        ? raw.completion_tokens_details->reasoning_tokens
                        : std::nullopt,
                    raw.reasoning_tokens, raw.reasoning});

  const std::int64_t output = std::max<std::int64_t>(
      0, FirstPresent({raw.completion_tokens, raw.output}).value_or(0));
  const std::optional<std::int64_t> wire_total =
      FirstPresent({raw.total_tokens, raw.totalTokens});

  std::int64_t input = 0;
  if (raw.prompt_tokens.has_value()) {
    const std::int64_t prompt = *raw.prompt_tokens;
    bool prompt_includes_cache = true;
    if (split_cache_fields_only && (cache_read > 0 || cache_write > 0)) {
      const bool total_excludes_cache =
          wire_total.has_value() &&
          *wire_total == prompt + output + cache_read + cache_write;
      if (prompt < cache_read + cache_write || total_excludes_cache) {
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
  return TokenUsage{
      .input = input,
      .output = output,
      .cache_read = cache_read,
      .cache_write = cache_write,
      .cache_write_1h = cache_write_1h,
      .reasoning = reasoning,
      .total_tokens = (wire_total.has_value() && *wire_total > 0)
                          ? *wire_total
                          : computed_total,
      .cost = DecodeUsageCost(raw),
  };
}

const std::string* FirstNonEmptyOpt(
    std::initializer_list<const std::optional<std::string>*> candidates) {
  for (const std::optional<std::string>* opt : candidates) {
    if (opt->has_value() && !(*opt)->empty()) {
      return &(**opt);
    }
  }
  return nullptr;
}

void AppendOptField(std::optional<std::string>& dst,
                    const std::optional<std::string>& src,
                    bool skip_empty = false) {
  if (!src.has_value() || (skip_empty && src->empty())) {
    return;
  }
  if (!dst.has_value()) {
    dst.emplace();
  }
  *dst += *src;
}

std::size_t WireReasoningDetailSize(const WireReasoningDetail& d) noexcept {
  return (d.text ? d.text->size() : 0U) + (d.summary ? d.summary->size() : 0U) +
         (d.data ? d.data->size() : 0U) +
         (d.signature ? d.signature->size() : 0U);
}

Status MergeWireReasoningDetails(
    const std::vector<WireReasoningDetail>& details,
    std::vector<WireReasoningDetail>& pending,
    std::size_t& buffered_reasoning_bytes, std::size_t max_buffer_bytes,
    bool emitted_any) {
  for (const WireReasoningDetail& detail : details) {
    if (!detail.type.has_value()) {
      continue;
    }
    const std::size_t add_len = WireReasoningDetailSize(detail);
    if (buffered_reasoning_bytes > max_buffer_bytes ||
        add_len > max_buffer_bytes - buffered_reasoning_bytes) {
      return Fail(ErrorCode::kProtocolError,
                  "OpenAI stream reasoning_details buffer exceeded maximum "
                  "size of " +
                      std::to_string(max_buffer_bytes) + " bytes")
          .WithPartialOutputEmitted(emitted_any);
    }
    buffered_reasoning_bytes += add_len;
    const std::string& type = *detail.type;
    if (type == "reasoning.text" &&
        (detail.text.has_value() || detail.signature.has_value())) {
      if (!pending.empty() && pending.back().type == "reasoning.text") {
        auto& last = pending.back();
        AppendOptField(last.text, detail.text);
        AppendOptField(last.signature, detail.signature, /*skip_empty=*/true);
        MergeReasoningDetailCommon(last, detail);
      } else {
        pending.push_back({
            .type = type,
            .id = detail.id,
            .format = detail.format,
            .index = detail.index,
            .text = detail.text.value_or(std::string{}),
            .signature = detail.signature,
        });
      }
    } else if (type == "reasoning.summary" && detail.summary.has_value()) {
      if (!pending.empty() && pending.back().type == "reasoning.summary") {
        auto& last = pending.back();
        AppendOptField(last.summary, detail.summary);
        MergeReasoningDetailCommon(last, detail);
      } else {
        pending.push_back({
            .type = type,
            .id = detail.id,
            .format = detail.format,
            .index = detail.index,
            .summary = detail.summary,
        });
      }
    } else if (type == "reasoning.encrypted" && detail.data.has_value()) {
      pending.push_back({
          .type = type,
          .id = detail.id,
          .format = detail.format,
          .index = detail.index,
          .data = detail.data,
      });
    }
  }
  return Ok();
}

Status ApplyToolCallDeltas(const auto& tool_calls, auto& pending_tool_calls,
                           std::size_t& buffered_tool_bytes,
                           std::size_t max_buffer_bytes, bool emitted_any,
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
        const std::size_t add_len = tool_call.function->arguments->size();
        if (buffered_tool_bytes > max_buffer_bytes ||
            add_len > max_buffer_bytes - buffered_tool_bytes) {
          return Fail(ErrorCode::kProtocolError,
                      "OpenAI stream tool_calls buffer exceeded maximum size "
                      "of " +
                          std::to_string(max_buffer_bytes) + " bytes")
              .WithPartialOutputEmitted(emitted_any);
        }
        buffered_tool_bytes += add_len;
        pending.arguments += *tool_call.function->arguments;
        delta.arguments_fragment = *tool_call.function->arguments;
      }
    }
    emit(delta);
  }
  return Ok();
}

Status FlushPendingToolCalls(auto& pending_tool_calls,
                             std::size_t& buffered_tool_bytes,
                             const auto& emit) {
  for (auto& [index, pending] : pending_tool_calls) {
    (void)index;
    if (pending.arguments.empty()) {
      pending.arguments = "{}";
    }
    if (!pike::json::ParseDoc(pending.arguments).has_value()) {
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
  buffered_tool_bytes = 0;
  return Ok();
}

}  // namespace

OpenAiStreamDecoder::OpenAiStreamDecoder(EventCallback on_event,
                                         std::size_t max_buffer_bytes)
    : on_event_(std::move(on_event)), max_buffer_bytes_(max_buffer_bytes) {}

void OpenAiStreamDecoder::Emit(const StreamEvent& event) {
  emitted_any_ = true;
  on_event_(event);
}

void OpenAiStreamDecoder::FlushPendingReasoningDetails() {
  if (pending_reasoning_details_.empty()) {
    buffered_reasoning_bytes_ = 0;
    return;
  }
  if (emitted_direct_thinking_signature_) {
    pending_reasoning_details_.clear();
    buffered_reasoning_bytes_ = 0;
    return;
  }
  const std::string json = pike::json::ToJsonString(pending_reasoning_details_);
  pending_reasoning_details_.clear();
  buffered_reasoning_bytes_ = 0;
  if (!json.empty()) {
    Emit(ThinkingSignature{.signature = json});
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

  WireBody body{};
  if (const Status st = pike::json::FromJsonString(
          event.data, body,
          {.unknown_keys = pike::json::UnknownKeyPolicy::kIgnore});
      !st.has_value()) {
    return Fail(ErrorCode::kParseError,
                "Malformed OpenAI stream chunk: " + st.error().message);
  }

  if (body.error) {
    return std::unexpected(Fail(MapErrorCode(body.error->code.value_or(""),
                                             body.error->type.value_or("")),
                                body.error->message.value_or("upstream error"))
                               .WithPartialOutputEmitted(emitted_any_));
  }

  const auto emit = [this](const StreamEvent& ev) { Emit(ev); };
  bool emitted_usage = false;
  if (body.choices) {
    for (const auto& choice : *body.choices) {
      if (choice.delta) {
        const ChunkDelta& d = *choice.delta;
        if (const auto* r = FirstNonEmptyOpt(
                {&d.reasoning_content, &d.reasoning, &d.reasoning_text})) {
          Emit(ReasoningDelta{.text = *r});
        }
        if (const auto* sig =
                FirstNonEmptyOpt({&d.reasoning_signature, &d.thinking_signature,
                                  &d.signature})) {
          emitted_direct_thinking_signature_ = true;
          Emit(ThinkingSignature{.signature = *sig});
        }
        if (d.reasoning_details) {
          PIKE_TRY(MergeWireReasoningDetails(
              *d.reasoning_details, pending_reasoning_details_,
              buffered_reasoning_bytes_, max_buffer_bytes_, emitted_any_));
        }
        if (d.content) {
          FlushPendingReasoningDetails();
          Emit(TextDelta{.text = *d.content});
        }
        if (d.text_signature && !d.text_signature->empty()) {
          FlushPendingReasoningDetails();
          Emit(TextSignature{.signature = *d.text_signature});
        }
        if (d.tool_calls) {
          FlushPendingReasoningDetails();
          PIKE_TRY(ApplyToolCallDeltas(*d.tool_calls, pending_tool_calls_,
                                       buffered_tool_bytes_, max_buffer_bytes_,
                                       emitted_any_, emit));
        }
      }
      if (!body.usage.has_value() && choice.usage.has_value()) {
        Emit(DecodeUsage(*choice.usage));
        emitted_usage = true;
      }
      if (choice.finish_reason.has_value()) {
        PIKE_ASSIGN_OR_RETURN(FinishReason reason,
                              MapFinishReason(*choice.finish_reason));
        FlushPendingReasoningDetails();
        PIKE_TRY(FlushPendingToolCalls(pending_tool_calls_,
                                       buffered_tool_bytes_, emit));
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
