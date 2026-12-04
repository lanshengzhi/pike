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
#include <vector>

namespace pike::ai {
namespace {

using detail::ActiveHttpStreams;
using detail::FindBool;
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

void SanitizeGeminiSchema(pike::json::Value& node) {
  if (auto* obj = node.AsObject()) {
    obj->erase("$schema");
    obj->erase("additionalProperties");
    for (auto& [k, v] : *obj) {
      (void)k;
      SanitizeGeminiSchema(v);
    }
  } else if (auto* arr = node.AsArray()) {
    for (auto& el : *arr) SanitizeGeminiSchema(el);
  }
}

pike::json::Value BuildGeminiUserPart(const ContentBlock& block) {
  return std::visit(pike::Overloaded{
                        [](const TextBlock& t) -> pike::json::Value {
                          pike::json::Object obj;
                          obj["text"] = t.text;
                          if (!t.signature.empty())
                            obj["thoughtSignature"] = t.signature;
                          return pike::json::Value{std::move(obj)};
                        },
                        [](const ImageBlock& img) -> pike::json::Value {
                          pike::json::Object data;
                          data["mimeType"] = img.mime_type.empty()
                                                 ? "image/png"
                                                 : img.mime_type;
                          data["data"] = img.data;
                          pike::json::Object obj;
                          obj["inlineData"] = std::move(data);
                          return pike::json::Value{std::move(obj)};
                        },
                    },
                    block);
}

pike::json::Array BuildGeminiAssistantParts(const ModelMessage& msg) {
  pike::json::Array parts;
  std::string pending_sig;
  bool attached_sig = false;
  for (const AssistantBlock& b : msg.blocks) {
    std::visit(pike::Overloaded{
                   [&](const ThinkingBlock& th) {
                     if (!th.thinking.empty()) {
                       pike::json::Object p;
                       p["thought"] = true;
                       p["text"] = th.thinking;
                       if (!th.signature.empty()) {
                         p["thoughtSignature"] = th.signature;
                         attached_sig = true;
                       }
                       parts.push_back(pike::json::Value{std::move(p)});
                     } else if (!th.signature.empty()) {
                       pending_sig = th.signature;
                     }
                   },
                   [&](const TextBlock& t) {
                     if (t.text.empty() && t.signature.empty()) return;
                     pike::json::Object p;
                     p["text"] = t.text;
                     if (!t.signature.empty()) {
                       p["thoughtSignature"] = t.signature;
                       attached_sig = true;
                     } else if (!pending_sig.empty() && !attached_sig) {
                       p["thoughtSignature"] = pending_sig;
                       attached_sig = true;
                     }
                     parts.push_back(pike::json::Value{std::move(p)});
                   },
                   [&](const ToolUseBlock& tu) {
                     pike::json::Object fc;
                     if (!tu.id.empty()) fc["id"] = tu.id;
                     fc["name"] = tu.name;
                     fc["args"] = ParseObjectOrEmpty(tu.input_json);
                     pike::json::Object p;
                     p["functionCall"] = std::move(fc);
                     if (!pending_sig.empty() && !attached_sig) {
                       p["thoughtSignature"] = pending_sig;
                       attached_sig = true;
                     }
                     parts.push_back(pike::json::Value{std::move(p)});
                   },
               },
               b);
  }
  if (parts.empty()) {
    pike::json::Object p;
    p["text"] = msg.content;
    parts.push_back(pike::json::Value{std::move(p)});
  }
  return parts;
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

pike::Result<std::string> EncodeGeminiRequestJson(
    const InferenceRequest& request) {
  if (NormalizeGeminiModelId(request.model).empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Gemini protocol adapter requires a non-empty model id");
  }
  pike::json::Object root;
  if (!request.system.empty()) {
    pike::json::Object tp;
    tp["text"] = request.system;
    pike::json::Array parts;
    parts.push_back(pike::json::Value{std::move(tp)});
    pike::json::Object si;
    si["parts"] = std::move(parts);
    root["systemInstruction"] = std::move(si);
  }
  if (!request.tools.empty()) {
    pike::json::Array decls;
    decls.reserve(request.tools.size());
    for (const ToolSchema& t : request.tools) {
      pike::json::Value params = ParseObjectOrEmpty(t.parameters_json, true);
      SanitizeGeminiSchema(params);
      pike::json::Object d;
      d["name"] = t.name;
      if (!t.description.empty()) d["description"] = t.description;
      d["parameters"] = std::move(params);
      decls.push_back(pike::json::Value{std::move(d)});
    }
    pike::json::Object grp;
    grp["functionDeclarations"] = std::move(decls);
    pike::json::Array arr;
    arr.push_back(pike::json::Value{std::move(grp)});
    root["tools"] = std::move(arr);
  }
  pike::json::Object gen;
  if (request.sampling.temperature.has_value()) {
    gen["temperature"] = *request.sampling.temperature;
  }
  if (request.sampling.max_tokens.has_value()) {
    gen["maxOutputTokens"] = *request.sampling.max_tokens;
  }
  if (const std::int32_t budget = GeminiThinkingBudget(request.thinking);
      budget > 0) {
    pike::json::Object tc;
    tc["includeThoughts"] = true;
    tc["thinkingBudget"] = budget;
    gen["thinkingConfig"] = std::move(tc);
  }
  if (!gen.empty()) root["generationConfig"] = std::move(gen);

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
    pike::json::Array parts{};
  };
  std::vector<RoleParts> contents;
  auto append = [&](std::string role, pike::json::Array parts) {
    if (parts.empty()) return;
    if (!contents.empty() && contents.back().role == role) {
      for (auto& p : parts) contents.back().parts.push_back(std::move(p));
      return;
    }
    contents.push_back({std::move(role), std::move(parts)});
  };
  for (const ModelMessage& msg : request.messages) {
    if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
      pike::json::Array parts;
      if (!msg.content_blocks.empty()) {
        for (const auto& cb : msg.content_blocks) {
          parts.push_back(BuildGeminiUserPart(cb));
        }
      } else {
        pike::json::Object p;
        p["text"] = msg.content;
        parts.push_back(pike::json::Value{std::move(p)});
      }
      append("user", std::move(parts));
    } else if (msg.role == MessageRole::kTool) {
      pike::json::Array parts;
      const auto it = names_by_id.find(msg.tool_call_id);
      pike::json::Object payload;
      payload["output"] = msg.content;
      pike::json::Object fr;
      if (!msg.tool_call_id.empty()) fr["id"] = msg.tool_call_id;
      fr["name"] = (it != names_by_id.end()) ? it->second : "tool";
      fr["response"] = std::move(payload);
      pike::json::Object fp;
      fp["functionResponse"] = std::move(fr);
      parts.push_back(pike::json::Value{std::move(fp)});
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
  pike::json::Array carr;
  carr.reserve(contents.size());
  for (auto& rp : contents) {
    pike::json::Object cobj;
    cobj["role"] = std::move(rp.role);
    cobj["parts"] = std::move(rp.parts);
    carr.push_back(pike::json::Value{std::move(cobj)});
  }
  root["contents"] = std::move(carr);
  return SerializeRoot(std::move(root), "Gemini");
}

class GeminiProtocolAdapter final : public InternalProviderAdapter {
 public:
  GeminiProtocolAdapter(pike::HttpClient& http, ProtocolAdapterConfig config)
      : config_(std::move(config)), streams_(http) {}

  pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, StreamEventCallback on_event,
      StreamCompletionCallback on_complete) override {
    if (config_.require_api_key && config_.api_key.empty()) {
      return pike::Fail(
          pike::ErrorCode::kAuthError,
          "Missing Gemini API key: set GEMINI_API_KEY or GOOGLE_API_KEY, or "
          "configure providers.gemini.api_key_env in config.json");
    }
    const std::string bare = NormalizeGeminiModelId(request.model);
    PIKE_ASSIGN_OR_RETURN(std::string body, EncodeGeminiRequestJson(request));
    auto req = MakeSseRequest(
        config_,
        detail::BuildEndpointUrl(
            config_.base_url, "https://generativelanguage.googleapis.com",
            "/v1beta", "/models/" + bare + ":streamGenerateContent?alt=sse"),
        std::move(body), "x-goog-api-key", config_.api_key);
    auto dec = std::make_shared<GeminiStreamDecoder>(
        std::move(on_event), config_.pricing, config_.max_sse_buffer_bytes);
    return LaunchDecoderStream(streams_, std::move(req), "Gemini",
                               config_.max_sse_buffer_bytes, std::move(dec),
                               std::move(on_complete));
  }

  bool Cancel(pike::OpId op) override { return streams_.Cancel(op); }

 private:
  ProtocolAdapterConfig config_;
  ActiveHttpStreams streams_;
};

}  // namespace

namespace detail {

std::unique_ptr<InternalProviderAdapter> CreateGeminiProtocolAdapter(
    pike::HttpClient& http, ProtocolAdapterConfig config) {
  return std::make_unique<GeminiProtocolAdapter>(http, std::move(config));
}

}  // namespace detail

}  // namespace pike::ai
