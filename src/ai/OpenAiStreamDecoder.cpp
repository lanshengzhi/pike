#include "OpenAiStreamDecoder.hpp"

#include "pike/support/Json.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::ai {

// Wire shapes for OpenAI chat.completion.chunk SSE frames.
// Unknown JSON fields are ignored; nullable/missing fields map to
// std::optional.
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
  std::optional<double> cost_scalar{};
  std::optional<ChunkUsageCostObject> cost_object{};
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

namespace parse_detail {

Status ReadOptString(pike::json::View obj, std::string_view key,
                     std::optional<std::string>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) return Ok();
  const auto s = v.AsString();
  if (!s.has_value()) {
    return Fail(ErrorCode::kParseError,
                "expected string for field '" + std::string{key} + "'");
  }
  out = std::string{*s};
  return Ok();
}

Status ReadOptInt64(pike::json::View obj, std::string_view key,
                    std::optional<std::int64_t>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) return Ok();
  const auto i = v.AsInt64();
  if (!i.has_value()) {
    return Fail(ErrorCode::kParseError,
                "expected integer for field '" + std::string{key} + "'");
  }
  out = i;
  return Ok();
}

Status ReadOptSize(pike::json::View obj, std::string_view key,
                   std::optional<std::size_t>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) return Ok();
  const auto u = v.AsUint64();
  if (!u.has_value()) {
    return Fail(
        ErrorCode::kParseError,
        "expected unsigned integer for field '" + std::string{key} + "'");
  }
  out = static_cast<std::size_t>(*u);
  return Ok();
}

Status ReadOptDouble(pike::json::View obj, std::string_view key,
                     std::optional<double>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) return Ok();
  const auto d = v.AsDouble();
  if (!d.has_value()) {
    return Fail(ErrorCode::kParseError,
                "expected number for field '" + std::string{key} + "'");
  }
  out = d;
  return Ok();
}

Status ReadOptBool(pike::json::View obj, std::string_view key,
                   std::optional<bool>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) return Ok();
  const auto b = v.AsBool();
  if (!b.has_value()) {
    return Fail(ErrorCode::kParseError,
                "expected boolean for field '" + std::string{key} + "'");
  }
  out = b;
  return Ok();
}

Status ParseErrorBody(pike::json::View v, ErrorBody& out) {
  if (!v.IsObject()) {
    return Fail(ErrorCode::kParseError, "expected object for 'error'");
  }
  PIKE_TRY(ReadOptString(v, "message", out.message));
  PIKE_TRY(ReadOptString(v, "type", out.type));
  PIKE_TRY(ReadOptString(v, "code", out.code));
  return Ok();
}

Status ParseChunkToolCallFunction(pike::json::View v,
                                  ChunkToolCallFunction& out) {
  if (!v.IsObject()) {
    return Fail(ErrorCode::kParseError, "expected object for 'function'");
  }
  PIKE_TRY(ReadOptString(v, "name", out.name));
  PIKE_TRY(ReadOptString(v, "arguments", out.arguments));
  return Ok();
}

Status ParseChunkToolCall(pike::json::View v, ChunkToolCall& out) {
  if (!v.IsObject()) {
    return Fail(ErrorCode::kParseError, "expected object in 'tool_calls'");
  }
  PIKE_TRY(ReadOptSize(v, "index", out.index));
  PIKE_TRY(ReadOptString(v, "id", out.id));
  PIKE_TRY(ReadOptString(v, "type", out.type));
  if (const pike::json::View fv = v.Find("function"); fv && !fv.IsNull()) {
    ChunkToolCallFunction fn{};
    PIKE_TRY(ParseChunkToolCallFunction(fv, fn));
    out.function = std::move(fn);
  }
  return Ok();
}

Status ParseWireReasoningDetail(pike::json::View v, WireReasoningDetail& out) {
  if (!v.IsObject()) {
    return Fail(ErrorCode::kParseError,
                "expected object in 'reasoning_details'");
  }
  PIKE_TRY(ReadOptString(v, "type", out.type));
  PIKE_TRY(ReadOptString(v, "id", out.id));
  PIKE_TRY(ReadOptString(v, "format", out.format));
  PIKE_TRY(ReadOptInt64(v, "index", out.index));
  PIKE_TRY(ReadOptString(v, "text", out.text));
  PIKE_TRY(ReadOptString(v, "summary", out.summary));
  PIKE_TRY(ReadOptString(v, "data", out.data));
  PIKE_TRY(ReadOptString(v, "signature", out.signature));
  return Ok();
}

Status ParseChunkDelta(pike::json::View v, ChunkDelta& out) {
  if (!v.IsObject()) {
    return Fail(ErrorCode::kParseError, "expected object for 'delta'");
  }
  PIKE_TRY(ReadOptString(v, "content", out.content));
  PIKE_TRY(ReadOptString(v, "text_signature", out.text_signature));
  PIKE_TRY(ReadOptString(v, "reasoning_content", out.reasoning_content));
  PIKE_TRY(ReadOptString(v, "reasoning", out.reasoning));
  PIKE_TRY(ReadOptString(v, "reasoning_text", out.reasoning_text));
  PIKE_TRY(ReadOptString(v, "reasoning_signature", out.reasoning_signature));
  PIKE_TRY(ReadOptString(v, "thinking_signature", out.thinking_signature));
  PIKE_TRY(ReadOptString(v, "signature", out.signature));
  if (const pike::json::View rdv = v.Find("reasoning_details");
      rdv && !rdv.IsNull()) {
    if (!rdv.IsArray()) {
      return Fail(ErrorCode::kParseError,
                  "expected array for 'reasoning_details'");
    }
    std::vector<WireReasoningDetail> list;
    list.reserve(rdv.Size());
    for (auto it = rdv.ArrayIter(); it.Next();) {
      WireReasoningDetail item{};
      PIKE_TRY(ParseWireReasoningDetail(it.Value(), item));
      list.push_back(std::move(item));
    }
    out.reasoning_details = std::move(list);
  }
  if (const pike::json::View tcv = v.Find("tool_calls"); tcv && !tcv.IsNull()) {
    if (!tcv.IsArray()) {
      return Fail(ErrorCode::kParseError, "expected array for 'tool_calls'");
    }
    std::vector<ChunkToolCall> list;
    list.reserve(tcv.Size());
    for (auto it = tcv.ArrayIter(); it.Next();) {
      ChunkToolCall item{};
      PIKE_TRY(ParseChunkToolCall(it.Value(), item));
      list.push_back(std::move(item));
    }
    out.tool_calls = std::move(list);
  }
  return Ok();
}

Status ParseChunkPromptTokensDetails(pike::json::View v,
                                     ChunkPromptTokensDetails& out) {
  if (!v.IsObject()) {
    return Fail(ErrorCode::kParseError,
                "expected object for 'prompt_tokens_details'");
  }
  PIKE_TRY(ReadOptInt64(v, "cached_tokens", out.cached_tokens));
  PIKE_TRY(ReadOptInt64(v, "cache_write_tokens", out.cache_write_tokens));
  PIKE_TRY(ReadOptInt64(v, "cache_write_1h_tokens", out.cache_write_1h_tokens));
  return Ok();
}

Status ParseChunkCacheCreation(pike::json::View v, ChunkCacheCreation& out) {
  if (!v.IsObject()) {
    return Fail(ErrorCode::kParseError, "expected object for 'cache_creation'");
  }
  PIKE_TRY(ReadOptInt64(v, "ephemeral_1h_input_tokens",
                        out.ephemeral_1h_input_tokens));
  return Ok();
}

Status ParseChunkCompletionTokensDetails(pike::json::View v,
                                         ChunkCompletionTokensDetails& out) {
  if (!v.IsObject()) {
    return Fail(ErrorCode::kParseError,
                "expected object for 'completion_tokens_details'");
  }
  PIKE_TRY(ReadOptInt64(v, "reasoning_tokens", out.reasoning_tokens));
  return Ok();
}

Status ParseChunkUsageCostObject(pike::json::View v,
                                 ChunkUsageCostObject& out) {
  if (!v.IsObject()) {
    return Fail(ErrorCode::kParseError, "expected object for 'cost'");
  }
  PIKE_TRY(ReadOptDouble(v, "input", out.input));
  PIKE_TRY(ReadOptDouble(v, "output", out.output));
  PIKE_TRY(ReadOptDouble(v, "cache_read", out.cache_read));
  PIKE_TRY(ReadOptDouble(v, "cacheRead", out.cacheRead));
  PIKE_TRY(ReadOptDouble(v, "cache_write", out.cache_write));
  PIKE_TRY(ReadOptDouble(v, "cacheWrite", out.cacheWrite));
  PIKE_TRY(ReadOptDouble(v, "total", out.total));
  PIKE_TRY(ReadOptBool(v, "total_from_provider", out.total_from_provider));
  PIKE_TRY(ReadOptBool(v, "totalFromProvider", out.totalFromProvider));
  return Ok();
}

Status ParseChunkUsageCostDetails(pike::json::View v,
                                  ChunkUsageCostDetails& out) {
  if (!v.IsObject()) {
    return Fail(ErrorCode::kParseError, "expected object for 'cost_details'");
  }
  PIKE_TRY(ReadOptDouble(v, "input", out.input));
  PIKE_TRY(ReadOptDouble(v, "output", out.output));
  PIKE_TRY(ReadOptDouble(v, "cache_read", out.cache_read));
  PIKE_TRY(ReadOptDouble(v, "cacheRead", out.cacheRead));
  PIKE_TRY(ReadOptDouble(v, "cache_write", out.cache_write));
  PIKE_TRY(ReadOptDouble(v, "cacheWrite", out.cacheWrite));
  PIKE_TRY(
      ReadOptDouble(v, "upstream_inference_cost", out.upstream_inference_cost));
  PIKE_TRY(ReadOptDouble(v, "upstream_inference_prompt_cost",
                         out.upstream_inference_prompt_cost));
  PIKE_TRY(ReadOptDouble(v, "upstream_inference_completions_cost",
                         out.upstream_inference_completions_cost));
  return Ok();
}

Status ParseChunkUsage(pike::json::View v, ChunkUsage& out) {
  if (!v.IsObject()) {
    return Fail(ErrorCode::kParseError, "expected object for 'usage'");
  }
  PIKE_TRY(ReadOptInt64(v, "prompt_tokens", out.prompt_tokens));
  PIKE_TRY(ReadOptInt64(v, "completion_tokens", out.completion_tokens));
  PIKE_TRY(ReadOptInt64(v, "total_tokens", out.total_tokens));
  PIKE_TRY(ReadOptInt64(v, "totalTokens", out.totalTokens));
  PIKE_TRY(ReadOptInt64(v, "input", out.input));
  PIKE_TRY(ReadOptInt64(v, "output", out.output));
  PIKE_TRY(ReadOptInt64(v, "cache_read", out.cache_read));
  PIKE_TRY(ReadOptInt64(v, "cacheRead", out.cacheRead));
  PIKE_TRY(ReadOptInt64(v, "cache_write", out.cache_write));
  PIKE_TRY(ReadOptInt64(v, "cacheWrite", out.cacheWrite));
  PIKE_TRY(ReadOptInt64(v, "cache_write_1h", out.cache_write_1h));
  PIKE_TRY(ReadOptInt64(v, "cacheWrite1h", out.cacheWrite1h));
  PIKE_TRY(ReadOptInt64(v, "reasoning", out.reasoning));
  PIKE_TRY(ReadOptInt64(v, "reasoning_tokens", out.reasoning_tokens));
  if (const pike::json::View ptd = v.Find("prompt_tokens_details");
      ptd && !ptd.IsNull()) {
    ChunkPromptTokensDetails details{};
    PIKE_TRY(ParseChunkPromptTokensDetails(ptd, details));
    out.prompt_tokens_details = details;
  }
  if (const pike::json::View ctd = v.Find("completion_tokens_details");
      ctd && !ctd.IsNull()) {
    ChunkCompletionTokensDetails details{};
    PIKE_TRY(ParseChunkCompletionTokensDetails(ctd, details));
    out.completion_tokens_details = details;
  }
  PIKE_TRY(
      ReadOptInt64(v, "prompt_cache_hit_tokens", out.prompt_cache_hit_tokens));
  PIKE_TRY(ReadOptInt64(v, "cached_tokens", out.cached_tokens));
  PIKE_TRY(ReadOptInt64(v, "num_cached_tokens", out.num_cached_tokens));
  PIKE_TRY(
      ReadOptInt64(v, "cache_read_input_tokens", out.cache_read_input_tokens));
  PIKE_TRY(ReadOptInt64(v, "cache_creation_input_tokens",
                        out.cache_creation_input_tokens));
  if (const pike::json::View cc = v.Find("cache_creation");
      cc && !cc.IsNull()) {
    ChunkCacheCreation creation{};
    PIKE_TRY(ParseChunkCacheCreation(cc, creation));
    out.cache_creation = creation;
  }
  if (const pike::json::View cv = v.Find("cost"); cv && !cv.IsNull()) {
    if (const auto scalar = cv.AsDouble(); scalar.has_value()) {
      out.cost_scalar = scalar;
    } else if (cv.IsObject()) {
      ChunkUsageCostObject cost_obj{};
      if (ParseChunkUsageCostObject(cv, cost_obj).has_value()) {
        out.cost_object = cost_obj;
      }
    }
  }
  if (const pike::json::View cdv = v.Find("cost_details");
      cdv && !cdv.IsNull()) {
    ChunkUsageCostDetails details{};
    PIKE_TRY(ParseChunkUsageCostDetails(cdv, details));
    out.cost_details = details;
  }
  return Ok();
}

Status ParseChunkChoice(pike::json::View v, ChunkChoice& out) {
  if (!v.IsObject()) {
    return Fail(ErrorCode::kParseError, "expected object in 'choices'");
  }
  if (const pike::json::View dv = v.Find("delta"); dv && !dv.IsNull()) {
    ChunkDelta delta{};
    PIKE_TRY(ParseChunkDelta(dv, delta));
    out.delta = std::move(delta);
  }
  PIKE_TRY(ReadOptString(v, "finish_reason", out.finish_reason));
  if (const pike::json::View uv = v.Find("usage"); uv && !uv.IsNull()) {
    ChunkUsage usage{};
    PIKE_TRY(ParseChunkUsage(uv, usage));
    out.usage = std::move(usage);
  }
  return Ok();
}

Status ParseWireBody(pike::json::View root, WireBody& out) {
  if (!root.IsObject()) {
    return Fail(ErrorCode::kParseError, "expected JSON object");
  }
  if (const pike::json::View ev = root.Find("error"); ev && !ev.IsNull()) {
    ErrorBody err{};
    PIKE_TRY(ParseErrorBody(ev, err));
    out.error = std::move(err);
  }
  if (const pike::json::View cv = root.Find("choices"); cv && !cv.IsNull()) {
    if (!cv.IsArray()) {
      return Fail(ErrorCode::kParseError, "expected array for 'choices'");
    }
    std::vector<ChunkChoice> list;
    list.reserve(cv.Size());
    for (auto it = cv.ArrayIter(); it.Next();) {
      ChunkChoice choice{};
      PIKE_TRY(ParseChunkChoice(it.Value(), choice));
      list.push_back(std::move(choice));
    }
    out.choices = std::move(list);
  }
  if (const pike::json::View uv = root.Find("usage"); uv && !uv.IsNull()) {
    ChunkUsage usage{};
    PIKE_TRY(ParseChunkUsage(uv, usage));
    out.usage = std::move(usage);
  }
  return Ok();
}

}  // namespace parse_detail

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
  return pike::json::ParseDoc(text).has_value();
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

  if (usage.cost_scalar.has_value()) {
    TokenCost cost{};
    cost.total = *usage.cost_scalar;
    cost.total_from_provider = true;
    result = cost;
  } else if (usage.cost_object.has_value()) {
    const auto& obj = *usage.cost_object;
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
  pike::json::Writer w;
  w.BeginArray();
  for (const PendingReasoningDetail& item : pending_reasoning_details_) {
    w.BeginObject();
    w.OptField("type", item.type);
    w.OptField("id", item.id);
    w.OptField("format", item.format);
    w.OptField("index", item.index);
    w.OptField("text", item.text);
    w.OptField("summary", item.summary);
    w.OptField("data", item.data);
    w.OptField("signature", item.signature);
    w.EndObject();
  }
  w.EndArray();
  pending_reasoning_details_.clear();
  buffered_reasoning_bytes_ = 0;
  const std::string json = w.Finish();
  if (!json.empty()) {
    Emit(ThinkingSignature{.signature = json});
  }
}

namespace {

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
  return (d.text.has_value() ? d.text->size() : 0U) +
         (d.summary.has_value() ? d.summary->size() : 0U) +
         (d.data.has_value() ? d.data->size() : 0U) +
         (d.signature.has_value() ? d.signature->size() : 0U);
}

template <typename PendingList>
Status MergeWireReasoningDetails(
    const std::vector<WireReasoningDetail>& details, PendingList& pending,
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

template <typename ReasoningVec, typename ToolCallVec, typename FlushFn,
          typename EmitFn>
Status ApplyChunkDelta(const ChunkDelta& delta,
                       bool& emitted_direct_thinking_signature,
                       ReasoningVec& pending_reasoning_details,
                       ToolCallVec& pending_tool_calls,
                       std::size_t& buffered_tool_bytes,
                       std::size_t& buffered_reasoning_bytes,
                       std::size_t max_buffer_bytes, bool& emitted_any,
                       FlushFn& flush_reasoning, EmitFn& emit) {
  if (const auto* r =
          FirstNonEmptyOpt({&delta.reasoning_content, &delta.reasoning,
                            &delta.reasoning_text})) {
    emit(ReasoningDelta{.text = *r});
  }
  if (const auto* sig =
          FirstNonEmptyOpt({&delta.reasoning_signature,
                            &delta.thinking_signature, &delta.signature})) {
    emitted_direct_thinking_signature = true;
    emit(ThinkingSignature{.signature = *sig});
  }
  if (delta.reasoning_details.has_value()) {
    PIKE_TRY(MergeWireReasoningDetails(
        *delta.reasoning_details, pending_reasoning_details,
        buffered_reasoning_bytes, max_buffer_bytes, emitted_any));
  }
  if (delta.content.has_value()) {
    flush_reasoning();
    emit(TextDelta{.text = *delta.content});
  }
  if (delta.text_signature.has_value() && !delta.text_signature->empty()) {
    flush_reasoning();
    emit(TextSignature{.signature = *delta.text_signature});
  }
  if (delta.tool_calls.has_value()) {
    flush_reasoning();
    PIKE_TRY(ApplyToolCallDeltas(*delta.tool_calls, pending_tool_calls,
                                 buffered_tool_bytes, max_buffer_bytes,
                                 emitted_any, emit));
  }
  return Ok();
}

}  // namespace

Result<void> OpenAiStreamDecoder::FeedSseEvent(const SseParser::Event& event) {
  if (event.data.empty()) {
    return Ok();
  }
  if (event.data == "[DONE]") {
    FlushPendingReasoningDetails();
    return Ok();
  }

  const auto doc = pike::json::ParseDoc(event.data);
  if (!doc.has_value()) {
    return Fail(ErrorCode::kParseError,
                "Malformed OpenAI stream chunk: " + doc.error().message);
  }
  WireBody body;
  if (const Status st =
          openai_stream_wire::parse_detail::ParseWireBody(doc->Root(), body);
      !st.has_value()) {
    return Fail(ErrorCode::kParseError,
                "Malformed OpenAI stream chunk: " + st.error().message);
  }

  if (body.error) {
    Error err = Fail(MapErrorCode(body.error->code.value_or(""),
                                  body.error->type.value_or("")),
                     body.error->message.value_or("upstream error"))
                    .WithPartialOutputEmitted(emitted_any_);
    return std::unexpected(std::move(err));
  }

  const auto emit = [this](const StreamEvent& ev) { Emit(ev); };
  const auto flush_reasoning = [this]() { FlushPendingReasoningDetails(); };
  bool emitted_usage = false;
  if (body.choices) {
    for (const auto& choice : *body.choices) {
      if (choice.delta) {
        PIKE_TRY(ApplyChunkDelta(
            *choice.delta, emitted_direct_thinking_signature_,
            pending_reasoning_details_, pending_tool_calls_,
            buffered_tool_bytes_, buffered_reasoning_bytes_, max_buffer_bytes_,
            emitted_any_, flush_reasoning, emit));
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
