#include "InternalProviderAdapter.hpp"
#include "ProtocolCommon.hpp"
#include "pike/support/Overloaded.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>

namespace pike::ai {
namespace {

using detail::FindBool;
using detail::FindInt64;
using detail::FindObj;
using detail::FindStr;
using detail::FinishRequestJson;
using detail::ProtocolAdapterConfig;
using detail::ProtocolSpec;
using detail::StreamDecoderBase;
using detail::StreamingProtocolAdapter;
using detail::WriteObjectFieldOrEmpty;
using detail::WriteSanitizedGeminiSchemaField;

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

void WriteGeminiUserPart(pike::json::Writer& w, const ContentBlock& block) {
  std::visit(pike::Overloaded{
                 [&](const TextBlock& t) {
                   w.BeginObject();
                   w.Field("text", t.text);
                   if (!t.signature.empty()) {
                     w.Field("thoughtSignature", t.signature);
                   }
                   w.EndObject();
                 },
                 [&](const ImageBlock& img) {
                   w.BeginObject();
                   w.BeginObject("inlineData");
                   w.Field("mimeType", img.mime_type.empty()
                                           ? std::string_view{"image/png"}
                                           : std::string_view{img.mime_type});
                   w.Field("data", img.data);
                   w.EndObject();
                   w.EndObject();
                 },
             },
             block);
}

void WriteGeminiAssistantParts(pike::json::Writer& w, const ModelMessage& msg) {
  std::string pending_sig;
  bool attached_sig = false;
  bool emitted_any = false;
  for (const AssistantBlock& b : msg.blocks) {
    std::visit(pike::Overloaded{
                   [&](const ThinkingBlock& th) {
                     if (!th.thinking.empty()) {
                       w.BeginObject();
                       w.Field("thought", true);
                       w.Field("text", th.thinking);
                       if (!th.signature.empty()) {
                         w.Field("thoughtSignature", th.signature);
                         attached_sig = true;
                       }
                       w.EndObject();
                       emitted_any = true;
                     } else if (!th.signature.empty()) {
                       pending_sig = th.signature;
                     }
                   },
                   [&](const TextBlock& t) {
                     if (t.text.empty() && t.signature.empty()) return;
                     w.BeginObject();
                     w.Field("text", t.text);
                     if (!t.signature.empty()) {
                       w.Field("thoughtSignature", t.signature);
                       attached_sig = true;
                     } else if (!pending_sig.empty() && !attached_sig) {
                       w.Field("thoughtSignature", pending_sig);
                       attached_sig = true;
                     }
                     w.EndObject();
                     emitted_any = true;
                   },
                   [&](const ToolUseBlock& tu) {
                     w.BeginObject();
                     w.BeginObject("functionCall");
                     if (!tu.id.empty()) w.Field("id", tu.id);
                     w.Field("name", tu.name);
                     WriteObjectFieldOrEmpty(w, "args", tu.input_json);
                     w.EndObject();
                     if (!pending_sig.empty() && !attached_sig) {
                       w.Field("thoughtSignature", pending_sig);
                       attached_sig = true;
                     }
                     w.EndObject();
                     emitted_any = true;
                   },
               },
               b);
  }
  if (!emitted_any) {
    w.BeginObject();
    w.Field("text", msg.content);
    w.EndObject();
  }
}

void WriteGeminiMessageParts(
    pike::json::Writer& w, const ModelMessage& msg,
    const std::unordered_map<std::string, std::string>& names_by_id) {
  if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
    if (!msg.content_blocks.empty()) {
      for (const ContentBlock& cb : msg.content_blocks) {
        WriteGeminiUserPart(w, cb);
      }
    } else {
      w.BeginObject();
      w.Field("text", msg.content);
      w.EndObject();
    }
  } else if (msg.role == MessageRole::kTool) {
    const auto it = names_by_id.find(msg.tool_call_id);
    w.BeginObject();
    w.BeginObject("functionResponse");
    if (!msg.tool_call_id.empty()) w.Field("id", msg.tool_call_id);
    w.Field("name", (it != names_by_id.end()) ? std::string_view{it->second}
                                              : std::string_view{"tool"});
    w.BeginObject("response");
    w.Field("output", msg.content);
    w.EndObject();
    w.EndObject();
    w.EndObject();
    for (const ContentBlock& cb : msg.content_blocks) {
      if (std::holds_alternative<ImageBlock>(cb)) {
        WriteGeminiUserPart(w, cb);
      }
    }
  } else if (msg.role == MessageRole::kAssistant) {
    WriteGeminiAssistantParts(w, msg);
  }
}

std::string_view GeminiWireRole(MessageRole role) noexcept {
  return role == MessageRole::kAssistant ? "model" : "user";
}

class GeminiStreamDecoder final : public StreamDecoderBase {
 public:
  using StreamDecoderBase::StreamDecoderBase;

  pike::Status FeedSseEvent(const pike::SseParser::Event& sse) {
    if (sse.data.empty() || sse.data == "[DONE]") return pike::Ok();
    PIKE_ASSIGN_OR_RETURN(pike::json::Doc doc,
                          ParseSseJson(sse.data, "Gemini"));
    const pike::json::View obj = doc.Root();
    if (const pike::json::View e = FindObj(obj, "error")) {
      return std::unexpected(
          detail::ClassifyStreamErrorFields(
              FindStr(e, "status").value_or(""),
              FindStr(e, "message").value_or("Gemini stream error"), "Gemini")
              .WithPartialOutputEmitted(emitted_any_));
    }
    if (const pike::json::View u = FindObj(obj, "usageMetadata")) {
      saw_usage_ = true;
      const std::int64_t prompt = FindInt64(u, "promptTokenCount").value_or(0);
      const std::int64_t cands =
          FindInt64(u, "candidatesTokenCount").value_or(0);
      const std::int64_t cached =
          FindInt64(u, "cachedContentTokenCount").value_or(0);
      const std::int64_t thoughts =
          FindInt64(u, "thoughtsTokenCount").value_or(0);
      usage_.cache_read = cached;
      usage_.input = std::max<std::int64_t>(0, prompt - cached);
      usage_.reasoning = thoughts;
      usage_.output = cands + thoughts;
    }
    if (const pike::json::View cands_arr = obj.Find("candidates");
        cands_arr.IsArray() && cands_arr.Size() > 0 &&
        cands_arr.At(0).IsObject()) {
      const pike::json::View cobj = cands_arr.At(0);
      if (const pike::json::View content = FindObj(cobj, "content")) {
        if (const pike::json::View parts = content.Find("parts");
            parts.IsArray()) {
          for (auto pit = parts.ArrayIter(); pit.Next();) {
            if (pit.Value().IsObject()) PIKE_TRY(ProcessPart(pit.Value()));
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
  pike::Status ProcessPart(pike::json::View pobj) {
    const bool is_thought = FindBool(pobj, "thought");
    const std::string sig = FindStr(pobj, "thoughtSignature").value_or("");
    if (const pike::json::View fc = FindObj(pobj, "functionCall")) {
      if (!sig.empty()) Emit(ThinkingSignature{.signature = sig});
      std::string name = FindStr(fc, "name").value_or("");
      std::string call_id = FindStr(fc, "id").value_or(
          "gemini_call_" + std::to_string(next_call_seq_++));
      std::string args = "{}";
      if (const pike::json::View a = fc.Find("args")) {
        std::string dumped = a.AsRawJson();
        if (!dumped.empty()) args = std::move(dumped);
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

struct GeminiProtocolTraits {
  static constexpr ProviderProtocol kProtocol =
      ProviderProtocol::kGeminiGenerateContent;
  using Decoder = GeminiStreamDecoder;

  static std::string BuildUrl(const InferenceRequest& request,
                              const ProtocolAdapterConfig& config,
                              const ProtocolSpec& spec) {
    return detail::BuildEndpointUrl(
        config.base_url, spec.default_base_url, spec.version_prefix,
        "/models/" + NormalizeGeminiModelId(request.model) +
            ":streamGenerateContent?alt=sse");
  }

  static pike::Result<std::string> EncodeRequest(
      const InferenceRequest& request, const ProtocolAdapterConfig&) {
    if (NormalizeGeminiModelId(request.model).empty()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "Gemini protocol adapter requires a non-empty model id");
    }

    pike::json::Writer w;
    w.BeginObject();
    if (!request.system.empty()) {
      w.BeginObject("systemInstruction");
      w.BeginArray("parts");
      w.BeginObject();
      w.Field("text", request.system);
      w.EndObject();
      w.EndArray();
      w.EndObject();
    }
    if (!request.tools.empty()) {
      w.BeginArray("tools");
      w.BeginObject();
      w.BeginArray("functionDeclarations");
      for (const ToolSchema& t : request.tools) {
        w.BeginObject();
        w.Field("name", t.name);
        if (!t.description.empty()) w.Field("description", t.description);
        WriteSanitizedGeminiSchemaField(w, "parameters", t.parameters_json);
        w.EndObject();
      }
      w.EndArray();
      w.EndObject();
      w.EndArray();
    }
    const std::int32_t budget = GeminiThinkingBudget(request.thinking);
    if (request.sampling.temperature.has_value() ||
        request.sampling.max_tokens.has_value() || budget > 0) {
      w.BeginObject("generationConfig");
      if (request.sampling.temperature.has_value()) {
        w.Field("temperature", *request.sampling.temperature);
      }
      if (request.sampling.max_tokens.has_value()) {
        w.Field("maxOutputTokens", *request.sampling.max_tokens);
      }
      if (budget > 0) {
        w.BeginObject("thinkingConfig");
        w.Field("includeThoughts", true);
        w.Field("thinkingBudget", budget);
        w.EndObject();
      }
      w.EndObject();
    }

    std::unordered_map<std::string, std::string> names_by_id;
    for (const ModelMessage& m : request.messages) {
      for (const AssistantBlock& b : m.blocks) {
        if (const auto* tu = std::get_if<ToolUseBlock>(&b);
            tu != nullptr && !tu->id.empty() && !tu->name.empty()) {
          names_by_id[tu->id] = tu->name;
        }
      }
    }

    w.BeginArray("contents");
    for (std::size_t i = 0; i < request.messages.size();) {
      const std::string_view role = GeminiWireRole(request.messages[i].role);
      std::size_t run_end = i + 1;
      while (run_end < request.messages.size() &&
             GeminiWireRole(request.messages[run_end].role) == role) {
        ++run_end;
      }
      w.BeginObject();
      w.Field("role", role);
      w.BeginArray("parts");
      for (std::size_t j = i; j < run_end; ++j) {
        WriteGeminiMessageParts(w, request.messages[j], names_by_id);
      }
      w.EndArray();
      w.EndObject();
      i = run_end;
    }
    w.EndArray();
    w.EndObject();
    return FinishRequestJson(w, "Gemini");
  }
};

}  // namespace

namespace detail {

std::unique_ptr<InternalProviderAdapter> CreateGeminiProtocolAdapter(
    pike::HttpClient& http, ProtocolAdapterConfig config) {
  return std::make_unique<StreamingProtocolAdapter<GeminiProtocolTraits>>(
      http, std::move(config));
}

}  // namespace detail

}  // namespace pike::ai
