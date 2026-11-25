#include "pike/ai/AnthropicAdapter.hpp"

#include "AdapterCommon.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::ai {
namespace {

constexpr std::string_view kRedactedThinkingPrefix = "redacted_thinking:";

std::int32_t ThinkingBudgetForLevel(ThinkingLevel level) noexcept {
  switch (level) {
    case ThinkingLevel::kOff:
      return 0;
    case ThinkingLevel::kMinimal:
      return 1024;
    case ThinkingLevel::kLow:
      return 2048;
    case ThinkingLevel::kMedium:
      return 8192;
    case ThinkingLevel::kHigh:
      return 16384;
    case ThinkingLevel::kXHigh:
      return 24576;
    case ThinkingLevel::kMax:
      return 32000;
  }
  return 0;
}

glz::generic MakeCacheControl(CacheRetention retention) {
  glz::generic::object_t cc;
  cc["type"] = "ephemeral";
  if (retention == CacheRetention::kLong) {
    cc["ttl"] = "1h";
  }
  return cc;
}

void InjectCacheControlOnLastBlock(glz::generic& content,
                                   CacheRetention retention) {
  if (retention == CacheRetention::kNone) {
    return;
  }
  if (content.is_string()) {
    const std::string text = content.get<std::string>();
    if (text.empty()) {
      return;
    }
    glz::generic::object_t block;
    block["type"] = "text";
    block["text"] = text;
    block["cache_control"] = MakeCacheControl(retention);
    glz::generic::array_t arr;
    arr.push_back(std::move(block));
    content.data = std::move(arr);
    return;
  }
  if (content.is_array() && !content.get_array().empty()) {
    auto& arr = content.get_array();
    // Anthropic disallows cache_control directly on thinking blocks; attach to
    // the last eligible block (or last block if none).
    for (auto it = arr.rbegin(); it != arr.rend(); ++it) {
      if (!it->is_object()) {
        continue;
      }
      auto& obj = it->get_object();
      if (const auto tit = obj.find("type");
          tit != obj.end() && tit->second.is_string()) {
        const std::string& t = tit->second.get<std::string>();
        if (t == "thinking" || t == "redacted_thinking") {
          continue;
        }
      }
      obj["cache_control"] = MakeCacheControl(retention);
      return;
    }
  }
}

glz::generic BuildContentBlockObject(const ContentBlock& block) {
  return std::visit(
      [](const auto& item) -> glz::generic {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, TextBlock>) {
          glz::generic::object_t obj;
          obj["type"] = "text";
          obj["text"] = item.text;
          return obj;
        } else if constexpr (std::is_same_v<T, ImageBlock>) {
          glz::generic::object_t source;
          source["type"] = "base64";
          source["media_type"] =
              item.mime_type.empty() ? "image/png" : item.mime_type;
          source["data"] = item.data;
          glz::generic::object_t obj;
          obj["type"] = "image";
          obj["source"].data = std::move(source);
          return obj;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled content block");
        }
      },
      block);
}

glz::generic BuildToolResultObject(const ModelMessage& msg) {
  glz::generic::object_t tr;
  tr["type"] = "tool_result";
  tr["tool_use_id"] = msg.tool_call_id;
  if (!msg.content_blocks.empty()) {
    glz::generic::array_t blocks;
    bool has_text = false;
    for (const ContentBlock& cb : msg.content_blocks) {
      if (std::holds_alternative<TextBlock>(cb)) {
        has_text = true;
      }
      blocks.push_back(BuildContentBlockObject(cb));
    }
    if (!has_text && !msg.content.empty()) {
      glz::generic::object_t text_obj;
      text_obj["type"] = "text";
      text_obj["text"] = msg.content;
      blocks.insert(blocks.begin(), std::move(text_obj));
    }
    tr["content"].data = std::move(blocks);
  } else {
    tr["content"] = msg.content;
  }
  return tr;
}

glz::generic::array_t BuildAssistantBlocksArray(const ModelMessage& msg) {
  glz::generic::array_t arr;
  if (!msg.blocks.empty()) {
    for (const AssistantBlock& block : msg.blocks) {
      std::visit(
          [&arr](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, TextBlock>) {
              if (item.text.empty()) {
                return;
              }
              glz::generic::object_t obj;
              obj["type"] = "text";
              obj["text"] = item.text;
              arr.push_back(std::move(obj));
            } else if constexpr (std::is_same_v<T, ThinkingBlock>) {
              if (item.signature.starts_with(kRedactedThinkingPrefix)) {
                glz::generic::object_t obj;
                obj["type"] = "redacted_thinking";
                obj["data"] =
                    item.signature.substr(kRedactedThinkingPrefix.size());
                arr.push_back(std::move(obj));
                return;
              }
              if (item.signature.empty()) {
                return;
              }
              glz::generic::object_t obj;
              obj["type"] = "thinking";
              obj["thinking"] = item.thinking;
              obj["signature"] = item.signature;
              arr.push_back(std::move(obj));
            } else if constexpr (std::is_same_v<T, ToolUseBlock>) {
              glz::generic input_obj = glz::generic::object_t{};
              if (!item.input_json.empty()) {
                if (glz::read_json(input_obj, item.input_json) ||
                    !input_obj.is_object()) {
                  input_obj = glz::generic::object_t{};
                }
              }
              glz::generic::object_t obj;
              obj["type"] = "tool_use";
              obj["id"] = item.id;
              obj["name"] = item.name;
              obj["input"] = std::move(input_obj);
              arr.push_back(std::move(obj));
            } else {
              static_assert(kAlwaysFalse<T>, "unhandled assistant block");
            }
          },
          block);
    }
  }
  if (arr.empty()) {
    glz::generic::object_t obj;
    obj["type"] = "text";
    obj["text"] = msg.content;
    arr.push_back(std::move(obj));
  }
  return arr;
}

class AnthropicStreamDecoder {
 public:
  AnthropicStreamDecoder(
      ProviderAdapter::EventCallback on_event,
      std::optional<ModelPricing> pricing,
      std::size_t max_buffer_bytes = SseParser::kDefaultMaxBufferBytes)
      : on_event_(std::move(on_event)),
        pricing_(std::move(pricing)),
        max_buffer_bytes_(max_buffer_bytes) {}

  [[nodiscard]] bool emitted_any() const noexcept { return emitted_any_; }

  pike::Status FeedSseEvent(const SseParser::Event& sse) {
    if (sse.data.empty() || sse.name == "ping") {
      return pike::Ok();
    }
    glz::generic doc{};
    if (const auto ec = glz::read_json(doc, sse.data); ec || !doc.is_object()) {
      pike::Error err =
          pike::MakeError(pike::ErrorCode::kParseError,
                          "Malformed Anthropic SSE JSON payload: " +
                              glz::format_error(ec, sse.data));
      err.partial_output_emitted = emitted_any_;
      return std::unexpected(std::move(err));
    }
    const auto& obj = doc.get_object();
    const std::string type = FindString(obj, "type").value_or(sse.name);

    if (type == "error") {
      return HandleErrorEvent(obj);
    }
    if (type == "message_start") {
      HandleMessageStart(obj);
      return pike::Ok();
    }
    if (type == "content_block_start") {
      HandleContentBlockStart(obj);
      return pike::Ok();
    }
    if (type == "content_block_delta") {
      return HandleContentBlockDelta(obj);
    }
    if (type == "content_block_stop") {
      HandleContentBlockStop(obj);
      return pike::Ok();
    }
    if (type == "message_delta") {
      HandleMessageDelta(obj);
      return pike::Ok();
    }
    if (type == "message_stop") {
      return Finalize();
    }
    return pike::Ok();
  }

  pike::Status Finalize() {
    if (finished_) {
      return pike::Ok();
    }
    finished_ = true;
    for (auto& [idx, block] : blocks_) {
      (void)idx;
      if (block.type == "tool_use") {
        completed_tools_.push_back(ToolCall{
            .id = block.tool_id,
            .name = block.tool_name,
            .arguments =
                block.tool_args.empty() ? std::string{"{}"} : block.tool_args,
        });
      }
    }
    blocks_.clear();
    if (!completed_tools_.empty() && finish_reason_ == FinishReason::kStop) {
      finish_reason_ = FinishReason::kToolCalls;
    }
    for (const ToolCall& tc : completed_tools_) {
      Emit(tc);
    }
    completed_tools_.clear();
    if (saw_usage_) {
      detail::ApplyPricingFallback(usage_, pricing_);
      Emit(usage_);
    }
    Emit(StreamFinished{.reason = finish_reason_});
    return pike::Ok();
  }

 private:
  struct BlockState {
    std::string type{};
    std::string tool_id{};
    std::string tool_name{};
    std::string tool_args{};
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

  static std::size_t ReadBlockIndex(const glz::generic::object_t& obj) {
    if (const auto iit = obj.find("index");
        iit != obj.end() && iit->second.is_number()) {
      return static_cast<std::size_t>(iit->second.get<double>());
    }
    return 0;
  }

  pike::Status HandleErrorEvent(const glz::generic::object_t& obj) const {
    std::string err_type;
    std::string err_msg = "Anthropic stream error";
    if (const auto* eobj = FindObject(obj, "error")) {
      err_type = FindString(*eobj, "type").value_or("");
      err_msg = FindString(*eobj, "message").value_or(err_msg);
    }
    pike::Error err =
        detail::ClassifyStreamErrorFields(err_type, err_msg, "Anthropic");
    err.partial_output_emitted = emitted_any_;
    return std::unexpected(std::move(err));
  }

  void HandleMessageStart(const glz::generic::object_t& obj) {
    if (const auto* mobj = FindObject(obj, "message")) {
      if (const auto* uobj = FindObject(*mobj, "usage")) {
        ApplyUsageObject(*uobj);
      }
    }
  }

  void HandleContentBlockStart(const glz::generic::object_t& obj) {
    const std::size_t index = ReadBlockIndex(obj);
    const auto* bobj = FindObject(obj, "content_block");
    if (bobj == nullptr) {
      return;
    }
    const std::string btype = FindString(*bobj, "type").value_or("");
    BlockState& state = blocks_[index];
    state.type = btype;
    if (btype == "tool_use") {
      state.tool_id = FindString(*bobj, "id").value_or("");
      state.tool_name = FindString(*bobj, "name").value_or("");
      Emit(ToolCallDelta{.index = index,
                         .id = state.tool_id,
                         .name = state.tool_name,
                         .arguments_fragment = {}});
      return;
    }
    if (btype == "redacted_thinking") {
      if (const auto data = FindString(*bobj, "data"); data.has_value()) {
        Emit(ThinkingSignature{
            .signature = std::string{kRedactedThinkingPrefix} + *data});
      }
      return;
    }
    if (btype == "text") {
      if (const auto initial = FindString(*bobj, "text");
          initial.has_value() && !initial->empty()) {
        Emit(TextDelta{.text = *initial});
      }
      return;
    }
    if (btype == "thinking") {
      if (const auto initial = FindString(*bobj, "thinking");
          initial.has_value() && !initial->empty()) {
        Emit(ReasoningDelta{.text = *initial});
      }
    }
  }

  pike::Status HandleContentBlockDelta(const glz::generic::object_t& obj) {
    const std::size_t index = ReadBlockIndex(obj);
    const auto* dobj = FindObject(obj, "delta");
    if (dobj == nullptr) {
      return pike::Ok();
    }
    const std::string dtype = FindString(*dobj, "type").value_or("");
    if (dtype == "text_delta") {
      if (const auto piece = FindString(*dobj, "text");
          piece.has_value() && !piece->empty()) {
        Emit(TextDelta{.text = *piece});
      }
      return pike::Ok();
    }
    if (dtype == "thinking_delta") {
      if (const auto piece = FindString(*dobj, "thinking");
          piece.has_value() && !piece->empty()) {
        Emit(ReasoningDelta{.text = *piece});
      }
      return pike::Ok();
    }
    if (dtype == "signature_delta") {
      if (const auto piece = FindString(*dobj, "signature");
          piece.has_value() && !piece->empty()) {
        Emit(ThinkingSignature{.signature = *piece});
      }
      return pike::Ok();
    }
    if (dtype == "input_json_delta") {
      if (const auto piece = FindString(*dobj, "partial_json");
          piece.has_value()) {
        if (buffered_tool_bytes_ > max_buffer_bytes_ ||
            piece->size() > max_buffer_bytes_ - buffered_tool_bytes_) {
          return pike::Fail(
                     pike::ErrorCode::kProtocolError,
                     "Anthropic stream tool_use arguments exceeded maximum "
                     "buffer size of " +
                         std::to_string(max_buffer_bytes_) + " bytes")
              .WithPartialOutputEmitted(emitted_any_);
        }
        buffered_tool_bytes_ += piece->size();
        BlockState& state = blocks_[index];
        state.tool_args += *piece;
        Emit(ToolCallDelta{.index = index,
                           .id = state.tool_id,
                           .name = state.tool_name,
                           .arguments_fragment = *piece});
      }
    }
    return pike::Ok();
  }

  void HandleContentBlockStop(const glz::generic::object_t& obj) {
    const std::size_t index = ReadBlockIndex(obj);
    if (const auto it = blocks_.find(index);
        it != blocks_.end() && it->second.type == "tool_use") {
      completed_tools_.push_back(ToolCall{
          .id = it->second.tool_id,
          .name = it->second.tool_name,
          .arguments = it->second.tool_args.empty() ? std::string{"{}"}
                                                    : it->second.tool_args,
      });
      blocks_.erase(it);
    }
  }

  void HandleMessageDelta(const glz::generic::object_t& obj) {
    if (const auto* dobj = FindObject(obj, "delta")) {
      if (const auto sr = FindString(*dobj, "stop_reason"); sr.has_value()) {
        finish_reason_ = MapStopReason(*sr);
      }
    }
    if (const auto* uobj = FindObject(obj, "usage")) {
      ApplyUsageObject(*uobj);
    }
  }

  static FinishReason MapStopReason(std::string_view sr) noexcept {
    if (sr == "tool_use") {
      return FinishReason::kToolCalls;
    }
    if (sr == "max_tokens") {
      return FinishReason::kLength;
    }
    if (sr == "refusal") {
      return FinishReason::kContentFilter;
    }
    return FinishReason::kStop;
  }

  void ApplyUsageObject(const glz::generic::object_t& uobj) {
    saw_usage_ = true;
    if (const auto it = uobj.find("input_tokens");
        it != uobj.end() && it->second.is_number()) {
      usage_.input = static_cast<std::int64_t>(it->second.get<double>());
    }
    if (const auto it = uobj.find("output_tokens");
        it != uobj.end() && it->second.is_number()) {
      usage_.output = static_cast<std::int64_t>(it->second.get<double>());
    }
    if (const auto it = uobj.find("cache_read_input_tokens");
        it != uobj.end() && it->second.is_number()) {
      usage_.cache_read = static_cast<std::int64_t>(it->second.get<double>());
    }
    if (const auto it = uobj.find("cache_creation_input_tokens");
        it != uobj.end() && it->second.is_number()) {
      usage_.cache_write = static_cast<std::int64_t>(it->second.get<double>());
    }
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
  std::map<std::size_t, BlockState> blocks_{};
  std::vector<ToolCall> completed_tools_{};
  TokenUsage usage_{};
  bool saw_usage_{false};
  FinishReason finish_reason_{FinishReason::kStop};
  bool emitted_any_{false};
  bool finished_{false};
};

}  // namespace

struct AnthropicAdapter::Impl {
  Impl(pike::HttpClient& http_ref, Config cfg)
      : config(std::move(cfg)), streams(http_ref) {}

  Config config;
  detail::ActiveHttpStreams streams;
};

AnthropicAdapter::AnthropicAdapter(pike::HttpClient& http, Config config)
    : impl_(std::make_unique<Impl>(http, std::move(config))) {}

AnthropicAdapter::~AnthropicAdapter() = default;
AnthropicAdapter::AnthropicAdapter(AnthropicAdapter&&) noexcept = default;
AnthropicAdapter& AnthropicAdapter::operator=(AnthropicAdapter&&) noexcept =
    default;

pike::Result<std::string> AnthropicAdapter::EncodeRequestJson(
    const InferenceRequest& request) {
  const std::string bare_model =
      detail::StripProviderPrefix(request.model, "anthropic");
  if (bare_model.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "AnthropicAdapter requires a non-empty model id");
  }

  glz::generic::object_t root;
  root["model"] = bare_model;
  root["stream"] = true;

  const std::int32_t thinking_budget = ThinkingBudgetForLevel(request.thinking);
  std::int32_t max_tokens = request.sampling.max_tokens.value_or(8192);
  if (thinking_budget > 0) {
    max_tokens = std::max(max_tokens, thinking_budget + 4096);
    glz::generic::object_t thinking;
    thinking["type"] = "enabled";
    thinking["budget_tokens"] = thinking_budget;
    root["thinking"].data = std::move(thinking);
  } else if (request.sampling.temperature.has_value()) {
    root["temperature"] = *request.sampling.temperature;
  }
  root["max_tokens"] = max_tokens;

  const CacheRetention retention = request.cache.retention;

  // System prompt block (with cache_control when enabled).
  if (!request.system.empty()) {
    glz::generic::object_t sys_block;
    sys_block["type"] = "text";
    sys_block["text"] = request.system;
    if (retention != CacheRetention::kNone && request.cache.cache_system) {
      sys_block["cache_control"] = MakeCacheControl(retention);
    }
    glz::generic::array_t sys_arr;
    sys_arr.push_back(std::move(sys_block));
    root["system"].data = std::move(sys_arr);
  }

  // Tool definitions (with cache_control on the final tool when enabled).
  if (!request.tools.empty()) {
    glz::generic::array_t tools_arr;
    tools_arr.reserve(request.tools.size());
    for (std::size_t i = 0; i < request.tools.size(); ++i) {
      const ToolSchema& t = request.tools[i];
      glz::generic schema_obj = glz::generic::object_t{};
      if (!t.parameters_json.empty()) {
        if (glz::read_json(schema_obj, t.parameters_json) ||
            !schema_obj.is_object()) {
          schema_obj = glz::generic::object_t{};
          schema_obj.get_object()["type"] = "object";
        }
      } else {
        schema_obj.get_object()["type"] = "object";
      }
      glz::generic::object_t tool_obj;
      tool_obj["name"] = t.name;
      if (!t.description.empty()) {
        tool_obj["description"] = t.description;
      }
      tool_obj["input_schema"] = std::move(schema_obj);
      if (i + 1 == request.tools.size() && retention != CacheRetention::kNone &&
          request.cache.cache_tools) {
        tool_obj["cache_control"] = MakeCacheControl(retention);
      }
      tools_arr.push_back(std::move(tool_obj));
    }
    root["tools"].data = std::move(tools_arr);
  }

  // Messages: coalesce adjacent same-role turns (specifically consecutive
  // `kTool` results into one `"user"` message of `tool_result` blocks as
  // required by Anthropic's alternating-role wire contract), while tracking
  // how `request.cache.message_breakpoints` map onto encoded messages.
  std::set<std::size_t> breakpoint_indices(
      request.cache.message_breakpoints.begin(),
      request.cache.message_breakpoints.end());

  struct EncodedMsg {
    std::string role{};
    glz::generic::array_t blocks{};
    bool hit_breakpoint{false};
  };
  std::vector<EncodedMsg> encoded;
  encoded.reserve(request.messages.size());

  auto push_or_coalesce = [&](std::string role, glz::generic::array_t blocks,
                              bool is_bp) {
    if (!encoded.empty() && encoded.back().role == role) {
      auto& prev_blocks = encoded.back().blocks;
      for (auto& b : blocks) {
        prev_blocks.push_back(std::move(b));
      }
      if (is_bp && !prev_blocks.empty() && prev_blocks.back().is_object() &&
          retention != CacheRetention::kNone) {
        prev_blocks.back().get_object()["cache_control"] =
            MakeCacheControl(retention);
      }
      encoded.back().hit_breakpoint = encoded.back().hit_breakpoint || is_bp;
      return;
    }
    if (is_bp && !blocks.empty() && retention != CacheRetention::kNone) {
      glz::generic wrapper = std::move(blocks);
      InjectCacheControlOnLastBlock(wrapper, retention);
      blocks = std::move(wrapper.get_array());
    }
    encoded.push_back(EncodedMsg{
        .role = std::move(role),
        .blocks = std::move(blocks),
        .hit_breakpoint = is_bp,
    });
  };

  for (std::size_t i = 0; i < request.messages.size(); ++i) {
    const ModelMessage& msg = request.messages[i];
    const bool is_bp = breakpoint_indices.contains(i);

    if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
      glz::generic::array_t blocks;
      if (!msg.content_blocks.empty()) {
        for (const ContentBlock& cb : msg.content_blocks) {
          blocks.push_back(BuildContentBlockObject(cb));
        }
      } else {
        glz::generic::object_t t;
        t["type"] = "text";
        t["text"] = msg.content;
        blocks.push_back(std::move(t));
      }
      push_or_coalesce("user", std::move(blocks), is_bp);
    } else if (msg.role == MessageRole::kTool) {
      glz::generic::array_t blocks;
      blocks.push_back(BuildToolResultObject(msg));
      push_or_coalesce("user", std::move(blocks), is_bp);
    } else if (msg.role == MessageRole::kAssistant) {
      push_or_coalesce("assistant", BuildAssistantBlocksArray(msg), is_bp);
    }
  }

  glz::generic::array_t messages_arr;
  messages_arr.reserve(encoded.size());
  for (EncodedMsg& m : encoded) {
    glz::generic::object_t mobj;
    mobj["role"].data = std::move(m.role);
    mobj["content"].data = std::move(m.blocks);
    messages_arr.push_back(std::move(mobj));
  }
  root["messages"].data = std::move(messages_arr);

  std::string json_body;
  glz::generic root_val = std::move(root);
  if (const auto ec = glz::write_json(root_val, json_body)) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "Failed to serialize Anthropic request JSON: " +
                          glz::format_error(ec, json_body));
  }
  return json_body;
}

pike::Result<pike::OpId> AnthropicAdapter::StartStream(
    const InferenceRequest& request, EventCallback on_event,
    CompletionCallback on_complete) {
  if (impl_->config.api_key.empty()) {
    return pike::Fail(
        pike::ErrorCode::kAuthError,
        "Missing Anthropic API key: set ANTHROPIC_API_KEY or configure "
        "providers.anthropic.api_key_env in config.json");
  }
  PIKE_ASSIGN_OR_RETURN(std::string body, EncodeRequestJson(request));

  pike::HttpRequest http_req;
  http_req.method = "POST";
  http_req.url = detail::BuildEndpointUrl(
      impl_->config.base_url, "https://api.anthropic.com", "/v1", "/messages");
  http_req.connect_timeout = impl_->config.connect_timeout;
  http_req.total_timeout = impl_->config.total_timeout;
  http_req.idle_timeout = impl_->config.idle_timeout;
  http_req.headers.push_back({"x-api-key", impl_->config.api_key});
  http_req.headers.push_back(
      {"anthropic-version", impl_->config.anthropic_version});
  http_req.headers.push_back({"content-type", "application/json"});
  http_req.headers.push_back({"accept", "text/event-stream"});
  if (request.cache.retention == CacheRetention::kLong) {
    http_req.headers.push_back(
        {"anthropic-beta", "extended-cache-ttl-2025-04-11"});
  }
  for (const auto& [k, v] : impl_->config.extra_headers) {
    http_req.headers.push_back({k, v});
  }
  http_req.body = std::move(body);

  std::optional<ModelPricing> pricing = impl_->config.pricing;
  if (!pricing.has_value()) {
    pricing = detail::LookupBuiltinPricing("anthropic", request.model);
  }
  const std::size_t max_sse_buf = impl_->config.max_sse_buffer_bytes;
  auto decoder = std::make_shared<AnthropicStreamDecoder>(
      on_event, std::move(pricing), max_sse_buf);

  return impl_->streams.StartSseStream(
      std::move(http_req), "Anthropic", on_event,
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

bool AnthropicAdapter::Cancel(pike::OpId op) {
  return impl_->streams.Cancel(op);
}

bool AnthropicAdapter::CancelActive() { return impl_->streams.CancelAll(); }

}  // namespace pike::ai
