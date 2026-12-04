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
#include <vector>

namespace pike::ai {
namespace {

using detail::FinishRequestJson;
using detail::ProtocolAdapterConfig;
using detail::StreamEventCallback;
using detail::StreamingProtocolAdapter;
using detail::WriteObjectFieldOrEmpty;
using detail::WriteToolContentField;

void WriteCompatTextPart(pike::json::Writer& w, std::string_view text) {
  w.BeginObject();
  w.Field("type", "text");
  w.Field("text", text);
  w.EndObject();
}

void WriteCompatContentPart(pike::json::Writer& w, const ContentBlock& block) {
  std::visit(
      pike::Overloaded{
          [&](const TextBlock& t) { WriteCompatTextPart(w, t.text); },
          [&](const ImageBlock& img) {
            const std::string_view mime = img.mime_type.empty()
                                              ? std::string_view{"image/png"}
                                              : std::string_view{img.mime_type};
            w.BeginObject();
            w.Field("type", "image_url");
            w.BeginObject("image_url");
            w.Field("url", "data:" + std::string{mime} + ";base64," + img.data);
            w.EndObject();
            w.EndObject();
          },
      },
      block);
}

void WriteCompatMessage(pike::json::Writer& w, const ModelMessage& msg) {
  w.BeginObject();
  if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
    w.Field("role", msg.role == MessageRole::kSystem ? "system" : "user");
    if (!msg.content_blocks.empty()) {
      w.BeginArray("content");
      for (const ContentBlock& cb : msg.content_blocks) {
        WriteCompatContentPart(w, cb);
      }
      w.EndArray();
    } else {
      w.Field("content", msg.content);
    }
    w.EndObject();
    return;
  }
  if (msg.role == MessageRole::kTool) {
    w.Field("role", "tool");
    w.Field("tool_call_id", msg.tool_call_id);
    WriteToolContentField(w, "content", msg, WriteCompatContentPart,
                          WriteCompatTextPart);
    w.EndObject();
    return;
  }

  w.Field("role", "assistant");
  if (msg.blocks.empty()) {
    w.Field("content", msg.content);
    w.EndObject();
    return;
  }

  std::string text;
  std::string reasoning;
  std::vector<const ToolUseBlock*> calls;
  for (const AssistantBlock& b : msg.blocks) {
    std::visit(pike::Overloaded{
                   [&](const TextBlock& t) { text += t.text; },
                   [&](const ThinkingBlock& th) { reasoning += th.thinking; },
                   [&](const ToolUseBlock& tu) { calls.push_back(&tu); },
               },
               b);
  }
  if (!text.empty() || calls.empty()) {
    w.Field("content", text.empty() ? msg.content : text);
  } else {
    w.NullField("content");
  }
  if (!reasoning.empty()) w.Field("reasoning_content", reasoning);
  if (!calls.empty()) {
    w.BeginArray("tool_calls");
    for (const ToolUseBlock* tu : calls) {
      w.BeginObject();
      w.Field("id", tu->id);
      w.Field("type", "function");
      w.BeginObject("function");
      w.Field("name", tu->name);
      w.Field("arguments", tu->input_json.empty()
                               ? std::string_view{"{}"}
                               : std::string_view{tu->input_json});
      w.EndObject();
      w.EndObject();
    }
    w.EndArray();
  }
  w.EndObject();
}

struct CompatStreamDecoder {
  std::shared_ptr<bool> emitted{std::make_shared<bool>(false)};
  OpenAiStreamDecoder inner;

  CompatStreamDecoder(StreamEventCallback cb,
                      std::optional<ModelPricing> pricing, std::size_t max_buf)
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

struct OpenAiChatProtocolTraits {
  static constexpr ProviderProtocol kProtocol =
      ProviderProtocol::kOpenAiChatCompletions;
  using Decoder = CompatStreamDecoder;

  static pike::Result<std::string> EncodeRequest(
      const InferenceRequest& request, const ProtocolAdapterConfig& config) {
    const std::string wire_model =
        config.provider_name.empty()
            ? request.model
            : detail::StripProviderPrefix(request.model, config.provider_name);
    if (wire_model.empty()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "OpenAI Chat Completions protocol adapter requires a "
                        "non-empty model id");
    }

    pike::json::Writer w;
    w.BeginObject();
    w.Field("model", wire_model);
    w.Field("stream", true);
    w.BeginObject("stream_options");
    w.Field("include_usage", true);
    w.EndObject();
    if (request.sampling.temperature.has_value()) {
      w.Field("temperature", *request.sampling.temperature);
    }
    if (request.sampling.max_tokens.has_value()) {
      w.Field("max_tokens", *request.sampling.max_tokens);
    }
    if (request.thinking != ThinkingLevel::kOff) {
      w.Field("reasoning_effort", ThinkingLevelName(request.thinking));
    }
    if (request.cache.retention != CacheRetention::kNone &&
        config.allow_prompt_cache_key && !request.cache.routing_key.empty()) {
      w.Field("prompt_cache_key",
              std::string_view{request.cache.routing_key}.substr(0, 64));
    }
    w.BeginArray("messages");
    if (!request.system.empty()) {
      w.BeginObject();
      w.Field("role", "system");
      w.Field("content", request.system);
      w.EndObject();
    }
    for (const ModelMessage& m : request.messages) {
      WriteCompatMessage(w, m);
    }
    w.EndArray();
    if (!request.tools.empty()) {
      w.BeginArray("tools");
      for (const ToolSchema& t : request.tools) {
        w.BeginObject();
        w.Field("type", "function");
        w.BeginObject("function");
        w.Field("name", t.name);
        if (!t.description.empty()) w.Field("description", t.description);
        WriteObjectFieldOrEmpty(w, "parameters", t.parameters_json, true);
        w.EndObject();
        w.EndObject();
      }
      w.EndArray();
    }
    w.EndObject();
    return FinishRequestJson(w, "OpenAI Chat Completions");
  }
};

}  // namespace

namespace detail {

std::unique_ptr<InternalProviderAdapter> CreateOpenAiChatProtocolAdapter(
    pike::HttpClient& http, ProtocolAdapterConfig config) {
  return std::make_unique<StreamingProtocolAdapter<OpenAiChatProtocolTraits>>(
      http, std::move(config));
}

}  // namespace detail

}  // namespace pike::ai
