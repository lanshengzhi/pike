#include "InternalProviderAdapter.hpp"
#include "ProtocolCommon.hpp"
#include "pike/support/Overloaded.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace pike::ai {
namespace {

using detail::ActiveHttpStreams;
using detail::FindInt64;
using detail::FindObj;
using detail::FindStr;
using detail::InternalProviderAdapter;
using detail::LaunchDecoderStream;
using detail::MakeSseRequest;
using detail::ParseObjectOrEmpty;
using detail::ProtocolAdapterConfig;
using detail::SerializeRoot;
using detail::StreamCompletionCallback;
using detail::StreamDecoderBase;
using detail::StreamEventCallback;

std::string_view ResponsesReasoningEffort(ThinkingLevel level) noexcept {
  switch (level) {
    case ThinkingLevel::kOff:
      return {};
    case ThinkingLevel::kMinimal:
    case ThinkingLevel::kLow:
      return "low";
    case ThinkingLevel::kMedium:
      return "medium";
    case ThinkingLevel::kHigh:
    case ThinkingLevel::kXHigh:
    case ThinkingLevel::kMax:
      return "high";
  }
  return {};
}

pike::json::Value MakeResponsesTextPart(std::string_view type,
                                        std::string_view text) {
  pike::json::Object obj;
  obj["type"] = std::string{type};
  obj["text"] = std::string{text};
  return pike::json::Value{std::move(obj)};
}

pike::json::Value BuildResponsesInputPart(const ContentBlock& block) {
  return std::visit(
      pike::Overloaded{
          [](const TextBlock& t) {
            return MakeResponsesTextPart("input_text", t.text);
          },
          [](const ImageBlock& img) -> pike::json::Value {
            const std::string mime =
                img.mime_type.empty() ? "image/png" : img.mime_type;
            pike::json::Object obj;
            obj["type"] = "input_image";
            obj["image_url"] = "data:" + mime + ";base64," + img.data;
            return pike::json::Value{std::move(obj)};
          },
      },
      block);
}

void AppendResponsesMessage(const ModelMessage& msg, pike::json::Array& items) {
  if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
    pike::json::Object item;
    item["type"] = "message";
    item["role"] = msg.role == MessageRole::kSystem ? "developer" : "user";
    pike::json::Array content;
    if (!msg.content_blocks.empty()) {
      for (const ContentBlock& cb : msg.content_blocks) {
        content.push_back(BuildResponsesInputPart(cb));
      }
    } else {
      content.push_back(MakeResponsesTextPart("input_text", msg.content));
    }
    item["content"] = std::move(content);
    items.push_back(pike::json::Value{std::move(item)});
    return;
  }
  if (msg.role == MessageRole::kTool) {
    pike::json::Object item;
    item["type"] = "function_call_output";
    item["call_id"] = msg.tool_call_id;
    item["output"] = detail::EncodeToolContent(
        msg, BuildResponsesInputPart, [](std::string_view t) {
          return MakeResponsesTextPart("input_text", t);
        });
    items.push_back(pike::json::Value{std::move(item)});
    return;
  }
  if (msg.role != MessageRole::kAssistant) return;

  pike::json::Array text_parts;
  auto flush_text = [&]() {
    if (text_parts.empty()) return;
    pike::json::Object m;
    m["type"] = "message";
    m["role"] = "assistant";
    m["content"] = std::move(text_parts);
    text_parts.clear();
    items.push_back(pike::json::Value{std::move(m)});
  };
  if (msg.blocks.empty()) {
    text_parts.push_back(MakeResponsesTextPart("output_text", msg.content));
    flush_text();
    return;
  }
  for (const AssistantBlock& block : msg.blocks) {
    std::visit(pike::Overloaded{
                   [&](const ThinkingBlock& th) {
                     if (th.signature.empty()) return;
                     flush_text();
                     pike::json::Object r;
                     r["type"] = "reasoning";
                     r["encrypted_content"] = th.signature;
                     pike::json::Array summary;
                     if (!th.thinking.empty()) {
                       summary.push_back(
                           MakeResponsesTextPart("summary_text", th.thinking));
                     }
                     r["summary"] = std::move(summary);
                     items.push_back(pike::json::Value{std::move(r)});
                   },
                   [&](const TextBlock& t) {
                     if (!t.text.empty()) {
                       text_parts.push_back(
                           MakeResponsesTextPart("output_text", t.text));
                     }
                   },
                   [&](const ToolUseBlock& tu) {
                     flush_text();
                     pike::json::Object fc;
                     fc["type"] = "function_call";
                     fc["call_id"] = tu.id;
                     fc["name"] = tu.name;
                     fc["arguments"] =
                         tu.input_json.empty() ? "{}" : tu.input_json;
                     items.push_back(pike::json::Value{std::move(fc)});
                   },
               },
               block);
  }
  flush_text();
}

class OpenAiResponsesStreamDecoder final : public StreamDecoderBase {
 public:
  using StreamDecoderBase::StreamDecoderBase;

  pike::Status FeedSseEvent(const pike::SseParser::Event& sse) {
    if (sse.data.empty() || sse.data == "[DONE]") return pike::Ok();
    PIKE_ASSIGN_OR_RETURN(pike::json::Doc doc,
                          ParseSseJson(sse.data, "OpenAI Responses"));
    const pike::json::View obj = doc.Root();
    const std::string type = FindStr(obj, "type").value_or(sse.name);

    if (type == "error") {
      const pike::json::View e = FindObj(obj, "error");
      return FailInnerError(e ? e : obj);
    }
    if (type == "response.failed") {
      if (const pike::json::View r = FindObj(obj, "response")) {
        if (const pike::json::View e = FindObj(r, "error")) {
          return FailInnerError(e);
        }
      }
      return pike::Fail(pike::ErrorCode::kUpstreamServerError,
                        "OpenAI response failed")
          .WithPartialOutputEmitted(emitted_any_);
    }
    if (type == "response.output_text.delta") {
      if (const auto p = FindStr(obj, "delta"); p && !p->empty()) {
        Emit(TextDelta{.text = *p});
      }
      return pike::Ok();
    }
    if (type == "response.reasoning_summary_text.delta" ||
        type == "response.reasoning_text.delta") {
      if (const auto p = FindStr(obj, "delta"); p && !p->empty()) {
        Emit(ReasoningDelta{.text = *p});
      }
      return pike::Ok();
    }
    if (type == "response.output_item.added") {
      const auto idx =
          static_cast<std::size_t>(FindInt64(obj, "output_index").value_or(0));
      const pike::json::View it = FindObj(obj, "item");
      if (it && FindStr(it, "type").value_or("") == "function_call") {
        auto& fc = calls_[idx];
        if (auto cid = FindStr(it, "call_id"))
          fc.id = std::move(*cid);
        else if (auto id = FindStr(it, "id"))
          fc.id = std::move(*id);
        if (auto nm = FindStr(it, "name")) fc.name = std::move(*nm);
        Emit(ToolCallDelta{.index = idx, .id = fc.id, .name = fc.name});
      }
      return pike::Ok();
    }
    if (type == "response.function_call_arguments.delta") {
      const auto idx =
          static_cast<std::size_t>(FindInt64(obj, "output_index").value_or(0));
      if (const auto p = FindStr(obj, "delta")) {
        PIKE_TRY(ConsumeToolBytes(p->size(),
                                  "OpenAI Responses function_call arguments"));
        auto& fc = calls_[idx];
        fc.args += *p;
        Emit(ToolCallDelta{.index = idx,
                           .id = fc.id,
                           .name = fc.name,
                           .arguments_fragment = *p});
      }
      return pike::Ok();
    }
    if (type == "response.output_item.done") return HandleItemDone(obj);
    if (type == "response.completed" || type == "response.incomplete") {
      if (const pike::json::View r = FindObj(obj, "response")) {
        if (const pike::json::View u = FindObj(r, "usage")) ParseUsage(u);
        if (const pike::json::View inc = FindObj(r, "incomplete_details")) {
          const std::string reason = FindStr(inc, "reason").value_or("");
          if (reason == "max_output_tokens")
            finish_reason_ = FinishReason::kLength;
          else if (reason == "content_filter") {
            finish_reason_ = FinishReason::kContentFilter;
          }
        }
      }
      return Finalize();
    }
    return pike::Ok();
  }

  pike::Status Finalize() {
    if (finished_) return pike::Ok();
    finished_ = true;
    for (auto& [idx, fc] : calls_) {
      (void)idx;
      completed_tools_.push_back(ToolCall{
          .id = fc.id,
          .name = fc.name,
          .arguments = fc.args.empty() ? "{}" : fc.args,
      });
    }
    calls_.clear();
    return FinalizeCommon();
  }

 private:
  struct PendingCall {
    std::string id{}, name{}, args{};
  };

  pike::Status FailInnerError(pike::json::View e) const {
    const std::string code =
        FindStr(e, "code").value_or(FindStr(e, "type").value_or(""));
    const std::string msg =
        FindStr(e, "message").value_or("OpenAI Responses stream error");
    return std::unexpected(
        detail::ClassifyStreamErrorFields(code, msg, "OpenAI")
            .WithPartialOutputEmitted(emitted_any_));
  }

  pike::Status HandleItemDone(pike::json::View obj) {
    const auto idx =
        static_cast<std::size_t>(FindInt64(obj, "output_index").value_or(0));
    const pike::json::View it = FindObj(obj, "item");
    if (!it) return pike::Ok();
    const std::string itype = FindStr(it, "type").value_or("");
    if (itype == "reasoning") {
      if (const auto sig = FindStr(it, "encrypted_content");
          sig && !sig->empty()) {
        Emit(ThinkingSignature{.signature = *sig});
      }
    } else if (itype == "function_call") {
      auto& fc = calls_[idx];
      if (auto cid = FindStr(it, "call_id")) fc.id = std::move(*cid);
      if (auto nm = FindStr(it, "name")) fc.name = std::move(*nm);
      if (auto args = FindStr(it, "arguments"); args && !args->empty()) {
        const std::size_t extra = args->size() > fc.args.size()
                                      ? (args->size() - fc.args.size())
                                      : 0U;
        PIKE_TRY(ConsumeToolBytes(extra,
                                  "OpenAI Responses function_call arguments"));
        fc.args = std::move(*args);
      }
      completed_tools_.push_back(ToolCall{
          .id = fc.id,
          .name = fc.name,
          .arguments = fc.args.empty() ? "{}" : fc.args,
      });
      calls_.erase(idx);
    }
    return pike::Ok();
  }

  void ParseUsage(pike::json::View u) {
    saw_usage_ = true;
    const std::int64_t total_in = FindInt64(u, "input_tokens").value_or(0);
    if (const auto v = FindInt64(u, "output_tokens")) usage_.output = *v;
    std::int64_t cached = 0;
    if (const pike::json::View d = FindObj(u, "input_tokens_details")) {
      cached = FindInt64(d, "cached_tokens").value_or(0);
    }
    if (const pike::json::View d = FindObj(u, "output_tokens_details")) {
      if (const auto r = FindInt64(d, "reasoning_tokens")) usage_.reasoning = r;
    }
    usage_.cache_read = cached;
    usage_.input = std::max<std::int64_t>(0, total_in - cached);
  }

  std::map<std::size_t, PendingCall> calls_{};
};

pike::Result<std::string> EncodeOpenAiResponsesRequestJson(
    const InferenceRequest& request, bool allow_prompt_cache_key) {
  const std::string bare = detail::StripProviderPrefix(request.model, "openai");
  if (bare.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "OpenAI Responses protocol adapter requires a non-empty model id");
  }
  pike::json::Object root;
  root["model"] = bare;
  root["store"] = false;
  root["stream"] = true;
  pike::json::Array inc;
  inc.push_back(pike::json::Value{"reasoning.encrypted_content"});
  root["include"] = std::move(inc);
  if (!request.system.empty()) root["instructions"] = request.system;
  if (request.cache.retention != CacheRetention::kNone &&
      allow_prompt_cache_key && !request.cache.routing_key.empty()) {
    root["prompt_cache_key"] = request.cache.routing_key.substr(0, 64);
    if (request.cache.retention == CacheRetention::kLong) {
      root["prompt_cache_retention"] = "24h";
    }
  }
  if (request.sampling.max_tokens.has_value()) {
    root["max_output_tokens"] = *request.sampling.max_tokens;
  }
  if (const std::string_view eff = ResponsesReasoningEffort(request.thinking);
      !eff.empty()) {
    pike::json::Object r;
    r["effort"] = std::string{eff};
    r["summary"] = "auto";
    root["reasoning"] = std::move(r);
  } else if (request.sampling.temperature.has_value()) {
    root["temperature"] = *request.sampling.temperature;
  }
  if (!request.tools.empty()) {
    pike::json::Array arr;
    arr.reserve(request.tools.size());
    for (const ToolSchema& t : request.tools) {
      pike::json::Object tobj;
      tobj["type"] = "function";
      tobj["name"] = t.name;
      if (!t.description.empty()) tobj["description"] = t.description;
      tobj["parameters"] = ParseObjectOrEmpty(t.parameters_json, true);
      arr.push_back(pike::json::Value{std::move(tobj)});
    }
    root["tools"] = std::move(arr);
  }
  pike::json::Array input;
  for (const ModelMessage& msg : request.messages) {
    AppendResponsesMessage(msg, input);
  }
  root["input"] = std::move(input);
  return SerializeRoot(std::move(root), "OpenAI Responses");
}

class OpenAiResponsesProtocolAdapter final : public InternalProviderAdapter {
 public:
  OpenAiResponsesProtocolAdapter(pike::HttpClient& http,
                                 ProtocolAdapterConfig config)
      : config_(std::move(config)), streams_(http) {}

  pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, StreamEventCallback on_event,
      StreamCompletionCallback on_complete) override {
    if (config_.require_api_key && config_.api_key.empty()) {
      return pike::Fail(pike::ErrorCode::kAuthError,
                        "Missing OpenAI API key: set OPENAI_API_KEY or "
                        "configure providers.openai.api_key_env in "
                        "config.json");
    }
    PIKE_ASSIGN_OR_RETURN(std::string body,
                          EncodeOpenAiResponsesRequestJson(
                              request, config_.allow_prompt_cache_key));
    const std::string auth =
        config_.api_key.empty() ? "" : ("Bearer " + config_.api_key);
    auto req = MakeSseRequest(
        config_,
        detail::BuildEndpointUrl(config_.base_url, "https://api.openai.com",
                                 "/v1", "/responses"),
        std::move(body), "authorization", auth);
    auto dec = std::make_shared<OpenAiResponsesStreamDecoder>(
        std::move(on_event), config_.pricing, config_.max_sse_buffer_bytes);
    return LaunchDecoderStream(streams_, std::move(req), "OpenAI",
                               config_.max_sse_buffer_bytes, std::move(dec),
                               std::move(on_complete));
  }

  bool Cancel(pike::OpId op) override { return streams_.Cancel(op); }

 private:
  ProtocolAdapterConfig config_;
  ActiveHttpStreams streams_;
};

}  // namespace

namespace detail {

std::unique_ptr<InternalProviderAdapter> CreateOpenAiResponsesProtocolAdapter(
    pike::HttpClient& http, ProtocolAdapterConfig config) {
  return std::make_unique<OpenAiResponsesProtocolAdapter>(http,
                                                          std::move(config));
}

}  // namespace detail

}  // namespace pike::ai
