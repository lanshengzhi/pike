#pragma once

#include "AdapterCommon.hpp"
#include "InternalProviderAdapter.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/SseParser.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::ai::detail {

inline std::optional<std::string> FindStr(pike::json::View obj,
                                          std::string_view key) {
  if (const auto s = obj.GetString(key); s.has_value()) {
    return std::string{*s};
  }
  return std::nullopt;
}

inline pike::json::View FindObj(pike::json::View obj, std::string_view key) {
  const pike::json::View v = obj.Find(key);
  return v.IsObject() ? v : pike::json::View{};
}

inline std::optional<std::int64_t> FindInt64(pike::json::View obj,
                                             std::string_view key) {
  const pike::json::View v = obj.Find(key);
  if (const auto i = v.AsInt64(); i.has_value()) {
    return i;
  }
  if (const auto d = v.AsDouble(); d.has_value() && std::isfinite(*d)) {
    return static_cast<std::int64_t>(*d);
  }
  return std::nullopt;
}

inline bool FindBool(pike::json::View obj, std::string_view key) {
  return obj.GetBool(key).value_or(false);
}

// Writes a validated JSON object string directly into yyjson's mutable arena,
// falling back to `{}` (or `{"type":"object"}` when `set_type_object` is true)
// without constructing any intermediate `pike::json::Object` DOM.
inline void WriteObjectFieldOrEmpty(pike::json::Writer& w, std::string_view key,
                                    std::string_view json,
                                    bool set_type_object = false) {
  if (!json.empty()) {
    if (auto doc = pike::json::ParseDoc(json);
        doc.has_value() && doc->Root().IsObject()) {
      w.RawField(key, json);
      return;
    }
  }
  w.BeginObject(key);
  if (set_type_object) {
    w.Field("type", "object");
  }
  w.EndObject();
}

// Streams a parsed `pike::json::View` directly into `pike::json::Writer`
// (optionally stripping `$schema` and `additionalProperties` for Gemini) with
// zero intermediate DOM allocations.
inline void WriteJsonView(pike::json::Writer& w, pike::json::View v,
                          bool strip_gemini_schema = false) {
  if (const auto b = v.AsBool()) {
    w.Elem(*b);
  } else if (const auto i = v.AsInt64(); v.IsInt() && i.has_value()) {
    w.Elem(*i);
  } else if (const auto u = v.AsUint64(); v.IsUint() && u.has_value()) {
    w.Elem(*u);
  } else if (const auto d = v.AsDouble()) {
    w.Elem(*d);
  } else if (const auto s = v.AsString()) {
    w.Elem(*s);
  } else if (v.IsArray()) {
    w.BeginArray();
    for (auto it = v.ArrayIter(); it.Next();) {
      WriteJsonView(w, it.Value(), strip_gemini_schema);
    }
    w.EndArray();
  } else if (v.IsObject()) {
    w.BeginObject();
    for (auto it = v.ObjectIter(); it.Next();) {
      const std::string_view k = it.Key();
      if (strip_gemini_schema &&
          (k == "$schema" || k == "additionalProperties")) {
        continue;
      }
      w.Key(k);
      WriteJsonView(w, it.Value(), strip_gemini_schema);
    }
    w.EndObject();
  } else {
    w.NullElem();
  }
}

inline void WriteSanitizedGeminiSchemaField(pike::json::Writer& w,
                                            std::string_view key,
                                            std::string_view json) {
  if (!json.empty()) {
    if (auto doc = pike::json::ParseDoc(json);
        doc.has_value() && doc->Root().IsObject()) {
      w.Key(key);
      WriteJsonView(w, doc->Root(), /*strip_gemini_schema=*/true);
      return;
    }
  }
  w.BeginObject(key);
  w.Field("type", "object");
  w.EndObject();
}

inline pike::Result<std::string> FinishRequestJson(const pike::json::Writer& w,
                                                   std::string_view label) {
  std::string body = w.Finish();
  if (body.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInternal,
        "Failed to serialize " + std::string{label} + " request JSON");
  }
  return body;
}

// Writes `msg.content_blocks` (prepending `msg.content` as a text part if
// missing) or falls back to `msg.content` string directly into `Writer`.
template <typename WritePartFn, typename WriteTextPartFn>
void WriteToolContentField(pike::json::Writer& w, std::string_view key,
                           const ModelMessage& msg,
                           const WritePartFn& write_part,
                           const WriteTextPartFn& write_text_part) {
  if (msg.content_blocks.empty()) {
    w.Field(key, msg.content);
    return;
  }
  bool has_text = false;
  for (const ContentBlock& cb : msg.content_blocks) {
    if (std::holds_alternative<TextBlock>(cb)) {
      has_text = true;
      break;
    }
  }
  w.BeginArray(key);
  if (!has_text && !msg.content.empty()) {
    write_text_part(w, msg.content);
  }
  for (const ContentBlock& cb : msg.content_blocks) {
    write_part(w, cb);
  }
  w.EndArray();
}

class StreamDecoderBase {
 public:
  StreamDecoderBase(StreamEventCallback on_event,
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

  pike::Result<pike::json::Doc> ParseSseJson(std::string_view data,
                                             std::string_view label) const {
    auto doc = pike::json::ParseDoc(data);
    if (!doc.has_value() || !doc->Root().IsObject()) {
      const std::string detail =
          doc.has_value() ? "expected JSON object" : doc.error().message;
      return std::unexpected(pike::MakeError(pike::ErrorCode::kParseError,
                                             "Malformed " + std::string{label} +
                                                 " SSE JSON payload: " + detail)
                                 .WithPartialOutputEmitted(emitted_any_));
    }
    return std::move(*doc);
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
      ApplyPricingFallback(usage_, pricing_);
      Emit(usage_);
    }
    Emit(StreamFinished{.reason = finish_reason_});
    return pike::Ok();
  }

  StreamEventCallback on_event_;
  std::optional<ModelPricing> pricing_;
  std::size_t max_buffer_bytes_{pike::SseParser::kDefaultMaxBufferBytes};
  std::size_t buffered_tool_bytes_{0};
  std::vector<ToolCall> completed_tools_{};
  TokenUsage usage_{};
  bool saw_usage_{false};
  FinishReason finish_reason_{FinishReason::kStop};
  bool emitted_any_{false};
  bool finished_{false};
};

inline pike::HttpRequest MakeSseRequest(
    const ProtocolAdapterConfig& cfg, std::string url, std::string body,
    std::string_view auth_header_name, std::string auth_header_val,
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
    ActiveHttpStreams& streams, pike::HttpRequest req,
    std::string provider_name, std::size_t max_sse_buf,
    std::shared_ptr<Decoder> decoder, StreamCompletionCallback on_complete) {
  return streams.StartSseStream(
      std::move(req), std::move(provider_name),
      [decoder](const pike::SseParser::Event& ev) {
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

// Option-A shared streaming adapter shell parameterized by protocol traits:
// enforces credential checks, endpoint/header assembly from `ProtocolSpec`,
// and SSE decoder lifecycle while keeping per-protocol request encoding and
// SSE decoding explicit and self-contained.
template <typename Traits>
class StreamingProtocolAdapter final : public InternalProviderAdapter {
 public:
  StreamingProtocolAdapter(pike::HttpClient& http, ProtocolAdapterConfig config)
      : config_(std::move(config)), streams_(http) {}

  pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, StreamEventCallback on_event,
      StreamCompletionCallback on_complete) override {
    const ProtocolSpec& spec = ProtocolSpecFor(Traits::kProtocol);
    if (config_.require_api_key && config_.api_key.empty()) {
      return pike::Fail(pike::ErrorCode::kAuthError,
                        !spec.missing_key_error.empty()
                            ? std::string{spec.missing_key_error}
                            : ("Missing API key for provider '" +
                               config_.provider_name + "'"));
    }

    PIKE_ASSIGN_OR_RETURN(std::string body,
                          Traits::EncodeRequest(request, config_));

    std::string url;
    if constexpr (requires { Traits::BuildUrl(request, config_, spec); }) {
      url = Traits::BuildUrl(request, config_, spec);
    } else {
      url = BuildEndpointUrl(config_.base_url, spec.default_base_url,
                             spec.version_prefix, spec.stream_path);
    }

    std::vector<pike::HttpHeader> extra;
    if constexpr (requires { Traits::ExtraHeaders(request, config_); }) {
      extra = Traits::ExtraHeaders(request, config_);
    }

    auto req = MakeSseRequest(
        config_, std::move(url), std::move(body), spec.auth_header_name,
        FormatProtocolAuthValue(spec, config_.api_key), std::move(extra));
    auto dec = std::make_shared<typename Traits::Decoder>(
        std::move(on_event), config_.pricing, config_.max_sse_buffer_bytes);
    const std::string error_label = !spec.display_name.empty()
                                        ? std::string{spec.display_name}
                                        : config_.provider_name;
    return LaunchDecoderStream(streams_, std::move(req), error_label,
                               config_.max_sse_buffer_bytes, std::move(dec),
                               std::move(on_complete));
  }

  bool Cancel(pike::OpId op) override { return streams_.Cancel(op); }

 private:
  ProtocolAdapterConfig config_;
  ActiveHttpStreams streams_;
};

}  // namespace pike::ai::detail
