#include "InternalProviderAdapter.hpp"
#include "OpenAiStreamDecoder.hpp"
#include "ProtocolCommon.hpp"
#include "pike/support/Overloaded.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace pike::ai {
namespace {

using detail::ActiveHttpStreams;
using detail::InternalProviderAdapter;
using detail::LaunchDecoderStream;
using detail::MakeSseRequest;
using detail::ParseObjectOrEmpty;
using detail::ProtocolAdapterConfig;
using detail::SerializeRoot;
using detail::StreamCompletionCallback;
using detail::StreamEventCallback;

pike::json::Value MakeCompatTextPart(std::string_view text) {
  pike::json::Object obj;
  obj["type"] = "text";
  obj["text"] = std::string{text};
  return pike::json::Value{std::move(obj)};
}

pike::json::Value BuildCompatContentPart(const ContentBlock& block) {
  return std::visit(
      pike::Overloaded{
          [](const TextBlock& t) { return MakeCompatTextPart(t.text); },
          [](const ImageBlock& img) -> pike::json::Value {
            const std::string mime =
                img.mime_type.empty() ? "image/png" : img.mime_type;
            pike::json::Object url;
            url["url"] = "data:" + mime + ";base64," + img.data;
            pike::json::Object obj;
            obj["type"] = "image_url";
            obj["image_url"] = std::move(url);
            return pike::json::Value{std::move(obj)};
          },
      },
      block);
}

pike::json::Value BuildCompatMessage(const ModelMessage& msg) {
  pike::json::Object mobj;
  if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
    mobj["role"] = msg.role == MessageRole::kSystem ? "system" : "user";
    if (!msg.content_blocks.empty()) {
      pike::json::Array parts;
      for (const ContentBlock& cb : msg.content_blocks) {
        parts.push_back(BuildCompatContentPart(cb));
      }
      mobj["content"] = std::move(parts);
    } else {
      mobj["content"] = msg.content;
    }
    return pike::json::Value{std::move(mobj)};
  }
  if (msg.role == MessageRole::kTool) {
    mobj["role"] = "tool";
    mobj["tool_call_id"] = msg.tool_call_id;
    mobj["content"] = detail::EncodeToolContent(msg, BuildCompatContentPart,
                                                MakeCompatTextPart);
    return pike::json::Value{std::move(mobj)};
  }
  mobj["role"] = "assistant";
  if (msg.blocks.empty()) {
    mobj["content"] = msg.content;
    return pike::json::Value{std::move(mobj)};
  }
  std::string text, reasoning;
  pike::json::Array calls;
  for (const AssistantBlock& b : msg.blocks) {
    std::visit(pike::Overloaded{
                   [&](const TextBlock& t) { text += t.text; },
                   [&](const ThinkingBlock& th) { reasoning += th.thinking; },
                   [&](const ToolUseBlock& tu) {
                     pike::json::Object fn;
                     fn["name"] = tu.name;
                     fn["arguments"] =
                         tu.input_json.empty() ? "{}" : tu.input_json;
                     pike::json::Object tc;
                     tc["id"] = tu.id;
                     tc["type"] = "function";
                     tc["function"] = std::move(fn);
                     calls.push_back(pike::json::Value{std::move(tc)});
                   },
               },
               b);
  }
  if (!text.empty() || calls.empty()) {
    mobj["content"] = text.empty() ? msg.content : text;
  } else {
    mobj["content"] = nullptr;
  }
  if (!reasoning.empty()) mobj["reasoning_content"] = std::move(reasoning);
  if (!calls.empty()) mobj["tool_calls"] = std::move(calls);
  return pike::json::Value{std::move(mobj)};
}

pike::Result<std::string> EncodeOpenAiCompatRequestJson(
    const InferenceRequest& request, std::string_view provider_prefix,
    bool allow_prompt_cache_key) {
  const std::string wire_model =
      provider_prefix.empty()
          ? request.model
          : detail::StripProviderPrefix(request.model, provider_prefix);
  if (wire_model.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "OpenAI Chat Completions protocol adapter requires a "
                      "non-empty model id");
  }
  pike::json::Object root;
  root["model"] = wire_model;
  root["stream"] = true;
  pike::json::Object sopts;
  sopts["include_usage"] = true;
  root["stream_options"] = std::move(sopts);
  if (request.sampling.temperature.has_value()) {
    root["temperature"] = *request.sampling.temperature;
  }
  if (request.sampling.max_tokens.has_value()) {
    root["max_tokens"] = *request.sampling.max_tokens;
  }
  if (request.thinking != ThinkingLevel::kOff) {
    root["reasoning_effort"] = std::string{ThinkingLevelName(request.thinking)};
  }
  if (request.cache.retention != CacheRetention::kNone &&
      allow_prompt_cache_key && !request.cache.routing_key.empty()) {
    root["prompt_cache_key"] = request.cache.routing_key.substr(0, 64);
  }
  pike::json::Array msgs;
  msgs.reserve(request.messages.size() + (request.system.empty() ? 0 : 1));
  if (!request.system.empty()) {
    pike::json::Object sys;
    sys["role"] = "system";
    sys["content"] = request.system;
    msgs.push_back(pike::json::Value{std::move(sys)});
  }
  for (const ModelMessage& m : request.messages) {
    msgs.push_back(BuildCompatMessage(m));
  }
  root["messages"] = std::move(msgs);
  if (!request.tools.empty()) {
    pike::json::Array arr;
    arr.reserve(request.tools.size());
    for (const ToolSchema& t : request.tools) {
      pike::json::Object fn;
      fn["name"] = t.name;
      if (!t.description.empty()) fn["description"] = t.description;
      fn["parameters"] = ParseObjectOrEmpty(t.parameters_json, true);
      pike::json::Object tobj;
      tobj["type"] = "function";
      tobj["function"] = std::move(fn);
      arr.push_back(pike::json::Value{std::move(tobj)});
    }
    root["tools"] = std::move(arr);
  }
  return SerializeRoot(std::move(root), "OpenAI Chat Completions");
}

class OpenAiChatProtocolAdapter final : public InternalProviderAdapter {
 public:
  OpenAiChatProtocolAdapter(pike::HttpClient& http,
                            ProtocolAdapterConfig config)
      : config_(std::move(config)), streams_(http) {}

  pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, StreamEventCallback on_event,
      StreamCompletionCallback on_complete) override {
    if (config_.require_api_key && config_.api_key.empty()) {
      return pike::Fail(
          pike::ErrorCode::kAuthError,
          "Missing API key for provider '" + config_.provider_name + "'");
    }
    PIKE_ASSIGN_OR_RETURN(
        std::string body,
        EncodeOpenAiCompatRequestJson(request, config_.provider_name,
                                      config_.allow_prompt_cache_key));
    const std::string auth =
        config_.api_key.empty() ? "" : ("Bearer " + config_.api_key);
    auto req =
        MakeSseRequest(config_,
                       detail::BuildEndpointUrl(config_.base_url,
                                                "https://openrouter.ai/api/v1",
                                                "/v1", "/chat/completions"),
                       std::move(body), "authorization", auth);

    struct CompatDecoder {
      std::shared_ptr<bool> emitted{std::make_shared<bool>(false)};
      OpenAiStreamDecoder inner;
      CompatDecoder(StreamEventCallback cb, std::optional<ModelPricing> pricing,
                    std::size_t max_buf)
          : inner(
                [cb = std::move(cb), pricing = std::move(pricing),
                 flag = emitted](const StreamEvent& ev) {
                  *flag = true;
                  if (const auto* tok = std::get_if<TokenUsage>(&ev)) {
                    TokenUsage copy = *tok;
                    detail::ApplyPricingFallback(copy, pricing);
                    if (cb) cb(copy);
                    return;
                  }
                  if (cb) cb(ev);
                },
                max_buf) {}
      pike::Status FeedSseEvent(const pike::SseParser::Event& ev) {
        return inner.FeedSseEvent(ev);
      }
      pike::Status Finalize() noexcept { return pike::Ok(); }
      [[nodiscard]] bool emitted_any() const noexcept { return *emitted; }
    };

    auto dec = std::make_shared<CompatDecoder>(
        std::move(on_event), config_.pricing, config_.max_sse_buffer_bytes);
    return LaunchDecoderStream(streams_, std::move(req), config_.provider_name,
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

std::unique_ptr<InternalProviderAdapter> CreateOpenAiChatProtocolAdapter(
    pike::HttpClient& http, ProtocolAdapterConfig config) {
  return std::make_unique<OpenAiChatProtocolAdapter>(http, std::move(config));
}

}  // namespace detail

}  // namespace pike::ai
