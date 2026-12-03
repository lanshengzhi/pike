#include "InternalProviderAdapter.hpp"
#include "ProtocolCommon.hpp"
#include "pike/ai/AnthropicAdapter.hpp"
#include "pike/support/Overloaded.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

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

constexpr std::string_view kRedactedThinkingPrefix = "redacted_thinking:";

std::int32_t AnthropicThinkingBudget(ThinkingLevel level) noexcept {
  static constexpr std::array<std::int32_t, 7> kBudgets = {
      0, 1024, 2048, 8192, 16384, 24576, 32000};
  const auto i = static_cast<std::size_t>(level);
  return i < kBudgets.size() ? kBudgets[i] : 0;
}

glz::generic MakeCacheControl(CacheRetention r) {
  glz::generic::object_t cc;
  cc["type"] = "ephemeral";
  if (r == CacheRetention::kLong) cc["ttl"] = "1h";
  return cc;
}

void InjectCacheControlOnLastBlock(glz::generic::array_t& arr,
                                   CacheRetention r) {
  if (r == CacheRetention::kNone) return;
  for (auto it = arr.rbegin(); it != arr.rend(); ++it) {
    if (!it->is_object()) continue;
    auto& obj = it->get_object();
    const std::string t = FindStr(obj, "type").value_or("");
    if (t == "thinking" || t == "redacted_thinking") continue;
    obj["cache_control"] = MakeCacheControl(r);
    return;
  }
}

glz::generic MakeAnthropicTextBlock(std::string_view text) {
  glz::generic::object_t obj;
  obj["type"] = "text";
  obj["text"] = std::string{text};
  return obj;
}

glz::generic BuildAnthropicContentBlock(const ContentBlock& block) {
  return std::visit(
      pike::Overloaded{
          [](const TextBlock& t) { return MakeAnthropicTextBlock(t.text); },
          [](const ImageBlock& img) -> glz::generic {
            glz::generic::object_t src;
            src["type"] = "base64";
            src["media_type"] =
                img.mime_type.empty() ? "image/png" : img.mime_type;
            src["data"] = img.data;
            glz::generic::object_t obj;
            obj["type"] = "image";
            obj["source"].data = std::move(src);
            return obj;
          },
      },
      block);
}

glz::generic::array_t BuildAnthropicAssistantBlocks(const ModelMessage& msg) {
  glz::generic::array_t arr;
  for (const AssistantBlock& block : msg.blocks) {
    std::visit(pike::Overloaded{
                   [&](const TextBlock& t) {
                     if (!t.text.empty())
                       arr.push_back(MakeAnthropicTextBlock(t.text));
                   },
                   [&](const ThinkingBlock& th) {
                     if (th.signature.starts_with(kRedactedThinkingPrefix)) {
                       glz::generic::object_t obj;
                       obj["type"] = "redacted_thinking";
                       obj["data"] =
                           th.signature.substr(kRedactedThinkingPrefix.size());
                       arr.push_back(std::move(obj));
                     } else if (!th.signature.empty()) {
                       glz::generic::object_t obj;
                       obj["type"] = "thinking";
                       obj["thinking"] = th.thinking;
                       obj["signature"] = th.signature;
                       arr.push_back(std::move(obj));
                     }
                   },
                   [&](const ToolUseBlock& tu) {
                     glz::generic::object_t obj;
                     obj["type"] = "tool_use";
                     obj["id"] = tu.id;
                     obj["name"] = tu.name;
                     obj["input"] = ParseObjectOrEmpty(tu.input_json);
                     arr.push_back(std::move(obj));
                   },
               },
               block);
  }
  if (arr.empty()) arr.push_back(MakeAnthropicTextBlock(msg.content));
  return arr;
}

class AnthropicStreamDecoder final : public StreamDecoderBase {
 public:
  using StreamDecoderBase::StreamDecoderBase;

  pike::Status FeedSseEvent(const pike::SseParser::Event& sse) {
    if (sse.data.empty() || sse.name == "ping") return pike::Ok();
    PIKE_ASSIGN_OR_RETURN(glz::generic doc,
                          ParseSseJson(sse.data, "Anthropic"));
    const auto& obj = doc.get_object();
    const std::string type = FindStr(obj, "type").value_or(sse.name);

    if (type == "error") {
      const auto* e = FindObj(obj, "error");
      return std::unexpected(
          detail::ClassifyStreamErrorFields(
              e ? FindStr(*e, "type").value_or("") : "",
              e ? FindStr(*e, "message").value_or("Anthropic stream error")
                : "Anthropic stream error",
              "Anthropic")
              .WithPartialOutputEmitted(emitted_any_));
    }
    if (type == "message_start") {
      if (const auto* m = FindObj(obj, "message")) {
        if (const auto* u = FindObj(*m, "usage")) ApplyUsage(*u);
      }
      return pike::Ok();
    }
    if (type == "content_block_start") {
      HandleBlockStart(obj);
      return pike::Ok();
    }
    if (type == "content_block_delta") return HandleBlockDelta(obj);
    if (type == "content_block_stop") {
      const auto idx =
          static_cast<std::size_t>(FindInt64(obj, "index").value_or(0));
      if (const auto it = blocks_.find(idx);
          it != blocks_.end() && it->second.type == "tool_use") {
        completed_tools_.push_back(ToolCall{
            .id = it->second.tool_id,
            .name = it->second.tool_name,
            .arguments =
                it->second.tool_args.empty() ? "{}" : it->second.tool_args,
        });
        blocks_.erase(it);
      }
      return pike::Ok();
    }
    if (type == "message_delta") {
      if (const auto* d = FindObj(obj, "delta")) {
        if (const auto sr = FindStr(*d, "stop_reason")) {
          if (*sr == "tool_use")
            finish_reason_ = FinishReason::kToolCalls;
          else if (*sr == "max_tokens")
            finish_reason_ = FinishReason::kLength;
          else if (*sr == "refusal")
            finish_reason_ = FinishReason::kContentFilter;
          else
            finish_reason_ = FinishReason::kStop;
        }
      }
      if (const auto* u = FindObj(obj, "usage")) ApplyUsage(*u);
      return pike::Ok();
    }
    if (type == "message_stop") return Finalize();
    return pike::Ok();
  }

  pike::Status Finalize() {
    if (finished_) return pike::Ok();
    finished_ = true;
    for (auto& [idx, b] : blocks_) {
      (void)idx;
      if (b.type == "tool_use") {
        completed_tools_.push_back(ToolCall{
            .id = b.tool_id,
            .name = b.tool_name,
            .arguments = b.tool_args.empty() ? "{}" : b.tool_args,
        });
      }
    }
    blocks_.clear();
    return FinalizeCommon();
  }

 private:
  struct BlockState {
    std::string type{}, tool_id{}, tool_name{}, tool_args{};
  };

  void HandleBlockStart(const glz::generic::object_t& obj) {
    const auto idx =
        static_cast<std::size_t>(FindInt64(obj, "index").value_or(0));
    const auto* b = FindObj(obj, "content_block");
    if (b == nullptr) return;
    const std::string bt = FindStr(*b, "type").value_or("");
    BlockState& st = blocks_[idx];
    st.type = bt;
    if (bt == "tool_use") {
      st.tool_id = FindStr(*b, "id").value_or("");
      st.tool_name = FindStr(*b, "name").value_or("");
      Emit(ToolCallDelta{.index = idx, .id = st.tool_id, .name = st.tool_name});
    } else if (bt == "redacted_thinking") {
      if (const auto d = FindStr(*b, "data")) {
        Emit(ThinkingSignature{.signature =
                                   std::string{kRedactedThinkingPrefix} + *d});
      }
    } else if (bt == "text") {
      if (const auto t = FindStr(*b, "text"); t && !t->empty()) {
        Emit(TextDelta{.text = *t});
      }
    } else if (bt == "thinking") {
      if (const auto t = FindStr(*b, "thinking"); t && !t->empty()) {
        Emit(ReasoningDelta{.text = *t});
      }
    }
  }

  pike::Status HandleBlockDelta(const glz::generic::object_t& obj) {
    const auto idx =
        static_cast<std::size_t>(FindInt64(obj, "index").value_or(0));
    const auto* d = FindObj(obj, "delta");
    if (d == nullptr) return pike::Ok();
    const std::string dt = FindStr(*d, "type").value_or("");
    if (dt == "text_delta") {
      if (const auto p = FindStr(*d, "text"); p && !p->empty()) {
        Emit(TextDelta{.text = *p});
      }
    } else if (dt == "thinking_delta") {
      if (const auto p = FindStr(*d, "thinking"); p && !p->empty()) {
        Emit(ReasoningDelta{.text = *p});
      }
    } else if (dt == "signature_delta") {
      if (const auto p = FindStr(*d, "signature"); p && !p->empty()) {
        Emit(ThinkingSignature{.signature = *p});
      }
    } else if (dt == "input_json_delta") {
      if (const auto p = FindStr(*d, "partial_json")) {
        PIKE_TRY(
            ConsumeToolBytes(p->size(), "Anthropic stream tool_use arguments"));
        BlockState& st = blocks_[idx];
        st.tool_args += *p;
        Emit(ToolCallDelta{.index = idx,
                           .id = st.tool_id,
                           .name = st.tool_name,
                           .arguments_fragment = *p});
      }
    }
    return pike::Ok();
  }

  void ApplyUsage(const glz::generic::object_t& u) {
    saw_usage_ = true;
    if (const auto v = FindInt64(u, "input_tokens")) usage_.input = *v;
    if (const auto v = FindInt64(u, "output_tokens")) usage_.output = *v;
    if (const auto v = FindInt64(u, "cache_read_input_tokens"))
      usage_.cache_read = *v;
    if (const auto v = FindInt64(u, "cache_creation_input_tokens"))
      usage_.cache_write = *v;
  }

  std::map<std::size_t, BlockState> blocks_{};
};

pike::Result<std::string> EncodeAnthropicRequestJson(
    const InferenceRequest& request) {
  const std::string bare =
      detail::StripProviderPrefix(request.model, "anthropic");
  if (bare.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "AnthropicAdapter requires a non-empty model id");
  }
  glz::generic::object_t root;
  root["model"] = bare;
  root["stream"] = true;

  const std::int32_t budget = AnthropicThinkingBudget(request.thinking);
  std::int32_t max_tokens = request.sampling.max_tokens.value_or(8192);
  if (budget > 0) {
    max_tokens = std::max(max_tokens, budget + 4096);
    glz::generic::object_t th;
    th["type"] = "enabled";
    th["budget_tokens"] = budget;
    root["thinking"].data = std::move(th);
  } else if (request.sampling.temperature.has_value()) {
    root["temperature"] = *request.sampling.temperature;
  }
  root["max_tokens"] = max_tokens;

  const CacheRetention retention = request.cache.retention;
  if (!request.system.empty()) {
    glz::generic sys_block = MakeAnthropicTextBlock(request.system);
    if (retention != CacheRetention::kNone && request.cache.cache_system) {
      sys_block.get_object()["cache_control"] = MakeCacheControl(retention);
    }
    glz::generic::array_t arr;
    arr.push_back(std::move(sys_block));
    root["system"].data = std::move(arr);
  }
  if (!request.tools.empty()) {
    glz::generic::array_t arr;
    arr.reserve(request.tools.size());
    for (std::size_t i = 0; i < request.tools.size(); ++i) {
      const ToolSchema& t = request.tools[i];
      glz::generic::object_t tobj;
      tobj["name"] = t.name;
      if (!t.description.empty()) tobj["description"] = t.description;
      tobj["input_schema"] = ParseObjectOrEmpty(t.parameters_json, true);
      if (i + 1 == request.tools.size() && retention != CacheRetention::kNone &&
          request.cache.cache_tools) {
        tobj["cache_control"] = MakeCacheControl(retention);
      }
      arr.push_back(std::move(tobj));
    }
    root["tools"].data = std::move(arr);
  }

  std::set<std::size_t> breakpoints(request.cache.message_breakpoints.begin(),
                                    request.cache.message_breakpoints.end());
  struct EncodedMsg {
    std::string role{};
    glz::generic::array_t blocks{};
  };
  std::vector<EncodedMsg> encoded;
  encoded.reserve(request.messages.size());
  auto push = [&](std::string role, glz::generic::array_t blocks, bool bp) {
    if (!encoded.empty() && encoded.back().role == role) {
      auto& prev = encoded.back().blocks;
      for (auto& b : blocks) prev.push_back(std::move(b));
      if (bp && !prev.empty() && prev.back().is_object() &&
          retention != CacheRetention::kNone) {
        prev.back().get_object()["cache_control"] = MakeCacheControl(retention);
      }
      return;
    }
    if (bp && !blocks.empty()) InjectCacheControlOnLastBlock(blocks, retention);
    encoded.push_back({std::move(role), std::move(blocks)});
  };

  for (std::size_t i = 0; i < request.messages.size(); ++i) {
    const ModelMessage& msg = request.messages[i];
    const bool bp = breakpoints.contains(i);
    if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
      glz::generic::array_t blocks;
      if (!msg.content_blocks.empty()) {
        for (const auto& cb : msg.content_blocks) {
          blocks.push_back(BuildAnthropicContentBlock(cb));
        }
      } else {
        blocks.push_back(MakeAnthropicTextBlock(msg.content));
      }
      push("user", std::move(blocks), bp);
    } else if (msg.role == MessageRole::kTool) {
      glz::generic::object_t tr;
      tr["type"] = "tool_result";
      tr["tool_use_id"] = msg.tool_call_id;
      tr["content"] = detail::EncodeToolContent(msg, BuildAnthropicContentBlock,
                                                MakeAnthropicTextBlock);
      glz::generic::array_t blocks;
      blocks.push_back(std::move(tr));
      push("user", std::move(blocks), bp);
    } else if (msg.role == MessageRole::kAssistant) {
      push("assistant", BuildAnthropicAssistantBlocks(msg), bp);
    }
  }
  glz::generic::array_t msgs;
  msgs.reserve(encoded.size());
  for (auto& m : encoded) {
    glz::generic::object_t mobj;
    mobj["role"].data = std::move(m.role);
    mobj["content"].data = std::move(m.blocks);
    msgs.push_back(std::move(mobj));
  }
  root["messages"].data = std::move(msgs);
  return SerializeRoot(std::move(root), "Anthropic");
}

class AnthropicProtocolAdapter final : public InternalProviderAdapter {
 public:
  AnthropicProtocolAdapter(pike::HttpClient& http, ProtocolAdapterConfig config)
      : config_(std::move(config)), streams_(http) {}

  pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, StreamEventCallback on_event,
      StreamCompletionCallback on_complete) override {
    if (config_.require_api_key && config_.api_key.empty()) {
      return pike::Fail(
          pike::ErrorCode::kAuthError,
          "Missing Anthropic API key: set ANTHROPIC_API_KEY or configure "
          "providers.anthropic.api_key_env in config.json");
    }
    PIKE_ASSIGN_OR_RETURN(std::string body,
                          EncodeAnthropicRequestJson(request));
    std::vector<pike::HttpHeader> extra = {
        {"anthropic-version", config_.anthropic_version}};
    if (request.cache.retention == CacheRetention::kLong) {
      extra.push_back({"anthropic-beta", "extended-cache-ttl-2025-04-11"});
    }
    auto req = MakeSseRequest(
        config_,
        detail::BuildEndpointUrl(config_.base_url, "https://api.anthropic.com",
                                 "/v1", "/messages"),
        std::move(body), "x-api-key", config_.api_key, std::move(extra));
    auto dec = std::make_shared<AnthropicStreamDecoder>(
        on_event, config_.pricing, config_.max_sse_buffer_bytes);
    return LaunchDecoderStream(streams_, std::move(req), "Anthropic",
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

std::unique_ptr<InternalProviderAdapter> CreateAnthropicProtocolAdapter(
    pike::HttpClient& http, ProtocolAdapterConfig config) {
  return std::make_unique<AnthropicProtocolAdapter>(http, std::move(config));
}

}  // namespace detail

struct AnthropicAdapter::Impl {
  std::unique_ptr<detail::InternalProviderAdapter> inner;
};

AnthropicAdapter::AnthropicAdapter(pike::HttpClient& http, Config config)
    : impl_(std::make_unique<Impl>(Impl{
          .inner = detail::CreateAnthropicProtocolAdapter(
              http,
              detail::ProtocolAdapterConfig{
                  .provider_name = "anthropic",
                  .base_url = std::move(config.base_url),
                  .api_key = std::move(config.api_key),
                  .require_api_key = config.require_api_key,
                  .anthropic_version = std::move(config.anthropic_version),
                  .extra_headers = std::move(config.extra_headers),
                  .pricing = std::move(config.pricing),
                  .connect_timeout = config.connect_timeout,
                  .total_timeout = config.total_timeout,
                  .idle_timeout = config.idle_timeout,
                  .max_sse_buffer_bytes = config.max_sse_buffer_bytes,
              }),
      })) {}

AnthropicAdapter::~AnthropicAdapter() = default;
AnthropicAdapter::AnthropicAdapter(AnthropicAdapter&&) noexcept = default;
AnthropicAdapter& AnthropicAdapter::operator=(AnthropicAdapter&&) noexcept =
    default;

pike::Result<pike::OpId> AnthropicAdapter::StartStream(
    const InferenceRequest& request, EventCallback on_event,
    CompletionCallback on_complete) {
  return impl_->inner->StartStream(request, std::move(on_event),
                                   std::move(on_complete));
}

bool AnthropicAdapter::Cancel(pike::OpId op) {
  return impl_->inner->Cancel(op);
}

}  // namespace pike::ai
