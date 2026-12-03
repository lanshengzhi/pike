#include "InternalProviderAdapter.hpp"
#include "OpenAiStreamDecoder.hpp"
#include "ProtocolCommon.hpp"
#include "pike/ai/OpenAiCompatAdapter.hpp"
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

glz::generic MakeCompatTextPart(std::string_view text) {
  glz::generic::object_t obj;
  obj["type"] = "text";
  obj["text"] = std::string{text};
  return obj;
}

glz::generic BuildCompatContentPart(const ContentBlock& block) {
  return std::visit(
      pike::Overloaded{
          [](const TextBlock& t) { return MakeCompatTextPart(t.text); },
          [](const ImageBlock& img) -> glz::generic {
            const std::string mime =
                img.mime_type.empty() ? "image/png" : img.mime_type;
            glz::generic::object_t url;
            url["url"] = "data:" + mime + ";base64," + img.data;
            glz::generic::object_t obj;
            obj["type"] = "image_url";
            obj["image_url"].data = std::move(url);
            return obj;
          },
      },
      block);
}

glz::generic BuildCompatMessage(const ModelMessage& msg) {
  glz::generic::object_t mobj;
  if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
    mobj["role"] = msg.role == MessageRole::kSystem ? "system" : "user";
    if (!msg.content_blocks.empty()) {
      glz::generic::array_t parts;
      for (const ContentBlock& cb : msg.content_blocks) {
        parts.push_back(BuildCompatContentPart(cb));
      }
      mobj["content"].data = std::move(parts);
    } else {
      mobj["content"] = msg.content;
    }
    return mobj;
  }
  if (msg.role == MessageRole::kTool) {
    mobj["role"] = "tool";
    mobj["tool_call_id"] = msg.tool_call_id;
    mobj["content"] = detail::EncodeToolContent(msg, BuildCompatContentPart,
                                                MakeCompatTextPart);
    return mobj;
  }
  mobj["role"] = "assistant";
  if (msg.blocks.empty()) {
    mobj["content"] = msg.content;
    return mobj;
  }
  std::string text, reasoning;
  glz::generic::array_t calls;
  for (const AssistantBlock& b : msg.blocks) {
    std::visit(pike::Overloaded{
                   [&](const TextBlock& t) { text += t.text; },
                   [&](const ThinkingBlock& th) { reasoning += th.thinking; },
                   [&](const ToolUseBlock& tu) {
                     glz::generic::object_t fn;
                     fn["name"] = tu.name;
                     fn["arguments"] =
                         tu.input_json.empty() ? "{}" : tu.input_json;
                     glz::generic::object_t tc;
                     tc["id"] = tu.id;
                     tc["type"] = "function";
                     tc["function"].data = std::move(fn);
                     calls.push_back(std::move(tc));
                   },
               },
               b);
  }
  if (!text.empty() || calls.empty()) {
    mobj["content"] = text.empty() ? msg.content : text;
  } else {
    mobj["content"] = nullptr;
  }
  if (!reasoning.empty()) mobj["reasoning_content"].data = std::move(reasoning);
  if (!calls.empty()) mobj["tool_calls"].data = std::move(calls);
  return mobj;
}

pike::Result<std::string> EncodeOpenAiCompatRequestJson(
    const InferenceRequest& request, std::string_view provider_prefix) {
  const std::string wire_model =
      provider_prefix.empty()
          ? request.model
          : detail::StripProviderPrefix(request.model, provider_prefix);
  if (wire_model.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "OpenAiCompatAdapter requires a non-empty model id");
  }
  glz::generic::object_t root;
  root["model"] = wire_model;
  root["stream"] = true;
  glz::generic::object_t sopts;
  sopts["include_usage"] = true;
  root["stream_options"].data = std::move(sopts);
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
      !request.session_id.empty()) {
    root["prompt_cache_key"] = request.session_id.substr(0, 64);
  }
  glz::generic::array_t msgs;
  msgs.reserve(request.messages.size() + (request.system.empty() ? 0 : 1));
  if (!request.system.empty()) {
    glz::generic::object_t sys;
    sys["role"] = "system";
    sys["content"] = request.system;
    msgs.push_back(std::move(sys));
  }
  for (const ModelMessage& m : request.messages) {
    msgs.push_back(BuildCompatMessage(m));
  }
  root["messages"].data = std::move(msgs);
  if (!request.tools.empty()) {
    glz::generic::array_t arr;
    arr.reserve(request.tools.size());
    for (const ToolSchema& t : request.tools) {
      glz::generic::object_t fn;
      fn["name"] = t.name;
      if (!t.description.empty()) fn["description"] = t.description;
      fn["parameters"] = ParseObjectOrEmpty(t.parameters_json, true);
      glz::generic::object_t tobj;
      tobj["type"] = "function";
      tobj["function"].data = std::move(fn);
      arr.push_back(std::move(tobj));
    }
    root["tools"].data = std::move(arr);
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
        EncodeOpenAiCompatRequestJson(request, config_.provider_name));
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

    auto dec = std::make_shared<CompatDecoder>(on_event, config_.pricing,
                                               config_.max_sse_buffer_bytes);
    return LaunchDecoderStream(streams_, std::move(req), config_.provider_name,
                               config_.max_sse_buffer_bytes, std::move(dec),
                               std::move(on_event), std::move(on_complete));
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

struct OpenAiCompatAdapter::Impl {
  std::unique_ptr<detail::InternalProviderAdapter> inner;
};

OpenAiCompatAdapter::OpenAiCompatAdapter(pike::HttpClient& http, Config config)
    : impl_(std::make_unique<Impl>(Impl{
          .inner = detail::CreateOpenAiChatProtocolAdapter(
              http,
              detail::ProtocolAdapterConfig{
                  .provider_name = std::move(config.provider_name),
                  .base_url = std::move(config.base_url),
                  .api_key = std::move(config.api_key),
                  .require_api_key = config.require_api_key,
                  .extra_headers = std::move(config.extra_headers),
                  .pricing = std::move(config.pricing),
                  .connect_timeout = config.connect_timeout,
                  .total_timeout = config.total_timeout,
                  .idle_timeout = config.idle_timeout,
                  .max_sse_buffer_bytes = config.max_sse_buffer_bytes,
              }),
      })) {}

OpenAiCompatAdapter::~OpenAiCompatAdapter() = default;
OpenAiCompatAdapter::OpenAiCompatAdapter(OpenAiCompatAdapter&&) noexcept =
    default;
OpenAiCompatAdapter& OpenAiCompatAdapter::operator=(
    OpenAiCompatAdapter&&) noexcept = default;

pike::Result<pike::OpId> OpenAiCompatAdapter::StartStream(
    const InferenceRequest& request, EventCallback on_event,
    CompletionCallback on_complete) {
  return impl_->inner->StartStream(request, std::move(on_event),
                                   std::move(on_complete));
}

bool OpenAiCompatAdapter::Cancel(pike::OpId op) {
  return impl_->inner->Cancel(op);
}

}  // namespace pike::ai
