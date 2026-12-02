#include "AdapterCommon.hpp"
#include "pike/ai/AnthropicAdapter.hpp"
#include "pike/ai/GeminiAdapter.hpp"
#include "pike/ai/OpenAiCompatAdapter.hpp"
#include "pike/ai/OpenAiResponsesAdapter.hpp"
#include "OpenAiStreamDecoder.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike_json/JsonWrite.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::ai {
namespace {

constexpr std::string_view kRedactedThinkingPrefix = "redacted_thinking:";

// --- Shared glz::generic helpers ---

std::optional<std::string> FindStr(const glz::generic::object_t& obj,
                                   std::string_view key) {
  if (const auto it = obj.find(key);
      it != obj.end() && it->second.is_string()) {
    return it->second.get<std::string>();
  }
  return std::nullopt;
}

const glz::generic::object_t* FindObj(const glz::generic::object_t& obj,
                                      std::string_view key) {
  if (const auto it = obj.find(key);
      it != obj.end() && it->second.is_object()) {
    return &it->second.get_object();
  }
  return nullptr;
}

std::optional<std::int64_t> FindInt64(const glz::generic::object_t& obj,
                                      std::string_view key) {
  if (const auto it = obj.find(key);
      it != obj.end() && it->second.is_number()) {
    return static_cast<std::int64_t>(it->second.get<double>());
  }
  return std::nullopt;
}

bool FindBool(const glz::generic::object_t& obj, std::string_view key) {
  const auto it = obj.find(key);
  return it != obj.end() && it->second.is_boolean() && it->second.get<bool>();
}

glz::generic ParseObjectOrEmpty(std::string_view json,
                                bool set_type_object = false) {
  glz::generic out = glz::generic::object_t{};
  if (!json.empty() && !glz::read_json(out, json) && out.is_object()) {
    return out;
  }
  out = glz::generic::object_t{};
  if (set_type_object) out.get_object()["type"] = "object";
  return out;
}

pike::Result<std::string> SerializeRoot(glz::generic::object_t&& root,
                                        std::string_view label) {
  std::string body;
  glz::generic val = std::move(root);
  if (const auto ec = pike::json::Write(val, body)) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "Failed to serialize " + std::string{label} +
                          " request JSON: " + glz::format_error(ec, body));
  }
  return body;
}

// Encodes `msg.content_blocks` (prepending `msg.content` as a text part if
// missing) or falls back to `msg.content` string.
template <typename PartFn, typename TextPartFn>
glz::generic EncodeToolContent(const ModelMessage& msg, const PartFn& make_part,
                               const TextPartFn& make_text_part) {
  if (msg.content_blocks.empty()) {
    glz::generic out;
    out = msg.content;
    return out;
  }
  glz::generic::array_t parts;
  bool has_text = false;
  for (const ContentBlock& cb : msg.content_blocks) {
    if (std::holds_alternative<TextBlock>(cb)) has_text = true;
    parts.push_back(make_part(cb));
  }
  if (!has_text && !msg.content.empty()) {
    parts.insert(parts.begin(), make_text_part(msg.content));
  }
  glz::generic out;
  out.data = std::move(parts);
  return out;
}

// --- Shared SSE Stream Decoder Base & HTTP Launch Helper ---

class StreamDecoderBase {
 public:
  StreamDecoderBase(ProviderAdapter::EventCallback on_event,
                    std::optional<ModelPricing> pricing,
                    std::size_t max_buffer_bytes)
      : on_event_(std::move(on_event)),
        pricing_(std::move(pricing)),
        max_buffer_bytes_(max_buffer_bytes) {}

  [[nodiscard]] bool emitted_any() const noexcept { return emitted_any_; }

 protected:
  void Emit(const StreamEvent& ev) {
    emitted_any_ = true;
    if (on_event_) on_event_(ev);
  }

  pike::Result<glz::generic> ParseSseJson(std::string_view data,
                                          std::string_view label) const {
    glz::generic doc{};
    if (const auto ec = glz::read_json(doc, data); ec || !doc.is_object()) {
      return std::unexpected(pike::MakeError(pike::ErrorCode::kParseError,
                                             "Malformed " + std::string{label} +
                                                 " SSE JSON payload: " +
                                                 glz::format_error(ec, data))
                                 .WithPartialOutputEmitted(emitted_any_));
    }
    return doc;
  }

  pike::Status ConsumeToolBytes(std::size_t extra, std::string_view what) {
    if (buffered_tool_bytes_ > max_buffer_bytes_ ||
        extra > max_buffer_bytes_ - buffered_tool_bytes_) {
      return pike::Fail(pike::ErrorCode::kProtocolError,
                        std::string{what} +
                            " exceeded maximum buffer size of " +
                            std::to_string(max_buffer_bytes_) + " bytes")
          .WithPartialOutputEmitted(emitted_any_);
    }
    buffered_tool_bytes_ += extra;
    return pike::Ok();
  }

  pike::Status FinalizeCommon() {
    if (!completed_tools_.empty() && finish_reason_ == FinishReason::kStop) {
      finish_reason_ = FinishReason::kToolCalls;
    }
    for (const ToolCall& tc : completed_tools_) Emit(tc);
    completed_tools_.clear();
    if (saw_usage_) {
      detail::ApplyPricingFallback(usage_, pricing_);
      Emit(usage_);
    }
    Emit(StreamFinished{.reason = finish_reason_});
    return pike::Ok();
  }

  ProviderAdapter::EventCallback on_event_;
  std::optional<ModelPricing> pricing_;
  std::size_t max_buffer_bytes_{SseParser::kDefaultMaxBufferBytes};
  std::size_t buffered_tool_bytes_{0};
  std::vector<ToolCall> completed_tools_{};
  TokenUsage usage_{};
  bool saw_usage_{false};
  FinishReason finish_reason_{FinishReason::kStop};
  bool emitted_any_{false};
  bool finished_{false};
};

template <typename Config>
pike::HttpRequest MakeSseRequest(const Config& cfg, std::string url,
                                 std::string body,
                                 std::string_view auth_header_name,
                                 std::string auth_header_val,
                                 std::vector<pike::HttpHeader> extra = {}) {
  pike::HttpRequest req;
  req.method = "POST";
  req.url = std::move(url);
  req.connect_timeout = cfg.connect_timeout;
  req.total_timeout = cfg.total_timeout;
  req.idle_timeout = cfg.idle_timeout;
  if (!auth_header_val.empty()) {
    req.headers.push_back(
        {std::string{auth_header_name}, std::move(auth_header_val)});
  }
  for (auto& h : extra) req.headers.push_back(std::move(h));
  req.headers.push_back({"content-type", "application/json"});
  req.headers.push_back({"accept", "text/event-stream"});
  for (const auto& [k, v] : cfg.extra_headers) req.headers.push_back({k, v});
  req.body = std::move(body);
  return req;
}

template <typename Decoder>
pike::Result<pike::OpId> LaunchDecoderStream(
    detail::ActiveHttpStreams& streams, pike::HttpRequest req,
    std::string provider_name, std::size_t max_sse_buf,
    std::shared_ptr<Decoder> decoder, ProviderAdapter::EventCallback on_event,
    ProviderAdapter::CompletionCallback on_complete) {
  return streams.StartSseStream(
      std::move(req), std::move(provider_name), std::move(on_event),
      [decoder](const SseParser::Event& ev) {
        return decoder->FeedSseEvent(ev);
      },
      [decoder]() { return decoder->Finalize(); },
      [decoder, cb = std::move(on_complete)](pike::Status st) mutable {
        if (!st.has_value() && decoder->emitted_any()) {
          st.error().partial_output_emitted = true;
        }
        if (cb) cb(std::move(st));
      },
      max_sse_buf);
}

// ============================================================================
// Anthropic Messages API
// ============================================================================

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

  pike::Status FeedSseEvent(const SseParser::Event& sse) {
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

// ============================================================================
// OpenAI Responses API
// ============================================================================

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

glz::generic MakeResponsesTextPart(std::string_view type,
                                   std::string_view text) {
  glz::generic::object_t obj;
  obj["type"] = std::string{type};
  obj["text"] = std::string{text};
  return obj;
}

glz::generic BuildResponsesInputPart(const ContentBlock& block) {
  return std::visit(
      pike::Overloaded{
          [](const TextBlock& t) {
            return MakeResponsesTextPart("input_text", t.text);
          },
          [](const ImageBlock& img) -> glz::generic {
            const std::string mime =
                img.mime_type.empty() ? "image/png" : img.mime_type;
            glz::generic::object_t obj;
            obj["type"] = "input_image";
            obj["image_url"] = "data:" + mime + ";base64," + img.data;
            return obj;
          },
      },
      block);
}

void AppendResponsesMessage(const ModelMessage& msg,
                            glz::generic::array_t& items) {
  if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
    glz::generic::object_t item;
    item["type"] = "message";
    item["role"] = msg.role == MessageRole::kSystem ? "developer" : "user";
    glz::generic::array_t content;
    if (!msg.content_blocks.empty()) {
      for (const ContentBlock& cb : msg.content_blocks) {
        content.push_back(BuildResponsesInputPart(cb));
      }
    } else {
      content.push_back(MakeResponsesTextPart("input_text", msg.content));
    }
    item["content"].data = std::move(content);
    items.push_back(std::move(item));
    return;
  }
  if (msg.role == MessageRole::kTool) {
    glz::generic::object_t item;
    item["type"] = "function_call_output";
    item["call_id"] = msg.tool_call_id;
    item["output"] =
        EncodeToolContent(msg, BuildResponsesInputPart, [](std::string_view t) {
          return MakeResponsesTextPart("input_text", t);
        });
    items.push_back(std::move(item));
    return;
  }
  if (msg.role != MessageRole::kAssistant) return;

  glz::generic::array_t text_parts;
  auto flush_text = [&]() {
    if (text_parts.empty()) return;
    glz::generic::object_t m;
    m["type"] = "message";
    m["role"] = "assistant";
    m["content"].data = std::move(text_parts);
    text_parts.clear();
    items.push_back(std::move(m));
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
                     glz::generic::object_t r;
                     r["type"] = "reasoning";
                     r["encrypted_content"] = th.signature;
                     glz::generic::array_t summary;
                     if (!th.thinking.empty()) {
                       summary.push_back(
                           MakeResponsesTextPart("summary_text", th.thinking));
                     }
                     r["summary"].data = std::move(summary);
                     items.push_back(std::move(r));
                   },
                   [&](const TextBlock& t) {
                     if (!t.text.empty()) {
                       text_parts.push_back(
                           MakeResponsesTextPart("output_text", t.text));
                     }
                   },
                   [&](const ToolUseBlock& tu) {
                     flush_text();
                     glz::generic::object_t fc;
                     fc["type"] = "function_call";
                     fc["call_id"] = tu.id;
                     fc["name"] = tu.name;
                     fc["arguments"] =
                         tu.input_json.empty() ? "{}" : tu.input_json;
                     items.push_back(std::move(fc));
                   },
               },
               block);
  }
  flush_text();
}

class OpenAiResponsesStreamDecoder final : public StreamDecoderBase {
 public:
  using StreamDecoderBase::StreamDecoderBase;

  pike::Status FeedSseEvent(const SseParser::Event& sse) {
    if (sse.data.empty() || sse.data == "[DONE]") return pike::Ok();
    PIKE_ASSIGN_OR_RETURN(glz::generic doc,
                          ParseSseJson(sse.data, "OpenAI Responses"));
    const auto& obj = doc.get_object();
    const std::string type = FindStr(obj, "type").value_or(sse.name);

    if (type == "error") {
      const auto* e = FindObj(obj, "error");
      return FailInnerError(e ? *e : obj);
    }
    if (type == "response.failed") {
      if (const auto* r = FindObj(obj, "response")) {
        if (const auto* e = FindObj(*r, "error")) return FailInnerError(*e);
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
      const auto* it = FindObj(obj, "item");
      if (it != nullptr &&
          FindStr(*it, "type").value_or("") == "function_call") {
        auto& fc = calls_[idx];
        if (auto cid = FindStr(*it, "call_id"))
          fc.id = std::move(*cid);
        else if (auto id = FindStr(*it, "id"))
          fc.id = std::move(*id);
        if (auto nm = FindStr(*it, "name")) fc.name = std::move(*nm);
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
      if (const auto* r = FindObj(obj, "response")) {
        if (const auto* u = FindObj(*r, "usage")) ParseUsage(*u);
        if (const auto* inc = FindObj(*r, "incomplete_details")) {
          const std::string reason = FindStr(*inc, "reason").value_or("");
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

  pike::Status FailInnerError(const glz::generic::object_t& e) const {
    const std::string code =
        FindStr(e, "code").value_or(FindStr(e, "type").value_or(""));
    const std::string msg =
        FindStr(e, "message").value_or("OpenAI Responses stream error");
    return std::unexpected(
        detail::ClassifyStreamErrorFields(code, msg, "OpenAI")
            .WithPartialOutputEmitted(emitted_any_));
  }

  pike::Status HandleItemDone(const glz::generic::object_t& obj) {
    const auto idx =
        static_cast<std::size_t>(FindInt64(obj, "output_index").value_or(0));
    const auto* it = FindObj(obj, "item");
    if (it == nullptr) return pike::Ok();
    const std::string itype = FindStr(*it, "type").value_or("");
    if (itype == "reasoning") {
      if (const auto sig = FindStr(*it, "encrypted_content");
          sig && !sig->empty()) {
        Emit(ThinkingSignature{.signature = *sig});
      }
    } else if (itype == "function_call") {
      auto& fc = calls_[idx];
      if (auto cid = FindStr(*it, "call_id")) fc.id = std::move(*cid);
      if (auto nm = FindStr(*it, "name")) fc.name = std::move(*nm);
      if (auto args = FindStr(*it, "arguments"); args && !args->empty()) {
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

  void ParseUsage(const glz::generic::object_t& u) {
    saw_usage_ = true;
    const std::int64_t total_in = FindInt64(u, "input_tokens").value_or(0);
    if (const auto v = FindInt64(u, "output_tokens")) usage_.output = *v;
    std::int64_t cached = 0;
    if (const auto* d = FindObj(u, "input_tokens_details")) {
      cached = FindInt64(*d, "cached_tokens").value_or(0);
    }
    if (const auto* d = FindObj(u, "output_tokens_details")) {
      if (const auto r = FindInt64(*d, "reasoning_tokens"))
        usage_.reasoning = r;
    }
    usage_.cache_read = cached;
    usage_.input = std::max<std::int64_t>(0, total_in - cached);
  }

  std::map<std::size_t, PendingCall> calls_{};
};

// ============================================================================
// Gemini generateContent API
// ============================================================================

std::int32_t GeminiThinkingBudget(ThinkingLevel level) noexcept {
  static constexpr std::array<std::int32_t, 7> kBudgets = {
      0, 1024, 2048, 8192, 16384, 24576, 24576};
  const auto i = static_cast<std::size_t>(level);
  return i < kBudgets.size() ? kBudgets[i] : 0;
}

std::string NormalizeGeminiModelId(std::string_view model) {
  std::string bare = detail::StripProviderPrefix(model, "gemini");
  bare = detail::StripProviderPrefix(bare, "google");
  if (bare.starts_with("models/")) bare.erase(0, 7);
  return bare;
}

void SanitizeGeminiSchema(glz::generic& node) {
  if (node.is_object()) {
    auto& obj = node.get_object();
    obj.erase("$schema");
    obj.erase("additionalProperties");
    for (auto& [k, v] : obj) {
      (void)k;
      SanitizeGeminiSchema(v);
    }
  } else if (node.is_array()) {
    for (auto& el : node.get_array()) SanitizeGeminiSchema(el);
  }
}

glz::generic BuildGeminiUserPart(const ContentBlock& block) {
  return std::visit(pike::Overloaded{
                        [](const TextBlock& t) -> glz::generic {
                          glz::generic::object_t obj;
                          obj["text"] = t.text;
                          if (!t.signature.empty())
                            obj["thoughtSignature"] = t.signature;
                          return obj;
                        },
                        [](const ImageBlock& img) -> glz::generic {
                          glz::generic::object_t data;
                          data["mimeType"] = img.mime_type.empty()
                                                 ? "image/png"
                                                 : img.mime_type;
                          data["data"] = img.data;
                          glz::generic::object_t obj;
                          obj["inlineData"].data = std::move(data);
                          return obj;
                        },
                    },
                    block);
}

glz::generic::array_t BuildGeminiAssistantParts(const ModelMessage& msg) {
  glz::generic::array_t parts;
  std::string pending_sig;
  bool attached_sig = false;
  for (const AssistantBlock& b : msg.blocks) {
    std::visit(pike::Overloaded{
                   [&](const ThinkingBlock& th) {
                     if (!th.thinking.empty()) {
                       glz::generic::object_t p;
                       p["thought"] = true;
                       p["text"] = th.thinking;
                       if (!th.signature.empty()) {
                         p["thoughtSignature"] = th.signature;
                         attached_sig = true;
                       }
                       parts.push_back(std::move(p));
                     } else if (!th.signature.empty()) {
                       pending_sig = th.signature;
                     }
                   },
                   [&](const TextBlock& t) {
                     if (t.text.empty() && t.signature.empty()) return;
                     glz::generic::object_t p;
                     p["text"] = t.text;
                     if (!t.signature.empty()) {
                       p["thoughtSignature"] = t.signature;
                       attached_sig = true;
                     } else if (!pending_sig.empty() && !attached_sig) {
                       p["thoughtSignature"] = pending_sig;
                       attached_sig = true;
                     }
                     parts.push_back(std::move(p));
                   },
                   [&](const ToolUseBlock& tu) {
                     glz::generic::object_t fc;
                     if (!tu.id.empty()) fc["id"] = tu.id;
                     fc["name"] = tu.name;
                     fc["args"] = ParseObjectOrEmpty(tu.input_json);
                     glz::generic::object_t p;
                     p["functionCall"].data = std::move(fc);
                     if (!pending_sig.empty() && !attached_sig) {
                       p["thoughtSignature"] = pending_sig;
                       attached_sig = true;
                     }
                     parts.push_back(std::move(p));
                   },
               },
               b);
  }
  if (parts.empty()) {
    glz::generic::object_t p;
    p["text"] = msg.content;
    parts.push_back(std::move(p));
  }
  return parts;
}

class GeminiStreamDecoder final : public StreamDecoderBase {
 public:
  using StreamDecoderBase::StreamDecoderBase;

  pike::Status FeedSseEvent(const SseParser::Event& sse) {
    if (sse.data.empty() || sse.data == "[DONE]") return pike::Ok();
    PIKE_ASSIGN_OR_RETURN(glz::generic doc, ParseSseJson(sse.data, "Gemini"));
    const auto& obj = doc.get_object();
    if (const auto* e = FindObj(obj, "error")) {
      return std::unexpected(
          detail::ClassifyStreamErrorFields(
              FindStr(*e, "status").value_or(""),
              FindStr(*e, "message").value_or("Gemini stream error"), "Gemini")
              .WithPartialOutputEmitted(emitted_any_));
    }
    if (const auto* u = FindObj(obj, "usageMetadata")) {
      saw_usage_ = true;
      const std::int64_t prompt = FindInt64(*u, "promptTokenCount").value_or(0);
      const std::int64_t cands =
          FindInt64(*u, "candidatesTokenCount").value_or(0);
      const std::int64_t cached =
          FindInt64(*u, "cachedContentTokenCount").value_or(0);
      const std::int64_t thoughts =
          FindInt64(*u, "thoughtsTokenCount").value_or(0);
      usage_.cache_read = cached;
      usage_.input = std::max<std::int64_t>(0, prompt - cached);
      usage_.reasoning = thoughts;
      usage_.output = cands + thoughts;
    }
    const auto cit = obj.find("candidates");
    if (cit != obj.end() && cit->second.is_array() &&
        !cit->second.get_array().empty() &&
        cit->second.get_array().front().is_object()) {
      const auto& cobj = cit->second.get_array().front().get_object();
      if (const auto* content = FindObj(cobj, "content")) {
        if (const auto pit = content->find("parts");
            pit != content->end() && pit->second.is_array()) {
          for (const glz::generic& p : pit->second.get_array()) {
            if (p.is_object()) PIKE_TRY(ProcessPart(p.get_object()));
          }
        }
      }
      if (const auto fr = FindStr(cobj, "finishReason")) {
        if (*fr == "MAX_TOKENS")
          finish_reason_ = FinishReason::kLength;
        else if (*fr == "SAFETY" || *fr == "RECITATION" || *fr == "BLOCKLIST" ||
                 *fr == "PROHIBITED_CONTENT" || *fr == "SPII") {
          finish_reason_ = FinishReason::kContentFilter;
        } else {
          finish_reason_ = FinishReason::kStop;
        }
      }
    }
    return pike::Ok();
  }

  pike::Status Finalize() {
    if (finished_) return pike::Ok();
    finished_ = true;
    return FinalizeCommon();
  }

 private:
  pike::Status ProcessPart(const glz::generic::object_t& pobj) {
    const bool is_thought = FindBool(pobj, "thought");
    const std::string sig = FindStr(pobj, "thoughtSignature").value_or("");
    if (const auto* fc = FindObj(pobj, "functionCall")) {
      if (!sig.empty()) Emit(ThinkingSignature{.signature = sig});
      std::string name = FindStr(*fc, "name").value_or("");
      std::string call_id = FindStr(*fc, "id").value_or(
          "gemini_call_" + std::to_string(next_call_seq_++));
      std::string args = "{}";
      if (const auto ait = fc->find("args"); ait != fc->end()) {
        std::string dumped;
        if (!pike::json::Write(ait->second, dumped)) args = std::move(dumped);
      }
      PIKE_TRY(ConsumeToolBytes(args.size(),
                                "Gemini stream functionCall arguments"));
      const std::size_t idx = completed_tools_.size();
      Emit(ToolCallDelta{.index = idx,
                         .id = call_id,
                         .name = name,
                         .arguments_fragment = args});
      completed_tools_.push_back(ToolCall{
          .id = std::move(call_id),
          .name = std::move(name),
          .arguments = std::move(args),
      });
      return pike::Ok();
    }
    if (const auto piece = FindStr(pobj, "text")) {
      if (is_thought) {
        if (!piece->empty()) Emit(ReasoningDelta{.text = *piece});
        if (!sig.empty()) Emit(ThinkingSignature{.signature = sig});
      } else {
        if (!piece->empty()) Emit(TextDelta{.text = *piece});
        if (!sig.empty()) Emit(TextSignature{.signature = sig});
      }
      return pike::Ok();
    }
    if (!sig.empty()) Emit(ThinkingSignature{.signature = sig});
    return pike::Ok();
  }

  std::size_t next_call_seq_{1};
};

// ============================================================================
// OpenAI Chat Completions (Compatible) API
// ============================================================================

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
    mobj["content"] =
        EncodeToolContent(msg, BuildCompatContentPart, MakeCompatTextPart);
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

}  // namespace

// ============================================================================
// Adapter Pimpl Definitions & Public Methods
// ============================================================================

// NOLINTBEGIN(bugprone-macro-parentheses)
#define PIKE_DEFINE_ADAPTER_BOILERPLATE(AdapterClass)                       \
  struct AdapterClass::Impl {                                               \
    Impl(pike::HttpClient& http_ref, Config cfg)                            \
        : config(std::move(cfg)), streams(http_ref) {}                      \
    Config config;                                                          \
    detail::ActiveHttpStreams streams;                                      \
  };                                                                        \
  AdapterClass::AdapterClass(pike::HttpClient& http, Config config)         \
      : impl_(std::make_unique<Impl>(http, std::move(config))) {}           \
  AdapterClass::~AdapterClass() = default;                                  \
  AdapterClass::AdapterClass(AdapterClass&&) noexcept = default;            \
  AdapterClass& AdapterClass::operator=(AdapterClass&&) noexcept = default; \
  bool AdapterClass::Cancel(pike::OpId op) { return impl_->streams.Cancel(op); }

PIKE_DEFINE_ADAPTER_BOILERPLATE(AnthropicAdapter)
PIKE_DEFINE_ADAPTER_BOILERPLATE(OpenAiResponsesAdapter)
PIKE_DEFINE_ADAPTER_BOILERPLATE(GeminiAdapter)
PIKE_DEFINE_ADAPTER_BOILERPLATE(OpenAiCompatAdapter)

#undef PIKE_DEFINE_ADAPTER_BOILERPLATE
// NOLINTEND(bugprone-macro-parentheses)

// --- AnthropicAdapter ---

namespace {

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
      tr["content"] = EncodeToolContent(msg, BuildAnthropicContentBlock,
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

}  // namespace

pike::Result<pike::OpId> AnthropicAdapter::StartStream(
    const InferenceRequest& request, EventCallback on_event,
    CompletionCallback on_complete) {
  if (impl_->config.require_api_key && impl_->config.api_key.empty()) {
    return pike::Fail(
        pike::ErrorCode::kAuthError,
        "Missing Anthropic API key: set ANTHROPIC_API_KEY or configure "
        "providers.anthropic.api_key_env in config.json");
  }
  PIKE_ASSIGN_OR_RETURN(std::string body, EncodeAnthropicRequestJson(request));
  std::vector<pike::HttpHeader> extra = {
      {"anthropic-version", impl_->config.anthropic_version}};
  if (request.cache.retention == CacheRetention::kLong) {
    extra.push_back({"anthropic-beta", "extended-cache-ttl-2025-04-11"});
  }
  auto req = MakeSseRequest(
      impl_->config,
      detail::BuildEndpointUrl(impl_->config.base_url,
                               "https://api.anthropic.com", "/v1", "/messages"),
      std::move(body), "x-api-key", impl_->config.api_key, std::move(extra));
  auto dec = std::make_shared<AnthropicStreamDecoder>(
      on_event, impl_->config.pricing, impl_->config.max_sse_buffer_bytes);
  return LaunchDecoderStream(impl_->streams, std::move(req), "Anthropic",
                             impl_->config.max_sse_buffer_bytes, std::move(dec),
                             std::move(on_event), std::move(on_complete));
}

// --- OpenAiResponsesAdapter ---

namespace {

pike::Result<std::string> EncodeOpenAiResponsesRequestJson(
    const InferenceRequest& request) {
  const std::string bare = detail::StripProviderPrefix(request.model, "openai");
  if (bare.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "OpenAiResponsesAdapter requires a non-empty model id");
  }
  glz::generic::object_t root;
  root["model"] = bare;
  root["store"] = false;
  root["stream"] = true;
  glz::generic::array_t inc;
  inc.push_back("reasoning.encrypted_content");
  root["include"].data = std::move(inc);
  if (!request.system.empty()) root["instructions"] = request.system;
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
  if (const std::string_view eff = ResponsesReasoningEffort(request.thinking);
      !eff.empty()) {
    glz::generic::object_t r;
    r["effort"] = std::string{eff};
    r["summary"] = "auto";
    root["reasoning"].data = std::move(r);
  } else if (request.sampling.temperature.has_value()) {
    root["temperature"] = *request.sampling.temperature;
  }
  if (!request.tools.empty()) {
    glz::generic::array_t arr;
    arr.reserve(request.tools.size());
    for (const ToolSchema& t : request.tools) {
      glz::generic::object_t tobj;
      tobj["type"] = "function";
      tobj["name"] = t.name;
      if (!t.description.empty()) tobj["description"] = t.description;
      tobj["parameters"] = ParseObjectOrEmpty(t.parameters_json, true);
      arr.push_back(std::move(tobj));
    }
    root["tools"].data = std::move(arr);
  }
  glz::generic::array_t input;
  for (const ModelMessage& msg : request.messages) {
    AppendResponsesMessage(msg, input);
  }
  root["input"].data = std::move(input);
  return SerializeRoot(std::move(root), "OpenAI Responses");
}

}  // namespace

pike::Result<pike::OpId> OpenAiResponsesAdapter::StartStream(
    const InferenceRequest& request, EventCallback on_event,
    CompletionCallback on_complete) {
  if (impl_->config.require_api_key && impl_->config.api_key.empty()) {
    return pike::Fail(pike::ErrorCode::kAuthError,
                      "Missing OpenAI API key: set OPENAI_API_KEY or configure "
                      "providers.openai.api_key_env in config.json");
  }
  PIKE_ASSIGN_OR_RETURN(std::string body,
                        EncodeOpenAiResponsesRequestJson(request));
  const std::string auth =
      impl_->config.api_key.empty() ? "" : ("Bearer " + impl_->config.api_key);
  auto req = MakeSseRequest(
      impl_->config,
      detail::BuildEndpointUrl(impl_->config.base_url, "https://api.openai.com",
                               "/v1", "/responses"),
      std::move(body), "authorization", auth);
  auto dec = std::make_shared<OpenAiResponsesStreamDecoder>(
      on_event, impl_->config.pricing, impl_->config.max_sse_buffer_bytes);
  return LaunchDecoderStream(impl_->streams, std::move(req), "OpenAI",
                             impl_->config.max_sse_buffer_bytes, std::move(dec),
                             std::move(on_event), std::move(on_complete));
}

// --- GeminiAdapter ---

namespace {

pike::Result<std::string> EncodeGeminiRequestJson(
    const InferenceRequest& request) {
  if (NormalizeGeminiModelId(request.model).empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "GeminiAdapter requires a non-empty model id");
  }
  glz::generic::object_t root;
  if (!request.system.empty()) {
    glz::generic::object_t tp;
    tp["text"] = request.system;
    glz::generic::array_t parts;
    parts.push_back(std::move(tp));
    glz::generic::object_t si;
    si["parts"].data = std::move(parts);
    root["systemInstruction"].data = std::move(si);
  }
  if (!request.tools.empty()) {
    glz::generic::array_t decls;
    decls.reserve(request.tools.size());
    for (const ToolSchema& t : request.tools) {
      glz::generic params = ParseObjectOrEmpty(t.parameters_json, true);
      SanitizeGeminiSchema(params);
      glz::generic::object_t d;
      d["name"] = t.name;
      if (!t.description.empty()) d["description"] = t.description;
      d["parameters"] = std::move(params);
      decls.push_back(std::move(d));
    }
    glz::generic::object_t grp;
    grp["functionDeclarations"].data = std::move(decls);
    glz::generic::array_t arr;
    arr.push_back(std::move(grp));
    root["tools"].data = std::move(arr);
  }
  glz::generic::object_t gen;
  if (request.sampling.temperature.has_value()) {
    gen["temperature"] = *request.sampling.temperature;
  }
  if (request.sampling.max_tokens.has_value()) {
    gen["maxOutputTokens"] = *request.sampling.max_tokens;
  }
  if (const std::int32_t budget = GeminiThinkingBudget(request.thinking);
      budget > 0) {
    glz::generic::object_t tc;
    tc["includeThoughts"] = true;
    tc["thinkingBudget"] = budget;
    gen["thinkingConfig"].data = std::move(tc);
  }
  if (!gen.empty()) root["generationConfig"].data = std::move(gen);

  std::unordered_map<std::string, std::string> names_by_id;
  for (const ModelMessage& m : request.messages) {
    for (const AssistantBlock& b : m.blocks) {
      if (const auto* tu = std::get_if<ToolUseBlock>(&b);
          tu != nullptr && !tu->id.empty() && !tu->name.empty()) {
        names_by_id[tu->id] = tu->name;
      }
    }
  }
  struct RoleParts {
    std::string role{};
    glz::generic::array_t parts{};
  };
  std::vector<RoleParts> contents;
  auto append = [&](std::string role, glz::generic::array_t parts) {
    if (parts.empty()) return;
    if (!contents.empty() && contents.back().role == role) {
      for (auto& p : parts) contents.back().parts.push_back(std::move(p));
      return;
    }
    contents.push_back({std::move(role), std::move(parts)});
  };
  for (const ModelMessage& msg : request.messages) {
    if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
      glz::generic::array_t parts;
      if (!msg.content_blocks.empty()) {
        for (const auto& cb : msg.content_blocks) {
          parts.push_back(BuildGeminiUserPart(cb));
        }
      } else {
        glz::generic::object_t p;
        p["text"] = msg.content;
        parts.push_back(std::move(p));
      }
      append("user", std::move(parts));
    } else if (msg.role == MessageRole::kTool) {
      glz::generic::array_t parts;
      const auto it = names_by_id.find(msg.tool_call_id);
      glz::generic::object_t payload;
      payload["output"] = msg.content;
      glz::generic::object_t fr;
      if (!msg.tool_call_id.empty()) fr["id"] = msg.tool_call_id;
      fr["name"] = (it != names_by_id.end()) ? it->second : "tool";
      fr["response"].data = std::move(payload);
      glz::generic::object_t fp;
      fp["functionResponse"].data = std::move(fr);
      parts.push_back(std::move(fp));
      for (const auto& cb : msg.content_blocks) {
        if (std::holds_alternative<ImageBlock>(cb)) {
          parts.push_back(BuildGeminiUserPart(cb));
        }
      }
      append("user", std::move(parts));
    } else if (msg.role == MessageRole::kAssistant) {
      append("model", BuildGeminiAssistantParts(msg));
    }
  }
  glz::generic::array_t carr;
  carr.reserve(contents.size());
  for (auto& rp : contents) {
    glz::generic::object_t cobj;
    cobj["role"].data = std::move(rp.role);
    cobj["parts"].data = std::move(rp.parts);
    carr.push_back(std::move(cobj));
  }
  root["contents"].data = std::move(carr);
  return SerializeRoot(std::move(root), "Gemini");
}

}  // namespace

pike::Result<pike::OpId> GeminiAdapter::StartStream(
    const InferenceRequest& request, EventCallback on_event,
    CompletionCallback on_complete) {
  if (impl_->config.require_api_key && impl_->config.api_key.empty()) {
    return pike::Fail(
        pike::ErrorCode::kAuthError,
        "Missing Gemini API key: set GEMINI_API_KEY or GOOGLE_API_KEY, or "
        "configure providers.gemini.api_key_env in config.json");
  }
  const std::string bare = NormalizeGeminiModelId(request.model);
  PIKE_ASSIGN_OR_RETURN(std::string body, EncodeGeminiRequestJson(request));
  auto req = MakeSseRequest(
      impl_->config,
      detail::BuildEndpointUrl(
          impl_->config.base_url, "https://generativelanguage.googleapis.com",
          "/v1beta", "/models/" + bare + ":streamGenerateContent?alt=sse"),
      std::move(body), "x-goog-api-key", impl_->config.api_key);
  auto dec = std::make_shared<GeminiStreamDecoder>(
      on_event, impl_->config.pricing, impl_->config.max_sse_buffer_bytes);
  return LaunchDecoderStream(impl_->streams, std::move(req), "Gemini",
                             impl_->config.max_sse_buffer_bytes, std::move(dec),
                             std::move(on_event), std::move(on_complete));
}

// --- OpenAiCompatAdapter ---

namespace {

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

}  // namespace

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
      EncodeOpenAiCompatRequestJson(request, impl_->config.provider_name));
  const std::string auth =
      impl_->config.api_key.empty() ? "" : ("Bearer " + impl_->config.api_key);
  auto req =
      MakeSseRequest(impl_->config,
                     detail::BuildEndpointUrl(impl_->config.base_url,
                                              "https://openrouter.ai/api/v1",
                                              "/v1", "/chat/completions"),
                     std::move(body), "authorization", auth);

  struct CompatDecoder {
    std::shared_ptr<bool> emitted{std::make_shared<bool>(false)};
    OpenAiStreamDecoder inner;
    CompatDecoder(EventCallback cb, std::optional<ModelPricing> pricing,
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
    pike::Status FeedSseEvent(const SseParser::Event& ev) {
      return inner.FeedSseEvent(ev);
    }
    pike::Status Finalize() noexcept { return pike::Ok(); }
    [[nodiscard]] bool emitted_any() const noexcept { return *emitted; }
  };

  auto dec = std::make_shared<CompatDecoder>(
      on_event, impl_->config.pricing, impl_->config.max_sse_buffer_bytes);
  return LaunchDecoderStream(impl_->streams, std::move(req),
                             impl_->config.provider_name,
                             impl_->config.max_sse_buffer_bytes, std::move(dec),
                             std::move(on_event), std::move(on_complete));
}

}  // namespace pike::ai
