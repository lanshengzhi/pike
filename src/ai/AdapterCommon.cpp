#include "AdapterCommon.hpp"

#include "pike/ai/ModelRouter.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::ai::detail {
namespace {

std::string ToLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::string_view TrimAscii(std::string_view s) noexcept {
  const std::size_t first = s.find_first_not_of(" \t\r\n");
  if (first == std::string_view::npos) {
    return {};
  }
  const std::size_t last = s.find_last_not_of(" \t\r\n");
  return s.substr(first, last - first + 1);
}

bool ContainsContextOverflowHint(std::string_view lower_type,
                                 std::string_view lower_msg) noexcept {
  return lower_type.find("context_length") != std::string_view::npos ||
         lower_type.find("token_limit") != std::string_view::npos ||
         lower_msg.find("context_length_exceeded") != std::string_view::npos ||
         lower_msg.find("maximum context length") != std::string_view::npos ||
         lower_msg.find("prompt is too long") != std::string_view::npos ||
         lower_msg.find("input is too long") != std::string_view::npos ||
         lower_msg.find("exceeds the maximum number of tokens") !=
             std::string_view::npos ||
         lower_msg.find("input token count") != std::string_view::npos ||
         lower_msg.find("context window") != std::string_view::npos;
}

struct ParsedErrorEnvelope {
  std::string type_or_code{};
  std::string message{};
};

ParsedErrorEnvelope ExtractErrorEnvelope(std::string_view body) {
  ParsedErrorEnvelope out;
  const std::string_view trimmed = TrimAscii(body);
  if (trimmed.empty()) {
    return out;
  }
  glz::generic root{};
  if (glz::read_json(root, trimmed)) {
    return out;
  }

  const glz::generic::object_t* err_obj = nullptr;
  if (root.is_object()) {
    const auto& obj = root.get_object();
    if (const auto it = obj.find("error");
        it != obj.end() && it->second.is_object()) {
      err_obj = &it->second.get_object();
    } else {
      err_obj = &obj;
    }
  } else if (root.is_array() && !root.get_array().empty() &&
             root.get_array().front().is_object()) {
    const auto& first_obj = root.get_array().front().get_object();
    if (const auto it = first_obj.find("error");
        it != first_obj.end() && it->second.is_object()) {
      err_obj = &it->second.get_object();
    }
  }

  if (err_obj == nullptr) {
    return out;
  }
  if (const auto it = err_obj->find("message");
      it != err_obj->end() && it->second.is_string()) {
    out.message = it->second.get<std::string>();
  }
  if (const auto it = err_obj->find("code");
      it != err_obj->end() && it->second.is_string()) {
    out.type_or_code = it->second.get<std::string>();
  } else if (const auto tit = err_obj->find("type");
             tit != err_obj->end() && tit->second.is_string()) {
    out.type_or_code = tit->second.get<std::string>();
  } else if (const auto sit = err_obj->find("status");
             sit != err_obj->end() && sit->second.is_string()) {
    out.type_or_code = sit->second.get<std::string>();
  }
  return out;
}

}  // namespace

std::string StripTrailingSlashes(std::string_view url) {
  while (!url.empty() && url.back() == '/') {
    url.remove_suffix(1);
  }
  return std::string{url};
}

std::string BuildEndpointUrl(std::string_view base_url,
                             std::string_view default_base,
                             std::string_view version_prefix,
                             std::string_view endpoint_path) {
  const std::string base = StripTrailingSlashes(
      TrimAscii(base_url).empty() ? default_base : TrimAscii(base_url));
  if (!version_prefix.empty() && !base.ends_with(version_prefix)) {
    return base + std::string{version_prefix} + std::string{endpoint_path};
  }
  return base + std::string{endpoint_path};
}

std::string StripProviderPrefix(std::string_view model,
                                std::string_view provider_prefix) {
  const std::string lower_model = ToLowerAscii(model);
  const std::string lower_prefix = ToLowerAscii(provider_prefix) + "/";
  if (lower_model.starts_with(lower_prefix)) {
    return std::string{model.substr(lower_prefix.size())};
  }
  return std::string{model};
}

std::uint64_t ParseRetryAfterMs(
    std::span<const pike::HttpHeader> headers) noexcept {
  if (const auto ms_hdr = pike::FindHttpHeader(headers, "retry-after-ms");
      ms_hdr.has_value()) {
    const std::string_view trimmed = TrimAscii(*ms_hdr);
    std::uint64_t ms = 0;
    const auto [ptr, ec] =
        std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), ms);
    if (ec == std::errc{} && ptr == trimmed.data() + trimmed.size()) {
      return ms;
    }
  }
  if (const auto sec_hdr = pike::FindHttpHeader(headers, "retry-after");
      sec_hdr.has_value()) {
    const std::string_view trimmed = TrimAscii(*sec_hdr);
    double secs = 0.0;
    const auto [ptr, ec] =
        std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), secs);
    if (ec == std::errc{} && ptr == trimmed.data() + trimmed.size() &&
        secs > 0.0 && std::isfinite(secs)) {
      return static_cast<std::uint64_t>(std::ceil(secs * 1000.0));
    }
  }
  return 0;
}

pike::Error ClassifyStreamErrorFields(std::string_view type_or_code,
                                      std::string_view message,
                                      std::string_view provider_name) {
  const std::string lower_type = ToLowerAscii(type_or_code);
  const std::string lower_msg = ToLowerAscii(message);

  pike::ErrorCode code = pike::ErrorCode::kUpstreamServerError;
  if (ContainsContextOverflowHint(lower_type, lower_msg)) {
    code = pike::ErrorCode::kContextLengthExceeded;
  } else if (lower_type.find("rate_limit") != std::string_view::npos ||
             lower_type.find("overloaded") != std::string_view::npos ||
             lower_type.find("resource_exhausted") != std::string_view::npos ||
             lower_type.find("too_many_requests") != std::string_view::npos) {
    code = pike::ErrorCode::kRateLimited;
  } else if (lower_type.find("auth") != std::string_view::npos ||
             lower_type.find("permission") != std::string_view::npos ||
             lower_type.find("api_key") != std::string_view::npos ||
             lower_type.find("unauthenticated") != std::string_view::npos) {
    code = pike::ErrorCode::kAuthError;
  } else if (lower_type.find("invalid_request") != std::string_view::npos ||
             lower_type.find("invalid_argument") != std::string_view::npos ||
             lower_type.find("bad_request") != std::string_view::npos) {
    code = pike::ErrorCode::kInvalidArgument;
  }

  std::string formatted{provider_name};
  formatted += " error";
  if (!type_or_code.empty()) {
    formatted += " (";
    formatted += type_or_code;
    formatted += ")";
  }
  if (!message.empty()) {
    formatted += ": ";
    formatted += message;
  }
  return pike::MakeError(code, std::move(formatted));
}

pike::Error ClassifyProviderError(long http_status, std::string_view body,
                                  std::uint64_t retry_after_ms,
                                  std::string_view provider_name) {
  const ParsedErrorEnvelope env = ExtractErrorEnvelope(body);
  const std::string lower_type = ToLowerAscii(env.type_or_code);
  const std::string lower_msg =
      ToLowerAscii(env.message.empty() ? body : std::string_view{env.message});

  pike::ErrorCode code = pike::ErrorCode::kUnknown;
  if (http_status == 401 || http_status == 403 ||
      lower_type.find("auth") != std::string_view::npos ||
      lower_type.find("api_key") != std::string_view::npos ||
      lower_type == "permission_denied") {
    code = pike::ErrorCode::kAuthError;
  } else if (http_status == 429 || http_status == 529 ||
             lower_type.find("rate_limit") != std::string_view::npos ||
             lower_type.find("overloaded") != std::string_view::npos ||
             lower_type == "resource_exhausted") {
    code = pike::ErrorCode::kRateLimited;
  } else if (http_status == 413 ||
             (http_status >= 400 && http_status < 500 &&
              ContainsContextOverflowHint(lower_type, lower_msg))) {
    code = pike::ErrorCode::kContextLengthExceeded;
  } else if (http_status >= 500) {
    code = pike::ErrorCode::kUpstreamServerError;
  } else if (http_status >= 400 && http_status < 500) {
    code = pike::ErrorCode::kInvalidArgument;
  }

  std::string msg{provider_name};
  msg += " HTTP ";
  msg += std::to_string(http_status);
  if (!env.type_or_code.empty()) {
    msg += " (";
    msg += env.type_or_code;
    msg += ")";
  }
  const std::string_view detail_text =
      !env.message.empty() ? std::string_view{env.message} : TrimAscii(body);
  if (!detail_text.empty()) {
    msg += ": ";
    msg.append(detail_text.substr(0, 512));
  }

  return pike::MakeError(code, std::move(msg))
      .WithSysOrHttpCode(http_status)
      .WithRetryAfterMs(retry_after_ms);
}

void ApplyPricingFallback(TokenUsage& usage,
                          const std::optional<ModelPricing>& pricing) noexcept {
  if (usage.total_tokens <= 0) {
    usage.total_tokens = std::max<std::int64_t>(0, usage.input) +
                         std::max<std::int64_t>(0, usage.output) +
                         std::max<std::int64_t>(0, usage.cache_read) +
                         std::max<std::int64_t>(0, usage.cache_write);
  }
  if (!pricing.has_value() ||
      (usage.cost.has_value() && usage.cost->total > 0.0)) {
    return;
  }
  constexpr double kPerMillion = 1'000'000.0;
  const double in_cost =
      (static_cast<double>(std::max<std::int64_t>(0, usage.input)) *
       pricing->input_per_million) /
      kPerMillion;
  const double out_cost =
      (static_cast<double>(std::max<std::int64_t>(0, usage.output)) *
       pricing->output_per_million) /
      kPerMillion;
  const double cr_cost =
      (static_cast<double>(std::max<std::int64_t>(0, usage.cache_read)) *
       pricing->cache_read_per_million) /
      kPerMillion;
  const std::int64_t write_1h =
      std::max<std::int64_t>(0, usage.cache_write_1h.value_or(0));
  const std::int64_t write_5m =
      std::max<std::int64_t>(0, usage.cache_write - write_1h);
  const double rate_1h = pricing->cache_write_1h_per_million.value_or(
      pricing->cache_write_per_million);
  const double cw_cost =
      (static_cast<double>(write_5m) * pricing->cache_write_per_million +
       static_cast<double>(write_1h) * rate_1h) /
      kPerMillion;
  usage.cost = TokenCost{
      .input = in_cost,
      .output = out_cost,
      .cache_read = cr_cost,
      .cache_write = cw_cost,
      .total = in_cost + out_cost + cr_cost + cw_cost,
      .total_from_provider = false,
  };
}

std::optional<ModelPricing> LookupBuiltinPricing(std::string_view provider,
                                                 std::string_view model_id) {
  const std::string bare = StripProviderPrefix(model_id, provider);
  const std::string lower_bare = ToLowerAscii(bare);
  const std::string lower_prov = ToLowerAscii(provider);
  for (const ModelInfo& info : BuiltinCatalog()) {
    if (!lower_prov.empty() && ToLowerAscii(info.provider) != lower_prov) {
      continue;
    }
    if (ToLowerAscii(info.id) == lower_bare && info.pricing.has_value()) {
      return info.pricing;
    }
  }
  return std::nullopt;
}

pike::Result<pike::OpId> ActiveHttpStreams::StartSseStream(
    pike::HttpRequest request, std::string provider_name,
    ProviderAdapter::EventCallback on_event, FeedEventFn feed_sse_event,
    FinalizeFn on_eof, ProviderAdapter::CompletionCallback on_complete,
    std::size_t max_sse_buffer_bytes) {
  struct StreamContext {
    std::string provider_name{};
    long http_status{0};
    std::uint64_t retry_after_ms{0};
    std::string error_body{};
    bool emitted_any{false};
    std::optional<pike::Error> decode_error{};
    FeedEventFn feed_event{};
    FinalizeFn finalize{};
    ProviderAdapter::CompletionCallback on_complete{};
    std::unique_ptr<SseParser> parser{};
  };

  auto ctx = std::make_shared<StreamContext>();
  ctx->provider_name = std::move(provider_name);
  ctx->feed_event = std::move(feed_sse_event);
  ctx->finalize = std::move(on_eof);
  ctx->on_complete = std::move(on_complete);

  StreamContext* raw_ctx = ctx.get();
  ctx->parser = std::make_unique<SseParser>(
      [raw_ctx](const SseParser::Event& ev) {
        if (raw_ctx->decode_error.has_value()) {
          return;
        }
        if (const pike::Status st = raw_ctx->feed_event(ev); !st.has_value()) {
          raw_ctx->decode_error = st.error();
        }
      },
      max_sse_buffer_bytes);

  // Ensure the caller's EventCallback tracks emitted_any.
  (void)on_event;
  const std::shared_ptr<bool> is_alive = alive_;
  auto started = http_.Start(
      std::move(request),
      pike::HttpClient::Handlers{
          .on_headers =
              [ctx](long status, std::span<const pike::HttpHeader> headers) {
                ctx->http_status = status;
                ctx->retry_after_ms = ParseRetryAfterMs(headers);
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
                if (!ctx->decode_error.has_value()) {
                  if (!ctx->parser->Feed(chunk)) {
                    ctx->decode_error = ctx->parser->status().error();
                  }
                }
              },
          .on_complete =
              [this, is_alive, ctx](pike::OpId op,
                                    const pike::HttpTransferResult& res) {
                if (*is_alive) {
                  active_ops_.erase(op);
                }
                if (!ctx->on_complete) {
                  return;
                }
                auto finish = [ctx](pike::Status st) {
                  auto cb = std::move(ctx->on_complete);
                  ctx->parser.reset();
                  ctx->feed_event = {};
                  ctx->finalize = {};
                  cb(std::move(st));
                };

                if (!res.ok()) {
                  if (ctx->decode_error.has_value() &&
                      res.error.code != pike::ErrorCode::kCancelled) {
                    finish(std::unexpected(std::move(*ctx->decode_error)));
                    return;
                  }
                  pike::Error err = res.error;
                  if (ctx->retry_after_ms > 0 && err.retry_after_ms == 0) {
                    err.retry_after_ms = ctx->retry_after_ms;
                  }
                  finish(std::unexpected(std::move(err)));
                  return;
                }

                if (ctx->http_status >= 400) {
                  finish(std::unexpected(ClassifyProviderError(
                      ctx->http_status, ctx->error_body, ctx->retry_after_ms,
                      ctx->provider_name)));
                  return;
                }

                if (!ctx->decode_error.has_value()) {
                  if (!ctx->parser->Complete()) {
                    ctx->decode_error = ctx->parser->status().error();
                  }
                }
                if (!ctx->decode_error.has_value() && ctx->finalize) {
                  if (const pike::Status st = ctx->finalize();
                      !st.has_value()) {
                    ctx->decode_error = st.error();
                  }
                }
                if (ctx->decode_error.has_value()) {
                  finish(std::unexpected(std::move(*ctx->decode_error)));
                  return;
                }
                finish(pike::Ok());
              },
      });

  if (!started.has_value()) {
    return std::unexpected(std::move(started.error()));
  }
  active_ops_.insert(*started);
  return *started;
}

bool ActiveHttpStreams::Cancel(pike::OpId op) noexcept {
  if (!active_ops_.contains(op)) {
    return false;
  }
  active_ops_.erase(op);
  return http_.Cancel(op);
}

bool ActiveHttpStreams::CancelAll() noexcept {
  if (active_ops_.empty()) {
    return false;
  }
  const std::vector<pike::OpId> ops(active_ops_.begin(), active_ops_.end());
  active_ops_.clear();
  bool any = false;
  for (const pike::OpId op : ops) {
    any = http_.Cancel(op) || any;
  }
  return any;
}

}  // namespace pike::ai::detail
