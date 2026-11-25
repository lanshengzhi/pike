#include "pike/ai/OpenAiCompatAdapter.hpp"

#include "AdapterCommon.hpp"
#include "pike/ai/OpenAiStreamDecoder.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::ai {
namespace {

std::string_view CompatReasoningEffort(ThinkingLevel level) noexcept {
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

glz::generic BuildCompatContentPart(const ContentBlock& block) {
  return std::visit(
      [](const auto& item) -> glz::generic {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, TextBlock>) {
          glz::generic::object_t obj;
          obj["type"] = "text";
          obj["text"] = item.text;
          return obj;
        } else if constexpr (std::is_same_v<T, ImageBlock>) {
          const std::string mime =
              item.mime_type.empty() ? "image/png" : item.mime_type;
          glz::generic::object_t img_url;
          img_url["url"] = "data:" + mime + ";base64," + item.data;
          glz::generic::object_t obj;
          obj["type"] = "image_url";
          obj["image_url"].data = std::move(img_url);
          return obj;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled content block");
        }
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
    if (!msg.content_blocks.empty()) {
      glz::generic::array_t parts;
      bool has_text = false;
      for (const ContentBlock& cb : msg.content_blocks) {
        if (std::holds_alternative<TextBlock>(cb)) {
          has_text = true;
        }
        parts.push_back(BuildCompatContentPart(cb));
      }
      if (!has_text && !msg.content.empty()) {
        glz::generic::object_t tp;
        tp["type"] = "text";
        tp["text"] = msg.content;
        parts.insert(parts.begin(), std::move(tp));
      }
      mobj["content"].data = std::move(parts);
    } else {
      mobj["content"] = msg.content;
    }
    return mobj;
  }

  mobj["role"] = "assistant";
  if (!msg.blocks.empty()) {
    std::string combined_text;
    std::string combined_reasoning;
    glz::generic::array_t tool_calls;
    for (const AssistantBlock& b : msg.blocks) {
      std::visit(
          [&](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, TextBlock>) {
              combined_text += item.text;
            } else if constexpr (std::is_same_v<T, ThinkingBlock>) {
              combined_reasoning += item.thinking;
            } else if constexpr (std::is_same_v<T, ToolUseBlock>) {
              glz::generic::object_t fn;
              fn["name"] = item.name;
              fn["arguments"] =
                  item.input_json.empty() ? std::string{"{}"} : item.input_json;
              glz::generic::object_t tc;
              tc["id"] = item.id;
              tc["type"] = "function";
              tc["function"].data = std::move(fn);
              tool_calls.push_back(std::move(tc));
            } else {
              static_assert(kAlwaysFalse<T>, "unhandled assistant block");
            }
          },
          b);
    }
    if (!combined_text.empty() || tool_calls.empty()) {
      mobj["content"] = combined_text.empty() ? msg.content : combined_text;
    } else {
      mobj["content"] = nullptr;
    }
    if (!combined_reasoning.empty()) {
      mobj["reasoning_content"].data = std::move(combined_reasoning);
    }
    if (!tool_calls.empty()) {
      mobj["tool_calls"].data = std::move(tool_calls);
    }
  } else {
    mobj["content"] = msg.content;
  }
  return mobj;
}

}  // namespace

struct OpenAiCompatAdapter::Impl {
  Impl(pike::HttpClient& http_ref, Config cfg)
      : config(std::move(cfg)), streams(http_ref) {}

  Config config;
  detail::ActiveHttpStreams streams;
};

OpenAiCompatAdapter::OpenAiCompatAdapter(pike::HttpClient& http, Config config)
    : impl_(std::make_unique<Impl>(http, std::move(config))) {}

OpenAiCompatAdapter::~OpenAiCompatAdapter() = default;
OpenAiCompatAdapter::OpenAiCompatAdapter(OpenAiCompatAdapter&&) noexcept =
    default;
OpenAiCompatAdapter& OpenAiCompatAdapter::operator=(
    OpenAiCompatAdapter&&) noexcept = default;

pike::Result<std::string> OpenAiCompatAdapter::EncodeRequestJson(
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

  glz::generic::object_t stream_opts;
  stream_opts["include_usage"] = true;
  root["stream_options"].data = std::move(stream_opts);

  if (request.sampling.temperature.has_value()) {
    root["temperature"] = *request.sampling.temperature;
  }
  if (request.sampling.max_tokens.has_value()) {
    root["max_tokens"] = *request.sampling.max_tokens;
  }
  const std::string_view effort = CompatReasoningEffort(request.thinking);
  if (!effort.empty()) {
    root["reasoning_effort"] = std::string{effort};
  }
  if (request.cache.retention != CacheRetention::kNone &&
      !request.session_id.empty()) {
    root["prompt_cache_key"] = request.session_id.substr(0, 64);
  }

  glz::generic::array_t messages_arr;
  messages_arr.reserve(request.messages.size() +
                       (request.system.empty() ? 0 : 1));
  if (!request.system.empty()) {
    glz::generic::object_t sys_msg;
    sys_msg["role"] = "system";
    sys_msg["content"] = request.system;
    messages_arr.push_back(std::move(sys_msg));
  }
  for (const ModelMessage& msg : request.messages) {
    messages_arr.push_back(BuildCompatMessage(msg));
  }
  root["messages"].data = std::move(messages_arr);

  if (!request.tools.empty()) {
    glz::generic::array_t tools_arr;
    tools_arr.reserve(request.tools.size());
    for (const ToolSchema& t : request.tools) {
      glz::generic params = glz::generic::object_t{};
      if (!t.parameters_json.empty()) {
        if (glz::read_json(params, t.parameters_json) || !params.is_object()) {
          params = glz::generic::object_t{};
          params.get_object()["type"] = "object";
        }
      } else {
        params.get_object()["type"] = "object";
      }
      glz::generic::object_t fn;
      fn["name"] = t.name;
      if (!t.description.empty()) {
        fn["description"] = t.description;
      }
      fn["parameters"] = std::move(params);
      glz::generic::object_t tobj;
      tobj["type"] = "function";
      tobj["function"].data = std::move(fn);
      tools_arr.push_back(std::move(tobj));
    }
    root["tools"].data = std::move(tools_arr);
  }

  std::string json_body;
  glz::generic root_val = std::move(root);
  if (const auto ec = glz::write_json(root_val, json_body)) {
    return pike::Fail(
        pike::ErrorCode::kInternal,
        "Failed to serialize OpenAI Chat Completions request JSON: " +
            glz::format_error(ec, json_body));
  }
  return json_body;
}

pike::Result<pike::OpId> OpenAiCompatAdapter::StartStream(
    const InferenceRequest& request, EventCallback on_event,
    CompletionCallback on_complete) {
  if (impl_->config.require_api_key && impl_->config.api_key.empty()) {
    return pike::Fail(
        pike::ErrorCode::kAuthError,
        "Missing API key for provider '" + impl_->config.provider_name + "'");
  }
  PIKE_ASSIGN_OR_RETURN(
      std::string body,
      EncodeRequestJson(request, impl_->config.provider_name));

  pike::HttpRequest http_req;
  http_req.method = "POST";
  http_req.url = detail::BuildEndpointUrl(impl_->config.base_url,
                                          "https://openrouter.ai/api/v1", "/v1",
                                          "/chat/completions");
  http_req.connect_timeout = impl_->config.connect_timeout;
  http_req.total_timeout = impl_->config.total_timeout;
  http_req.idle_timeout = impl_->config.idle_timeout;
  if (!impl_->config.api_key.empty()) {
    http_req.headers.push_back(
        {"authorization", "Bearer " + impl_->config.api_key});
  }
  http_req.headers.push_back({"content-type", "application/json"});
  http_req.headers.push_back({"accept", "text/event-stream"});
  for (const auto& [k, v] : impl_->config.extra_headers) {
    http_req.headers.push_back({k, v});
  }
  http_req.body = std::move(body);

  std::optional<ModelPricing> pricing = impl_->config.pricing;
  if (!pricing.has_value()) {
    pricing = detail::LookupBuiltinPricing(impl_->config.provider_name,
                                           request.model);
  }

  const std::size_t max_sse_buf = impl_->config.max_sse_buffer_bytes;
  struct DecoderState {
    OpenAiStreamDecoder decoder;
    bool emitted_any{false};
    DecoderState(OpenAiStreamDecoder::EventCallback cb,
                 std::size_t max_buf_bytes)
        : decoder(std::move(cb), max_buf_bytes) {}
  };

  auto emitted_flag = std::make_shared<bool>(false);
  auto state = std::make_shared<DecoderState>(
      [on_event, pricing, emitted_flag](const StreamEvent& ev) {
        *emitted_flag = true;
        if (const auto* tok = std::get_if<TokenUsage>(&ev)) {
          TokenUsage copy = *tok;
          detail::ApplyPricingFallback(copy, pricing);
          if (on_event) {
            on_event(copy);
          }
          return;
        }
        if (on_event) {
          on_event(ev);
        }
      },
      max_sse_buf);

  return impl_->streams.StartSseStream(
      std::move(http_req), impl_->config.provider_name, on_event,
      [state, emitted_flag](const SseParser::Event& ev) {
        pike::Status st = state->decoder.FeedSseEvent(ev);
        state->emitted_any = *emitted_flag;
        return st;
      },
      []() noexcept -> pike::Status { return pike::Ok(); },
      [state, emitted_flag,
       cb = std::move(on_complete)](pike::Status st) mutable {
        if (!st.has_value() && (state->emitted_any || *emitted_flag)) {
          st.error().partial_output_emitted = true;
        }
        if (cb) {
          cb(std::move(st));
        }
      },
      max_sse_buf);
}

bool OpenAiCompatAdapter::Cancel(pike::OpId op) {
  return impl_->streams.Cancel(op);
}

bool OpenAiCompatAdapter::CancelActive() { return impl_->streams.CancelAll(); }

}  // namespace pike::ai
