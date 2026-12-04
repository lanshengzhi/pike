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

using detail::FindInt64;
using detail::FindObj;
using detail::FindStr;
using detail::FinishRequestJson;
using detail::ProtocolAdapterConfig;
using detail::StreamDecoderBase;
using detail::StreamingProtocolAdapter;
using detail::WriteObjectFieldOrEmpty;
using detail::WriteToolContentField;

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

void WriteResponsesTextPart(pike::json::Writer& w, std::string_view type,
                            std::string_view text) {
  w.BeginObject();
  w.Field("type", type);
  w.Field("text", text);
  w.EndObject();
}

void WriteResponsesInputPart(pike::json::Writer& w, const ContentBlock& block) {
  std::visit(pike::Overloaded{
                 [&](const TextBlock& t) {
                   WriteResponsesTextPart(w, "input_text", t.text);
                 },
                 [&](const ImageBlock& img) {
                   const std::string_view mime =
                       img.mime_type.empty() ? std::string_view{"image/png"}
                                             : std::string_view{img.mime_type};
                   w.BeginObject();
                   w.Field("type", "input_image");
                   w.Field("image_url",
                           "data:" + std::string{mime} + ";base64," + img.data);
                   w.EndObject();
                 },
             },
             block);
}

void WriteResponsesMessage(pike::json::Writer& w, const ModelMessage& msg) {
  if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
    w.BeginObject();
    w.Field("type", "message");
    w.Field("role", msg.role == MessageRole::kSystem ? "developer" : "user");
    w.BeginArray("content");
    if (!msg.content_blocks.empty()) {
      for (const ContentBlock& cb : msg.content_blocks) {
        WriteResponsesInputPart(w, cb);
      }
    } else {
      WriteResponsesTextPart(w, "input_text", msg.content);
    }
    w.EndArray();
    w.EndObject();
    return;
  }
  if (msg.role == MessageRole::kTool) {
    w.BeginObject();
    w.Field("type", "function_call_output");
    w.Field("call_id", msg.tool_call_id);
    WriteToolContentField(w, "output", msg, WriteResponsesInputPart,
                          [](pike::json::Writer& wr, std::string_view text) {
                            WriteResponsesTextPart(wr, "input_text", text);
                          });
    w.EndObject();
    return;
  }
  if (msg.role != MessageRole::kAssistant) return;

  bool in_text_msg = false;
  auto open_text = [&]() {
    if (!in_text_msg) {
      w.BeginObject();
      w.Field("type", "message");
      w.Field("role", "assistant");
      w.BeginArray("content");
      in_text_msg = true;
    }
  };
  auto flush_text = [&]() {
    if (in_text_msg) {
      w.EndArray();
      w.EndObject();
      in_text_msg = false;
    }
  };

  if (msg.blocks.empty()) {
    open_text();
    WriteResponsesTextPart(w, "output_text", msg.content);
    flush_text();
    return;
  }
  for (const AssistantBlock& block : msg.blocks) {
    std::visit(pike::Overloaded{
                   [&](const ThinkingBlock& th) {
                     if (th.signature.empty()) return;
                     flush_text();
                     w.BeginObject();
                     w.Field("type", "reasoning");
                     w.Field("encrypted_content", th.signature);
                     w.BeginArray("summary");
                     if (!th.thinking.empty()) {
                       WriteResponsesTextPart(w, "summary_text", th.thinking);
                     }
                     w.EndArray();
                     w.EndObject();
                   },
                   [&](const TextBlock& t) {
                     if (!t.text.empty()) {
                       open_text();
                       WriteResponsesTextPart(w, "output_text", t.text);
                     }
                   },
                   [&](const ToolUseBlock& tu) {
                     flush_text();
                     w.BeginObject();
                     w.Field("type", "function_call");
                     w.Field("call_id", tu.id);
                     w.Field("name", tu.name);
                     w.Field("arguments",
                             tu.input_json.empty()
                                 ? std::string_view{"{}"}
                                 : std::string_view{tu.input_json});
                     w.EndObject();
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

struct OpenAiResponsesProtocolTraits {
  static constexpr ProviderProtocol kProtocol =
      ProviderProtocol::kOpenAiResponses;
  using Decoder = OpenAiResponsesStreamDecoder;

  static pike::Result<std::string> EncodeRequest(
      const InferenceRequest& request, const ProtocolAdapterConfig& config) {
    const std::string bare =
        detail::StripProviderPrefix(request.model, "openai");
    if (bare.empty()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "OpenAI Responses protocol adapter requires a non-empty model id");
    }

    pike::json::Writer w;
    w.BeginObject();
    w.Field("model", bare);
    w.Field("store", false);
    w.Field("stream", true);
    w.BeginArray("include");
    w.Elem("reasoning.encrypted_content");
    w.EndArray();
    if (!request.system.empty()) w.Field("instructions", request.system);
    if (request.cache.retention != CacheRetention::kNone &&
        config.allow_prompt_cache_key && !request.cache.routing_key.empty()) {
      w.Field("prompt_cache_key",
              std::string_view{request.cache.routing_key}.substr(0, 64));
      if (request.cache.retention == CacheRetention::kLong) {
        w.Field("prompt_cache_retention", "24h");
      }
    }
    if (request.sampling.max_tokens.has_value()) {
      w.Field("max_output_tokens", *request.sampling.max_tokens);
    }
    if (const std::string_view eff = ResponsesReasoningEffort(request.thinking);
        !eff.empty()) {
      w.BeginObject("reasoning");
      w.Field("effort", eff);
      w.Field("summary", "auto");
      w.EndObject();
    } else if (request.sampling.temperature.has_value()) {
      w.Field("temperature", *request.sampling.temperature);
    }
    if (!request.tools.empty()) {
      w.BeginArray("tools");
      for (const ToolSchema& t : request.tools) {
        w.BeginObject();
        w.Field("type", "function");
        w.Field("name", t.name);
        if (!t.description.empty()) w.Field("description", t.description);
        WriteObjectFieldOrEmpty(w, "parameters", t.parameters_json, true);
        w.EndObject();
      }
      w.EndArray();
    }
    w.BeginArray("input");
    for (const ModelMessage& msg : request.messages) {
      WriteResponsesMessage(w, msg);
    }
    w.EndArray();
    w.EndObject();
    return FinishRequestJson(w, "OpenAI Responses");
  }
};

}  // namespace

namespace detail {

std::unique_ptr<InternalProviderAdapter> CreateOpenAiResponsesProtocolAdapter(
    pike::HttpClient& http, ProtocolAdapterConfig config) {
  return std::make_unique<
      StreamingProtocolAdapter<OpenAiResponsesProtocolTraits>>(
      http, std::move(config));
}

}  // namespace detail

}  // namespace pike::ai
