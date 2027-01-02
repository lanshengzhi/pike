#include "AiInternal.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/SseParser.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::ai::proto_detail {

struct ReasoningDetail {
  std::optional<std::string> type{}, id{}, format{}, text{}, summary{}, data{},
      signature{};
  std::optional<std::int64_t> index{};
};

}  // namespace pike::ai::proto_detail

namespace pike::json {

template <>
struct JsonStruct<pike::ai::proto_detail::ReasoningDetail> {
  static constexpr auto Fields() noexcept {
    using T = pike::ai::proto_detail::ReasoningDetail;
    return std::make_tuple(
        Field("type", &T::type), Field("id", &T::id),
        Field("format", &T::format), Field("index", &T::index),
        Field("text", &T::text), Field("summary", &T::summary),
        Field("data", &T::data), Field("signature", &T::signature));
  }
};

}  // namespace pike::json

namespace pike::ai {
namespace proto_detail {

using pike::ToLowerAscii;
using pike::TrimAscii;

// ---- Shared JSON view & writer helpers ----

std::optional<std::string> FindStr(pike::json::View obj, std::string_view k) {
  const auto s = obj.GetString(k);
  return s ? std::optional<std::string>{std::string{*s}} : std::nullopt;
}

pike::json::View FindObj(pike::json::View obj, std::string_view k) {
  const auto v = obj.Find(k);
  return v.IsObject() ? v : pike::json::View{};
}

std::optional<std::int64_t> FindInt64(pike::json::View obj,
                                      std::string_view k) {
  const auto v = obj.Find(k);
  if (const auto i = v.AsInt64()) return i;
  if (const auto d = v.AsDouble(); d && std::isfinite(*d)) {
    return static_cast<std::int64_t>(*d);
  }
  return std::nullopt;
}

std::optional<double> FindDouble(pike::json::View obj, std::string_view k) {
  const auto d = obj.Find(k).AsDouble();
  return (d && std::isfinite(*d)) ? d : std::nullopt;
}

std::optional<std::int64_t> FirstInt64(
    pike::json::View obj, std::initializer_list<std::string_view> keys) {
  if (!obj) return std::nullopt;
  for (std::string_view k : keys) {
    if (auto v = FindInt64(obj, k)) return v;
  }
  return std::nullopt;
}

std::optional<double> FirstDouble(
    pike::json::View obj, std::initializer_list<std::string_view> keys) {
  if (!obj) return std::nullopt;
  for (std::string_view k : keys) {
    if (auto v = FindDouble(obj, k)) return v;
  }
  return std::nullopt;
}

std::optional<std::string_view> FirstNonEmptyStr(
    pike::json::View obj, std::initializer_list<std::string_view> keys) {
  if (!obj) return std::nullopt;
  for (std::string_view k : keys) {
    if (const auto s = obj.GetString(k); s && !s->empty()) return s;
  }
  return std::nullopt;
}

std::string StripProviderPrefix(std::string_view model,
                                std::string_view prefix) {
  const std::string lp = ToLowerAscii(prefix) + "/";
  return ToLowerAscii(model).starts_with(lp)
             ? std::string{model.substr(lp.size())}
             : std::string{model};
}

void WriteObjectFieldOrEmpty(pike::json::Writer& w, std::string_view key,
                             std::string_view json, bool set_type_obj = false) {
  if (!json.empty()) {
    if (auto doc = pike::json::ParseDoc(json); doc && doc->Root().IsObject()) {
      w.RawField(key, json);
      return;
    }
  }
  w.BeginObject(key);
  if (set_type_obj) w.Field("type", "object");
  w.EndObject();
}

void WriteJsonView(pike::json::Writer& w, pike::json::View v,
                   bool strip_gemini_schema = false) {
  if (const auto b = v.AsBool()) {
    w.Elem(*b);
  } else if (const auto i = v.AsInt64(); v.IsInt() && i) {
    w.Elem(*i);
  } else if (const auto u = v.AsUint64(); v.IsUint() && u) {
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
      const auto k = it.Key();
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

pike::Result<std::string> FinishRequestJson(const pike::json::Writer& w,
                                            std::string_view label) {
  std::string body = w.Finish();
  if (body.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInternal,
        "Failed to serialize " + std::string{label} + " request JSON");
  }
  return body;
}

template <typename WritePartFn, typename WriteTextPartFn>
void WriteToolContentField(pike::json::Writer& w, std::string_view key,
                           const ModelMessage& msg,
                           const WritePartFn& write_part,
                           const WriteTextPartFn& write_text_part) {
  if (msg.content_blocks.empty()) {
    w.Field(key, msg.content);
    return;
  }
  const bool has_text =
      std::ranges::any_of(msg.content_blocks, [](const ContentBlock& cb) {
        return std::holds_alternative<TextBlock>(cb);
      });
  w.BeginArray(key);
  if (!has_text && !msg.content.empty()) write_text_part(w, msg.content);
  for (const auto& cb : msg.content_blocks) write_part(w, cb);
  w.EndArray();
}

// ---- Error classification, pricing, and HTTP SSE lifecycle ----

bool ContainsContextOverflowHint(std::string_view lower_type,
                                 std::string_view lower_msg) noexcept {
  constexpr std::array<std::string_view, 7> kMsgHints = {
      "context_length_exceeded",
      "maximum context length",
      "prompt is too long",
      "input is too long",
      "exceeds the maximum number of tokens",
      "input token count",
      "context window"};
  if (lower_type.find("context_length") != std::string_view::npos ||
      lower_type.find("token_limit") != std::string_view::npos) {
    return true;
  }
  return std::ranges::any_of(kMsgHints, [&](std::string_view h) {
    return lower_msg.find(h) != std::string_view::npos;
  });
}

std::uint64_t ParseRetryAfterMs(
    std::span<const pike::HttpHeader> headers) noexcept {
  if (const auto ms_hdr = pike::FindHttpHeader(headers, "retry-after-ms")) {
    const auto t = TrimAscii(*ms_hdr);
    std::uint64_t ms = 0;
    const auto [ptr, ec] = std::from_chars(t.data(), t.data() + t.size(), ms);
    if (ec == std::errc{} && ptr == t.data() + t.size()) return ms;
  }
  if (const auto sec_hdr = pike::FindHttpHeader(headers, "retry-after")) {
    const auto t = TrimAscii(*sec_hdr);
    double secs = 0.0;
    const auto [ptr, ec] = std::from_chars(t.data(), t.data() + t.size(), secs);
    if (ec == std::errc{} && ptr == t.data() + t.size() && secs > 0.0 &&
        std::isfinite(secs)) {
      return static_cast<std::uint64_t>(std::ceil(secs * 1000.0));
    }
  }
  return 0;
}

pike::Error ClassifyStreamErrorFields(std::string_view type_or_code,
                                      std::string_view message,
                                      std::string_view provider_name) {
  const std::string lt = ToLowerAscii(type_or_code);
  const std::string lm = ToLowerAscii(message);
  pike::ErrorCode code = pike::ErrorCode::kUpstreamServerError;
  if (ContainsContextOverflowHint(lt, lm)) {
    code = pike::ErrorCode::kContextLengthExceeded;
  } else if (lt.find("rate_limit") != std::string::npos ||
             lt.find("overloaded") != std::string::npos ||
             lt.find("resource_exhausted") != std::string::npos ||
             lt.find("too_many_requests") != std::string::npos) {
    code = pike::ErrorCode::kRateLimited;
  } else if (lt.find("auth") != std::string::npos ||
             lt.find("permission") != std::string::npos ||
             lt.find("api_key") != std::string::npos ||
             lt.find("unauthenticated") != std::string::npos) {
    code = pike::ErrorCode::kAuthError;
  } else if (lt.find("invalid_request") != std::string::npos ||
             lt.find("invalid_argument") != std::string::npos ||
             lt.find("bad_request") != std::string::npos) {
    code = pike::ErrorCode::kInvalidArgument;
  }
  std::string msg = std::string{provider_name} + " error";
  if (!type_or_code.empty()) msg += " (" + std::string{type_or_code} + ")";
  if (!message.empty()) msg += ": " + std::string{message};
  return pike::MakeError(code, std::move(msg));
}

pike::Error ClassifyProviderError(long http_status, std::string_view body,
                                  std::uint64_t retry_after_ms,
                                  std::string_view provider_name) {
  std::string err_type, err_msg;
  if (const auto parsed = pike::json::ParseDoc(TrimAscii(body))) {
    const auto root = parsed->Root();
    pike::json::View err_obj{};
    if (root.IsObject()) {
      err_obj = FindObj(root, "error");
      if (!err_obj) err_obj = root;
    } else if (root.IsArray() && root.Size() > 0 && root.At(0).IsObject()) {
      err_obj = FindObj(root.At(0), "error");
    }
    if (err_obj) {
      err_msg = FindStr(err_obj, "message").value_or("");
      if (const auto s =
              FirstNonEmptyStr(err_obj, {"code", "type", "status"})) {
        err_type = std::string{*s};
      }
    }
  }
  const std::string lt = ToLowerAscii(err_type);
  const std::string lm =
      ToLowerAscii(err_msg.empty() ? body : std::string_view{err_msg});
  pike::ErrorCode code = pike::ErrorCode::kUnknown;
  if (http_status == 401 || http_status == 403 ||
      lt.find("auth") != std::string::npos ||
      lt.find("api_key") != std::string::npos || lt == "permission_denied") {
    code = pike::ErrorCode::kAuthError;
  } else if (http_status == 429 || http_status == 529 ||
             lt.find("rate_limit") != std::string::npos ||
             lt.find("overloaded") != std::string::npos ||
             lt == "resource_exhausted") {
    code = pike::ErrorCode::kRateLimited;
  } else if (http_status == 413 || (http_status >= 400 && http_status < 500 &&
                                    ContainsContextOverflowHint(lt, lm))) {
    code = pike::ErrorCode::kContextLengthExceeded;
  } else if (http_status >= 500) {
    code = pike::ErrorCode::kUpstreamServerError;
  } else if (http_status >= 400 && http_status < 500) {
    code = pike::ErrorCode::kInvalidArgument;
  }
  std::string msg =
      std::string{provider_name} + " HTTP " + std::to_string(http_status);
  if (!err_type.empty()) msg += " (" + err_type + ")";
  const std::string_view detail_txt =
      !err_msg.empty() ? std::string_view{err_msg} : TrimAscii(body);
  if (!detail_txt.empty()) {
    msg += ": ";
    msg.append(detail_txt.substr(0, 512));
  }
  return pike::MakeError(code, std::move(msg))
      .WithSysOrHttpCode(http_status)
      .WithRetryAfterMs(retry_after_ms);
}

void ApplyPricingFallback(TokenUsage& usage,
                          const std::optional<ModelPricing>& pricing) noexcept {
  auto nn = [](std::int64_t v) { return std::max<std::int64_t>(0, v); };
  if (usage.total_tokens <= 0) {
    usage.total_tokens = nn(usage.input) + nn(usage.output) +
                         nn(usage.cache_read) + nn(usage.cache_write);
  }
  if (!pricing) return;
  if (usage.cost && !usage.cost->total_from_provider) return;
  constexpr double kPerM = 1'000'000.0;
  const double in_c =
      (static_cast<double>(nn(usage.input)) * pricing->input_per_million) /
      kPerM;
  const double out_c =
      (static_cast<double>(nn(usage.output)) * pricing->output_per_million) /
      kPerM;
  const double cr_c = (static_cast<double>(nn(usage.cache_read)) *
                       pricing->cache_read_per_million) /
                      kPerM;
  const std::int64_t w1h = nn(usage.cache_write_1h.value_or(0));
  const std::int64_t w5m = nn(usage.cache_write - w1h);
  const double cw_c =
      (static_cast<double>(w5m) * pricing->cache_write_per_million +
       static_cast<double>(w1h) * pricing->cache_write_1h_per_million.value_or(
                                      pricing->cache_write_per_million)) /
      kPerM;
  if (usage.cost) {
    if (!usage.cost->list_total) {
      usage.cost->list_total = in_c + out_c + cr_c + cw_c;
    }
    return;
  }
  usage.cost = TokenCost{.input = in_c,
                         .output = out_c,
                         .cache_read = cr_c,
                         .cache_write = cw_c,
                         .total = in_c + out_c + cr_c + cw_c,
                         .total_from_provider = false};
}

class ActiveHttpStreams {
 public:
  explicit ActiveHttpStreams(pike::HttpClient& http) noexcept : http_(http) {}
  ~ActiveHttpStreams() {
    lifetime_.Invalidate();
    const std::vector<pike::OpId> ops(active_ops_.begin(), active_ops_.end());
    active_ops_.clear();
    for (const auto op : ops) (void)http_.Cancel(op);
  }
  ActiveHttpStreams(const ActiveHttpStreams&) = delete;
  ActiveHttpStreams& operator=(const ActiveHttpStreams&) = delete;
  ActiveHttpStreams(ActiveHttpStreams&&) = delete;
  ActiveHttpStreams& operator=(ActiveHttpStreams&&) = delete;

  using FeedEventFn =
      std::move_only_function<pike::Status(const pike::SseParser::Event&)>;
  using FinalizeFn = std::move_only_function<pike::Status()>;

  pike::Result<pike::OpId> StartSseStream(
      pike::HttpRequest request, std::string provider_name,
      FeedEventFn feed_sse_event, FinalizeFn on_eof,
      detail::StreamCompletionCallback on_complete,
      std::size_t max_sse_buffer_bytes) {
    struct Ctx {
      std::string provider_name{}, error_body{};
      long http_status{0};
      std::uint64_t retry_after_ms{0};
      std::optional<pike::Error> decode_error{};
      FeedEventFn feed_event{};
      FinalizeFn finalize{};
      detail::StreamCompletionCallback on_complete{};
      std::unique_ptr<SseParser> parser{};
    };
    auto ctx = std::make_shared<Ctx>();
    ctx->provider_name = std::move(provider_name);
    ctx->feed_event = std::move(feed_sse_event);
    ctx->finalize = std::move(on_eof);
    ctx->on_complete = std::move(on_complete);
    Ctx* raw = ctx.get();
    ctx->parser = std::make_unique<SseParser>(
        [raw](const SseParser::Event& ev) {
          if (raw->decode_error) return;
          if (const auto st = raw->feed_event(ev); !st) {
            raw->decode_error = st.error();
          }
        },
        max_sse_buffer_bytes);

    const auto self = lifetime_.Weak();
    auto started = http_.Start(
        std::move(request),
        {.on_headers =
             [ctx](long status, std::span<const pike::HttpHeader> hdrs) {
               ctx->http_status = status;
               ctx->retry_after_ms = ParseRetryAfterMs(hdrs);
             },
         .on_body =
             [ctx](std::string_view chunk) {
               if (ctx->http_status >= 400) {
                 if (ctx->error_body.size() < 16384) {
                   ctx->error_body.append(
                       chunk.substr(0, 16384 - ctx->error_body.size()));
                 }
                 return;
               }
               if (!ctx->decode_error && !ctx->parser->Feed(chunk)) {
                 ctx->decode_error = ctx->parser->status().error();
               }
             },
         .on_complete =
             [self, ctx](pike::OpId op, const pike::HttpTransferResult& res) {
               if (auto* owner = self.Get()) owner->active_ops_.erase(op);
               if (!ctx->on_complete) return;
               auto finish = [ctx](pike::Status st) {
                 auto cb = std::move(ctx->on_complete);
                 ctx->parser.reset();
                 ctx->feed_event = {};
                 ctx->finalize = {};
                 cb(std::move(st));
               };
               if (!res.ok()) {
                 if (ctx->decode_error &&
                     res.error.code != pike::ErrorCode::kCancelled) {
                   return finish(
                       std::unexpected(std::move(*ctx->decode_error)));
                 }
                 pike::Error err = res.error;
                 if (ctx->retry_after_ms > 0 && err.retry_after_ms == 0) {
                   err.retry_after_ms = ctx->retry_after_ms;
                 }
                 return finish(std::unexpected(std::move(err)));
               }
               if (ctx->http_status >= 400) {
                 return finish(std::unexpected(ClassifyProviderError(
                     ctx->http_status, ctx->error_body, ctx->retry_after_ms,
                     ctx->provider_name)));
               }
               if (!ctx->decode_error && !ctx->parser->Complete()) {
                 ctx->decode_error = ctx->parser->status().error();
               }
               if (!ctx->decode_error && ctx->finalize) {
                 if (const auto st = ctx->finalize(); !st) {
                   ctx->decode_error = st.error();
                 }
               }
               finish(ctx->decode_error ? pike::Status{std::unexpected(
                                              std::move(*ctx->decode_error))}
                                        : pike::Ok());
             }});
    if (!started) return std::unexpected(std::move(started.error()));
    active_ops_.insert(*started);
    return *started;
  }

  bool Cancel(pike::OpId op) noexcept {
    return active_ops_.erase(op) > 0 && http_.Cancel(op);
  }

 private:
  pike::HttpClient& http_;
  pike::LifetimeOwner<ActiveHttpStreams> lifetime_{this};
  std::unordered_set<pike::OpId> active_ops_{};
};

class StreamDecoderBase {
 public:
  StreamDecoderBase(detail::StreamEventCallback on_event,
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
    if (!doc || !doc->Root().IsObject()) {
      const std::string detail =
          doc ? "expected JSON object" : doc.error().message;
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
    for (const auto& tc : completed_tools_) Emit(tc);
    completed_tools_.clear();
    if (saw_usage_) {
      ApplyPricingFallback(usage_, pricing_);
      Emit(usage_);
    }
    Emit(StreamFinished{.reason = finish_reason_,
                        .response_model = response_model_});
    return pike::Ok();
  }

  detail::StreamEventCallback on_event_;
  std::optional<ModelPricing> pricing_;
  std::size_t max_buffer_bytes_{pike::SseParser::kDefaultMaxBufferBytes};
  std::size_t buffered_tool_bytes_{0};
  std::vector<ToolCall> completed_tools_{};
  TokenUsage usage_{};
  bool saw_usage_{false}, emitted_any_{false}, finished_{false};
  FinishReason finish_reason_{FinishReason::kStop};
  std::string response_model_{};
};

template <typename Traits>
class StreamingProtocolAdapter final : public detail::InternalProviderAdapter {
 public:
  StreamingProtocolAdapter(pike::HttpClient& http,
                           detail::ProtocolAdapterConfig config)
      : config_(std::move(config)), streams_(http) {}

  pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, detail::StreamEventCallback on_event,
      detail::StreamCompletionCallback on_complete) override {
    const auto& spec = detail::ProtocolSpecFor(Traits::kProtocol);
    if (config_.require_api_key && config_.api_key.empty()) {
      return pike::Fail(pike::ErrorCode::kAuthError,
                        !spec.missing_key_error.empty()
                            ? std::string{spec.missing_key_error}
                            : ("Missing API key for provider '" +
                               config_.provider_name + "'"));
    }
    PIKE_ASSIGN_OR_RETURN(std::string body,
                          Traits::EncodeRequest(request, config_));

    pike::HttpRequest req;
    req.method = "POST";
    if constexpr (requires { Traits::BuildUrl(request, config_, spec); }) {
      req.url = Traits::BuildUrl(request, config_, spec);
    } else {
      req.url =
          detail::BuildEndpointUrl(config_.base_url, spec.default_base_url,
                                   spec.version_prefix, spec.stream_path);
    }
    req.connect_timeout = config_.connect_timeout;
    req.total_timeout = config_.total_timeout;
    req.idle_timeout = config_.idle_timeout;
    const bool use_oauth_bearer =
        config_.auth_mode == RouteAuthMode::kOAuthBearer ||
        (Traits::kProtocol == ProviderProtocol::kAnthropicMessages &&
         IsAnthropicOAuthToken(config_.api_key));
    if (!config_.api_key.empty()) {
      if (use_oauth_bearer) {
        req.headers.push_back({"authorization", "Bearer " + config_.api_key});
      } else if (auto auth =
                     detail::FormatProtocolAuthValue(spec, config_.api_key);
                 !auth.empty()) {
        req.headers.push_back(
            {std::string{spec.auth_header_name}, std::move(auth)});
      }
    }
    if constexpr (requires { Traits::ExtraHeaders(request, config_); }) {
      for (auto& h : Traits::ExtraHeaders(request, config_)) {
        req.headers.push_back(std::move(h));
      }
    }
    req.headers.push_back({"content-type", "application/json"});
    req.headers.push_back({"accept", "text/event-stream"});
    for (const auto& [k, v] : config_.extra_headers)
      req.headers.push_back({k, v});
    req.body = std::move(body);

    auto dec = std::make_shared<typename Traits::Decoder>(
        std::move(on_event), config_.pricing, config_.max_sse_buffer_bytes);
    const std::string label = !spec.display_name.empty()
                                  ? std::string{spec.display_name}
                                  : config_.provider_name;
    return streams_.StartSseStream(
        std::move(req), label,
        [dec](const pike::SseParser::Event& ev) {
          return dec->FeedSseEvent(ev);
        },
        [dec]() { return dec->Finalize(); },
        [dec, cb = std::move(on_complete)](pike::Status st) mutable {
          if (!st && dec->emitted_any())
            st.error().partial_output_emitted = true;
          if (cb) cb(std::move(st));
        },
        config_.max_sse_buffer_bytes);
  }

  bool Cancel(pike::OpId op) override { return streams_.Cancel(op); }

 private:
  detail::ProtocolAdapterConfig config_;
  ActiveHttpStreams streams_;
};

// ---- Shared usage-cost parsing across all protocol adapters ----

std::optional<TokenCost> ParseCostObject(pike::json::View cv) {
  for (std::string_view k : {"input", "output", "cache_read", "cacheRead",
                             "cache_write", "cacheWrite", "total"}) {
    if (const auto f = cv.Find(k); f && !f.IsNull() && !f.IsNumber()) {
      return std::nullopt;
    }
  }
  for (std::string_view k : {"total_from_provider", "totalFromProvider"}) {
    if (const auto f = cv.Find(k); f && !f.IsNull() && !f.IsBool()) {
      return std::nullopt;
    }
  }
  TokenCost c{};
  c.input = FindDouble(cv, "input").value_or(0.0);
  c.output = FindDouble(cv, "output").value_or(0.0);
  c.cache_read = FirstDouble(cv, {"cache_read", "cacheRead"}).value_or(0.0);
  c.cache_write = FirstDouble(cv, {"cache_write", "cacheWrite"}).value_or(0.0);
  const auto tot = FindDouble(cv, "total");
  c.total = tot.value_or(c.input + c.output + c.cache_read + c.cache_write);
  const auto tfp = cv.GetBool("total_from_provider")
                       ? cv.GetBool("total_from_provider")
                       : cv.GetBool("totalFromProvider");
  c.total_from_provider = tfp.value_or(tot.has_value());
  return c;
}

std::optional<TokenCost> ParseUsageCost(pike::json::View raw) {
  std::optional<TokenCost> cost;
  std::optional<double> scalar_cost;
  if (const auto cv = raw.Find("cost"); cv && !cv.IsNull()) {
    if (const auto d = cv.AsDouble(); d && std::isfinite(*d) && *d >= 0.0) {
      scalar_cost = d;
      cost = TokenCost{.total = *d, .total_from_provider = true};
    } else if (cv.IsObject()) {
      cost = ParseCostObject(cv);
    }
  }
  const bool is_byok = raw.GetBool("is_byok").value_or(false);
  if (const auto cd = FindObj(raw, "cost_details")) {
    const auto d_in =
        FirstDouble(cd, {"input", "upstream_inference_prompt_cost"});
    const auto d_out =
        FirstDouble(cd, {"output", "upstream_inference_completions_cost"});
    const auto d_cr = FirstDouble(cd, {"cache_read", "cacheRead"});
    const auto d_cw = FirstDouble(cd, {"cache_write", "cacheWrite"});
    const auto d_up = FindDouble(cd, "upstream_inference_cost");
    const auto d_up_prompt = FindDouble(cd, "upstream_inference_prompt_cost");
    const auto d_up_comp =
        FindDouble(cd, "upstream_inference_completions_cost");
    if (d_in || d_out || d_cr || d_cw || d_up) {
      if (!cost) cost.emplace();
      if (d_in) cost->input = *d_in;
      if (d_out) cost->output = *d_out;
      if (d_cr) cost->cache_read = *d_cr;
      if (d_cw) cost->cache_write = *d_cw;
      if (is_byok && scalar_cost) {
        std::optional<double> upstream;
        if (d_up && *d_up >= 0.0) {
          upstream = d_up;
        } else if (d_up_prompt && *d_up_prompt >= 0.0 && d_up_comp &&
                   *d_up_comp >= 0.0) {
          upstream = *d_up_prompt + *d_up_comp;
        }
        if (upstream) {
          cost->total = *scalar_cost + *upstream;
          cost->total_from_provider = true;
        } else {
          cost.reset();
        }
      } else if (!cost->total_from_provider && d_up) {
        cost->total = *d_up;
        cost->total_from_provider = true;
      } else if (!cost->total_from_provider && cost->total == 0.0) {
        cost->total =
            cost->input + cost->output + cost->cache_read + cost->cache_write;
      }
    } else if (is_byok && scalar_cost) {
      cost.reset();
    }
  } else if (is_byok && scalar_cost) {
    cost.reset();
  }
  // OpenCode Go/Zen gateways bill against a plan allowance and report
  // `cost: 0` alongside the list-price equivalent.
  if (cost && cost->total_from_provider) {
    if (const auto oc = FindObj(raw, "opencode")) {
      if (const auto lc = FindDouble(oc, "list_cost");
          lc && std::isfinite(*lc) && *lc >= 0.0) {
        cost->list_total = lc;
      }
    }
  }
  return cost;
}

// ---- OpenAI Chat Completions SSE Decoder (zero-alloc View decoding) ----

class OpenAiChatDecoder {
 public:
  explicit OpenAiChatDecoder(
      detail::StreamEventCallback cb,
      std::optional<ModelPricing> pricing = std::nullopt,
      std::size_t max_buf = pike::SseParser::kDefaultMaxBufferBytes)
      : on_event_(std::move(cb)),
        pricing_(std::move(pricing)),
        max_buffer_bytes_(max_buf) {}

  [[nodiscard]] bool emitted_any() const noexcept { return emitted_any_; }
  pike::Status Finalize() noexcept { return pike::Ok(); }

  pike::Status FeedSseEvent(const SseParser::Event& event) {
    if (event.data.empty()) return pike::Ok();
    if (event.data == "[DONE]") {
      FlushPendingReasoningDetails();
      return pike::Ok();
    }
    auto doc = pike::json::ParseDoc(event.data);
    if (!doc || !doc->Root().IsObject()) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        "Malformed OpenAI stream chunk: " +
                            (doc ? std::string{"expected JSON object"}
                                 : doc.error().message));
    }
    const auto root = doc->Root();
    if (const auto err = FindObj(root, "error")) {
      return std::unexpected(MapStreamError(err));
    }
    if (const auto rm = root.GetString("model"); rm && !rm->empty()) {
      response_model_ = std::string{*rm};
    }

    const auto root_usage = FindObj(root, "usage");
    bool emitted_usage = false;
    if (const auto choices = root.Find("choices"); choices.IsArray()) {
      for (auto cit = choices.ArrayIter(); cit.Next();) {
        const auto ch = cit.Value();
        if (!ch.IsObject()) continue;
        if (const auto d = FindObj(ch, "delta")) {
          PIKE_TRY(ApplyDelta(d));
        }
        if (!root_usage) {
          if (const auto cu = FindObj(ch, "usage")) {
            EmitUsage(cu);
            emitted_usage = true;
          }
        }
        if (const auto fr = ch.GetString("finish_reason")) {
          PIKE_ASSIGN_OR_RETURN(const FinishReason reason,
                                ParseFinishReason(*fr));
          FlushPendingReasoningDetails();
          PIKE_TRY(FlushToolCalls());
          Emit(StreamFinished{.reason = reason,
                              .response_model = response_model_});
        }
      }
    }
    if (root_usage && !emitted_usage) EmitUsage(root_usage);
    return pike::Ok();
  }

 private:
  struct PendingToolCall {
    std::string id{}, name{}, arguments{};
  };

  [[nodiscard]] pike::Error MapStreamError(pike::json::View err) const {
    const std::string_view code = err.GetString("code").value_or("");
    const std::string_view type = err.GetString("type").value_or("");
    ErrorCode mapped = type == "server_error" ? ErrorCode::kUpstreamServerError
                                              : ErrorCode::kUpstreamBadRequest;
    constexpr std::array<std::pair<std::string_view, ErrorCode>, 6> kErrs = {{
        {"context_length_exceeded", ErrorCode::kContextLengthExceeded},
        {"invalid_api_key", ErrorCode::kAuthError},
        {"rate_limit_exceeded", ErrorCode::kRateLimited},
        {"slow_down", ErrorCode::kRateLimited},
        {"insufficient_quota", ErrorCode::kUpstreamBadRequest},
        {"credit_balance_exhausted", ErrorCode::kUpstreamBadRequest},
    }};
    for (const auto& [k, v] : kErrs) {
      if (code == k) mapped = v;
    }
    return pike::MakeError(mapped,
                           FindStr(err, "message").value_or("upstream error"))
        .WithPartialOutputEmitted(emitted_any_);
  }

  static pike::Result<FinishReason> ParseFinishReason(std::string_view fr) {
    if (fr == "stop") return FinishReason::kStop;
    if (fr == "length") return FinishReason::kLength;
    if (fr == "tool_calls") return FinishReason::kToolCalls;
    if (fr == "content_filter") return FinishReason::kContentFilter;
    return pike::Fail(
        pike::ErrorCode::kProtocolError,
        "Unknown OpenAI finish_reason: '" + std::string{fr} + "'");
  }

  pike::Status ApplyDelta(pike::json::View d) {
    if (const auto r = FirstNonEmptyStr(
            d, {"reasoning_content", "reasoning", "reasoning_text"})) {
      Emit(ReasoningDelta{.text = std::string{*r}});
    }
    if (const auto sig = FirstNonEmptyStr(
            d, {"reasoning_signature", "thinking_signature", "signature"})) {
      emitted_direct_sig_ = true;
      Emit(ThinkingSignature{.signature = std::string{*sig}});
    }
    if (const auto rd = d.Find("reasoning_details"); rd.IsArray()) {
      PIKE_TRY(MergeReasoningDetails(rd));
    }
    if (const auto cv = d.Find("content"); cv && !cv.IsNull()) {
      const auto content = cv.AsString();
      if (!content) {
        return pike::Fail(
            pike::ErrorCode::kParseError,
            "Malformed OpenAI stream chunk: delta.content must be string");
      }
      FlushPendingReasoningDetails();
      Emit(TextDelta{.text = std::string{*content}});
    }
    if (const auto ts = d.GetString("text_signature"); ts && !ts->empty()) {
      FlushPendingReasoningDetails();
      Emit(TextSignature{.signature = std::string{*ts}});
    }
    if (const auto tcs = d.Find("tool_calls"); tcs.IsArray()) {
      FlushPendingReasoningDetails();
      PIKE_TRY(ApplyToolCallDeltas(tcs));
    }
    return pike::Ok();
  }

  void Emit(const StreamEvent& ev) {
    emitted_any_ = true;
    if (on_event_) on_event_(ev);
  }

  void EmitUsage(pike::json::View raw) {
    const auto ptd = FindObj(raw, "prompt_tokens_details");
    const auto ctd = FindObj(raw, "completion_tokens_details");
    const auto cc = FindObj(raw, "cache_creation");

    auto opt_or = [](std::optional<std::int64_t> a,
                     std::optional<std::int64_t> b) { return a ? a : b; };
    const auto oai_cr = opt_or(
        FirstInt64(ptd, {"cached_tokens"}),
        FirstInt64(raw, {"prompt_cache_hit_tokens", "cached_tokens",
                         "num_cached_tokens", "cache_read", "cacheRead"}));
    const auto oai_cw = opt_or(FirstInt64(ptd, {"cache_write_tokens"}),
                               FirstInt64(raw, {"cache_write", "cacheWrite"}));
    const auto ant_cr = FindInt64(raw, "cache_read_input_tokens");
    const auto ant_cw = FindInt64(raw, "cache_creation_input_tokens");
    const bool split_only = !oai_cr && !oai_cw && (ant_cr || ant_cw);

    const std::int64_t cache_read =
        std::max<std::int64_t>(0, opt_or(oai_cr, ant_cr).value_or(0));
    const std::int64_t cache_write =
        std::max<std::int64_t>(0, opt_or(oai_cw, ant_cw).value_or(0));
    const auto cache_write_1h =
        opt_or(FirstInt64(ptd, {"cache_write_1h_tokens"}),
               opt_or(FirstInt64(cc, {"ephemeral_1h_input_tokens"}),
                      FirstInt64(raw, {"cache_write_1h", "cacheWrite1h"})));
    const auto reasoning =
        opt_or(FirstInt64(ctd, {"reasoning_tokens"}),
               FirstInt64(raw, {"reasoning_tokens", "reasoning"}));
    const std::int64_t output = std::max<std::int64_t>(
        0, FirstInt64(raw, {"completion_tokens", "output"}).value_or(0));
    const auto wire_total = FirstInt64(raw, {"total_tokens", "totalTokens"});

    std::int64_t input = 0;
    if (const auto prompt = FindInt64(raw, "prompt_tokens")) {
      bool includes_cache = true;
      if (split_only && (cache_read > 0 || cache_write > 0)) {
        const bool total_excl =
            wire_total &&
            *wire_total == *prompt + output + cache_read + cache_write;
        if (*prompt < cache_read + cache_write || total_excl) {
          includes_cache = false;
        }
      }
      input = std::max<std::int64_t>(
          0, includes_cache ? (*prompt - cache_read - cache_write) : *prompt);
    } else if (const auto in = FindInt64(raw, "input")) {
      input = std::max<std::int64_t>(0, *in);
    }

    TokenUsage u{
        .input = input,
        .output = output,
        .cache_read = cache_read,
        .cache_write = cache_write,
        .cache_write_1h = cache_write_1h,
        .reasoning = reasoning,
        .total_tokens = (wire_total && *wire_total > 0)
                            ? *wire_total
                            : (input + output + cache_read + cache_write),
        .cost = ParseUsageCost(raw),
    };
    ApplyPricingFallback(u, pricing_);
    Emit(u);
  }

  pike::Status MergeReasoningDetails(pike::json::View arr) {
    auto append_opt = [](std::optional<std::string>& dst,
                         const std::optional<std::string>& src,
                         bool skip_empty = false) {
      if (!src || (skip_empty && src->empty())) return;
      if (!dst) dst.emplace();
      *dst += *src;
    };
    auto merge_meta = [](ReasoningDetail& dst, const ReasoningDetail& src) {
      if (!dst.id && src.id) dst.id = src.id;
      if ((!dst.format || dst.format->empty()) && src.format &&
          !src.format->empty()) {
        dst.format = src.format;
      }
      if (!dst.index && src.index) dst.index = src.index;
    };

    for (auto it = arr.ArrayIter(); it.Next();) {
      const auto obj = it.Value();
      if (!obj.IsObject()) continue;
      ReasoningDetail d{
          .type = FindStr(obj, "type"),
          .id = FindStr(obj, "id"),
          .format = FindStr(obj, "format"),
          .text = FindStr(obj, "text"),
          .summary = FindStr(obj, "summary"),
          .data = FindStr(obj, "data"),
          .signature = FindStr(obj, "signature"),
          .index = FindInt64(obj, "index"),
      };
      if (!d.type) continue;
      const std::size_t add_len = (d.text ? d.text->size() : 0U) +
                                  (d.summary ? d.summary->size() : 0U) +
                                  (d.data ? d.data->size() : 0U) +
                                  (d.signature ? d.signature->size() : 0U);
      if (buffered_reasoning_bytes_ > max_buffer_bytes_ ||
          add_len > max_buffer_bytes_ - buffered_reasoning_bytes_) {
        return pike::Fail(pike::ErrorCode::kProtocolError,
                          "OpenAI stream reasoning_details buffer exceeded "
                          "maximum size of " +
                              std::to_string(max_buffer_bytes_) + " bytes")
            .WithPartialOutputEmitted(emitted_any_);
      }
      buffered_reasoning_bytes_ += add_len;
      if (*d.type == "reasoning.text" && (d.text || d.signature)) {
        if (!pending_reasoning_.empty() &&
            pending_reasoning_.back().type == "reasoning.text") {
          auto& last = pending_reasoning_.back();
          append_opt(last.text, d.text);
          append_opt(last.signature, d.signature, true);
          merge_meta(last, d);
        } else {
          pending_reasoning_.push_back({.type = d.type,
                                        .id = d.id,
                                        .format = d.format,
                                        .text = d.text.value_or(""),
                                        .signature = d.signature,
                                        .index = d.index});
        }
      } else if (*d.type == "reasoning.summary" && d.summary) {
        if (!pending_reasoning_.empty() &&
            pending_reasoning_.back().type == "reasoning.summary") {
          auto& last = pending_reasoning_.back();
          append_opt(last.summary, d.summary);
          merge_meta(last, d);
        } else {
          pending_reasoning_.push_back({.type = d.type,
                                        .id = d.id,
                                        .format = d.format,
                                        .summary = d.summary,
                                        .index = d.index});
        }
      } else if (*d.type == "reasoning.encrypted" && d.data) {
        pending_reasoning_.push_back({.type = d.type,
                                      .id = d.id,
                                      .format = d.format,
                                      .data = d.data,
                                      .index = d.index});
      }
    }
    return pike::Ok();
  }

  void FlushPendingReasoningDetails() {
    buffered_reasoning_bytes_ = 0;
    if (pending_reasoning_.empty()) return;
    if (emitted_direct_sig_) {
      pending_reasoning_.clear();
      return;
    }
    const std::string json = pike::json::ToJsonString(pending_reasoning_);
    pending_reasoning_.clear();
    if (!json.empty()) Emit(ThinkingSignature{.signature = json});
  }

  pike::Status ApplyToolCallDeltas(pike::json::View arr) {
    for (auto it = arr.ArrayIter(); it.Next();) {
      const auto tc = it.Value();
      if (!tc.IsObject()) continue;
      const auto idx =
          static_cast<std::size_t>(FindInt64(tc, "index").value_or(0));
      auto& p = pending_tools_[idx];
      ToolCallDelta delta{.index = idx};
      if (auto id = FindStr(tc, "id")) {
        p.id = *id;
        delta.id = std::move(*id);
      }
      if (const auto fn = FindObj(tc, "function")) {
        if (auto nm = FindStr(fn, "name")) {
          p.name = *nm;
          delta.name = std::move(*nm);
        }
        if (auto args = FindStr(fn, "arguments")) {
          if (buffered_tool_bytes_ > max_buffer_bytes_ ||
              args->size() > max_buffer_bytes_ - buffered_tool_bytes_) {
            return pike::Fail(pike::ErrorCode::kProtocolError,
                              "OpenAI stream tool_calls buffer exceeded "
                              "maximum size of " +
                                  std::to_string(max_buffer_bytes_) + " bytes")
                .WithPartialOutputEmitted(emitted_any_);
          }
          buffered_tool_bytes_ += args->size();
          p.arguments += *args;
          delta.arguments_fragment = std::move(*args);
        }
      }
      Emit(delta);
    }
    return pike::Ok();
  }

  pike::Status FlushToolCalls() {
    for (auto& [_, p] : pending_tools_) {
      if (p.arguments.empty()) p.arguments = "{}";
      if (!pike::json::ParseDoc(p.arguments)) {
        return pike::Fail(pike::ErrorCode::kParseError,
                          "Tool call '" + p.name +
                              "' arguments are not valid JSON: " + p.arguments)
            .WithPartialOutputEmitted(true);
      }
    }
    for (const auto& [idx, p] : pending_tools_) {
      Emit(ToolCall{
          .index = idx, .id = p.id, .name = p.name, .arguments = p.arguments});
    }
    pending_tools_.clear();
    buffered_tool_bytes_ = 0;
    return pike::Ok();
  }

  detail::StreamEventCallback on_event_;
  std::optional<ModelPricing> pricing_;
  std::size_t max_buffer_bytes_, buffered_tool_bytes_{0},
      buffered_reasoning_bytes_{0};
  bool emitted_any_{false}, emitted_direct_sig_{false};
  std::string response_model_{};
  std::map<std::size_t, PendingToolCall> pending_tools_{};
  std::vector<ReasoningDetail> pending_reasoning_{};
};

// ---- 1. Anthropic Messages Protocol ----

constexpr std::string_view kRedactedThinkingPrefix = "redacted_thinking:";

void WriteAnthropicCache(pike::json::Writer& w, CacheRetention r) {
  if (r == CacheRetention::kNone) return;
  w.BeginObject("cache_control");
  w.Field("type", "ephemeral");
  if (r == CacheRetention::kLong) w.Field("ttl", "1h");
  w.EndObject();
}

void WriteAnthropicText(pike::json::Writer& w, std::string_view text,
                        CacheRetention cc = CacheRetention::kNone) {
  w.BeginObject();
  w.Field("type", "text");
  w.Field("text", text);
  WriteAnthropicCache(w, cc);
  w.EndObject();
}

void WriteAnthropicContent(pike::json::Writer& w, const ContentBlock& block,
                           CacheRetention cc = CacheRetention::kNone) {
  std::visit(pike::Overloaded{
                 [&](const TextBlock& t) { WriteAnthropicText(w, t.text, cc); },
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
                   WriteAnthropicCache(w, cc);
                   w.EndObject();
                 },
                 [&](const DocumentBlock& doc) {
                   w.BeginObject();
                   w.Field("type", "document");
                   w.BeginObject("source");
                   w.Field("type", "base64");
                   w.Field("media_type",
                           doc.media_type.empty()
                               ? std::string_view{"application/pdf"}
                               : std::string_view{doc.media_type});
                   w.Field("data", doc.data_base64);
                   w.EndObject();
                   if (!doc.filename.empty()) {
                     w.Field("title", doc.filename);
                   }
                   WriteAnthropicCache(w, cc);
                   w.EndObject();
                 },
             },
             block);
}

class AnthropicDecoder final : public StreamDecoderBase {
 public:
  using StreamDecoderBase::StreamDecoderBase;

  pike::Status FeedSseEvent(const SseParser::Event& sse) {
    if (sse.data.empty() || sse.name == "ping") return pike::Ok();
    PIKE_ASSIGN_OR_RETURN(auto doc, ParseSseJson(sse.data, "Anthropic"));
    const auto obj = doc.Root();
    const std::string type = FindStr(obj, "type").value_or(sse.name);
    if (type == "error") {
      const auto e = FindObj(obj, "error");
      return std::unexpected(
          ClassifyStreamErrorFields(
              e ? FindStr(e, "type").value_or("") : "",
              e ? FindStr(e, "message").value_or("Anthropic stream error")
                : "Anthropic stream error",
              "Anthropic")
              .WithPartialOutputEmitted(emitted_any_));
    }
    if (type == "message_start") {
      if (const auto m = FindObj(obj, "message")) {
        if (const auto rm = m.GetString("model"); rm && !rm->empty()) {
          response_model_ = std::string{*rm};
        }
        if (const auto u = FindObj(m, "usage")) ApplyUsage(u);
      }
    } else if (type == "content_block_start") {
      const auto idx =
          static_cast<std::size_t>(FindInt64(obj, "index").value_or(0));
      if (const auto b = FindObj(obj, "content_block")) {
        HandleBlockStart(idx, b);
      }
    } else if (type == "content_block_delta") {
      const auto idx =
          static_cast<std::size_t>(FindInt64(obj, "index").value_or(0));
      if (const auto d = FindObj(obj, "delta")) {
        PIKE_TRY(HandleBlockDelta(idx, d));
      }
    } else if (type == "content_block_stop") {
      const auto idx =
          static_cast<std::size_t>(FindInt64(obj, "index").value_or(0));
      if (const auto it = blocks_.find(idx);
          it != blocks_.end() && it->second.type == "tool_use") {
        completed_tools_.push_back({.id = it->second.tool_id,
                                    .name = it->second.tool_name,
                                    .arguments = it->second.tool_args.empty()
                                                     ? "{}"
                                                     : it->second.tool_args});
        blocks_.erase(it);
      }
    } else if (type == "message_delta") {
      if (const auto d = FindObj(obj, "delta")) {
        if (const auto sr = d.GetString("stop_reason")) {
          finish_reason_ = *sr == "tool_use"     ? FinishReason::kToolCalls
                           : *sr == "max_tokens" ? FinishReason::kLength
                           : *sr == "refusal"    ? FinishReason::kContentFilter
                                                 : FinishReason::kStop;
        }
      }
      if (const auto u = FindObj(obj, "usage")) ApplyUsage(u);
    } else if (type == "message_stop") {
      return Finalize();
    }
    return pike::Ok();
  }

  pike::Status Finalize() {
    if (finished_) return pike::Ok();
    finished_ = true;
    for (auto& [_, b] : blocks_) {
      if (b.type == "tool_use") {
        completed_tools_.push_back(
            {.id = b.tool_id,
             .name = b.tool_name,
             .arguments = b.tool_args.empty() ? "{}" : b.tool_args});
      }
    }
    blocks_.clear();
    return FinalizeCommon();
  }

 private:
  void HandleBlockStart(std::size_t idx, pike::json::View b) {
    const std::string bt = FindStr(b, "type").value_or("");
    auto& st = blocks_[idx];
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

  pike::Status HandleBlockDelta(std::size_t idx, pike::json::View d) {
    const auto dt = d.GetString("type").value_or("");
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
        auto& st = blocks_[idx];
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
    if (const auto v = FindInt64(u, "cache_read_input_tokens")) {
      usage_.cache_read = *v;
    }
    const auto total_cw = FindInt64(u, "cache_creation_input_tokens");
    if (total_cw) {
      usage_.cache_write = std::max<std::int64_t>(0, *total_cw);
    }
    if (const auto cc = FindObj(u, "cache_creation")) {
      const auto e5m = FindInt64(cc, "ephemeral_5m_input_tokens");
      const auto e1h = FindInt64(cc, "ephemeral_1h_input_tokens");
      if (e1h && *e1h > 0) {
        usage_.cache_write_1h = e1h;
      }
      if (e5m || e1h) {
        const std::int64_t sum = std::max<std::int64_t>(0, e5m.value_or(0)) +
                                 std::max<std::int64_t>(0, e1h.value_or(0));
        if (!total_cw || sum > usage_.cache_write) {
          usage_.cache_write = sum;
        }
      }
    }
    if (auto cost = ParseUsageCost(u)) usage_.cost = std::move(cost);
  }
  struct BlockState {
    std::string type{}, tool_id{}, tool_name{}, tool_args{};
  };
  std::map<std::size_t, BlockState> blocks_{};
};

void WriteAnthropicAssistantContent(pike::json::Writer& w,
                                    const ModelMessage& msg, bool bp,
                                    CacheRetention ret) {
  const CacheRetention cc = bp ? ret : CacheRetention::kNone;
  bool any = false;
  std::optional<std::size_t> last_cc;
  for (std::size_t k = 0; k < msg.blocks.size(); ++k) {
    std::visit(pike::Overloaded{
                   [&](const TextBlock& t) {
                     if (!t.text.empty()) {
                       any = true;
                       last_cc = k;
                     }
                   },
                   [&](const ThinkingBlock& th) {
                     if (!th.signature.empty()) any = true;
                   },
                   [&](const ToolUseBlock&) {
                     any = true;
                     last_cc = k;
                   },
               },
               msg.blocks[k]);
  }
  if (!any) {
    WriteAnthropicText(w, msg.content, cc);
    return;
  }
  for (std::size_t k = 0; k < msg.blocks.size(); ++k) {
    const CacheRetention bcc =
        (bp && last_cc == k) ? ret : CacheRetention::kNone;
    std::visit(pike::Overloaded{
                   [&](const TextBlock& t) {
                     if (!t.text.empty()) WriteAnthropicText(w, t.text, bcc);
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
                     WriteAnthropicCache(w, bcc);
                     w.EndObject();
                   },
               },
               msg.blocks[k]);
  }
}

void WriteAnthropicMessageContent(pike::json::Writer& w,
                                  const ModelMessage& msg, bool bp,
                                  CacheRetention ret) {
  const CacheRetention cc = bp ? ret : CacheRetention::kNone;
  if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
    if (!msg.content_blocks.empty()) {
      for (std::size_t k = 0; k < msg.content_blocks.size(); ++k) {
        WriteAnthropicContent(
            w, msg.content_blocks[k],
            (k + 1 == msg.content_blocks.size()) ? cc : CacheRetention::kNone);
      }
    } else {
      WriteAnthropicText(w, msg.content, cc);
    }
    return;
  }
  if (msg.role == MessageRole::kTool) {
    w.BeginObject();
    w.Field("type", "tool_result");
    w.Field("tool_use_id", msg.tool_call_id);
    WriteToolContentField(
        w, "content", msg,
        [](pike::json::Writer& wr, const ContentBlock& cb) {
          WriteAnthropicContent(wr, cb);
        },
        [](pike::json::Writer& wr, std::string_view txt) {
          WriteAnthropicText(wr, txt);
        });
    WriteAnthropicCache(w, cc);
    w.EndObject();
    return;
  }
  if (msg.role == MessageRole::kAssistant) {
    WriteAnthropicAssistantContent(w, msg, bp, ret);
  }
}

bool IsAsciiDigit(char c) noexcept { return c >= '0' && c <= '9'; }
bool IsAsciiAlpha(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

std::optional<int> ParseSmallNonNegInt(std::string_view digits) noexcept {
  if (digits.empty() || digits.size() > 8) return std::nullopt;
  int value = 0;
  for (const char c : digits) {
    if (!IsAsciiDigit(c)) return std::nullopt;
    value = (value * 10) + (c - '0');
  }
  return value;
}

// Detects Claude 4.6+ and Claude 5+ models that use Anthropic's adaptive
// thinking API (`thinking: {type: "adaptive"}` + `output_config.effort`).
bool IsAnthropicAdaptiveModel(std::string_view model_id) noexcept {
  const std::string lower = ToLowerAscii(TrimAscii(model_id));
  std::string_view tail = lower;
  if (const auto slash = tail.rfind('/');
      slash != std::string_view::npos && slash + 1 < tail.size()) {
    tail = tail.substr(slash + 1);
  }
  const auto pos = tail.find("claude-");
  if (pos == std::string_view::npos) return false;
  tail = tail.substr(pos + 7);
  // Skip optional tier prefix such as "opus-", "sonnet-", "haiku-".
  if (!tail.empty() && IsAsciiAlpha(tail.front())) {
    std::size_t i = 0;
    while (i < tail.size() && IsAsciiAlpha(tail[i])) ++i;
    if (i < tail.size() && tail[i] == '-') {
      tail = tail.substr(i + 1);
    } else {
      return false;
    }
  }
  if (tail.empty() || !IsAsciiDigit(tail.front())) return false;
  std::size_t maj_end = 0;
  while (maj_end < tail.size() && IsAsciiDigit(tail[maj_end])) ++maj_end;
  const auto major = ParseSmallNonNegInt(tail.substr(0, maj_end));
  if (!major) return false;
  if (maj_end < tail.size() && tail[maj_end] != '-' && tail[maj_end] != '.' &&
      tail[maj_end] != '_') {
    return false;
  }
  if (*major >= 5) return true;
  if (*major != 4 || maj_end + 1 >= tail.size()) return false;
  if (tail[maj_end] != '-' && tail[maj_end] != '.') return false;
  const std::string_view rest = tail.substr(maj_end + 1);
  std::size_t min_end = 0;
  while (min_end < rest.size() && IsAsciiDigit(rest[min_end])) ++min_end;
  // Ignore 8-digit release dates such as `claude-sonnet-4-20250514`.
  if (min_end == 0 || min_end > 2) return false;
  if (min_end < rest.size() && rest[min_end] != '-' && rest[min_end] != '.' &&
      rest[min_end] != '_') {
    return false;
  }
  const auto minor = ParseSmallNonNegInt(rest.substr(0, min_end));
  return minor && *minor >= 6;
}

std::string_view AnthropicAdaptiveEffort(ThinkingLevel level) noexcept {
  switch (level) {
    case ThinkingLevel::kMinimal:
    case ThinkingLevel::kLow:
      return "low";
    case ThinkingLevel::kMedium:
      return "medium";
    case ThinkingLevel::kHigh:
      return "high";
    case ThinkingLevel::kXHigh:
    case ThinkingLevel::kMax:
      return "max";
    case ThinkingLevel::kOff:
      return "";
  }
  return "";
}

std::int32_t ResolveAnthropicBudget(ThinkingLevel level,
                                    const ThinkingBudgets& custom) noexcept {
  switch (level) {
    case ThinkingLevel::kOff:
      return 0;
    case ThinkingLevel::kMinimal:
      return custom.minimal.value_or(1024);
    case ThinkingLevel::kLow:
      return custom.low.value_or(2048);
    case ThinkingLevel::kMedium:
      return custom.medium.value_or(8192);
    case ThinkingLevel::kHigh:
      return custom.high.value_or(16384);
    case ThinkingLevel::kXHigh:
      return custom.high.value_or(24576);
    case ThinkingLevel::kMax:
      return custom.high.value_or(32000);
  }
  return 0;
}

struct AnthropicOutputLimit {
  std::int64_t max_tokens{0};
  std::int64_t thinking_budget{0};  // Part of max_tokens; 0 for no thinking.
};

// Anthropic requires a limit, rejects one above the model's own, and rejects
// input plus limit above the context window. The margins for an input counted
// higher than estimated are Pi's (`clampMaxTokensToContext`).
AnthropicOutputLimit ResolveAnthropicOutputLimit(const InferenceRequest& req,
                                                 std::int64_t budget) {
  constexpr std::int64_t kUnknownModelLimit = 8192;
  constexpr std::int64_t kSafetyTokens = 4096;
  constexpr std::int64_t kRoomWithoutWideMargin = 32768;
  constexpr std::int64_t kMinThinkingBudget = 1024;
  constexpr std::int64_t kMinAnswerTokens = 1024;
  const auto input = static_cast<std::int64_t>(req.input_tokens_estimate);
  const bool use_model_limit = req.max_output_tokens > 0 && input > 0;
  std::int64_t limit = req.sampling.max_tokens.value_or(
      use_model_limit ? req.max_output_tokens : kUnknownModelLimit);
  if (budget > 0) limit = std::max(limit, budget + kSafetyTokens);
  if (req.max_output_tokens > 0) limit = std::min(limit, req.max_output_tokens);
  if (req.context_window > 0 && input > 0) {
    const std::int64_t left = req.context_window - input;
    std::int64_t room = left - std::max(kSafetyTokens, input * 15 / 100);
    if (room < kRoomWithoutWideMargin) {
      room = std::min(kRoomWithoutWideMargin, left - kSafetyTokens);
    }
    limit = std::min(limit, std::max<std::int64_t>(1, room));
  }
  budget = std::min(budget, limit - kMinAnswerTokens);
  return {.max_tokens = limit,
          .thinking_budget = budget >= kMinThinkingBudget ? budget : 0};
}

bool NativeAnthropicTools(const InferenceRequest& req) {
  if (req.compat.tool_updates != ToolUpdateMode::kChanges) return false;
  if (req.tool_changes.empty()) return !req.tools.empty();
  return !req.initial_tools.empty() &&
         req.tool_changes.back().message_index <= req.messages.size();
}

void WriteAnthropicDefinition(pike::json::Writer& w, const ToolSchema& t) {
  w.Field("name", t.name);
  if (!t.description.empty()) w.Field("description", t.description);
  WriteObjectFieldOrEmpty(w, "input_schema", t.parameters_json, true);
}

void WriteAnthropicChanges(pike::json::Writer& w,
                           const InferenceRequest::ToolChange& change) {
  w.BeginObject();
  w.Field("role", "system");
  w.BeginArray("content");
  for (const auto& name : change.removed) {
    if (std::ranges::find(change.added, name, &ToolSchema::name) !=
        change.added.end())
      continue;
    w.BeginObject();
    w.Field("type", "tool_removal");
    w.BeginObject("tool");
    w.Field("type", "tool_reference");
    w.Field("name", name);
    w.EndObject();
    w.EndObject();
  }
  for (const auto& tool : change.added) {
    w.BeginObject();
    w.Field("type", "tool_addition");
    w.BeginObject("tool");
    w.Field("type", "tool_definition");
    w.BeginObject("definition");
    WriteAnthropicDefinition(w, tool);
    w.EndObject();
    w.EndObject();
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
}

struct AnthropicTraits {
  static constexpr ProviderProtocol kProtocol =
      ProviderProtocol::kAnthropicMessages;
  using Decoder = AnthropicDecoder;

  static std::vector<pike::HttpHeader> ExtraHeaders(
      const InferenceRequest& req, const detail::ProtocolAdapterConfig& cfg) {
    const bool is_oauth = cfg.auth_mode == RouteAuthMode::kOAuthBearer ||
                          IsAnthropicOAuthToken(cfg.api_key);
    std::vector<pike::HttpHeader> extra = {
        {"anthropic-version", cfg.anthropic_version}};
    std::string betas;
    auto add_beta = [&](std::string_view feat) {
      if (!betas.empty()) betas.push_back(',');
      betas.append(feat);
    };
    if (is_oauth) {
      add_beta("claude-code-20250219");
      add_beta("oauth-2025-04-20");
      extra.push_back({"anthropic-dangerous-direct-browser-access", "true"});
      extra.push_back({"x-app", "cli"});
    }
    if (req.cache.retention == CacheRetention::kLong) {
      add_beta("extended-cache-ttl-2025-04-11");
    }
    if (NativeAnthropicTools(req)) add_beta("inline-tools-2026-09-15");
    if (!betas.empty()) {
      extra.push_back({"anthropic-beta", std::move(betas)});
    }
    return extra;
  }

  // Anthropic enforces a 4-breakpoint limit evaluated in order:
  // tools -> system[0] -> system[1] (system_suffix) -> messages.
  // Standard sessions use tools + system[0] + messages.back() = 3, leaving one
  // slot to also cache system_suffix for 100% same-workspace Turn-1 prefix
  // reuse while preserving cross-cwd reuse on system[0].
  static bool ShouldCacheAnthropicSystemSuffix(
      const InferenceRequest& req, std::size_t unique_msg_bps) noexcept {
    constexpr std::size_t kAnthropicMaxCacheBreakpoints = 4U;
    if (!req.cache.cache_system ||
        req.cache.retention == CacheRetention::kNone ||
        req.system_suffix.empty()) {
      return false;
    }
    const std::size_t used =
        static_cast<std::size_t>(!req.system.empty()) +
        static_cast<std::size_t>(req.cache.cache_tools && !req.tools.empty()) +
        unique_msg_bps;
    return used < kAnthropicMaxCacheBreakpoints;
  }

  static std::set<std::size_t> ValidMessageBreakpoints(
      const InferenceRequest& req) {
    std::set<std::size_t> bps;
    for (const std::size_t idx : req.cache.message_breakpoints) {
      if (idx < req.messages.size()) bps.insert(idx);
    }
    return bps;
  }

  static pike::Result<std::string> EncodeRequest(
      const InferenceRequest& req, const detail::ProtocolAdapterConfig&) {
    const std::string bare = StripProviderPrefix(req.model, "anthropic");
    if (bare.empty()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "Anthropic protocol adapter requires a non-empty model id");
    }
    const bool use_adaptive = req.compat.force_adaptive_thinking.value_or(
        IsAnthropicAdaptiveModel(bare));

    pike::json::Writer w;
    w.BeginObject();
    w.Field("model", bare);
    w.Field("stream", true);
    const AnthropicOutputLimit limit = ResolveAnthropicOutputLimit(
        req, use_adaptive
                 ? 0
                 : ResolveAnthropicBudget(req.thinking, req.thinking_budgets));
    const bool has_output_effort =
        use_adaptive && req.thinking != ThinkingLevel::kOff;
    const bool has_output_schema = req.output_schema.has_value() &&
                                   !req.output_schema->json_schema.empty();
    if (use_adaptive) {
      if (req.thinking != ThinkingLevel::kOff) {
        w.BeginObject("thinking");
        w.Field("type", "adaptive");
        w.EndObject();
      } else {
        w.BeginObject("thinking");
        w.Field("type", "disabled");
        w.EndObject();
        if (req.sampling.temperature) {
          w.Field("temperature", *req.sampling.temperature);
        }
      }
    } else {
      if (limit.thinking_budget > 0) {
        w.BeginObject("thinking");
        w.Field("type", "enabled");
        w.Field("budget_tokens", limit.thinking_budget);
        w.EndObject();
      } else if (req.sampling.temperature) {
        w.Field("temperature", *req.sampling.temperature);
      }
    }
    if (has_output_effort || has_output_schema) {
      w.BeginObject("output_config");
      if (has_output_effort) {
        w.Field("effort", AnthropicAdaptiveEffort(req.thinking));
      }
      if (has_output_schema) {
        w.BeginObject("format");
        w.Field("type", "json_schema");
        WriteObjectFieldOrEmpty(w, "schema", req.output_schema->json_schema,
                                true);
        w.EndObject();
      }
      w.EndObject();
    }
    w.Field("max_tokens", limit.max_tokens);

    const CacheRetention ret = req.cache.retention;
    const std::set<std::size_t> bps = ValidMessageBreakpoints(req);
    const bool cache_system_suffix =
        ShouldCacheAnthropicSystemSuffix(req, bps.size());

    if (!req.system.empty() || !req.system_suffix.empty()) {
      w.BeginArray("system");
      if (!req.system.empty()) {
        WriteAnthropicText(
            w, req.system,
            req.cache.cache_system ? ret : CacheRetention::kNone);
      }
      if (!req.system_suffix.empty()) {
        WriteAnthropicText(w, req.system_suffix,
                           cache_system_suffix ? ret : CacheRetention::kNone);
      }
      w.EndArray();
    }
    const bool native = NativeAnthropicTools(req);
    const auto& initial =
        native && !req.tool_changes.empty() ? req.initial_tools : req.tools;
    if (!initial.empty()) {
      w.BeginArray("tools");
      for (std::size_t i = 0; i < initial.size(); ++i) {
        w.BeginObject();
        WriteAnthropicDefinition(w, initial[i]);
        if (i + 1 == initial.size() && req.cache.cache_tools)
          WriteAnthropicCache(w, ret);
        w.EndObject();
      }
      if (native) {
        w.BeginObject();
        w.Field("name", "__pike_deferred_placeholder__");
        w.Field("description", "Reserved placeholder. Never call this tool.");
        w.RawField("input_schema",
                   R"({"type":"object","properties":{},"required":[]})");
        w.Field("defer_loading", true);
        w.EndObject();
      }
      w.EndArray();
    }

    auto wire_role = [](MessageRole r) -> std::string_view {
      return r == MessageRole::kAssistant ? "assistant" : "user";
    };
    w.BeginArray("messages");
    std::size_t change = 0;
    auto emit_updates = [&](std::size_t end) {
      while (native && change < req.tool_changes.size() &&
             req.tool_changes[change].message_index <= end)
        WriteAnthropicChanges(w, req.tool_changes[change++]);
    };
    for (std::size_t i = 0; i < req.messages.size();) {
      if (req.messages[i].role == MessageRole::kAssistant) emit_updates(i);
      const auto role = wire_role(req.messages[i].role);
      std::size_t run_end = i + 1;
      while (run_end < req.messages.size() &&
             wire_role(req.messages[run_end].role) == role) {
        ++run_end;
      }
      w.BeginObject();
      w.Field("role", role);
      w.BeginArray("content");
      for (std::size_t j = i; j < run_end; ++j) {
        WriteAnthropicMessageContent(w, req.messages[j], bps.contains(j), ret);
      }
      w.EndArray();
      w.EndObject();
      i = run_end;
    }
    emit_updates(req.messages.size());
    w.EndArray();
    w.EndObject();
    return FinishRequestJson(w, "Anthropic");
  }
};

// ---- 2. OpenAI Responses Protocol ----

void WriteResponsesText(pike::json::Writer& w, std::string_view type,
                        std::string_view text) {
  w.BeginObject();
  w.Field("type", type);
  w.Field("text", text);
  w.EndObject();
}

void WriteResponsesOutputText(pike::json::Writer& w, std::string_view text) {
  w.BeginObject();
  w.Field("type", "output_text");
  w.Field("text", text);
  w.BeginArray("annotations");
  w.EndArray();
  w.EndObject();
}

struct ParsedAssistantTextMeta {
  std::string_view id{};
  std::string_view phase{};
};

ParsedAssistantTextMeta ParseAssistantTextSignature(std::string_view sig) {
  if (sig.empty()) return {};
  std::string_view id = sig;
  std::string_view phase;
  if (const auto sep = sig.find('|'); sep != std::string_view::npos) {
    id = sig.substr(0, sep);
    const std::string_view candidate = sig.substr(sep + 1);
    if (candidate == "commentary" || candidate == "final_answer") {
      phase = candidate;
    }
  }
  if (!id.starts_with("msg_") || id.size() > 64U) id = {};
  return {.id = id, .phase = phase};
}

void WriteResponsesInputPart(pike::json::Writer& w, const ContentBlock& block) {
  std::visit(pike::Overloaded{
                 [&](const TextBlock& t) {
                   WriteResponsesText(w, "input_text", t.text);
                 },
                 [&](const ImageBlock& img) {
                   const auto mime = img.mime_type.empty()
                                         ? std::string_view{"image/png"}
                                         : std::string_view{img.mime_type};
                   w.BeginObject();
                   w.Field("type", "input_image");
                   w.Field("image_url",
                           "data:" + std::string{mime} + ";base64," + img.data);
                   w.EndObject();
                 },
                 [&](const DocumentBlock& doc) {
                   const auto mime = doc.media_type.empty()
                                         ? std::string_view{"application/pdf"}
                                         : std::string_view{doc.media_type};
                   w.BeginObject();
                   w.Field("type", "input_file");
                   w.Field("filename", doc.filename.empty()
                                           ? std::string_view{"document.pdf"}
                                           : std::string_view{doc.filename});
                   w.Field("file_data", "data:" + std::string{mime} +
                                            ";base64," + doc.data_base64);
                   w.EndObject();
                 },
             },
             block);
}

std::string WrapCustomToolInputJson(std::string_view raw_input) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("code", raw_input);
  w.EndObject();
  return w.Finish();
}

std::string UnwrapCustomToolInput(std::string_view input_json) {
  if (auto doc = pike::json::ParseDoc(input_json);
      doc.has_value() && doc->Root().IsObject()) {
    if (const auto code = doc->Root().GetString("code")) {
      return std::string{*code};
    }
  }
  return std::string{input_json};
}

class OpenAiResponsesDecoder final : public StreamDecoderBase {
 public:
  using StreamDecoderBase::StreamDecoderBase;

  pike::Status FeedSseEvent(const SseParser::Event& sse) {
    if (sse.data.empty() || sse.data == "[DONE]") return pike::Ok();
    PIKE_ASSIGN_OR_RETURN(auto doc, ParseSseJson(sse.data, "OpenAI Responses"));
    const auto obj = doc.Root();
    const std::string type = FindStr(obj, "type").value_or(sse.name);
    if (type == "error") {
      const auto e = FindObj(obj, "error");
      return FailInner(e ? e : obj);
    }
    if (type == "response.failed") {
      if (const auto r = FindObj(obj, "response")) {
        if (const auto e = FindObj(r, "error")) return FailInner(e);
      }
      return pike::Fail(pike::ErrorCode::kUpstreamServerError,
                        "OpenAI response failed")
          .WithPartialOutputEmitted(emitted_any_);
    }
    if (type == "response.output_text.delta") {
      if (const auto p = FindStr(obj, "delta"); p && !p->empty()) {
        Emit(TextDelta{.text = *p});
      }
    } else if (type == "response.reasoning_summary_text.delta" ||
               type == "response.reasoning_text.delta") {
      if (const auto p = FindStr(obj, "delta"); p && !p->empty()) {
        Emit(ReasoningDelta{.text = *p});
      }
    } else if (type == "response.output_item.added") {
      PIKE_TRY(HandleOutputItemAdded(obj));
    } else if (type == "response.function_call_arguments.delta") {
      PIKE_TRY(HandleFunctionCallArgsDelta(obj));
    } else if (type == "response.custom_tool_call_input.delta") {
      PIKE_TRY(HandleCustomToolCallInputDelta(obj));
    } else if (type == "response.custom_tool_call_input.done") {
      PIKE_TRY(HandleCustomToolCallInputDone(obj));
    } else if (type == "response.output_item.done") {
      PIKE_TRY(HandleOutputItemDone(obj));
    } else if (type == "response.created" || type == "response.in_progress") {
      if (const auto r = FindObj(obj, "response")) {
        if (const auto rm = r.GetString("model"); rm && !rm->empty()) {
          response_model_ = std::string{*rm};
        }
      }
    } else if (type == "response.completed" || type == "response.incomplete") {
      if (const auto r = FindObj(obj, "response")) ApplyCompletedResponse(r);
      return Finalize();
    }
    return pike::Ok();
  }

  pike::Status Finalize() {
    if (finished_) return pike::Ok();
    finished_ = true;
    for (auto& [_, fc] : calls_) {
      completed_tools_.push_back(FinalizePendingCall(fc));
    }
    calls_.clear();
    return FinalizeCommon();
  }

 private:
  struct PendingCall {
    std::string id{}, item_id{}, name{}, args{};
    bool is_custom{false};
  };

  static ToolCall FinalizePendingCall(const PendingCall& fc) {
    return {.id = fc.id,
            .name = fc.name,
            .arguments = fc.is_custom
                             ? WrapCustomToolInputJson(fc.args)
                             : (fc.args.empty() ? std::string{"{}"} : fc.args),
            .item_id = fc.item_id};
  }

  pike::Status FailInner(pike::json::View e) const {
    return std::unexpected(
        ClassifyStreamErrorFields(
            FindStr(e, "code").value_or(FindStr(e, "type").value_or("")),
            FindStr(e, "message").value_or("OpenAI Responses stream error"),
            "OpenAI")
            .WithPartialOutputEmitted(emitted_any_));
  }

  pike::Status HandleOutputItemAdded(pike::json::View obj) {
    const auto idx =
        static_cast<std::size_t>(FindInt64(obj, "output_index").value_or(0));
    const auto it = FindObj(obj, "item");
    if (!it) return pike::Ok();
    const auto itype = it.GetString("type").value_or("");
    if (itype != "function_call" && itype != "custom_tool_call") {
      return pike::Ok();
    }
    auto& fc = calls_[idx];
    fc.is_custom = (itype == "custom_tool_call");
    if (auto cid = FindStr(it, "call_id")) {
      fc.id = std::move(*cid);
      if (auto iid = FindStr(it, "id")) fc.item_id = std::move(*iid);
    } else if (auto id = FindStr(it, "id")) {
      fc.id = std::move(*id);
    }
    if (auto nm = FindStr(it, "name")) fc.name = std::move(*nm);
    std::string initial_fragment;
    if (fc.is_custom) {
      if (auto inp = FindStr(it, "input"); inp && !inp->empty()) {
        PIKE_TRY(ConsumeToolBytes(inp->size(),
                                  "OpenAI Responses custom_tool_call input"));
        fc.args = *inp;
        initial_fragment = std::move(*inp);
      }
    }
    Emit(ToolCallDelta{.index = idx,
                       .id = fc.id,
                       .name = fc.name,
                       .arguments_fragment = std::move(initial_fragment)});
    return pike::Ok();
  }

  pike::Status AppendToolCallDelta(pike::json::View obj, bool is_custom,
                                   std::string_view label) {
    const auto idx =
        static_cast<std::size_t>(FindInt64(obj, "output_index").value_or(0));
    const auto p = FindStr(obj, "delta");
    if (!p) return pike::Ok();
    PIKE_TRY(ConsumeToolBytes(p->size(), label));
    auto& fc = calls_[idx];
    if (is_custom) fc.is_custom = true;
    fc.args += *p;
    Emit(ToolCallDelta{
        .index = idx, .id = fc.id, .name = fc.name, .arguments_fragment = *p});
    return pike::Ok();
  }

  pike::Status ApplyFinalToolPayload(PendingCall& fc, pike::json::View src,
                                     std::string_view field,
                                     std::string_view label) {
    if (auto payload = FindStr(src, field); payload && !payload->empty()) {
      const std::size_t extra = payload->size() > fc.args.size()
                                    ? (payload->size() - fc.args.size())
                                    : 0U;
      PIKE_TRY(ConsumeToolBytes(extra, label));
      fc.args = std::move(*payload);
    }
    return pike::Ok();
  }

  pike::Status HandleFunctionCallArgsDelta(pike::json::View obj) {
    return AppendToolCallDelta(obj, /*is_custom=*/false,
                               "OpenAI Responses function_call arguments");
  }

  pike::Status HandleCustomToolCallInputDelta(pike::json::View obj) {
    return AppendToolCallDelta(obj, /*is_custom=*/true,
                               "OpenAI Responses custom_tool_call input");
  }

  pike::Status HandleCustomToolCallInputDone(pike::json::View obj) {
    const auto idx =
        static_cast<std::size_t>(FindInt64(obj, "output_index").value_or(0));
    auto& fc = calls_[idx];
    fc.is_custom = true;
    return ApplyFinalToolPayload(fc, obj, "input",
                                 "OpenAI Responses custom_tool_call input");
  }

  pike::Status HandleOutputItemDone(pike::json::View obj) {
    const auto idx =
        static_cast<std::size_t>(FindInt64(obj, "output_index").value_or(0));
    const auto it = FindObj(obj, "item");
    if (!it) return pike::Ok();
    const auto itype = it.GetString("type").value_or("");
    if (itype == "reasoning") {
      if (const auto sig = FindStr(it, "encrypted_content");
          sig && !sig->empty()) {
        if (const auto id = FindStr(it, "id");
            id && !id->empty() && id->starts_with("rs_") &&
            id->find('|') == std::string::npos) {
          Emit(ThinkingSignature{.signature = *id + "|" + *sig});
        } else {
          Emit(ThinkingSignature{.signature = *sig});
        }
      }
      return pike::Ok();
    }
    if (itype == "message") {
      std::string id = FindStr(it, "id").value_or("");
      std::string phase = FindStr(it, "phase").value_or("");
      if (phase != "commentary" && phase != "final_answer") {
        phase.clear();
      }
      if ((!id.empty() || !phase.empty()) &&
          emitted_text_sig_indices_.insert(idx).second) {
        Emit(TextSignature{.signature = phase.empty() ? std::move(id)
                                                      : (id + "|" + phase)});
      }
      return pike::Ok();
    }
    if (itype == "function_call" || itype == "custom_tool_call") {
      const bool is_custom = (itype == "custom_tool_call");
      auto& fc = calls_[idx];
      if (is_custom) fc.is_custom = true;
      if (auto cid = FindStr(it, "call_id")) {
        fc.id = std::move(*cid);
        if (auto iid = FindStr(it, "id")) fc.item_id = std::move(*iid);
      } else if (is_custom && fc.id.empty()) {
        if (auto id = FindStr(it, "id")) fc.id = std::move(*id);
      }
      if (auto nm = FindStr(it, "name")) fc.name = std::move(*nm);
      PIKE_TRY(ApplyFinalToolPayload(
          fc, it, is_custom ? "input" : "arguments",
          is_custom ? "OpenAI Responses custom_tool_call input"
                    : "OpenAI Responses function_call arguments"));
      completed_tools_.push_back(FinalizePendingCall(fc));
      calls_.erase(idx);
    }
    return pike::Ok();
  }

  void ApplyCompletedResponse(pike::json::View r) {
    if (const auto rm = r.GetString("model"); rm && !rm->empty()) {
      response_model_ = std::string{*rm};
    }
    if (const auto u = FindObj(r, "usage")) {
      saw_usage_ = true;
      const std::int64_t total_in = FindInt64(u, "input_tokens").value_or(0);
      if (const auto v = FindInt64(u, "output_tokens")) usage_.output = *v;
      const std::int64_t cached =
          FirstInt64(FindObj(u, "input_tokens_details"), {"cached_tokens"})
              .value_or(0);
      if (const auto rs = FirstInt64(FindObj(u, "output_tokens_details"),
                                     {"reasoning_tokens"})) {
        usage_.reasoning = rs;
      }
      usage_.cache_read = cached;
      usage_.input = std::max<std::int64_t>(0, total_in - cached);
      if (auto cost = ParseUsageCost(u)) usage_.cost = std::move(cost);
    }
    if (const auto inc = FindObj(r, "incomplete_details")) {
      const auto reason = inc.GetString("reason").value_or("");
      if (reason == "max_output_tokens")
        finish_reason_ = FinishReason::kLength;
      else if (reason == "content_filter")
        finish_reason_ = FinishReason::kContentFilter;
    }
  }

  std::map<std::size_t, PendingCall> calls_{};
  std::unordered_set<std::size_t> emitted_text_sig_indices_{};
};

void WriteResponsesReasoningItem(pike::json::Writer& w,
                                 const ThinkingBlock& th) {
  std::string_view rs_id;
  std::string_view enc_content = th.signature;
  if (enc_content.starts_with("rs_")) {
    if (const auto sep = enc_content.find('|'); sep != std::string_view::npos) {
      rs_id = enc_content.substr(0, sep);
      enc_content = enc_content.substr(sep + 1);
    }
  }
  w.BeginObject();
  w.Field("type", "reasoning");
  if (!rs_id.empty() && rs_id.size() <= 64U) w.Field("id", rs_id);
  w.Field("encrypted_content", enc_content);
  w.BeginArray("summary");
  if (!th.thinking.empty()) {
    WriteResponsesText(w, "summary_text", th.thinking);
  }
  w.EndArray();
  w.EndObject();
}

// Resolve call and result types against the declarations at the time of
// each call. Gateways may omit the provider item ID.
std::unordered_set<std::string_view> ResponsesCustomCalls(
    const InferenceRequest& req) {
  std::unordered_set<std::string_view> names, calls;
  auto update = [&](const auto& schemas) {
    for (const auto& schema : schemas) {
      if (schema.openai_lark_grammar && !schema.openai_lark_grammar->empty())
        names.insert(schema.name);
      else
        names.erase(schema.name);
    }
  };
  update(req.tool_changes.empty() ? req.tools : req.initial_tools);
  auto change = req.tool_changes.begin();
  for (std::size_t i = 0; i < req.messages.size(); ++i) {
    while (change != req.tool_changes.end() && change->message_index <= i) {
      for (const auto& name : change->removed) names.erase(name);
      update(change->added);
      ++change;
    }
    for (const auto& block : req.messages[i].blocks) {
      const auto* tool = std::get_if<ToolUseBlock>(&block);
      if (!tool || tool->id.empty()) continue;
      if (tool->item_id.starts_with("ctc_") ||
          (!tool->item_id.starts_with("fc_") && names.contains(tool->name)))
        calls.insert(tool->id);
    }
  }
  return calls;
}

void WriteResponsesToolUseItem(
    pike::json::Writer& w, const ToolUseBlock& tu,
    const std::unordered_set<std::string_view>& custom_calls) {
  w.BeginObject();
  if (custom_calls.contains(tu.id)) {
    w.Field("type", "custom_tool_call");
    if (tu.item_id.starts_with("ctc_") && tu.item_id.size() <= 64U) {
      w.Field("id", tu.item_id);
    }
    w.Field("status", "completed");
    w.Field("call_id", tu.id);
    w.Field("name", tu.name);
    w.Field("input", UnwrapCustomToolInput(tu.input_json));
  } else {
    w.Field("type", "function_call");
    if (tu.item_id.starts_with("fc_") && tu.item_id.size() <= 64U) {
      w.Field("id", tu.item_id);
    }
    w.Field("status", "completed");
    w.Field("call_id", tu.id);
    w.Field("name", tu.name);
    w.Field("arguments", tu.input_json.empty()
                             ? std::string_view{"{}"}
                             : std::string_view{tu.input_json});
  }
  w.EndObject();
}

void WriteResponsesMessage(
    pike::json::Writer& w, const ModelMessage& msg,
    const std::unordered_set<std::string_view>& custom_calls,
    std::string_view system_role) {
  if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
    w.BeginObject();
    w.Field("type", "message");
    w.Field("role", msg.role == MessageRole::kSystem ? system_role : "user");
    w.BeginArray("content");
    if (!msg.content_blocks.empty()) {
      for (const auto& cb : msg.content_blocks) WriteResponsesInputPart(w, cb);
    } else {
      WriteResponsesText(w, "input_text", msg.content);
    }
    w.EndArray();
    w.EndObject();
    return;
  }
  if (msg.role == MessageRole::kTool) {
    const bool is_custom = custom_calls.contains(msg.tool_call_id);
    w.BeginObject();
    w.Field("type",
            is_custom ? "custom_tool_call_output" : "function_call_output");
    w.Field("call_id", msg.tool_call_id);
    WriteToolContentField(w, "output", msg, WriteResponsesInputPart,
                          [](pike::json::Writer& wr, std::string_view txt) {
                            WriteResponsesText(wr, "input_text", txt);
                          });
    w.EndObject();
    return;
  }
  if (msg.role != MessageRole::kAssistant) return;

  bool in_text = false;
  auto open_text = [&](ParsedAssistantTextMeta meta = {}) {
    if (!in_text) {
      w.BeginObject();
      w.Field("type", "message");
      w.Field("role", "assistant");
      w.Field("status", "completed");
      if (!meta.id.empty()) w.Field("id", meta.id);
      if (!meta.phase.empty()) w.Field("phase", meta.phase);
      w.BeginArray("content");
      in_text = true;
    }
  };
  auto flush_text = [&]() {
    if (in_text) {
      w.EndArray();
      w.EndObject();
      in_text = false;
    }
  };
  if (msg.blocks.empty()) {
    open_text();
    WriteResponsesOutputText(w, msg.content);
  } else {
    for (const auto& b : msg.blocks) {
      std::visit(pike::Overloaded{
                     [&](const ThinkingBlock& th) {
                       if (th.signature.empty()) return;
                       flush_text();
                       WriteResponsesReasoningItem(w, th);
                     },
                     [&](const TextBlock& t) {
                       if (t.text.empty()) return;
                       const auto meta =
                           ParseAssistantTextSignature(t.signature);
                       if (!meta.id.empty() || !meta.phase.empty()) {
                         flush_text();
                         open_text(meta);
                         WriteResponsesOutputText(w, t.text);
                         flush_text();
                       } else {
                         open_text();
                         WriteResponsesOutputText(w, t.text);
                       }
                     },
                     [&](const ToolUseBlock& tu) {
                       flush_text();
                       WriteResponsesToolUseItem(w, tu, custom_calls);
                     },
                 },
                 b);
    }
  }
  flush_text();
}

struct OpenAiResponsesTraits {
  static constexpr ProviderProtocol kProtocol =
      ProviderProtocol::kOpenAiResponses;
  using Decoder = OpenAiResponsesDecoder;

  static std::vector<pike::HttpHeader> ExtraHeaders(
      const InferenceRequest& req, const detail::ProtocolAdapterConfig& cfg) {
    std::vector<pike::HttpHeader> extra;
    if (cfg.openai_codex) {
      extra.push_back({"originator", "pike"});
      extra.push_back({"OpenAI-Beta", "responses=experimental"});
      if (!cfg.oauth_account_id.empty()) {
        extra.push_back({"chatgpt-account-id", cfg.oauth_account_id});
      }
    }
    if (req.session_id.empty()) return extra;
    auto has_override = [&](std::string_view name) {
      return std::ranges::any_of(cfg.extra_headers, [&](const auto& kv) {
        return ToLowerAscii(kv.first) == name;
      });
    };
    if (!has_override("session-id")) {
      extra.push_back({"session-id", req.session_id});
    }
    if (!has_override("x-client-request-id")) {
      extra.push_back({"x-client-request-id", req.session_id});
    }
    return extra;
  }

  static std::string BuildUrl(const InferenceRequest&,
                              const detail::ProtocolAdapterConfig& cfg,
                              const detail::ProtocolSpec& spec) {
    if (cfg.openai_codex) return cfg.base_url + "/responses";
    return detail::BuildEndpointUrl(cfg.base_url, spec.default_base_url,
                                    spec.version_prefix, spec.stream_path);
  }

  // True when tools added mid-conversation can be sent as incremental updates
  // instead of redeclaring the whole list up front.
  static bool UsesIncrementalTools(const InferenceRequest& req, bool changes) {
    bool incremental =
        (changes || req.compat.tool_updates == ToolUpdateMode::kAdditions) &&
        !req.tool_additions.empty();
    std::size_t last_message = 0, last_tool = 0;
    for (const auto& add : req.tool_additions) {
      if (add.message_index < last_message ||
          add.message_index > req.messages.size() ||
          add.first_tool < last_tool || add.first_tool >= req.tools.size())
        incremental = false;
      last_message = add.message_index;
      last_tool = add.first_tool + 1;
    }
    if (incremental && !changes) {
      for (std::size_t i = req.tool_additions.front().first_tool;
           i < req.tools.size(); ++i) {
        if (req.tools[i].openai_lark_grammar) incremental = false;
      }
    }
    return incremental;
  }

  static void WriteCacheAndSampling(pike::json::Writer& w,
                                    const InferenceRequest& req,
                                    const detail::ProtocolAdapterConfig& cfg,
                                    std::string_view routing_key) {
    if (req.cache.retention != CacheRetention::kNone) {
      if (cfg.allow_prompt_cache_key && !routing_key.empty()) {
        w.Field("prompt_cache_key", routing_key.substr(0, 64));
      }
      if (req.cache.retention == CacheRetention::kLong) {
        w.Field("prompt_cache_retention", "24h");
      }
    }
    if (req.sampling.max_tokens) {
      w.Field("max_output_tokens", *req.sampling.max_tokens);
    }
    if (req.thinking != ThinkingLevel::kOff) {
      w.BeginObject("reasoning");
      w.Field("effort", ThinkingLevelName(req.thinking));
      w.Field("summary", "auto");
      w.EndObject();
    } else if (req.sampling.temperature) {
      w.Field("temperature", *req.sampling.temperature);
    }
    if (req.output_schema.has_value() &&
        !req.output_schema->json_schema.empty()) {
      w.BeginObject("text");
      w.BeginObject("format");
      w.Field("type", "json_schema");
      w.Field("name", req.output_schema->name.empty()
                          ? std::string_view{"response"}
                          : std::string_view{req.output_schema->name});
      WriteObjectFieldOrEmpty(w, "schema", req.output_schema->json_schema,
                              true);
      w.Field("strict", req.output_schema->strict);
      w.EndObject();
      w.EndObject();
    }
  }

  static void WriteTools(pike::json::Writer& w,
                         std::span<const ToolSchema> tools, bool deferred) {
    w.BeginArray("tools");
    for (const auto& t : tools) {
      w.BeginObject();
      if (t.openai_lark_grammar.has_value() &&
          !t.openai_lark_grammar->empty()) {
        w.Field("type", "custom");
        w.Field("name", t.name);
        if (!t.description.empty()) w.Field("description", t.description);
        w.BeginObject("format");
        w.Field("type", "grammar");
        w.Field("syntax", "lark");
        w.Field("definition", *t.openai_lark_grammar);
        w.EndObject();
      } else {
        w.Field("type", "function");
        if (deferred) w.Field("defer_loading", true);
        w.Field("name", t.name);
        if (!t.description.empty()) w.Field("description", t.description);
        WriteObjectFieldOrEmpty(w, "parameters", t.parameters_json, true);
      }
      w.EndObject();
    }
    w.EndArray();
  }

  static void WriteAdditionalTools(pike::json::Writer& w,
                                   std::span<const ToolSchema> items) {
    w.BeginObject();
    w.Field("type", "additional_tools");
    w.Field("role", "developer");
    WriteTools(w, items, false);
    w.EndObject();
  }

  // Declares `items` as loaded before message `message_index`: one
  // `additional_tools` item when the route accepts tool changes, otherwise a
  // completed client `tool_search` call/output pair.
  static void WriteToolAddition(pike::json::Writer& w,
                                std::span<const ToolSchema> items, bool changes,
                                std::size_t message_index,
                                std::size_t first_tool) {
    if (changes) {
      WriteAdditionalTools(w, items);
      return;
    }
    const auto id = "pike_tool_load_" + std::to_string(message_index) + "_" +
                    std::to_string(first_tool);
    std::string query;
    for (const auto& tool : items) {
      if (!query.empty()) query.push_back(' ');
      query += tool.name;
    }
    for (bool output : {false, true}) {
      w.BeginObject();
      w.Field("type", output ? "tool_search_output" : "tool_search_call");
      w.Field("call_id", id);
      w.Field("execution", "client");
      w.Field("status", "completed");
      if (output)
        WriteTools(w, items, true);
      else {
        w.BeginObject("arguments");
        w.Field("query", query);
        w.Field("limit", items.size());
        w.EndObject();
      }
      w.EndObject();
    }
  }

  static pike::Result<std::string> EncodeRequest(
      const InferenceRequest& req, const detail::ProtocolAdapterConfig& cfg) {
    const std::string bare = StripProviderPrefix(req.model, "openai");
    if (bare.empty()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "OpenAI Responses protocol adapter requires a non-empty model id");
    }
    pike::json::Writer w;
    w.BeginObject();
    w.Field("model", bare);
    if (req.compat.supports_store.value_or(true)) {
      w.Field("store", false);
    }
    w.Field("stream", true);
    w.BeginArray("include");
    w.Elem("reasoning.encrypted_content");
    w.EndArray();
    if (!req.system.empty()) {
      w.Field("instructions", req.system);
    }
    const bool changes = req.compat.tool_updates == ToolUpdateMode::kChanges &&
                         req.compat.supports_developer_role.value_or(true);
    const bool incremental = UsesIncrementalTools(req, changes);
    const auto& routing_key = incremental && !req.tool_prefix_key.empty()
                                  ? req.tool_prefix_key
                                  : req.cache.routing_key;
    WriteCacheAndSampling(w, req, cfg, routing_key);
    const auto tools = std::span{req.tools};
    const auto initial_count =
        incremental ? req.tool_additions.front().first_tool : tools.size();
    if (!tools.empty()) {
      if (!changes && initial_count)
        WriteTools(w, tools.first(initial_count), false);
      w.Field("parallel_tool_calls", true);
    }
    const auto custom_calls = ResponsesCustomCalls(req);
    const std::string_view system_role =
        req.compat.supports_developer_role.value_or(true) ? "developer"
                                                          : "system";
    w.BeginArray("input");
    if (changes && initial_count)
      WriteAdditionalTools(w, tools.first(initial_count));
    if (!req.system_suffix.empty()) {
      WriteResponsesMessage(w,
                            ModelMessage{.role = MessageRole::kSystem,
                                         .content = req.system_suffix},
                            custom_calls, system_role);
    }
    std::size_t update = 0;
    for (std::size_t i = 0; i <= req.messages.size(); ++i) {
      while (incremental && update < req.tool_additions.size() &&
             req.tool_additions[update].message_index == i) {
        const auto first = req.tool_additions[update++].first_tool;
        const auto end = update == req.tool_additions.size()
                             ? tools.size()
                             : req.tool_additions[update].first_tool;
        WriteToolAddition(w, tools.subspan(first, end - first), changes, i,
                          first);
      }
      if (i < req.messages.size())
        WriteResponsesMessage(w, req.messages[i], custom_calls, system_role);
    }
    w.EndArray();
    w.EndObject();
    return FinishRequestJson(w, "OpenAI Responses");
  }
};

// ---- 3. Gemini GenerateContent Protocol ----

std::string NormalizeGeminiModelId(std::string_view model) {
  std::string bare =
      StripProviderPrefix(StripProviderPrefix(model, "gemini"), "google");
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
                 [&](const DocumentBlock& doc) {
                   w.BeginObject();
                   w.BeginObject("inlineData");
                   w.Field("mimeType", doc.media_type.empty()
                                           ? std::string_view{"application/pdf"}
                                           : std::string_view{doc.media_type});
                   w.Field("data", doc.data_base64);
                   w.EndObject();
                   w.EndObject();
                 },
             },
             block);
}

class GeminiDecoder final : public StreamDecoderBase {
 public:
  using StreamDecoderBase::StreamDecoderBase;

  pike::Status FeedSseEvent(const SseParser::Event& sse) {
    if (sse.data.empty() || sse.data == "[DONE]") return pike::Ok();
    PIKE_ASSIGN_OR_RETURN(auto doc, ParseSseJson(sse.data, "Gemini"));
    const auto obj = doc.Root();
    if (const auto e = FindObj(obj, "error")) {
      return std::unexpected(
          ClassifyStreamErrorFields(
              FindStr(e, "status").value_or(""),
              FindStr(e, "message").value_or("Gemini stream error"), "Gemini")
              .WithPartialOutputEmitted(emitted_any_));
    }
    if (const auto mv = obj.GetString("modelVersion"); mv && !mv->empty()) {
      response_model_ = std::string{*mv};
    }
    if (const auto u = FindObj(obj, "usageMetadata")) ApplyUsageMetadata(u);
    if (!usage_.cost) {
      if (auto cost = ParseUsageCost(obj)) {
        saw_usage_ = true;
        usage_.cost = std::move(cost);
      }
    }
    if (const auto cands = obj.Find("candidates");
        cands.IsArray() && cands.Size() > 0 && cands.At(0).IsObject()) {
      const auto cobj = cands.At(0);
      if (const auto content = FindObj(cobj, "content")) {
        if (const auto parts = content.Find("parts"); parts.IsArray()) {
          for (auto pit = parts.ArrayIter(); pit.Next();) {
            if (pit.Value().IsObject()) {
              PIKE_TRY(HandleCandidatePart(pit.Value()));
            }
          }
        }
      }
      if (const auto fr = cobj.GetString("finishReason")) {
        finish_reason_ =
            *fr == "MAX_TOKENS" ? FinishReason::kLength
            : (*fr == "SAFETY" || *fr == "RECITATION" || *fr == "BLOCKLIST" ||
               *fr == "PROHIBITED_CONTENT" || *fr == "SPII")
                ? FinishReason::kContentFilter
                : FinishReason::kStop;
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
  void ApplyUsageMetadata(pike::json::View u) {
    saw_usage_ = true;
    const std::int64_t prompt = FindInt64(u, "promptTokenCount").value_or(0);
    const std::int64_t cands = FindInt64(u, "candidatesTokenCount").value_or(0);
    const std::int64_t cached =
        FindInt64(u, "cachedContentTokenCount").value_or(0);
    const std::int64_t thoughts =
        FindInt64(u, "thoughtsTokenCount").value_or(0);
    usage_.cache_read = cached;
    usage_.input = std::max<std::int64_t>(0, prompt - cached);
    usage_.reasoning = thoughts;
    usage_.output = cands + thoughts;
    if (auto cost = ParseUsageCost(u)) usage_.cost = std::move(cost);
  }

  pike::Status HandleCandidatePart(pike::json::View pobj) {
    const bool is_thought = pobj.GetBool("thought").value_or(false);
    const std::string sig = FindStr(pobj, "thoughtSignature").value_or("");
    if (const auto fc = FindObj(pobj, "functionCall")) {
      if (!sig.empty()) Emit(ThinkingSignature{.signature = sig});
      std::string name = FindStr(fc, "name").value_or("");
      std::string cid = FindStr(fc, "id").value_or(
          "gemini_call_" + std::to_string(next_call_seq_++));
      std::string args = "{}";
      if (const auto a = fc.Find("args")) {
        if (auto dumped = a.AsRawJson(); !dumped.empty()) {
          args = std::move(dumped);
        }
      }
      PIKE_TRY(ConsumeToolBytes(args.size(),
                                "Gemini stream functionCall arguments"));
      Emit(ToolCallDelta{.index = completed_tools_.size(),
                         .id = cid,
                         .name = name,
                         .arguments_fragment = args});
      completed_tools_.push_back({.id = std::move(cid),
                                  .name = std::move(name),
                                  .arguments = std::move(args)});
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

void WriteGeminiAssistantParts(pike::json::Writer& w, const ModelMessage& msg) {
  std::string pending_sig;
  bool attached_sig = false;
  bool emitted_any = false;
  for (const auto& b : msg.blocks) {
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
      for (const auto& cb : msg.content_blocks) WriteGeminiUserPart(w, cb);
    } else {
      w.BeginObject();
      w.Field("text", msg.content);
      w.EndObject();
    }
    return;
  }
  if (msg.role == MessageRole::kTool) {
    const auto it = names_by_id.find(msg.tool_call_id);
    w.BeginObject();
    w.BeginObject("functionResponse");
    if (!msg.tool_call_id.empty()) w.Field("id", msg.tool_call_id);
    w.Field("name", it != names_by_id.end() ? std::string_view{it->second}
                                            : std::string_view{"tool"});
    w.BeginObject("response");
    w.Field("output", msg.content);
    w.EndObject();
    w.EndObject();
    w.EndObject();
    for (const auto& cb : msg.content_blocks) {
      if (std::holds_alternative<ImageBlock>(cb)) WriteGeminiUserPart(w, cb);
    }
    return;
  }
  if (msg.role == MessageRole::kAssistant) {
    WriteGeminiAssistantParts(w, msg);
  }
}

void WriteGeminiTools(pike::json::Writer& w,
                      const std::vector<ToolSchema>& tools) {
  w.BeginArray("tools");
  w.BeginObject();
  w.BeginArray("functionDeclarations");
  for (const auto& t : tools) {
    w.BeginObject();
    w.Field("name", t.name);
    if (!t.description.empty()) w.Field("description", t.description);
    if (auto doc = t.parameters_json.empty()
                       ? pike::Result<pike::json::Doc>{std::unexpected(
                             pike::MakeError(ErrorCode::kParseError, ""))}
                       : pike::json::ParseDoc(t.parameters_json);
        doc && doc->Root().IsObject()) {
      w.Key("parameters");
      WriteJsonView(w, doc->Root(), /*strip_gemini_schema=*/true);
    } else {
      w.BeginObject("parameters");
      w.Field("type", "object");
      w.EndObject();
    }
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  w.EndArray();
}

std::optional<int> GetGeminiMajorVersion(std::string_view lower_id) noexcept {
  std::size_t pos = 0;
  while ((pos = lower_id.find("gemini-", pos)) != std::string_view::npos) {
    std::string_view tail = lower_id.substr(pos + 7);
    if (tail.starts_with("live-")) tail.remove_prefix(5);
    std::size_t end = 0;
    while (end < tail.size() && IsAsciiDigit(tail[end])) ++end;
    if (const auto major = ParseSmallNonNegInt(tail.substr(0, end))) {
      return major;
    }
    pos += 7;
  }
  return std::nullopt;
}

bool UsesGoogleThinkingLevel(std::string_view bare_model) noexcept {
  const std::string id = ToLowerAscii(TrimAscii(bare_model));
  if (id == "gemini-flash-latest" || id == "gemini-flash-lite-latest") {
    return true;
  }
  if (id.find("gemma-4") != std::string::npos ||
      id.find("gemma4") != std::string::npos) {
    return true;
  }
  if (const auto major = GetGeminiMajorVersion(id); major && *major >= 4) {
    return true;
  }
  // Match Gemini 3 Pro/Flash IDs with or without a minor version, such as
  // gemini-3-flash-preview, gemini-3.1-pro-preview, and gemini-3.8-flash.
  std::size_t pos = 0;
  while ((pos = id.find("gemini-3", pos)) != std::string::npos) {
    std::string_view tail = std::string_view{id}.substr(pos + 8);
    if (tail.starts_with('.')) {
      std::size_t d = 1;
      while (d < tail.size() && IsAsciiDigit(tail[d])) ++d;
      if (d > 1) tail.remove_prefix(d);
    }
    if (tail.starts_with("-pro") || tail.starts_with("-flash")) return true;
    pos += 8;
  }
  return false;
}

std::string_view ToGoogleThinkingLevel(ThinkingLevel level) noexcept {
  switch (level) {
    case ThinkingLevel::kMinimal:
      return "MINIMAL";
    case ThinkingLevel::kLow:
      return "LOW";
    case ThinkingLevel::kMedium:
      return "MEDIUM";
    case ThinkingLevel::kHigh:
      return "HIGH";
    case ThinkingLevel::kXHigh:
    case ThinkingLevel::kMax:
      return "XHIGH";
    case ThinkingLevel::kOff:
      return "";
  }
  return "";
}

std::int32_t ResolveGeminiBudget(std::string_view bare_model,
                                 ThinkingLevel level,
                                 const ThinkingBudgets& custom) noexcept {
  if (level == ThinkingLevel::kOff) return 0;
  const ThinkingLevel eff =
      (level == ThinkingLevel::kXHigh || level == ThinkingLevel::kMax)
          ? ThinkingLevel::kHigh
          : level;
  switch (eff) {
    case ThinkingLevel::kMinimal:
      if (custom.minimal) return *custom.minimal;
      break;
    case ThinkingLevel::kLow:
      if (custom.low) return *custom.low;
      break;
    case ThinkingLevel::kMedium:
      if (custom.medium) return *custom.medium;
      break;
    case ThinkingLevel::kHigh:
      if (custom.high) return *custom.high;
      break;
    default:
      break;
  }
  const std::string lower = ToLowerAscii(bare_model);
  if (lower.find("2.5-pro") != std::string::npos) {
    switch (eff) {
      case ThinkingLevel::kMinimal:
        return 128;
      case ThinkingLevel::kLow:
        return 2048;
      case ThinkingLevel::kMedium:
        return 8192;
      default:
        return 32768;
    }
  }
  if (lower.find("2.5-flash-lite") != std::string::npos) {
    switch (eff) {
      case ThinkingLevel::kMinimal:
        return 512;
      case ThinkingLevel::kLow:
        return 2048;
      case ThinkingLevel::kMedium:
        return 8192;
      default:
        return 24576;
    }
  }
  if (lower.find("2.5-flash") != std::string::npos) {
    switch (eff) {
      case ThinkingLevel::kMinimal:
        return 128;
      case ThinkingLevel::kLow:
        return 2048;
      case ThinkingLevel::kMedium:
        return 8192;
      default:
        return 24576;
    }
  }
  switch (level) {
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
    case ThinkingLevel::kOff:
      return 0;
  }
  return 0;
}

struct GeminiTraits {
  static constexpr ProviderProtocol kProtocol =
      ProviderProtocol::kGeminiGenerateContent;
  using Decoder = GeminiDecoder;

  static std::string BuildUrl(const InferenceRequest& req,
                              const detail::ProtocolAdapterConfig& cfg,
                              const detail::ProtocolSpec& spec) {
    return detail::BuildEndpointUrl(
        cfg.base_url, spec.default_base_url, spec.version_prefix,
        "/models/" + NormalizeGeminiModelId(req.model) +
            ":streamGenerateContent?alt=sse");
  }

  static pike::Result<std::string> EncodeRequest(
      const InferenceRequest& req, const detail::ProtocolAdapterConfig&) {
    const std::string bare = NormalizeGeminiModelId(req.model);
    if (bare.empty()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "Gemini protocol adapter requires a non-empty model id");
    }
    pike::json::Writer w;
    w.BeginObject();
    if (!req.system.empty()) {
      w.BeginObject("systemInstruction");
      w.BeginArray("parts");
      w.BeginObject();
      w.Field("text", req.system);
      w.EndObject();
      w.EndArray();
      w.EndObject();
    }
    if (!req.tools.empty()) WriteGeminiTools(w, req.tools);

    const bool has_thinking = req.thinking != ThinkingLevel::kOff;
    const bool has_output_schema = req.output_schema.has_value() &&
                                   !req.output_schema->json_schema.empty();
    if (req.sampling.temperature || req.sampling.max_tokens || has_thinking ||
        has_output_schema) {
      w.BeginObject("generationConfig");
      if (req.sampling.temperature) {
        w.Field("temperature", *req.sampling.temperature);
      }
      if (req.sampling.max_tokens) {
        w.Field("maxOutputTokens", *req.sampling.max_tokens);
      }
      if (has_thinking) {
        w.BeginObject("thinkingConfig");
        w.Field("includeThoughts", true);
        if (UsesGoogleThinkingLevel(bare)) {
          w.Field("thinkingLevel", ToGoogleThinkingLevel(req.thinking));
        } else {
          w.Field("thinkingBudget", ResolveGeminiBudget(bare, req.thinking,
                                                        req.thinking_budgets));
        }
        w.EndObject();
      }
      if (has_output_schema) {
        w.Field("responseMimeType", "application/json");
        WriteObjectFieldOrEmpty(w, "responseJsonSchema",
                                req.output_schema->json_schema, true);
      }
      w.EndObject();
    }

    std::unordered_map<std::string, std::string> names_by_id;
    for (const auto& m : req.messages) {
      for (const auto& b : m.blocks) {
        if (const auto* tu = std::get_if<ToolUseBlock>(&b);
            tu && !tu->id.empty() && !tu->name.empty()) {
          names_by_id[tu->id] = tu->name;
        }
      }
    }

    auto wire_role = [](MessageRole r) -> std::string_view {
      return r == MessageRole::kAssistant ? "model" : "user";
    };
    w.BeginArray("contents");
    bool emitted_system_suffix = req.system_suffix.empty();
    if (!emitted_system_suffix &&
        (req.messages.empty() || wire_role(req.messages[0].role) != "user")) {
      w.BeginObject();
      w.Field("role", "user");
      w.BeginArray("parts");
      w.BeginObject();
      w.Field("text", req.system_suffix);
      w.EndObject();
      w.EndArray();
      w.EndObject();
      emitted_system_suffix = true;
    }
    for (std::size_t i = 0; i < req.messages.size();) {
      const auto role = wire_role(req.messages[i].role);
      std::size_t run_end = i + 1;
      while (run_end < req.messages.size() &&
             wire_role(req.messages[run_end].role) == role) {
        ++run_end;
      }
      w.BeginObject();
      w.Field("role", role);
      w.BeginArray("parts");
      if (!emitted_system_suffix && role == "user") {
        w.BeginObject();
        w.Field("text", req.system_suffix);
        w.EndObject();
        emitted_system_suffix = true;
      }
      for (std::size_t j = i; j < run_end; ++j) {
        WriteGeminiMessageParts(w, req.messages[j], names_by_id);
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

// ---- 4. OpenAI Chat Completions Protocol ----

void WriteCompatText(pike::json::Writer& w, std::string_view text,
                     CacheRetention cc = CacheRetention::kNone) {
  w.BeginObject();
  w.Field("type", "text");
  w.Field("text", text);
  WriteAnthropicCache(w, cc);
  w.EndObject();
}

void WriteCompatPart(pike::json::Writer& w, const ContentBlock& block,
                     CacheRetention cc = CacheRetention::kNone) {
  std::visit(
      pike::Overloaded{
          [&](const TextBlock& t) { WriteCompatText(w, t.text, cc); },
          [&](const ImageBlock& img) {
            const auto mime = img.mime_type.empty()
                                  ? std::string_view{"image/png"}
                                  : std::string_view{img.mime_type};
            w.BeginObject();
            w.Field("type", "image_url");
            w.BeginObject("image_url");
            w.Field("url", "data:" + std::string{mime} + ";base64," + img.data);
            w.EndObject();
            WriteAnthropicCache(w, cc);
            w.EndObject();
          },
          [&](const DocumentBlock& doc) {
            const std::string_view name = doc.filename.empty()
                                              ? std::string_view{"document.pdf"}
                                              : std::string_view{doc.filename};
            WriteCompatText(
                w,
                "[PDF attachment: " + std::string{name} +
                    " (not natively supported on chat completions)]",
                cc);
          },
      },
      block);
}

void WriteCompatTextField(pike::json::Writer& w, std::string_view text,
                          CacheRetention cc) {
  if (cc != CacheRetention::kNone && !text.empty()) {
    w.BeginArray("content");
    WriteCompatText(w, text, cc);
    w.EndArray();
  } else {
    w.Field("content", text);
  }
}

void WriteCompatContentBlocks(pike::json::Writer& w,
                              std::span<const ContentBlock> blocks,
                              CacheRetention cc,
                              std::string_view leading_text = {}) {
  w.BeginArray("content");
  if (!leading_text.empty()) WriteCompatText(w, leading_text);
  for (std::size_t k = 0; k < blocks.size(); ++k) {
    WriteCompatPart(w, blocks[k],
                    (k + 1 == blocks.size()) ? cc : CacheRetention::kNone);
  }
  w.EndArray();
}

void WriteCompatAssistantMessage(pike::json::Writer& w, const ModelMessage& msg,
                                 CacheRetention cc) {
  w.Field("role", "assistant");
  if (msg.blocks.empty()) {
    WriteCompatTextField(w, msg.content, cc);
    return;
  }
  std::string text;
  std::string reasoning;
  std::vector<const ToolUseBlock*> calls;
  for (const auto& b : msg.blocks) {
    std::visit(pike::Overloaded{
                   [&](const TextBlock& t) { text += t.text; },
                   [&](const ThinkingBlock& th) { reasoning += th.thinking; },
                   [&](const ToolUseBlock& tu) { calls.push_back(&tu); },
               },
               b);
  }
  if (!text.empty() || calls.empty()) {
    WriteCompatTextField(w, text.empty() ? msg.content : text, cc);
  } else {
    w.NullField("content");
  }
  if (!reasoning.empty()) w.Field("reasoning_content", reasoning);
  if (!calls.empty()) {
    w.BeginArray("tool_calls");
    for (const auto* tu : calls) {
      w.BeginObject();
      w.Field("id", tu->id);
      w.Field("type", "function");
      w.BeginObject("function");
      w.Field("name", tu->name);
      w.Field("arguments", tu->input_json.empty()
                               ? std::string_view{"{}"}
                               : std::string_view{tu->input_json});
      w.EndObject();
      w.EndObject();
    }
    w.EndArray();
  }
}

void WriteCompatMessage(pike::json::Writer& w, const ModelMessage& msg,
                        std::string_view system_role,
                        CacheRetention cc = CacheRetention::kNone) {
  w.BeginObject();
  if (msg.role == MessageRole::kUser || msg.role == MessageRole::kSystem) {
    w.Field("role", msg.role == MessageRole::kSystem ? system_role : "user");
    if (!msg.content_blocks.empty()) {
      WriteCompatContentBlocks(w, msg.content_blocks, cc);
    } else {
      WriteCompatTextField(w, msg.content, cc);
    }
  } else if (msg.role == MessageRole::kTool) {
    w.Field("role", "tool");
    w.Field("tool_call_id", msg.tool_call_id);
    if (!msg.content_blocks.empty()) {
      const bool has_text =
          std::ranges::any_of(msg.content_blocks, [](const ContentBlock& cb) {
            return std::holds_alternative<TextBlock>(cb);
          });
      WriteCompatContentBlocks(
          w, msg.content_blocks, cc,
          has_text ? std::string_view{} : std::string_view{msg.content});
    } else {
      WriteCompatTextField(w, msg.content, cc);
    }
  } else {
    WriteCompatAssistantMessage(w, msg, cc);
  }
  w.EndObject();
}

void WriteCompatThinkingParam(pike::json::Writer& w, ThinkingLevel thinking,
                              std::string_view thinking_format) {
  if (thinking == ThinkingLevel::kOff) return;
  const std::string_view tf =
      thinking_format.empty() ? std::string_view{"openai"} : thinking_format;
  if (tf == "openai") {
    w.Field("reasoning_effort", ThinkingLevelName(thinking));
  } else if (tf == "openrouter") {
    w.BeginObject("reasoning");
    w.Field("effort", ThinkingLevelName(thinking));
    w.EndObject();
  } else if (tf == "deepseek" || tf == "qwen") {
    w.Field("enable_thinking", true);
  } else if (tf == "zai") {
    w.BeginObject("thinking");
    w.Field("type", "enabled");
    w.EndObject();
  }
}

void WriteCompatFirstUserWithSuffix(pike::json::Writer& w,
                                    const ModelMessage& first,
                                    std::string_view suffix,
                                    CacheRetention msg_cc) {
  w.BeginObject();
  w.Field("role", "user");
  if (!first.content_blocks.empty()) {
    WriteCompatContentBlocks(w, first.content_blocks, msg_cc, suffix);
  } else {
    std::string combined{suffix};
    if (!first.content.empty()) {
      combined += "\n\n";
      combined += first.content;
    }
    WriteCompatTextField(w, combined, msg_cc);
  }
  w.EndObject();
}

void WriteCompatTools(pike::json::Writer& w,
                      const std::vector<ToolSchema>& tools,
                      CacheRetention last_tool_cc) {
  if (tools.empty()) return;
  w.BeginArray("tools");
  for (std::size_t i = 0; i < tools.size(); ++i) {
    const auto& t = tools[i];
    w.BeginObject();
    w.Field("type", "function");
    w.BeginObject("function");
    w.Field("name", t.name);
    if (!t.description.empty()) w.Field("description", t.description);
    WriteObjectFieldOrEmpty(w, "parameters", t.parameters_json, true);
    w.EndObject();
    if (i + 1 == tools.size()) WriteAnthropicCache(w, last_tool_cc);
    w.EndObject();
  }
  w.EndArray();
}

struct OpenAiChatTraits {
  static constexpr ProviderProtocol kProtocol =
      ProviderProtocol::kOpenAiChatCompletions;
  using Decoder = OpenAiChatDecoder;

  static pike::Result<std::string> EncodeRequest(
      const InferenceRequest& req, const detail::ProtocolAdapterConfig& cfg) {
    const std::string wire_model =
        cfg.provider_name.empty()
            ? req.model
            : StripProviderPrefix(req.model, cfg.provider_name);
    if (wire_model.empty()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "OpenAI Chat Completions protocol adapter requires a "
                        "non-empty model id");
    }
    const ProviderCompat& compat = req.compat;
    const std::string_view system_role =
        compat.supports_developer_role.value_or(false) ? "developer" : "system";
    const bool use_anthropic_cache =
        compat.cache_control_format == "anthropic" &&
        req.cache.retention != CacheRetention::kNone;
    const CacheRetention cache_ret =
        use_anthropic_cache ? req.cache.retention : CacheRetention::kNone;

    pike::json::Writer w;
    w.BeginObject();
    w.Field("model", wire_model);
    w.Field("stream", true);
    if (compat.supports_usage_in_streaming.value_or(true)) {
      w.BeginObject("stream_options");
      w.Field("include_usage", true);
      w.EndObject();
    }
    if (compat.supports_store.value_or(false)) w.Field("store", false);
    if (req.sampling.temperature) {
      w.Field("temperature", *req.sampling.temperature);
    }
    if (req.sampling.max_tokens) {
      w.Field(compat.max_tokens_field == "max_completion_tokens"
                  ? std::string_view{"max_completion_tokens"}
                  : std::string_view{"max_tokens"},
              *req.sampling.max_tokens);
    }
    WriteCompatThinkingParam(w, req.thinking, compat.thinking_format);
    if (req.output_schema.has_value() &&
        !req.output_schema->json_schema.empty()) {
      w.BeginObject("response_format");
      w.Field("type", "json_schema");
      w.BeginObject("json_schema");
      w.Field("name", req.output_schema->name.empty()
                          ? std::string_view{"response"}
                          : std::string_view{req.output_schema->name});
      WriteObjectFieldOrEmpty(w, "schema", req.output_schema->json_schema,
                              true);
      w.Field("strict", req.output_schema->strict);
      w.EndObject();
      w.EndObject();
    }
    if (req.cache.retention != CacheRetention::kNone &&
        cfg.allow_prompt_cache_key && !req.cache.routing_key.empty()) {
      w.Field("prompt_cache_key",
              std::string_view{req.cache.routing_key}.substr(0, 64));
    }

    std::set<std::size_t> bps(req.cache.message_breakpoints.begin(),
                              req.cache.message_breakpoints.end());
    w.BeginArray("messages");
    if (!req.system.empty()) {
      w.BeginObject();
      w.Field("role", system_role);
      WriteCompatTextField(
          w, req.system,
          req.cache.cache_system ? cache_ret : CacheRetention::kNone);
      w.EndObject();
    }
    bool emitted_suffix = req.system_suffix.empty();
    if (!emitted_suffix &&
        (req.messages.empty() || req.messages[0].role != MessageRole::kUser)) {
      w.BeginObject();
      w.Field("role", "user");
      w.Field("content", req.system_suffix);
      w.EndObject();
      emitted_suffix = true;
    }
    for (std::size_t i = 0; i < req.messages.size(); ++i) {
      const CacheRetention msg_cc =
          bps.contains(i) ? cache_ret : CacheRetention::kNone;
      if (!emitted_suffix && i == 0 &&
          req.messages[i].role == MessageRole::kUser) {
        emitted_suffix = true;
        WriteCompatFirstUserWithSuffix(w, req.messages[i], req.system_suffix,
                                       msg_cc);
        continue;
      }
      WriteCompatMessage(w, req.messages[i], system_role, msg_cc);
    }
    w.EndArray();
    WriteCompatTools(w, req.tools,
                     req.cache.cache_tools ? cache_ret : CacheRetention::kNone);
    w.EndObject();
    return FinishRequestJson(w, "OpenAI Chat Completions");
  }
};

// ---- 5. Internal Mock Adapter ----

Result<std::string> ReadMockFile(const char* path) {
  auto content = pike::ReadFileToString(path);
  if (!content) {
    return Fail(ErrorCode::kIoError,
                std::string{"Failed to read mock SSE fixture: "} + path + ": " +
                    content.error().message);
  }
  return content;
}

Result<void> WriteRequestCapture(const std::string& dir, std::size_t index,
                                 const InferenceRequest& req) {
  static constexpr std::array<std::string_view, 4> kRoles = {
      "system", "user", "assistant", "tool"};
  const auto ret = CacheRetentionName(req.cache.retention);
  pike::json::Writer w;
  w.BeginObject();
  w.Field("model", req.model);
  w.Field("system", req.system);
  w.Field("system_suffix", req.system_suffix);
  w.Field("thinking", ThinkingLevelName(req.thinking));
  w.Field("session_id", req.session_id);
  if (req.output_schema.has_value()) {
    w.BeginObject("output_schema");
    w.Field("name", req.output_schema->name);
    WriteObjectFieldOrEmpty(w, "json_schema", req.output_schema->json_schema,
                            true);
    w.Field("strict", req.output_schema->strict);
    w.EndObject();
  }
  w.Field("cache_retention", ret);
  w.BeginObject("cache");
  w.Field("retention", ret);
  w.Field("cache_system", req.cache.cache_system);
  w.Field("cache_tools", req.cache.cache_tools);
  w.BeginArray("message_breakpoints");
  for (const auto bp : req.cache.message_breakpoints) w.Elem(bp);
  w.EndArray();
  w.Field("routing_key", req.cache.routing_key);
  w.EndObject();
  w.BeginArray("tools");
  for (const auto& t : req.tools) w.Elem(t.name);
  w.EndArray();
  w.BeginArray("messages");
  for (const auto& msg : req.messages) {
    w.BeginObject();
    const auto ri = static_cast<std::size_t>(msg.role);
    w.Field("role", ri < kRoles.size() ? kRoles[ri] : "user");
    w.Field("content", msg.content);
    w.Field("tool_call_id", msg.tool_call_id);
    if (msg.tool_effect.has_value()) {
      w.Field("tool_effect", ToolEffectName(*msg.tool_effect));
    }
    w.BeginArray("content_blocks");
    for (const auto& blk : msg.content_blocks) {
      w.BeginObject();
      std::visit(pike::Overloaded{
                     [&](const TextBlock& t) {
                       w.Field("type", "text");
                       w.Field("text", t.text);
                       if (!t.signature.empty())
                         w.Field("signature", t.signature);
                     },
                     [&](const ImageBlock& img) {
                       w.Field("type", "image");
                       w.Field("mime_type", img.mime_type);
                       w.Field("data", img.data);
                     },
                     [&](const DocumentBlock& doc) {
                       w.Field("type", "document");
                       w.Field("media_type", doc.media_type);
                       w.Field("data_base64", doc.data_base64);
                       if (!doc.filename.empty()) {
                         w.Field("filename", doc.filename);
                       }
                       if (doc.page_count.has_value()) {
                         w.Field("page_count", *doc.page_count);
                       }
                     },
                 },
                 blk);
      w.EndObject();
    }
    w.EndArray();
    w.BeginArray("blocks");
    for (const auto& blk : msg.blocks) {
      w.BeginObject();
      std::visit(pike::Overloaded{
                     [&](const TextBlock& t) {
                       w.Field("type", "text");
                       w.Field("text", t.text);
                       if (!t.signature.empty())
                         w.Field("signature", t.signature);
                     },
                     [&](const ThinkingBlock& th) {
                       w.Field("type", "thinking");
                       w.Field("thinking", th.thinking);
                       if (!th.signature.empty()) {
                         w.Field("signature", th.signature);
                       }
                     },
                     [&](const ToolUseBlock& tu) {
                       w.Field("type", "tool_use");
                       w.Field("id", tu.id);
                       w.Field("name", tu.name);
                       w.Field("input_json", tu.input_json);
                     },
                 },
                 blk);
      w.EndObject();
    }
    w.EndArray();
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  const std::string text = w.Finish();
  if (text.empty()) {
    return Fail(ErrorCode::kInternal, "Failed to encode mock request capture");
  }
  const std::string path = dir + "/request-" + std::to_string(index) + ".json";
  pike::UniqueFile f = pike::OpenFile(path.c_str(), "wb");
  if (!f) {
    return Fail(ErrorCode::kIoError,
                "Failed to open mock request capture: " + path);
  }
  const bool ok =
      std::fwrite(text.data(), 1, text.size(), f.get()) == text.size();
  if (!ok || pike::CloseFile(f) != 0) {
    return Fail(ErrorCode::kIoError,
                "Failed to write mock request capture: " + path);
  }
  return Ok();
}

class InternalMockAdapterImpl final : public detail::InternalMockAdapter {
 public:
  explicit InternalMockAdapterImpl(MockScript script)
      : script_(std::move(script)) {
    if (const char* dir = std::getenv("PIKE_MOCK_CAPTURE_DIR");
        dir != nullptr && dir[0] != '\0') {
      capture_dir_ = dir;
    }
  }
  ~InternalMockAdapterImpl() override {
    lifetime_.Invalidate();
    auto hooks = std::move(active_hooks_);
    active_hooks_.clear();
    for (auto& [_, st] : hooks) CancelHookState(st);
  }
  InternalMockAdapterImpl(const InternalMockAdapterImpl&) = delete;
  InternalMockAdapterImpl& operator=(const InternalMockAdapterImpl&) = delete;
  InternalMockAdapterImpl(InternalMockAdapterImpl&&) = delete;
  InternalMockAdapterImpl& operator=(InternalMockAdapterImpl&&) = delete;

  pike::Result<pike::OpId> StartStream(
      const InferenceRequest& req, detail::StreamEventCallback on_event,
      detail::StreamCompletionCallback on_complete) override {
    const std::size_t idx = requests_.size();
    if (!capture_dir_.empty())
      PIKE_TRY(WriteRequestCapture(capture_dir_, idx, req));
    requests_.push_back(req);
    const pike::OpId op = next_op_id_++;
    if (script_.hook) {
      auto st = std::make_shared<HookState>();
      st->op = op;
      st->on_event = std::move(on_event);
      st->on_complete = std::move(on_complete);
      active_hooks_.emplace(op, st);
      const auto weak = lifetime_.Weak();
      auto emit_fn = [st](const StreamEvent& ev) {
        if (st->completed) return;
        st->emitted_any = true;
        if (auto cb = st->on_event) cb(ev);
      };
      auto finish_fn = [weak, st](pike::Status s) {
        if (st->completed) return;
        st->completed = true;
        if (!s && st->emitted_any && !s.error().partial_output_emitted) {
          s.error().partial_output_emitted = true;
        }
        if (auto* self = weak.Get()) self->active_hooks_.erase(st->op);
        st->cancel_cb = {};
        st->on_event = {};
        if (auto done = std::move(st->on_complete)) done(std::move(s));
      };
      auto replay_fn = [weak, st, emit_fn, finish_fn]() {
        if (st->completed) return;
        auto* self = weak.Get();
        if (!self) {
          return finish_fn(pike::Fail(ErrorCode::kCancelled,
                                      "mock runtime destroyed during replay"));
        }
        detail::StreamEventCallback cb = emit_fn;
        finish_fn(self->PlayNextScriptedTurn(cb));
      };
      auto hook_copy = script_.hook;
      auto cancel_cb =
          hook_copy(req, {.emit = std::move(emit_fn),
                          .finish = std::move(finish_fn),
                          .turn_index = idx,
                          .replay_scripted = std::move(replay_fn)});
      if (!st->completed) st->cancel_cb = std::move(cancel_cb);
      return op;
    }

    const auto weak = lifetime_.Weak();
    active_sync_op_ = op;
    cancel_requested_ = false;
    auto res = PlayNextScriptedTurn(on_event);
    if (weak.Alive()) {
      active_sync_op_.reset();
      cancel_requested_ = false;
    }
    if (on_complete) on_complete(std::move(res));
    return op;
  }

  bool Cancel(pike::OpId op) override {
    if (const auto it = active_hooks_.find(op); it != active_hooks_.end()) {
      auto st = std::move(it->second);
      active_hooks_.erase(it);
      return CancelHookState(st);
    }
    if (active_sync_op_ == op) {
      cancel_requested_ = true;
      return true;
    }
    return false;
  }

  std::span<const InferenceRequest> RecordedRequests() const noexcept override {
    return requests_;
  }
  const std::vector<ModelInfo>& Models() const noexcept override {
    return script_.models;
  }

 private:
  struct HookState {
    pike::OpId op{0};
    detail::StreamEventCallback on_event{};
    detail::StreamCompletionCallback on_complete{};
    MockCancelCallback cancel_cb{};
    bool emitted_any{false}, completed{false};
  };

  static bool CancelHookState(const std::shared_ptr<HookState>& st) {
    if (!st || st->completed) return false;
    if (auto c = std::move(st->cancel_cb)) c();
    if (!st->completed) {
      st->completed = true;
      st->on_event = {};
      if (auto done = std::move(st->on_complete)) {
        done(pike::Fail(ErrorCode::kCancelled, "mock stream cancelled")
                 .WithPartialOutputEmitted(st->emitted_any));
      }
    }
    return true;
  }

  pike::Status PlayNextScriptedTurn(detail::StreamEventCallback& on_event) {
    if (!script_.turns.empty()) {
      if (next_turn_ >= script_.turns.size()) {
        return Fail(ErrorCode::kInternal,
                    "mock script exhausted: every scripted turn was consumed");
      }
      const MockTurn turn = script_.turns[next_turn_++];
      return StreamOne(turn, on_event);
    }
    return StreamOne({.sse_replay = script_.sse_replay,
                      .events = script_.events,
                      .terminal_error = script_.terminal_error},
                     on_event);
  }

  pike::Status StreamOne(const MockTurn& turn,
                         detail::StreamEventCallback& on_event) {
    const auto weak = lifetime_.Weak();
    std::size_t emitted = 0;
    if (cancel_requested_) {
      return Fail(ErrorCode::kCancelled, "mock stream cancelled");
    }
    if (!turn.sse_replay.empty()) {
      std::optional<Error> decode_error;
      OpenAiChatDecoder dec([&](const StreamEvent& ev) {
        if (decode_error) return;
        ++emitted;
        if (on_event) on_event(ev);
        if (!weak.Alive()) {
          decode_error = pike::MakeError(ErrorCode::kCancelled,
                                         "mock runtime destroyed during stream")
                             .WithPartialOutputEmitted(true);
        }
      });
      SseParser parser([&](const SseParser::Event& ev) {
        if (decode_error) return;
        if (const auto st = dec.FeedSseEvent(ev); !st)
          decode_error = st.error();
      });
      for (std::size_t i = 0; i < turn.sse_replay.size() && !decode_error;
           ++i) {
        if (!parser.Feed({turn.sse_replay.data() + i, 1})) {
          decode_error = parser.status().error();
        }
      }
      if (!decode_error && !parser.Complete()) {
        decode_error = parser.status().error();
      }
      if (decode_error) {
        if (emitted > 0) decode_error->partial_output_emitted = true;
        return std::unexpected(*decode_error);
      }
    } else {
      for (const auto& ev : turn.events) {
        if (!weak.Alive()) {
          return Fail(ErrorCode::kCancelled,
                      "mock runtime destroyed during stream")
              .WithPartialOutputEmitted(emitted > 0);
        }
        if (cancel_requested_) {
          return Fail(ErrorCode::kCancelled, "mock stream cancelled")
              .WithPartialOutputEmitted(emitted > 0);
        }
        ++emitted;
        if (on_event) on_event(ev);
        if (!weak.Alive()) {
          return Fail(ErrorCode::kCancelled,
                      "mock runtime destroyed during stream")
              .WithPartialOutputEmitted(true);
        }
      }
    }
    if (turn.terminal_error) {
      Error err = *turn.terminal_error;
      if (emitted > 0) err.partial_output_emitted = true;
      return std::unexpected(std::move(err));
    }
    return Ok();
  }

  MockScript script_;
  std::size_t next_turn_{0};
  std::vector<InferenceRequest> requests_{};
  std::string capture_dir_{};
  pike::OpId next_op_id_{1};
  std::optional<pike::OpId> active_sync_op_{};
  bool cancel_requested_{false};
  std::unordered_map<pike::OpId, std::shared_ptr<HookState>> active_hooks_{};
  pike::LifetimeOwner<InternalMockAdapterImpl> lifetime_{this};
};

}  // namespace proto_detail

namespace detail {

std::string BuildEndpointUrl(std::string_view base_url,
                             std::string_view default_base,
                             std::string_view version_prefix,
                             std::string_view endpoint_path) {
  std::string_view base = pike::TrimAscii(base_url).empty()
                              ? default_base
                              : pike::TrimAscii(base_url);
  while (!base.empty() && base.back() == '/') base.remove_suffix(1);
  if (!version_prefix.empty() && !base.ends_with(version_prefix)) {
    return std::string{base} + std::string{version_prefix} +
           std::string{endpoint_path};
  }
  return std::string{base} + std::string{endpoint_path};
}

std::unique_ptr<InternalProviderAdapter> CreateProtocolAdapter(
    ProviderProtocol protocol, pike::HttpClient& http,
    ProtocolAdapterConfig config) {
  using namespace proto_detail;
  switch (protocol) {
    case ProviderProtocol::kAnthropicMessages:
      return std::make_unique<StreamingProtocolAdapter<AnthropicTraits>>(
          http, std::move(config));
    case ProviderProtocol::kOpenAiResponses:
      return std::make_unique<StreamingProtocolAdapter<OpenAiResponsesTraits>>(
          http, std::move(config));
    case ProviderProtocol::kGeminiGenerateContent:
      return std::make_unique<StreamingProtocolAdapter<GeminiTraits>>(
          http, std::move(config));
    case ProviderProtocol::kOpenAiChatCompletions:
      return std::make_unique<StreamingProtocolAdapter<OpenAiChatTraits>>(
          http, std::move(config));
  }
  return nullptr;
}

std::unique_ptr<InternalMockAdapter> CreateInternalMockAdapter(
    MockScript script) {
  return std::make_unique<proto_detail::InternalMockAdapterImpl>(
      std::move(script));
}

}  // namespace detail

// ---- Public MockTurn & MockScriptFromEnv ----

MockTurn MockTurn::Text(std::string text, FinishReason reason) {
  MockTurn t{};
  if (!text.empty()) t.events.push_back(TextDelta{.text = std::move(text)});
  t.events.push_back(StreamFinished{.reason = reason});
  return t;
}

MockTurn MockTurn::ToolCall(std::string id, std::string name,
                            std::string arguments, std::string leading_text) {
  MockTurn t{};
  if (!leading_text.empty()) {
    t.events.push_back(TextDelta{.text = std::move(leading_text)});
  }
  t.events.push_back(ai::ToolCall{.index = 0,
                                  .id = std::move(id),
                                  .name = std::move(name),
                                  .arguments = std::move(arguments)});
  t.events.push_back(StreamFinished{.reason = FinishReason::kToolCalls});
  return t;
}

MockTurn MockTurn::Fail(pike::Error error) {
  return {.terminal_error = std::move(error)};
}
MockTurn MockTurn::Fail(pike::ErrorCode code, std::string message) {
  return {.terminal_error = pike::MakeError(code, std::move(message))};
}
MockTurn MockTurn::Sse(std::string sse_replay_bytes) {
  return {.sse_replay = std::move(sse_replay_bytes)};
}

namespace proto_detail {

Result<std::vector<ModelInfo>> ParseMockModelsEnv(const char* raw) {
  std::string json_text{raw};
  const auto first = json_text.find_first_not_of(" \t\r\n");
  if (first != std::string::npos && json_text[first] != '[') {
    PIKE_ASSIGN_OR_RETURN(json_text, ReadMockFile(raw));
  }
  const auto parsed = pike::json::ParseDoc(json_text);
  if (!parsed || !parsed->Root().IsArray()) {
    return Fail(ErrorCode::kInvalidArgument,
                "PIKE_MOCK_MODELS must be a JSON array of model entries");
  }
  std::vector<ModelInfo> models;
  for (auto it = parsed->Root().ArrayIter(); it.Next();) {
    const auto item = it.Value();
    if (!item.IsObject()) continue;
    const auto id = FindStr(item, "id");
    if (!id || id->empty()) continue;
    ModelInfo info{
        .id = *id,
        .name = FindStr(item, "name").value_or(*id),
        .provider = FindStr(item, "provider").value_or("mock"),
        .context_window = FindInt64(item, "context_window").value_or(0),
        .max_output_tokens = FindInt64(item, "max_output_tokens").value_or(0),
    };
    if (const auto mods = item.Find("input_modalities"); mods.IsArray()) {
      info.input_modalities.clear();
      for (auto mit = mods.ArrayIter(); mit.Next();) {
        if (const auto s = mit.Value().AsString()) {
          detail::PushUniqueModality(info.input_modalities, *s);
        }
      }
      if (info.input_modalities.empty()) {
        info.input_modalities.push_back(InputModality::kText);
      }
    }
    if (const auto rlvls = item.Find("reasoning_levels"); rlvls.IsArray()) {
      for (auto rit = rlvls.ArrayIter(); rit.Next();) {
        if (const auto s = rit.Value().AsString()) {
          detail::PushUniqueReasoning(info.reasoning_levels, *s);
        }
      }
    }
    if (item.GetBool("reasoning").value_or(false) &&
        info.reasoning_levels.empty()) {
      info.reasoning_levels = ThinkingLevelsUpTo(ThinkingLevel::kMax);
    }
    models.push_back(std::move(info));
  }
  return models;
}

}  // namespace proto_detail

Result<MockScript> MockScriptFromEnv() {
  MockScript script;
  if (const char* raw = std::getenv("PIKE_MOCK_MODELS");
      raw != nullptr && raw[0] != '\0') {
    PIKE_ASSIGN_OR_RETURN(script.models, proto_detail::ParseMockModelsEnv(raw));
  }

  std::optional<Error> parsed_error;
  if (const char* spec_raw = std::getenv("PIKE_MOCK_ERROR")) {
    const std::string_view spec{spec_raw};
    const auto sep = spec.find(':');
    const std::string_view name = spec.substr(0, sep);
    const ErrorCode code = pike::ErrorCodeFromName(name);
    if (code == ErrorCode::kUnknown) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "Unknown PIKE_MOCK_ERROR code name: '" + std::string{name} + "'");
    }
    std::string msg = sep == std::string_view::npos
                          ? std::string{}
                          : std::string{spec.substr(sep + 1)};
    parsed_error = MakeError(
        code, msg.empty() ? "mock adapter scripted failure" : std::move(msg));
  }

  const char* turn_dir = std::getenv("PIKE_MOCK_SSE_DIR");
  const char* single_fixture = std::getenv("PIKE_MOCK_SSE");
  if (turn_dir && single_fixture) {
    return Fail(ErrorCode::kInvalidArgument,
                "PIKE_MOCK_SSE and PIKE_MOCK_SSE_DIR are mutually exclusive");
  }
  if (turn_dir) {
    for (std::size_t idx = 0;; ++idx) {
      const std::string path =
          std::string{turn_dir} + "/turn-" + std::to_string(idx) + ".sse";
      if (::access(path.c_str(), R_OK) != 0) break;
      PIKE_ASSIGN_OR_RETURN(auto bytes,
                            proto_detail::ReadMockFile(path.c_str()));
      script.turns.push_back({.sse_replay = std::move(bytes)});
    }
    if (script.turns.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  std::string{"PIKE_MOCK_SSE_DIR '"} + turn_dir +
                      "' contains no turn-0.sse fixture");
    }
    if (parsed_error) script.turns.back().terminal_error = parsed_error;
    return script;
  }
  if (parsed_error) {
    script.terminal_error = parsed_error;
  } else {
    script.events = {TextDelta{.text = "Hello from the pike mock adapter."},
                     StreamFinished{.reason = FinishReason::kStop}};
  }
  if (single_fixture) {
    PIKE_ASSIGN_OR_RETURN(script.sse_replay,
                          proto_detail::ReadMockFile(single_fixture));
  }
  return script;
}

}  // namespace pike::ai
