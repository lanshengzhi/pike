#include "pike/ai/OpenAiResponsesAdapter.hpp"

#include "AdapterCommon.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::ai {
namespace {

std::string_view ReasoningEffortForLevel(ThinkingLevel level) noexcept {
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

glz::generic BuildInputContentPart(const ContentBlock& block) {
  return std::visit(
      [](const auto& item) -> glz::generic {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, TextBlock>) {
          glz::generic::object_t obj;
          obj["type"] = "input_text";
          obj["text"] = item.text;
          return obj;
        } else if constexpr (std::is_same_v<T, ImageBlock>) {
          const std::string mime =
              item.mime_type.empty() ? "image/png" : item.mime_type;
          glz::generic::object_t obj;
          obj["type"] = "input_image";
          obj["image_url"] = "data:" + mime + ";base64," + item.data;
          return obj;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled content block");
        }
      },
      block);
}

void AppendUserOrSystemItem(const ModelMessage& msg,
                            glz::generic::array_t& items) {
  glz::generic::object_t item;
  item["type"] = "message";
  item["role"] = msg.role == MessageRole::kSystem ? "developer" : "user";
  glz::generic::array_t content;
  if (!msg.content_blocks.empty()) {
    for (const ContentBlock& cb : msg.content_blocks) {
      content.push_back(BuildInputContentPart(cb));
    }
  } else {
    glz::generic::object_t part;
    part["type"] = "input_text";
    part["text"] = msg.content;
    content.push_back(std::move(part));
  }
  item["content"].data = std::move(content);
  items.push_back(std::move(item));
}

void AppendToolOutputItem(const ModelMessage& msg,
                          glz::generic::array_t& items) {
  glz::generic::object_t item;
  item["type"] = "function_call_output";
  item["call_id"] = msg.tool_call_id;
  if (!msg.content_blocks.empty()) {
    glz::generic::array_t out_parts;
    bool has_text = false;
    for (const ContentBlock& cb : msg.content_blocks) {
      if (std::holds_alternative<TextBlock>(cb)) {
        has_text = true;
      }
      out_parts.push_back(BuildInputContentPart(cb));
    }
    if (!has_text && !msg.content.empty()) {
      glz::generic::object_t part;
      part["type"] = "input_text";
      part["text"] = msg.content;
      out_parts.insert(out_parts.begin(), std::move(part));
    }
    item["output"].data = std::move(out_parts);
  } else {
    item["output"] = msg.content;
  }
  items.push_back(std::move(item));
}

void AppendAssistantItems(const ModelMessage& msg,
                          glz::generic::array_t& items) {
  if (msg.blocks.empty()) {
    glz::generic::object_t mitem;
    mitem["type"] = "message";
    mitem["role"] = "assistant";
    glz::generic::array_t parts;
    glz::generic::object_t part;
    part["type"] = "output_text";
    part["text"] = msg.content;
    parts.push_back(std::move(part));
    mitem["content"].data = std::move(parts);
    items.push_back(std::move(mitem));
    return;
  }

  glz::generic::array_t pending_text_parts;
  auto flush_assistant_text = [&]() {
    if (pending_text_parts.empty()) {
      return;
    }
    glz::generic::object_t mitem;
    mitem["type"] = "message";
    mitem["role"] = "assistant";
    mitem["content"].data = std::move(pending_text_parts);
    pending_text_parts.clear();
    items.push_back(std::move(mitem));
  };

  for (const AssistantBlock& block : msg.blocks) {
    std::visit(
        [&](const auto& b) {
          using T = std::decay_t<decltype(b)>;
          if constexpr (std::is_same_v<T, ThinkingBlock>) {
            if (b.signature.empty()) {
              return;
            }
            flush_assistant_text();
            glz::generic::object_t ritem;
            ritem["type"] = "reasoning";
            ritem["encrypted_content"] = b.signature;
            glz::generic::array_t summary_arr;
            if (!b.thinking.empty()) {
              glz::generic::object_t s;
              s["type"] = "summary_text";
              s["text"] = b.thinking;
              summary_arr.push_back(std::move(s));
            }
            ritem["summary"].data = std::move(summary_arr);
            items.push_back(std::move(ritem));
          } else if constexpr (std::is_same_v<T, TextBlock>) {
            if (!b.text.empty()) {
              glz::generic::object_t part;
              part["type"] = "output_text";
              part["text"] = b.text;
              pending_text_parts.push_back(std::move(part));
            }
          } else if constexpr (std::is_same_v<T, ToolUseBlock>) {
            flush_assistant_text();
            glz::generic::object_t fc;
            fc["type"] = "function_call";
            fc["call_id"] = b.id;
            fc["name"] = b.name;
            fc["arguments"] =
                b.input_json.empty() ? std::string{"{}"} : b.input_json;
            items.push_back(std::move(fc));
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled assistant block");
          }
        },
        block);
  }
  flush_assistant_text();
}

void AppendEncodedMessageItems(const ModelMessage& msg,
                               glz::generic::array_t& items) {
  if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
    AppendUserOrSystemItem(msg, items);
    return;
  }
  if (msg.role == MessageRole::kTool) {
    AppendToolOutputItem(msg, items);
    return;
  }
  if (msg.role == MessageRole::kAssistant) {
    AppendAssistantItems(msg, items);
  }
}

class OpenAiResponsesStreamDecoder {
 public:
  OpenAiResponsesStreamDecoder(
      ProviderAdapter::EventCallback on_event,
      std::optional<ModelPricing> pricing,
      std::size_t max_buffer_bytes = SseParser::kDefaultMaxBufferBytes)
      : on_event_(std::move(on_event)),
        pricing_(std::move(pricing)),
        max_buffer_bytes_(max_buffer_bytes) {}

  [[nodiscard]] bool emitted_any() const noexcept { return emitted_any_; }

  pike::Status FeedSseEvent(const SseParser::Event& sse) {
    if (sse.data.empty() || sse.data == "[DONE]") {
      return pike::Ok();
    }
    glz::generic doc{};
    if (const auto ec = glz::read_json(doc, sse.data); ec || !doc.is_object()) {
      pike::Error err =
          pike::MakeError(pike::ErrorCode::kParseError,
                          "Malformed OpenAI Responses SSE JSON payload: " +
                              glz::format_error(ec, sse.data));
      err.partial_output_emitted = emitted_any_;
      return std::unexpected(std::move(err));
    }

    const auto& obj = doc.get_object();
    const std::string type = FindString(obj, "type").value_or(sse.name);

    if (type == "error") {
      return HandleErrorObject(obj);
    }
    if (type == "response.failed") {
      return HandleResponseFailed(obj);
    }
    if (type == "response.output_text.delta") {
      HandleDeltaText(obj, /*is_reasoning=*/false);
      return pike::Ok();
    }
    if (type == "response.reasoning_summary_text.delta" ||
        type == "response.reasoning_text.delta") {
      HandleDeltaText(obj, /*is_reasoning=*/true);
      return pike::Ok();
    }
    if (type == "response.output_item.added") {
      HandleOutputItemAdded(obj);
      return pike::Ok();
    }
    if (type == "response.function_call_arguments.delta") {
      return HandleFunctionArgumentsDelta(obj);
    }
    if (type == "response.output_item.done") {
      return HandleOutputItemDone(obj);
    }
    if (type == "response.completed" || type == "response.incomplete") {
      return HandleResponseCompleted(obj);
    }

    return pike::Ok();
  }

  pike::Status Finalize() {
    if (finished_) {
      return pike::Ok();
    }
    finished_ = true;
    for (auto& [idx, fc] : function_calls_) {
      (void)idx;
      completed_calls_.push_back(ToolCall{
          .id = fc.call_id,
          .name = fc.name,
          .arguments = fc.arguments.empty() ? std::string{"{}"} : fc.arguments,
      });
    }
    function_calls_.clear();
    if (!completed_calls_.empty() && finish_reason_ == FinishReason::kStop) {
      finish_reason_ = FinishReason::kToolCalls;
    }
    for (const ToolCall& tc : completed_calls_) {
      Emit(tc);
    }
    completed_calls_.clear();
    if (saw_usage_) {
      detail::ApplyPricingFallback(usage_, pricing_);
      Emit(usage_);
    }
    Emit(StreamFinished{.reason = finish_reason_});
    return pike::Ok();
  }

 private:
  struct PendingFunctionCall {
    std::string call_id{};
    std::string name{};
    std::string arguments{};
  };

  static std::optional<std::string> FindString(
      const glz::generic::object_t& obj, std::string_view key) {
    if (const auto it = obj.find(key);
        it != obj.end() && it->second.is_string()) {
      return it->second.get<std::string>();
    }
    return std::nullopt;
  }

  static const glz::generic::object_t* FindObject(
      const glz::generic::object_t& obj, std::string_view key) {
    if (const auto it = obj.find(key);
        it != obj.end() && it->second.is_object()) {
      return &it->second.get_object();
    }
    return nullptr;
  }

  static std::size_t ReadOutputIndex(const glz::generic::object_t& obj) {
    if (const auto it = obj.find("output_index");
        it != obj.end() && it->second.is_number()) {
      return static_cast<std::size_t>(it->second.get<double>());
    }
    return 0;
  }

  pike::Status HandleResponseFailed(const glz::generic::object_t& obj) const {
    if (const auto* robj = FindObject(obj, "response")) {
      if (const auto* eobj = FindObject(*robj, "error")) {
        return HandleInnerError(*eobj);
      }
    }
    pike::Error err = pike::MakeError(pike::ErrorCode::kUpstreamServerError,
                                      "OpenAI response failed");
    err.partial_output_emitted = emitted_any_;
    return std::unexpected(std::move(err));
  }

  void HandleDeltaText(const glz::generic::object_t& obj, bool is_reasoning) {
    const auto piece = FindString(obj, "delta");
    if (!piece.has_value() || piece->empty()) {
      return;
    }
    if (is_reasoning) {
      Emit(ReasoningDelta{.text = *piece});
    } else {
      Emit(TextDelta{.text = *piece});
    }
  }

  void HandleOutputItemAdded(const glz::generic::object_t& obj) {
    const std::size_t out_idx = ReadOutputIndex(obj);
    const auto* iobj = FindObject(obj, "item");
    if (iobj == nullptr ||
        FindString(*iobj, "type").value_or("") != "function_call") {
      return;
    }
    PendingFunctionCall& fc = function_calls_[out_idx];
    if (const auto cid = FindString(*iobj, "call_id"); cid.has_value()) {
      fc.call_id = *cid;
    } else if (const auto id = FindString(*iobj, "id"); id.has_value()) {
      fc.call_id = *id;
    }
    if (const auto nm = FindString(*iobj, "name"); nm.has_value()) {
      fc.name = *nm;
    }
    Emit(ToolCallDelta{.index = out_idx,
                       .id = fc.call_id,
                       .name = fc.name,
                       .arguments_fragment = {}});
  }

  pike::Status HandleFunctionArgumentsDelta(const glz::generic::object_t& obj) {
    const std::size_t out_idx = ReadOutputIndex(obj);
    if (const auto piece = FindString(obj, "delta"); piece.has_value()) {
      if (buffered_tool_bytes_ > max_buffer_bytes_ ||
          piece->size() > max_buffer_bytes_ - buffered_tool_bytes_) {
        return pike::Fail(pike::ErrorCode::kProtocolError,
                          "OpenAI Responses function_call arguments exceeded "
                          "maximum buffer size of " +
                              std::to_string(max_buffer_bytes_) + " bytes")
            .WithPartialOutputEmitted(emitted_any_);
      }
      buffered_tool_bytes_ += piece->size();
      PendingFunctionCall& fc = function_calls_[out_idx];
      fc.arguments += *piece;
      Emit(ToolCallDelta{.index = out_idx,
                         .id = fc.call_id,
                         .name = fc.name,
                         .arguments_fragment = *piece});
    }
    return pike::Ok();
  }

  pike::Status HandleOutputItemDone(const glz::generic::object_t& obj) {
    const std::size_t out_idx = ReadOutputIndex(obj);
    const auto* iobj = FindObject(obj, "item");
    if (iobj == nullptr) {
      return pike::Ok();
    }
    const std::string itype = FindString(*iobj, "type").value_or("");
    if (itype == "reasoning") {
      if (const auto sig = FindString(*iobj, "encrypted_content");
          sig.has_value() && !sig->empty()) {
        Emit(ThinkingSignature{.signature = *sig});
      }
      return pike::Ok();
    }
    if (itype == "function_call") {
      PendingFunctionCall& fc = function_calls_[out_idx];
      if (const auto cid = FindString(*iobj, "call_id"); cid.has_value()) {
        fc.call_id = *cid;
      }
      if (const auto nm = FindString(*iobj, "name"); nm.has_value()) {
        fc.name = *nm;
      }
      if (const auto args = FindString(*iobj, "arguments");
          args.has_value() && !args->empty()) {
        const std::size_t prev_len = fc.arguments.size();
        const std::size_t extra =
            args->size() > prev_len ? (args->size() - prev_len) : 0U;
        if (buffered_tool_bytes_ > max_buffer_bytes_ ||
            extra > max_buffer_bytes_ - buffered_tool_bytes_) {
          return pike::Fail(pike::ErrorCode::kProtocolError,
                            "OpenAI Responses function_call arguments exceeded "
                            "maximum buffer size of " +
                                std::to_string(max_buffer_bytes_) + " bytes")
              .WithPartialOutputEmitted(emitted_any_);
        }
        buffered_tool_bytes_ += extra;
        fc.arguments = *args;
      }
      completed_calls_.push_back(ToolCall{
          .id = fc.call_id,
          .name = fc.name,
          .arguments = fc.arguments.empty() ? std::string{"{}"} : fc.arguments,
      });
      function_calls_.erase(out_idx);
    }
    return pike::Ok();
  }

  pike::Status HandleResponseCompleted(const glz::generic::object_t& obj) {
    if (const auto* robj = FindObject(obj, "response")) {
      if (const auto* uobj = FindObject(*robj, "usage")) {
        ParseUsage(*uobj);
      }
      if (const auto* inc_obj = FindObject(*robj, "incomplete_details")) {
        const std::string reason_str =
            FindString(*inc_obj, "reason").value_or("");
        if (reason_str == "max_output_tokens") {
          finish_reason_ = FinishReason::kLength;
        } else if (reason_str == "content_filter") {
          finish_reason_ = FinishReason::kContentFilter;
        }
      }
    }
    return Finalize();
  }

  pike::Status HandleInnerError(const glz::generic::object_t& eobj) const {
    std::string code;
    std::string msg = "OpenAI Responses stream error";
    if (const auto it = eobj.find("code");
        it != eobj.end() && it->second.is_string()) {
      code = it->second.get<std::string>();
    } else if (const auto tit = eobj.find("type");
               tit != eobj.end() && tit->second.is_string()) {
      code = tit->second.get<std::string>();
    }
    if (const auto it = eobj.find("message");
        it != eobj.end() && it->second.is_string()) {
      msg = it->second.get<std::string>();
    }
    pike::Error err = detail::ClassifyStreamErrorFields(code, msg, "OpenAI");
    err.partial_output_emitted = emitted_any_;
    return std::unexpected(std::move(err));
  }

  pike::Status HandleErrorObject(const glz::generic::object_t& obj) const {
    if (const auto eit = obj.find("error");
        eit != obj.end() && eit->second.is_object()) {
      return HandleInnerError(eit->second.get_object());
    }
    return HandleInnerError(obj);
  }

  void ParseUsage(const glz::generic::object_t& uobj) {
    saw_usage_ = true;
    std::int64_t total_input = 0;
    std::int64_t cached = 0;
    if (const auto it = uobj.find("input_tokens");
        it != uobj.end() && it->second.is_number()) {
      total_input = static_cast<std::int64_t>(it->second.get<double>());
    }
    if (const auto it = uobj.find("output_tokens");
        it != uobj.end() && it->second.is_number()) {
      usage_.output = static_cast<std::int64_t>(it->second.get<double>());
    }
    if (const auto dit = uobj.find("input_tokens_details");
        dit != uobj.end() && dit->second.is_object()) {
      const auto& dobj = dit->second.get_object();
      if (const auto cit = dobj.find("cached_tokens");
          cit != dobj.end() && cit->second.is_number()) {
        cached = static_cast<std::int64_t>(cit->second.get<double>());
      }
    }
    if (const auto dit = uobj.find("output_tokens_details");
        dit != uobj.end() && dit->second.is_object()) {
      const auto& dobj = dit->second.get_object();
      if (const auto rit = dobj.find("reasoning_tokens");
          rit != dobj.end() && rit->second.is_number()) {
        usage_.reasoning = static_cast<std::int64_t>(rit->second.get<double>());
      }
    }
    usage_.cache_read = cached;
    usage_.input = std::max<std::int64_t>(0, total_input - cached);
  }

  void Emit(const StreamEvent& ev) {
    emitted_any_ = true;
    if (on_event_) {
      on_event_(ev);
    }
  }

  ProviderAdapter::EventCallback on_event_;
  std::optional<ModelPricing> pricing_;
  std::size_t max_buffer_bytes_{SseParser::kDefaultMaxBufferBytes};
  std::size_t buffered_tool_bytes_{0};
  std::map<std::size_t, PendingFunctionCall> function_calls_{};
  std::vector<ToolCall> completed_calls_{};
  TokenUsage usage_{};
  bool saw_usage_{false};
  FinishReason finish_reason_{FinishReason::kStop};
  bool emitted_any_{false};
  bool finished_{false};
};

}  // namespace

struct OpenAiResponsesAdapter::Impl {
  Impl(pike::HttpClient& http_ref, Config cfg)
      : config(std::move(cfg)), streams(http_ref) {}

  Config config;
  detail::ActiveHttpStreams streams;
};

OpenAiResponsesAdapter::OpenAiResponsesAdapter(pike::HttpClient& http,
                                               Config config)
    : impl_(std::make_unique<Impl>(http, std::move(config))) {}

OpenAiResponsesAdapter::~OpenAiResponsesAdapter() = default;
OpenAiResponsesAdapter::OpenAiResponsesAdapter(
    OpenAiResponsesAdapter&&) noexcept = default;
OpenAiResponsesAdapter& OpenAiResponsesAdapter::operator=(
    OpenAiResponsesAdapter&&) noexcept = default;

pike::Result<std::string> OpenAiResponsesAdapter::EncodeRequestJson(
    const InferenceRequest& request) {
  const std::string bare_model =
      detail::StripProviderPrefix(request.model, "openai");
  if (bare_model.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "OpenAiResponsesAdapter requires a non-empty model id");
  }

  glz::generic::object_t root;
  root["model"] = bare_model;
  root["store"] = false;
  root["stream"] = true;

  glz::generic::array_t include_arr;
  include_arr.push_back("reasoning.encrypted_content");
  root["include"].data = std::move(include_arr);

  if (!request.system.empty()) {
    root["instructions"] = request.system;
  }

  if (request.cache.retention != CacheRetention::kNone &&
      !request.session_id.empty()) {
    root["prompt_cache_key"] = request.session_id.substr(0, 64);
    if (request.cache.retention == CacheRetention::kLong) {
      root["prompt_cache_retention"] = "24h";
    }
  }

  if (request.sampling.max_tokens.has_value()) {
    root["max_output_tokens"] = *request.sampling.max_tokens;
  }

  const std::string_view effort = ReasoningEffortForLevel(request.thinking);
  if (!effort.empty()) {
    glz::generic::object_t reasoning;
    reasoning["effort"] = std::string{effort};
    reasoning["summary"] = "auto";
    root["reasoning"].data = std::move(reasoning);
  } else if (request.sampling.temperature.has_value()) {
    root["temperature"] = *request.sampling.temperature;
  }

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
      glz::generic::object_t tobj;
      tobj["type"] = "function";
      tobj["name"] = t.name;
      if (!t.description.empty()) {
        tobj["description"] = t.description;
      }
      tobj["parameters"] = std::move(params);
      tools_arr.push_back(std::move(tobj));
    }
    root["tools"].data = std::move(tools_arr);
  }

  glz::generic::array_t input_items;
  for (const ModelMessage& msg : request.messages) {
    AppendEncodedMessageItems(msg, input_items);
  }
  root["input"].data = std::move(input_items);

  std::string json_body;
  glz::generic root_val = std::move(root);
  if (const auto ec = glz::write_json(root_val, json_body)) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "Failed to serialize OpenAI Responses request JSON: " +
                          glz::format_error(ec, json_body));
  }
  return json_body;
}

pike::Result<pike::OpId> OpenAiResponsesAdapter::StartStream(
    const InferenceRequest& request, EventCallback on_event,
    CompletionCallback on_complete) {
  if (impl_->config.api_key.empty()) {
    return pike::Fail(pike::ErrorCode::kAuthError,
                      "Missing OpenAI API key: set OPENAI_API_KEY or configure "
                      "providers.openai.api_key_env in config.json");
  }
  PIKE_ASSIGN_OR_RETURN(std::string body, EncodeRequestJson(request));

  pike::HttpRequest http_req;
  http_req.method = "POST";
  http_req.url = detail::BuildEndpointUrl(
      impl_->config.base_url, "https://api.openai.com", "/v1", "/responses");
  http_req.connect_timeout = impl_->config.connect_timeout;
  http_req.total_timeout = impl_->config.total_timeout;
  http_req.idle_timeout = impl_->config.idle_timeout;
  http_req.headers.push_back(
      {"authorization", "Bearer " + impl_->config.api_key});
  http_req.headers.push_back({"content-type", "application/json"});
  http_req.headers.push_back({"accept", "text/event-stream"});
  for (const auto& [k, v] : impl_->config.extra_headers) {
    http_req.headers.push_back({k, v});
  }
  http_req.body = std::move(body);

  std::optional<ModelPricing> pricing = impl_->config.pricing;
  if (!pricing.has_value()) {
    pricing = detail::LookupBuiltinPricing("openai", request.model);
  }
  const std::size_t max_sse_buf = impl_->config.max_sse_buffer_bytes;
  auto decoder = std::make_shared<OpenAiResponsesStreamDecoder>(
      on_event, std::move(pricing), max_sse_buf);

  return impl_->streams.StartSseStream(
      std::move(http_req), "OpenAI", on_event,
      [decoder](const SseParser::Event& ev) {
        return decoder->FeedSseEvent(ev);
      },
      [decoder]() { return decoder->Finalize(); },
      [decoder, cb = std::move(on_complete)](pike::Status st) mutable {
        if (!st.has_value() && decoder->emitted_any()) {
          st.error().partial_output_emitted = true;
        }
        if (cb) {
          cb(std::move(st));
        }
      },
      max_sse_buf);
}

bool OpenAiResponsesAdapter::Cancel(pike::OpId op) {
  return impl_->streams.Cancel(op);
}

bool OpenAiResponsesAdapter::CancelActive() {
  return impl_->streams.CancelAll();
}

}  // namespace pike::ai
