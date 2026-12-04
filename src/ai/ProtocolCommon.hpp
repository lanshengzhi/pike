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

inline pike::json::Value ParseObjectOrEmpty(std::string_view json,
                                            bool set_type_object = false) {
  if (!json.empty()) {
    if (auto parsed = pike::json::Parse(json);
        parsed.has_value() && parsed->IsObject()) {
      return std::move(*parsed);
    }
  }
  pike::json::Object obj;
  if (set_type_object) {
    obj["type"] = "object";
  }
  return pike::json::Value{std::move(obj)};
}

inline pike::Result<std::string> SerializeRoot(pike::json::Object&& root,
                                               std::string_view label) {
  std::string body = pike::json::Write(pike::json::Value{std::move(root)});
  if (body.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInternal,
        "Failed to serialize " + std::string{label} + " request JSON");
  }
  return body;
}

// Encodes `msg.content_blocks` (prepending `msg.content` as a text part if
// missing) or falls back to `msg.content` string.
template <typename PartFn, typename TextPartFn>
pike::json::Value EncodeToolContent(const ModelMessage& msg,
                                    const PartFn& make_part,
                                    const TextPartFn& make_text_part) {
  if (msg.content_blocks.empty()) {
    return pike::json::Value{msg.content};
  }
  pike::json::Array parts;
  bool has_text = false;
  for (const ContentBlock& cb : msg.content_blocks) {
    if (std::holds_alternative<TextBlock>(cb)) has_text = true;
    parts.push_back(make_part(cb));
  }
  if (!has_text && !msg.content.empty()) {
    parts.insert(parts.begin(), make_text_part(msg.content));
  }
  return pike::json::Value{std::move(parts)};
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

}  // namespace pike::ai::detail
