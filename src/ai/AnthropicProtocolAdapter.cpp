#include "InternalProviderAdapter.hpp"
#include "ProtocolCommon.hpp"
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

using detail::FindInt64;
using detail::FindObj;
using detail::FindStr;
using detail::FinishRequestJson;
using detail::ProtocolAdapterConfig;
using detail::StreamDecoderBase;
using detail::StreamingProtocolAdapter;
using detail::WriteObjectFieldOrEmpty;
using detail::WriteToolContentField;

constexpr std::string_view kRedactedThinkingPrefix = "redacted_thinking:";

std::int32_t AnthropicThinkingBudget(ThinkingLevel level) noexcept {
  static constexpr std::array<std::int32_t, 7> kBudgets = {
      0, 1024, 2048, 8192, 16384, 24576, 32000};
  const auto i = static_cast<std::size_t>(level);
  return i < kBudgets.size() ? kBudgets[i] : 0;
}

void WriteCacheControlField(pike::json::Writer& w, CacheRetention r) {
  if (r == CacheRetention::kNone) return;
  w.BeginObject("cache_control");
  w.Field("type", "ephemeral");
  if (r == CacheRetention::kLong) w.Field("ttl", "1h");
  w.EndObject();
}

void WriteAnthropicTextBlock(pike::json::Writer& w, std::string_view text,
                             CacheRetention cc = CacheRetention::kNone) {
  w.BeginObject();
  w.Field("type", "text");
  w.Field("text", text);
  WriteCacheControlField(w, cc);
  w.EndObject();
}

void WriteAnthropicContentBlock(pike::json::Writer& w,
                                const ContentBlock& block,
                                CacheRetention cc = CacheRetention::kNone) {
  std::visit(
      pike::Overloaded{
          [&](const TextBlock& t) { WriteAnthropicTextBlock(w, t.text, cc); },
          [&](const ImageBlock& img) {
            w.BeginObject();
            w.Field("type", "image");
            w.BeginObject("source");
            w.Field("type", "base64");
            w.Field("media_type", img.mime_type.empty()
                                      ? std::string_view{"image/png"}
                                      : std::string_view{img.mime_type});
            w.Field("data", img.data);
            w.EndObject();
            WriteCacheControlField(w, cc);
            w.EndObject();
          },
      },
      block);
}

void WriteAnthropicAssistantBlocks(pike::json::Writer& w,
                                   const ModelMessage& msg, CacheRetention r,
                                   bool bp) {
  bool any_emitted = false;
  std::optional<std::size_t> last_cacheable;
  for (std::size_t i = 0; i < msg.blocks.size(); ++i) {
    std::visit(pike::Overloaded{
                   [&](const TextBlock& t) {
                     if (!t.text.empty()) {
                       any_emitted = true;
                       last_cacheable = i;
                     }
                   },
                   [&](const ThinkingBlock& th) {
                     if (th.signature.starts_with(kRedactedThinkingPrefix) ||
                         !th.signature.empty()) {
                       any_emitted = true;
                     }
                   },
                   [&](const ToolUseBlock&) {
                     any_emitted = true;
                     last_cacheable = i;
                   },
               },
               msg.blocks[i]);
  }
  if (!any_emitted) {
    WriteAnthropicTextBlock(w, msg.content, bp ? r : CacheRetention::kNone);
    return;
  }
  for (std::size_t i = 0; i < msg.blocks.size(); ++i) {
    const CacheRetention cc =
        (bp && last_cacheable == i) ? r : CacheRetention::kNone;
    std::visit(pike::Overloaded{
                   [&](const TextBlock& t) {
                     if (!t.text.empty())
                       WriteAnthropicTextBlock(w, t.text, cc);
                   },
                   [&](const ThinkingBlock& th) {
                     if (th.signature.starts_with(kRedactedThinkingPrefix)) {
                       w.BeginObject();
                       w.Field("type", "redacted_thinking");
                       w.Field("data", std::string_view{th.signature}.substr(
                                           kRedactedThinkingPrefix.size()));
                       w.EndObject();
                     } else if (!th.signature.empty()) {
                       w.BeginObject();
                       w.Field("type", "thinking");
                       w.Field("thinking", th.thinking);
                       w.Field("signature", th.signature);
                       w.EndObject();
                     }
                   },
                   [&](const ToolUseBlock& tu) {
                     w.BeginObject();
                     w.Field("type", "tool_use");
                     w.Field("id", tu.id);
                     w.Field("name", tu.name);
                     WriteObjectFieldOrEmpty(w, "input", tu.input_json);
                     WriteCacheControlField(w, cc);
                     w.EndObject();
                   },
               },
               msg.blocks[i]);
  }
}

void WriteAnthropicMessageBlocks(pike::json::Writer& w, const ModelMessage& msg,
                                 CacheRetention r, bool bp) {
  const CacheRetention cc = bp ? r : CacheRetention::kNone;
  if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
    if (!msg.content_blocks.empty()) {
      for (std::size_t k = 0; k < msg.content_blocks.size(); ++k) {
        WriteAnthropicContentBlock(
            w, msg.content_blocks[k],
            (k + 1 == msg.content_blocks.size()) ? cc : CacheRetention::kNone);
      }
    } else {
      WriteAnthropicTextBlock(w, msg.content, cc);
    }
  } else if (msg.role == MessageRole::kTool) {
    w.BeginObject();
    w.Field("type", "tool_result");
    w.Field("tool_use_id", msg.tool_call_id);
    WriteToolContentField(
        w, "content", msg,
        [](pike::json::Writer& wr, const ContentBlock& cb) {
          WriteAnthropicContentBlock(wr, cb);
        },
        [](pike::json::Writer& wr, std::string_view text) {
          WriteAnthropicTextBlock(wr, text);
        });
    WriteCacheControlField(w, cc);
    w.EndObject();
  } else if (msg.role == MessageRole::kAssistant) {
    WriteAnthropicAssistantBlocks(w, msg, r, bp);
  }
}

std::string_view AnthropicWireRole(MessageRole role) noexcept {
  return role == MessageRole::kAssistant ? "assistant" : "user";
}

class AnthropicStreamDecoder final : public StreamDecoderBase {
 public:
  using StreamDecoderBase::StreamDecoderBase;

  pike::Status FeedSseEvent(const pike::SseParser::Event& sse) {
    if (sse.data.empty() || sse.name == "ping") return pike::Ok();
    PIKE_ASSIGN_OR_RETURN(pike::json::Doc doc,
                          ParseSseJson(sse.data, "Anthropic"));
    const pike::json::View obj = doc.Root();
    const std::string type = FindStr(obj, "type").value_or(sse.name);

    if (type == "error") {
      const pike::json::View e = FindObj(obj, "error");
      return std::unexpected(
          detail::ClassifyStreamErrorFields(
              e ? FindStr(e, "type").value_or("") : "",
              e ? FindStr(e, "message").value_or("Anthropic stream error")
                : "Anthropic stream error",
              "Anthropic")
              .WithPartialOutputEmitted(emitted_any_));
    }
    if (type == "message_start") {
      if (const pike::json::View m = FindObj(obj, "message")) {
        if (const pike::json::View u = FindObj(m, "usage")) ApplyUsage(u);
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
      if (const pike::json::View d = FindObj(obj, "delta")) {
        if (const auto sr = FindStr(d, "stop_reason")) {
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
      if (const pike::json::View u = FindObj(obj, "usage")) ApplyUsage(u);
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

  void HandleBlockStart(pike::json::View obj) {
    const auto idx =
        static_cast<std::size_t>(FindInt64(obj, "index").value_or(0));
    const pike::json::View b = FindObj(obj, "content_block");
    if (!b) return;
    const std::string bt = FindStr(b, "type").value_or("");
    BlockState& st = blocks_[idx];
    st.type = bt;
    if (bt == "tool_use") {
      st.tool_id = FindStr(b, "id").value_or("");
      st.tool_name = FindStr(b, "name").value_or("");
      Emit(ToolCallDelta{.index = idx, .id = st.tool_id, .name = st.tool_name});
    } else if (bt == "redacted_thinking") {
      if (const auto d = FindStr(b, "data")) {
        Emit(ThinkingSignature{.signature =
                                   std::string{kRedactedThinkingPrefix} + *d});
      }
    } else if (bt == "text") {
      if (const auto t = FindStr(b, "text"); t && !t->empty()) {
        Emit(TextDelta{.text = *t});
      }
    } else if (bt == "thinking") {
      if (const auto t = FindStr(b, "thinking"); t && !t->empty()) {
        Emit(ReasoningDelta{.text = *t});
      }
    }
  }

  pike::Status HandleBlockDelta(pike::json::View obj) {
    const auto idx =
        static_cast<std::size_t>(FindInt64(obj, "index").value_or(0));
    const pike::json::View d = FindObj(obj, "delta");
    if (!d) return pike::Ok();
    const std::string dt = FindStr(d, "type").value_or("");
    if (dt == "text_delta") {
      if (const auto p = FindStr(d, "text"); p && !p->empty()) {
        Emit(TextDelta{.text = *p});
      }
    } else if (dt == "thinking_delta") {
      if (const auto p = FindStr(d, "thinking"); p && !p->empty()) {
        Emit(ReasoningDelta{.text = *p});
      }
    } else if (dt == "signature_delta") {
      if (const auto p = FindStr(d, "signature"); p && !p->empty()) {
        Emit(ThinkingSignature{.signature = *p});
      }
    } else if (dt == "input_json_delta") {
      if (const auto p = FindStr(d, "partial_json")) {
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

  void ApplyUsage(pike::json::View u) {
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

struct AnthropicProtocolTraits {
  static constexpr ProviderProtocol kProtocol =
      ProviderProtocol::kAnthropicMessages;
  using Decoder = AnthropicStreamDecoder;

  static std::vector<pike::HttpHeader> ExtraHeaders(
      const InferenceRequest& request, const ProtocolAdapterConfig& config) {
    std::vector<pike::HttpHeader> extra = {
        {"anthropic-version", config.anthropic_version}};
    if (request.cache.retention == CacheRetention::kLong) {
      extra.push_back({"anthropic-beta", "extended-cache-ttl-2025-04-11"});
    }
    return extra;
  }

  static pike::Result<std::string> EncodeRequest(
      const InferenceRequest& request, const ProtocolAdapterConfig&) {
    const std::string bare =
        detail::StripProviderPrefix(request.model, "anthropic");
    if (bare.empty()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "Anthropic protocol adapter requires a non-empty model id");
    }

    pike::json::Writer w;
    w.BeginObject();
    w.Field("model", bare);
    w.Field("stream", true);

    const std::int32_t budget = AnthropicThinkingBudget(request.thinking);
    std::int32_t max_tokens = request.sampling.max_tokens.value_or(8192);
    if (budget > 0) {
      max_tokens = std::max(max_tokens, budget + 4096);
      w.BeginObject("thinking");
      w.Field("type", "enabled");
      w.Field("budget_tokens", budget);
      w.EndObject();
    } else if (request.sampling.temperature.has_value()) {
      w.Field("temperature", *request.sampling.temperature);
    }
    w.Field("max_tokens", max_tokens);

    const CacheRetention retention = request.cache.retention;
    if (!request.system.empty()) {
      w.BeginArray("system");
      WriteAnthropicTextBlock(
          w, request.system,
          request.cache.cache_system ? retention : CacheRetention::kNone);
      w.EndArray();
    }
    if (!request.tools.empty()) {
      w.BeginArray("tools");
      for (std::size_t i = 0; i < request.tools.size(); ++i) {
        const ToolSchema& t = request.tools[i];
        w.BeginObject();
        w.Field("name", t.name);
        if (!t.description.empty()) w.Field("description", t.description);
        WriteObjectFieldOrEmpty(w, "input_schema", t.parameters_json, true);
        if (i + 1 == request.tools.size() && request.cache.cache_tools) {
          WriteCacheControlField(w, retention);
        }
        w.EndObject();
      }
      w.EndArray();
    }

    std::set<std::size_t> breakpoints(request.cache.message_breakpoints.begin(),
                                      request.cache.message_breakpoints.end());
    w.BeginArray("messages");
    for (std::size_t i = 0; i < request.messages.size();) {
      const std::string_view role = AnthropicWireRole(request.messages[i].role);
      std::size_t run_end = i + 1;
      while (run_end < request.messages.size() &&
             AnthropicWireRole(request.messages[run_end].role) == role) {
        ++run_end;
      }
      w.BeginObject();
      w.Field("role", role);
      w.BeginArray("content");
      for (std::size_t j = i; j < run_end; ++j) {
        WriteAnthropicMessageBlocks(w, request.messages[j], retention,
                                    breakpoints.contains(j));
      }
      w.EndArray();
      w.EndObject();
      i = run_end;
    }
    w.EndArray();
    w.EndObject();
    return FinishRequestJson(w, "Anthropic");
  }
};

}  // namespace

namespace detail {

std::unique_ptr<InternalProviderAdapter> CreateAnthropicProtocolAdapter(
    pike::HttpClient& http, ProtocolAdapterConfig config) {
  return std::make_unique<StreamingProtocolAdapter<AnthropicProtocolTraits>>(
      http, std::move(config));
}

}  // namespace detail

}  // namespace pike::ai
