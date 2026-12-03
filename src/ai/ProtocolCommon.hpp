#pragma once

#include "AdapterCommon.hpp"
#include "InternalProviderAdapter.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/SseParser.hpp"
#include "pike_json/JsonWrite.hpp"

#include <glaze/glaze.hpp>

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

inline std::optional<std::string> FindStr(const glz::generic::object_t& obj,
                                          std::string_view key) {
  if (const auto it = obj.find(key);
      it != obj.end() && it->second.is_string()) {
    return it->second.get<std::string>();
  }
  return std::nullopt;
}

inline const glz::generic::object_t* FindObj(const glz::generic::object_t& obj,
                                             std::string_view key) {
  if (const auto it = obj.find(key);
      it != obj.end() && it->second.is_object()) {
    return &it->second.get_object();
  }
  return nullptr;
}

inline std::optional<std::int64_t> FindInt64(const glz::generic::object_t& obj,
                                             std::string_view key) {
  if (const auto it = obj.find(key);
      it != obj.end() && it->second.is_number()) {
    return static_cast<std::int64_t>(it->second.get<double>());
  }
  return std::nullopt;
}

inline bool FindBool(const glz::generic::object_t& obj, std::string_view key) {
  const auto it = obj.find(key);
  return it != obj.end() && it->second.is_boolean() && it->second.get<bool>();
}

inline glz::generic ParseObjectOrEmpty(std::string_view json,
                                       bool set_type_object = false) {
  glz::generic out = glz::generic::object_t{};
  if (!json.empty() && !glz::read_json(out, json) && out.is_object()) {
    return out;
  }
  out = glz::generic::object_t{};
  if (set_type_object) out.get_object()["type"] = "object";
  return out;
}

inline pike::Result<std::string> SerializeRoot(glz::generic::object_t&& root,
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
    std::shared_ptr<Decoder> decoder, StreamEventCallback on_event,
    StreamCompletionCallback on_complete) {
  return streams.StartSseStream(
      std::move(req), std::move(provider_name), std::move(on_event),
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
