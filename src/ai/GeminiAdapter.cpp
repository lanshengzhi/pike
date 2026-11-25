#include "pike/ai/GeminiAdapter.hpp"

#include "AdapterCommon.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::ai {
namespace {

std::int32_t GeminiThinkingBudget(ThinkingLevel level) noexcept {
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
    case ThinkingLevel::kMax:
      return 24576;
  }
  return 0;
}

std::string NormalizeGeminiModelId(std::string_view model) {
  std::string bare = detail::StripProviderPrefix(model, "gemini");
  bare = detail::StripProviderPrefix(bare, "google");
  if (bare.starts_with("models/")) {
    bare.erase(0, 7);
  }
  return bare;
}

// Recursively strips JSON Schema keywords that Gemini's FunctionDeclaration
// OpenAPI subset rejects (`$schema`, `additionalProperties`).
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
    for (auto& el : node.get_array()) {
      SanitizeGeminiSchema(el);
    }
  }
}

glz::generic BuildGeminiUserPart(const ContentBlock& block) {
  return std::visit(
      [](const auto& item) -> glz::generic {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, TextBlock>) {
          glz::generic::object_t obj;
          obj["text"] = item.text;
          if (!item.signature.empty()) {
            obj["thoughtSignature"] = item.signature;
          }
          return obj;
        } else if constexpr (std::is_same_v<T, ImageBlock>) {
          glz::generic::object_t inline_data;
          inline_data["mimeType"] =
              item.mime_type.empty() ? "image/png" : item.mime_type;
          inline_data["data"] = item.data;
          glz::generic::object_t obj;
          obj["inlineData"].data = std::move(inline_data);
          return obj;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled content block");
        }
      },
      block);
}

glz::generic::array_t EncodeGeminiTools(std::span<const ToolSchema> tools) {
  glz::generic::array_t func_decls;
  func_decls.reserve(tools.size());
  for (const ToolSchema& t : tools) {
    glz::generic params = glz::generic::object_t{};
    if (!t.parameters_json.empty()) {
      if (glz::read_json(params, t.parameters_json) || !params.is_object()) {
        params = glz::generic::object_t{};
        params.get_object()["type"] = "object";
      }
    } else {
      params.get_object()["type"] = "object";
    }
    SanitizeGeminiSchema(params);
    glz::generic::object_t decl;
    decl["name"] = t.name;
    if (!t.description.empty()) {
      decl["description"] = t.description;
    }
    decl["parameters"] = std::move(params);
    func_decls.push_back(std::move(decl));
  }
  glz::generic::object_t tool_group;
  tool_group["functionDeclarations"].data = std::move(func_decls);
  glz::generic::array_t tools_arr;
  tools_arr.push_back(std::move(tool_group));
  return tools_arr;
}

glz::generic::object_t EncodeGeminiGenerationConfig(
    const InferenceRequest& request) {
  glz::generic::object_t gen_cfg;
  if (request.sampling.temperature.has_value()) {
    gen_cfg["temperature"] = *request.sampling.temperature;
  }
  if (request.sampling.max_tokens.has_value()) {
    gen_cfg["maxOutputTokens"] = *request.sampling.max_tokens;
  }
  const std::int32_t thinking_budget = GeminiThinkingBudget(request.thinking);
  if (thinking_budget > 0) {
    glz::generic::object_t tcfg;
    tcfg["includeThoughts"] = true;
    tcfg["thinkingBudget"] = thinking_budget;
    gen_cfg["thinkingConfig"].data = std::move(tcfg);
  }
  return gen_cfg;
}

std::unordered_map<std::string, std::string> CollectToolNamesById(
    std::span<const ModelMessage> messages) {
  std::unordered_map<std::string, std::string> tool_names_by_id;
  for (const ModelMessage& msg : messages) {
    for (const AssistantBlock& b : msg.blocks) {
      if (const auto* tu = std::get_if<ToolUseBlock>(&b)) {
        if (!tu->id.empty() && !tu->name.empty()) {
          tool_names_by_id[tu->id] = tu->name;
        }
      }
    }
  }
  return tool_names_by_id;
}

glz::generic::array_t BuildGeminiUserMessageParts(const ModelMessage& msg) {
  glz::generic::array_t parts;
  if (!msg.content_blocks.empty()) {
    for (const ContentBlock& cb : msg.content_blocks) {
      parts.push_back(BuildGeminiUserPart(cb));
    }
  } else {
    glz::generic::object_t p;
    p["text"] = msg.content;
    parts.push_back(std::move(p));
  }
  return parts;
}

glz::generic::array_t BuildGeminiToolResponseParts(
    const ModelMessage& msg,
    const std::unordered_map<std::string, std::string>& tool_names_by_id) {
  glz::generic::array_t parts;
  std::string fn_name = "tool";
  if (const auto it = tool_names_by_id.find(msg.tool_call_id);
      it != tool_names_by_id.end()) {
    fn_name = it->second;
  }
  glz::generic::object_t resp_payload;
  resp_payload["output"] = msg.content;
  glz::generic::object_t fn_resp;
  if (!msg.tool_call_id.empty()) {
    fn_resp["id"] = msg.tool_call_id;
  }
  fn_resp["name"].data = std::move(fn_name);
  fn_resp["response"].data = std::move(resp_payload);
  glz::generic::object_t fr_part;
  fr_part["functionResponse"].data = std::move(fn_resp);
  parts.push_back(std::move(fr_part));

  for (const ContentBlock& cb : msg.content_blocks) {
    if (std::holds_alternative<ImageBlock>(cb)) {
      parts.push_back(BuildGeminiUserPart(cb));
    }
  }
  return parts;
}

void AppendGeminiAssistantBlock(const AssistantBlock& block,
                                std::string& pending_thought_sig,
                                bool& attached_sig,
                                glz::generic::array_t& parts) {
  std::visit(
      [&](const auto& item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, ThinkingBlock>) {
          if (!item.thinking.empty()) {
            glz::generic::object_t p;
            p["thought"] = true;
            p["text"] = item.thinking;
            if (!item.signature.empty()) {
              p["thoughtSignature"] = item.signature;
              attached_sig = true;
            }
            parts.push_back(std::move(p));
          } else if (!item.signature.empty()) {
            pending_thought_sig = item.signature;
          }
        } else if constexpr (std::is_same_v<T, TextBlock>) {
          if (!item.text.empty() || !item.signature.empty()) {
            glz::generic::object_t p;
            p["text"] = item.text;
            if (!item.signature.empty()) {
              p["thoughtSignature"] = item.signature;
              attached_sig = true;
            } else if (!pending_thought_sig.empty() && !attached_sig) {
              p["thoughtSignature"] = pending_thought_sig;
              attached_sig = true;
            }
            parts.push_back(std::move(p));
          }
        } else if constexpr (std::is_same_v<T, ToolUseBlock>) {
          glz::generic args_obj = glz::generic::object_t{};
          if (!item.input_json.empty() &&
              (glz::read_json(args_obj, item.input_json) ||
               !args_obj.is_object())) {
            args_obj = glz::generic::object_t{};
          }
          glz::generic::object_t fc;
          if (!item.id.empty()) {
            fc["id"] = item.id;
          }
          fc["name"] = item.name;
          fc["args"] = std::move(args_obj);
          glz::generic::object_t p;
          p["functionCall"].data = std::move(fc);
          if (!pending_thought_sig.empty() && !attached_sig) {
            p["thoughtSignature"] = pending_thought_sig;
            attached_sig = true;
          }
          parts.push_back(std::move(p));
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled assistant block");
        }
      },
      block);
}

glz::generic::array_t BuildGeminiAssistantParts(const ModelMessage& msg) {
  glz::generic::array_t parts;
  if (!msg.blocks.empty()) {
    std::string pending_thought_sig;
    bool attached_sig = false;
    for (const AssistantBlock& b : msg.blocks) {
      AppendGeminiAssistantBlock(b, pending_thought_sig, attached_sig, parts);
    }
  }
  if (parts.empty()) {
    glz::generic::object_t p;
    p["text"] = msg.content;
    parts.push_back(std::move(p));
  }
  return parts;
}

class GeminiStreamDecoder {
 public:
  GeminiStreamDecoder(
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
      pike::Error err = pike::MakeError(pike::ErrorCode::kParseError,
                                        "Malformed Gemini SSE JSON payload: " +
                                            glz::format_error(ec, sse.data));
      err.partial_output_emitted = emitted_any_;
      return std::unexpected(std::move(err));
    }

    const auto& obj = doc.get_object();
    if (const auto eit = obj.find("error");
        eit != obj.end() && eit->second.is_object()) {
      const auto& eobj = eit->second.get_object();
      std::string status;
      std::string msg = "Gemini stream error";
      if (const auto sit = eobj.find("status");
          sit != eobj.end() && sit->second.is_string()) {
        status = sit->second.get<std::string>();
      }
      if (const auto mit = eobj.find("message");
          mit != eobj.end() && mit->second.is_string()) {
        msg = mit->second.get<std::string>();
      }
      pike::Error err =
          detail::ClassifyStreamErrorFields(status, msg, "Gemini");
      err.partial_output_emitted = emitted_any_;
      return std::unexpected(std::move(err));
    }

    if (const auto uit = obj.find("usageMetadata");
        uit != obj.end() && uit->second.is_object()) {
      ParseUsageMetadata(uit->second.get_object());
    }

    if (const auto cit = obj.find("candidates");
        cit != obj.end() && cit->second.is_array() &&
        !cit->second.get_array().empty()) {
      const glz::generic& cand0 = cit->second.get_array().front();
      if (cand0.is_object()) {
        const auto& cobj = cand0.get_object();
        if (const auto content_it = cobj.find("content");
            content_it != cobj.end() && content_it->second.is_object()) {
          const auto& content_obj = content_it->second.get_object();
          if (const auto parts_it = content_obj.find("parts");
              parts_it != content_obj.end() && parts_it->second.is_array()) {
            for (const glz::generic& p : parts_it->second.get_array()) {
              if (p.is_object()) {
                PIKE_TRY(ProcessPart(p.get_object()));
              }
            }
          }
        }
        if (const auto frit = cobj.find("finishReason");
            frit != cobj.end() && frit->second.is_string()) {
          finish_reason_ = MapFinishReason(frit->second.get<std::string>());
        }
      }
    }

    return pike::Ok();
  }

  pike::Status Finalize() {
    if (finished_) {
      return pike::Ok();
    }
    finished_ = true;
    if (!tool_calls_.empty() && finish_reason_ == FinishReason::kStop) {
      finish_reason_ = FinishReason::kToolCalls;
    }
    for (const ToolCall& tc : tool_calls_) {
      Emit(tc);
    }
    tool_calls_.clear();
    if (saw_usage_) {
      detail::ApplyPricingFallback(usage_, pricing_);
      Emit(usage_);
    }
    Emit(StreamFinished{.reason = finish_reason_});
    return pike::Ok();
  }

 private:
  static FinishReason MapFinishReason(std::string_view fr) noexcept {
    if (fr == "MAX_TOKENS") {
      return FinishReason::kLength;
    }
    if (fr == "SAFETY" || fr == "RECITATION" || fr == "BLOCKLIST" ||
        fr == "PROHIBITED_CONTENT" || fr == "SPII") {
      return FinishReason::kContentFilter;
    }
    return FinishReason::kStop;
  }

  pike::Status ProcessPart(const glz::generic::object_t& pobj) {
    bool is_thought = false;
    if (const auto th = pobj.find("thought");
        th != pobj.end() && th->second.is_boolean()) {
      is_thought = th->second.get<bool>();
    }
    std::string thought_sig;
    if (const auto sig = pobj.find("thoughtSignature");
        sig != pobj.end() && sig->second.is_string()) {
      thought_sig = sig->second.get<std::string>();
    }

    if (const auto fcit = pobj.find("functionCall");
        fcit != pobj.end() && fcit->second.is_object()) {
      if (!thought_sig.empty()) {
        Emit(ThinkingSignature{.signature = thought_sig});
      }
      const auto& fc = fcit->second.get_object();
      std::string name;
      if (const auto nm = fc.find("name");
          nm != fc.end() && nm->second.is_string()) {
        name = nm->second.get<std::string>();
      }
      std::string call_id;
      if (const auto id_it = fc.find("id");
          id_it != fc.end() && id_it->second.is_string()) {
        call_id = id_it->second.get<std::string>();
      } else {
        call_id = "gemini_call_" + std::to_string(next_call_seq_++);
      }
      std::string args_json = "{}";
      if (const auto ait = fc.find("args"); ait != fc.end()) {
        std::string dumped;
        if (!glz::write_json(ait->second, dumped)) {
          args_json = std::move(dumped);
        }
      }
      if (buffered_tool_bytes_ > max_buffer_bytes_ ||
          args_json.size() > max_buffer_bytes_ - buffered_tool_bytes_) {
        return pike::Fail(pike::ErrorCode::kProtocolError,
                          "Gemini stream functionCall arguments exceeded "
                          "maximum buffer size of " +
                              std::to_string(max_buffer_bytes_) + " bytes")
            .WithPartialOutputEmitted(emitted_any_);
      }
      buffered_tool_bytes_ += args_json.size();
      const std::size_t idx = tool_calls_.size();
      Emit(ToolCallDelta{.index = idx,
                         .id = call_id,
                         .name = name,
                         .arguments_fragment = args_json});
      tool_calls_.push_back(ToolCall{
          .id = std::move(call_id),
          .name = std::move(name),
          .arguments = std::move(args_json),
      });
      return pike::Ok();
    }

    if (const auto tx = pobj.find("text");
        tx != pobj.end() && tx->second.is_string()) {
      const std::string& piece = tx->second.get<std::string>();
      if (is_thought) {
        if (!piece.empty()) {
          Emit(ReasoningDelta{.text = piece});
        }
        if (!thought_sig.empty()) {
          Emit(ThinkingSignature{.signature = thought_sig});
        }
      } else {
        if (!piece.empty()) {
          Emit(TextDelta{.text = piece});
        }
        if (!thought_sig.empty()) {
          Emit(TextSignature{.signature = thought_sig});
        }
      }
      return pike::Ok();
    }

    if (!thought_sig.empty()) {
      Emit(ThinkingSignature{.signature = thought_sig});
    }
    return pike::Ok();
  }

  void ParseUsageMetadata(const glz::generic::object_t& uobj) {
    saw_usage_ = true;
    std::int64_t prompt = 0;
    std::int64_t candidates = 0;
    std::int64_t cached = 0;
    std::int64_t thoughts = 0;
    if (const auto it = uobj.find("promptTokenCount");
        it != uobj.end() && it->second.is_number()) {
      prompt = static_cast<std::int64_t>(it->second.get<double>());
    }
    if (const auto it = uobj.find("candidatesTokenCount");
        it != uobj.end() && it->second.is_number()) {
      candidates = static_cast<std::int64_t>(it->second.get<double>());
    }
    if (const auto it = uobj.find("cachedContentTokenCount");
        it != uobj.end() && it->second.is_number()) {
      cached = static_cast<std::int64_t>(it->second.get<double>());
    }
    if (const auto it = uobj.find("thoughtsTokenCount");
        it != uobj.end() && it->second.is_number()) {
      thoughts = static_cast<std::int64_t>(it->second.get<double>());
    }
    usage_.cache_read = cached;
    usage_.input = std::max<std::int64_t>(0, prompt - cached);
    usage_.reasoning = thoughts;
    usage_.output = candidates + thoughts;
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
  std::vector<ToolCall> tool_calls_{};
  std::size_t next_call_seq_{1};
  TokenUsage usage_{};
  bool saw_usage_{false};
  FinishReason finish_reason_{FinishReason::kStop};
  bool emitted_any_{false};
  bool finished_{false};
};

}  // namespace

struct GeminiAdapter::Impl {
  Impl(pike::HttpClient& http_ref, Config cfg)
      : config(std::move(cfg)), streams(http_ref) {}

  Config config;
  detail::ActiveHttpStreams streams;
};

GeminiAdapter::GeminiAdapter(pike::HttpClient& http, Config config)
    : impl_(std::make_unique<Impl>(http, std::move(config))) {}

GeminiAdapter::~GeminiAdapter() = default;
GeminiAdapter::GeminiAdapter(GeminiAdapter&&) noexcept = default;
GeminiAdapter& GeminiAdapter::operator=(GeminiAdapter&&) noexcept = default;

pike::Result<std::string> GeminiAdapter::EncodeRequestJson(
    const InferenceRequest& request) {
  const std::string bare_model = NormalizeGeminiModelId(request.model);
  if (bare_model.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "GeminiAdapter requires a non-empty model id");
  }

  glz::generic::object_t root;

  if (!request.system.empty()) {
    glz::generic::object_t text_part;
    text_part["text"] = request.system;
    glz::generic::array_t parts;
    parts.push_back(std::move(text_part));
    glz::generic::object_t sys_inst;
    sys_inst["parts"].data = std::move(parts);
    root["systemInstruction"].data = std::move(sys_inst);
  }

  if (!request.tools.empty()) {
    root["tools"].data = EncodeGeminiTools(request.tools);
  }

  glz::generic::object_t gen_cfg = EncodeGeminiGenerationConfig(request);
  if (!gen_cfg.empty()) {
    root["generationConfig"].data = std::move(gen_cfg);
  }

  // Track tool_call_id -> function name so `kTool` responses carry the exact
  // function name Gemini requires on `functionResponse`.
  const std::unordered_map<std::string, std::string> tool_names_by_id =
      CollectToolNamesById(request.messages);

  struct RoleParts {
    std::string role{};
    glz::generic::array_t parts{};
  };
  std::vector<RoleParts> contents;
  contents.reserve(request.messages.size());

  auto append_parts = [&](std::string role, glz::generic::array_t parts) {
    if (parts.empty()) {
      return;
    }
    if (!contents.empty() && contents.back().role == role) {
      for (auto& p : parts) {
        contents.back().parts.push_back(std::move(p));
      }
      return;
    }
    contents.push_back(
        RoleParts{.role = std::move(role), .parts = std::move(parts)});
  };

  for (const ModelMessage& msg : request.messages) {
    if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
      append_parts("user", BuildGeminiUserMessageParts(msg));
    } else if (msg.role == MessageRole::kTool) {
      append_parts("user", BuildGeminiToolResponseParts(msg, tool_names_by_id));
    } else if (msg.role == MessageRole::kAssistant) {
      append_parts("model", BuildGeminiAssistantParts(msg));
    }
  }

  glz::generic::array_t contents_arr;
  contents_arr.reserve(contents.size());
  for (RoleParts& rp : contents) {
    glz::generic::object_t cobj;
    cobj["role"].data = std::move(rp.role);
    cobj["parts"].data = std::move(rp.parts);
    contents_arr.push_back(std::move(cobj));
  }
  root["contents"].data = std::move(contents_arr);

  std::string json_body;
  glz::generic root_val = std::move(root);
  if (const auto ec = glz::write_json(root_val, json_body)) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "Failed to serialize Gemini request JSON: " +
                          glz::format_error(ec, json_body));
  }
  return json_body;
}

pike::Result<pike::OpId> GeminiAdapter::StartStream(
    const InferenceRequest& request, EventCallback on_event,
    CompletionCallback on_complete) {
  if (impl_->config.api_key.empty()) {
    return pike::Fail(
        pike::ErrorCode::kAuthError,
        "Missing Gemini API key: set GEMINI_API_KEY or GOOGLE_API_KEY, or "
        "configure providers.gemini.api_key_env in config.json");
  }
  const std::string bare_model = NormalizeGeminiModelId(request.model);
  PIKE_ASSIGN_OR_RETURN(std::string body, EncodeRequestJson(request));

  pike::HttpRequest http_req;
  http_req.method = "POST";
  http_req.url = detail::BuildEndpointUrl(
      impl_->config.base_url, "https://generativelanguage.googleapis.com",
      "/v1beta", "/models/" + bare_model + ":streamGenerateContent?alt=sse");
  http_req.connect_timeout = impl_->config.connect_timeout;
  http_req.total_timeout = impl_->config.total_timeout;
  http_req.idle_timeout = impl_->config.idle_timeout;
  http_req.headers.push_back({"x-goog-api-key", impl_->config.api_key});
  http_req.headers.push_back({"content-type", "application/json"});
  http_req.headers.push_back({"accept", "text/event-stream"});
  for (const auto& [k, v] : impl_->config.extra_headers) {
    http_req.headers.push_back({k, v});
  }
  http_req.body = std::move(body);

  std::optional<ModelPricing> pricing = impl_->config.pricing;
  if (!pricing.has_value()) {
    pricing = detail::LookupBuiltinPricing("gemini", bare_model);
  }
  const std::size_t max_sse_buf = impl_->config.max_sse_buffer_bytes;
  auto decoder = std::make_shared<GeminiStreamDecoder>(
      on_event, std::move(pricing), max_sse_buf);

  return impl_->streams.StartSseStream(
      std::move(http_req), "Gemini", on_event,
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

bool GeminiAdapter::Cancel(pike::OpId op) { return impl_->streams.Cancel(op); }

bool GeminiAdapter::CancelActive() { return impl_->streams.CancelAll(); }

}  // namespace pike::ai
