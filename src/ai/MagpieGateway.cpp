#include "pike/ai/MagpieGateway.hpp"

#include "MagpieCatalog.hpp"
#include "MagpieRequestEncoding.hpp"
#include "pike/ai/OpenAiStreamDecoder.hpp"
#include "pike/ai/SseParser.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::ai {

namespace {

void ApplyCatalogPricingIfNeeded(TokenUsage& usage,
                                 const std::optional<ModelPricing>& pricing) {
  if (!pricing.has_value()) {
    return;
  }
  const std::int64_t long_write = std::clamp<std::int64_t>(
      usage.cache_write_1h.value_or(0), 0, usage.cache_write);
  const std::int64_t short_write = usage.cache_write - long_write;
  const double long_write_rate = pricing->cache_write_1h_per_million.value_or(
      pricing->cache_write_per_million);
  const double input_cost = (static_cast<double>(usage.input) / 1'000'000.0) *
                            pricing->input_per_million;
  const double output_cost = (static_cast<double>(usage.output) / 1'000'000.0) *
                             pricing->output_per_million;
  const double cache_read_cost =
      (static_cast<double>(usage.cache_read) / 1'000'000.0) *
      pricing->cache_read_per_million;
  const double cache_write_cost =
      (pricing->cache_write_per_million * static_cast<double>(short_write) +
       long_write_rate * static_cast<double>(long_write)) /
      1'000'000.0;

  if (!usage.cost.has_value()) {
    usage.cost = TokenCost{
        .input = input_cost,
        .output = output_cost,
        .cache_read = cache_read_cost,
        .cache_write = cache_write_cost,
        .total = input_cost + output_cost + cache_read_cost + cache_write_cost,
        .total_from_provider = false,
    };
    return;
  }

  // Provider reported a scalar total without per-component breakdown: fill
  // catalog component estimates while preserving the authoritative provider
  // total.
  TokenCost& cost = *usage.cost;
  if (cost.total_from_provider && cost.input == 0.0 && cost.output == 0.0 &&
      cost.cache_read == 0.0 && cost.cache_write == 0.0) {
    cost.input = input_cost;
    cost.output = output_cost;
    cost.cache_read = cache_read_cost;
    cost.cache_write = cache_write_cost;
  }
}

std::string_view Trim(std::string_view value) {
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.front())) != 0) {
    value.remove_prefix(1);
  }
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.back())) != 0) {
    value.remove_suffix(1);
  }
  return value;
}

std::uint64_t ParseRetryAfterMs(std::string_view value) {
  value = Trim(value);
  if (!value.empty() && std::all_of(value.begin(), value.end(), [](char c) {
        return std::isdigit(static_cast<unsigned char>(c)) != 0;
      })) {
    constexpr std::uint64_t kMaxSeconds =
        std::numeric_limits<std::uint64_t>::max() / 1000;
    const std::uint64_t seconds = std::min<std::uint64_t>(
        std::strtoull(std::string{value}.c_str(), nullptr, 10), kMaxSeconds);
    return seconds * 1000;
  }
  std::tm tm{};
  const std::string copy{value};
  if (::strptime(copy.c_str(), "%a, %d %b %Y %H:%M:%S", &tm) != nullptr) {
    const std::time_t at = ::timegm(&tm);
    const std::time_t now = std::time(nullptr);
    if (at > now) {
      return static_cast<std::uint64_t>(at - now) * 1000;
    }
  }
  return 0;
}

std::uint64_t RetryAfterFromHeaders(std::span<const pike::HttpHeader> headers) {
  if (const auto ms = pike::FindHttpHeader(headers, "retry-after-ms");
      ms.has_value()) {
    const std::string trimmed{Trim(*ms)};
    if (!trimmed.empty()) {
      return std::strtoull(trimmed.c_str(), nullptr, 10);
    }
  }
  if (const auto seconds = pike::FindHttpHeader(headers, "retry-after");
      seconds.has_value()) {
    return ParseRetryAfterMs(*seconds);
  }
  return 0;
}

Error ClassifyHttpFailure(long http_status,
                          std::span<const pike::HttpHeader> headers) {
  ErrorCode code = ErrorCode::kUpstreamBadRequest;
  if (http_status == 401 || http_status == 403) {
    code = ErrorCode::kAuthError;
  } else if (http_status == 429) {
    code = ErrorCode::kRateLimited;
  } else if (http_status >= 500) {
    code = ErrorCode::kUpstreamServerError;
  }
  Error err = MakeError(
      code, "Model gateway returned HTTP " + std::to_string(http_status));
  err.sys_or_http_code = http_status;
  err.retry_after_ms = RetryAfterFromHeaders(headers);
  return err;
}

struct StreamState {
  StreamState(ProviderAdapter::EventCallback event_cb,
              ProviderAdapter::CompletionCallback complete_cb,
              std::optional<ModelPricing> model_pricing)
      : on_event(std::move(event_cb)),
        on_complete(std::move(complete_cb)),
        pricing(std::move(model_pricing)) {}

  void OnSseEvent(const SseParser::Event& event) {
    if (decode_error.has_value()) {
      return;
    }
    if (const auto st = decoder.FeedSseEvent(event); !st.has_value()) {
      decode_error = st.error();
    }
  }

  void OnStreamEvent(const StreamEvent& event) {
    ++emitted;
    if (!on_event) {
      return;
    }
    if (const auto* usage = std::get_if<TokenUsage>(&event);
        usage != nullptr && pricing.has_value()) {
      TokenUsage enriched = *usage;
      ApplyCatalogPricingIfNeeded(enriched, pricing);
      on_event(StreamEvent{std::move(enriched)});
      return;
    }
    on_event(event);
  }

  Result<void> Finalize() {
    if (event_stream) {
      parser.Complete();
    } else if (!raw_body.empty()) {
      OnSseEvent(SseParser::Event{.name = "message", .data = raw_body});
    }

    if (transfer.error.code != ErrorCode::kUnknown) {
      Error err = transfer.error;
      if (emitted > 0) {
        err.partial_output_emitted = true;
      }
      return std::unexpected(std::move(err));
    }

    if (const std::optional<Error>& err_opt = decode_error;
        err_opt.has_value()) {
      Error err = *err_opt;
      if (err.sys_or_http_code == 0) {
        err.sys_or_http_code = http_status;
      }
      if (err.retry_after_ms == 0) {
        err.retry_after_ms = RetryAfterFromHeaders(headers);
      }
      if (emitted > 0) {
        err.partial_output_emitted = true;
      }
      return std::unexpected(std::move(err));
    }

    if (http_status >= 400) {
      Error err = ClassifyHttpFailure(http_status, headers);
      if (emitted > 0) {
        err.partial_output_emitted = true;
      }
      return std::unexpected(std::move(err));
    }

    return Ok();
  }

  ProviderAdapter::EventCallback on_event;
  ProviderAdapter::CompletionCallback on_complete;
  std::optional<ModelPricing> pricing{};
  long http_status{0};
  std::vector<pike::HttpHeader> headers{};
  bool event_stream{false};
  std::string raw_body{};
  std::size_t emitted{0};
  std::optional<Error> decode_error{};
  pike::HttpTransferResult transfer{
      .error = MakeError(ErrorCode::kInternal, "transfer did not complete")};
  SseParser parser{
      [this](const SseParser::Event& event) { OnSseEvent(event); }};
  OpenAiStreamDecoder decoder{
      [this](const StreamEvent& event) { OnStreamEvent(event); }};
};

pike::AsyncOp StartModelJsonPost(
    const MagpieGateway::Config& config, pike::HttpClient& http,
    const std::shared_ptr<bool>& alive, std::string_view endpoint_path,
    std::string_view model, std::string_view request_json,
    std::size_t max_response_bytes, std::chrono::milliseconds timeout,
    ProviderAdapter::JsonCompletionCallback on_complete) {
  pike::HttpRequest http_req{
      .method = "POST",
      .url = detail::StripTrailingSlashes(config.base_url) +
             std::string{endpoint_path},
      .body = detail::InjectModelField(model, request_json),
      .connect_timeout = timeout,
      .total_timeout = timeout,
  };
  detail::AppendGatewayRequestHeaders(http_req.headers, config);
  auto cb_holder = std::make_shared<ProviderAdapter::JsonCompletionCallback>(
      std::move(on_complete));
  auto started = http.StartBuffered(
      std::move(http_req), max_response_bytes,
      [cb_holder](Result<pike::HttpResponse> resp) {
        auto cb = std::move(*cb_holder);
        if (!cb) {
          return;
        }
        if (!resp.has_value()) {
          cb(std::unexpected(std::move(resp.error())));
          return;
        }
        if (resp->http_status < 200 || resp->http_status >= 300) {
          cb(std::unexpected(
              ClassifyHttpFailure(resp->http_status, resp->headers)));
          return;
        }
        cb(std::move(resp->body));
      });
  if (!started.has_value()) {
    auto cb = std::move(*cb_holder);
    if (cb) {
      cb(std::unexpected(std::move(started.error())));
    }
    return {};
  }
  const pike::OpId op = *started;
  pike::HttpClient* raw_http = &http;
  return pike::AsyncOp{
      .op = op,
      .cancel =
          [raw_http, alive, op]() {
            if (*alive) {
              (void)raw_http->Cancel(op);
            }
          },
  };
}

}  // namespace

struct MagpieGateway::Impl {
  Impl(EventLoop& loop_ref, pike::HttpClient& http_ref, Config cfg)
      : loop(loop_ref), http(http_ref), config(std::move(cfg)) {}
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  ~Impl() {
    *alive = false;
    auto refreshes = std::move(active_refreshes);
    active_refreshes.clear();
    for (auto& [id, cancel] : refreshes) {
      (void)id;
      if (cancel) {
        cancel();
      }
    }
    const std::vector<OpId> ops = active_ops;
    active_ops.clear();
    for (const OpId op : ops) {
      (void)http.Cancel(op);
    }
  }

  [[nodiscard]] bool ManagedCatalog() const noexcept {
    return !config.models.empty();
  }

  [[nodiscard]] const ModelInfo* FindModel(std::string_view id) const noexcept {
    for (const ModelInfo& model : config.models) {
      if (model.id == id) {
        return &model;
      }
    }
    return nullptr;
  }

  void EraseActiveOp(OpId op) {
    const auto it = std::find(active_ops.begin(), active_ops.end(), op);
    if (it != active_ops.end()) {
      active_ops.erase(it);
    }
  }

  void EraseActiveRefresh(std::uint64_t id) {
    active_refreshes.erase(
        std::remove_if(active_refreshes.begin(), active_refreshes.end(),
                       [id](const auto& pair) { return pair.first == id; }),
        active_refreshes.end());
  }

  Result<void> UpdateCatalog(const MagpieCatalog& catalog) {
    if (catalog.models.empty()) {
      return Fail(ErrorCode::kInvalidArgument, "gateway catalog is empty");
    }
    const bool has_chat = std::any_of(
        catalog.models.begin(), catalog.models.end(),
        [](const ModelInfo& model) { return model.kind == ModelKind::kChat; });
    if (!has_chat) {
      return Fail(
          ErrorCode::kNotFound,
          "Model gateway has no chat models; add a provider in gateway");
    }
    PIKE_ASSIGN_OR_RETURN(std::vector<ModelInfo> validated,
                          detail::ValidateGatewayModelList(catalog.models));

    config.models = std::move(validated);
    if (!catalog.base_url.empty()) {
      config.base_url = catalog.base_url;
    }
    config.api_key = catalog.api_key;
    if (!catalog.session_affinity_header.empty()) {
      config.session_affinity_header = catalog.session_affinity_header;
    }
    if (catalog.cache_retention.has_value()) {
      config.cache_retention = catalog.cache_retention;
    }
    config.default_model = catalog.default_model;

    if (active_model.empty() || FindModel(active_model) == nullptr) {
      if (const ModelInfo* selected = catalog.FindModel(catalog.default_model);
          selected != nullptr && selected->kind == ModelKind::kChat) {
        active_model = selected->id;
      } else if (const ModelInfo* first =
                     detail::FirstChatOrAnyModel(config.models);
                 first != nullptr) {
        active_model = first->id;
      }
    }
    return Ok();
  }

  EventLoop& loop;
  pike::HttpClient& http;
  Config config;
  std::string active_model{};
  std::vector<OpId> active_ops{};
  std::vector<std::pair<std::uint64_t, std::move_only_function<void()>>>
      active_refreshes{};
  std::uint64_t next_refresh_id{1};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
};

Result<MagpieGateway> MagpieGateway::Connect(EventLoop& loop,
                                             pike::HttpClient& http,
                                             GatewayDiscoveryOptions options) {
  PIKE_ASSIGN_OR_RETURN(MagpieCatalog catalog,
                        DiscoverCatalog(http, std::move(options)));
  const bool has_chat = std::any_of(
      catalog.models.begin(), catalog.models.end(),
      [](const ModelInfo& model) { return model.kind == ModelKind::kChat; });
  if (!has_chat) {
    return Fail(ErrorCode::kNotFound,
                "Model gateway has no chat models; add a provider in gateway");
  }
  const ModelInfo* selected = catalog.FindModel(catalog.default_model);
  if (selected == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "Model '" + catalog.default_model +
                    "' is not available in gateway; run pike models");
  }
  if (selected->kind != ModelKind::kChat) {
    return Fail(ErrorCode::kInvalidArgument,
                "Model '" + selected->id + "' is a " +
                    std::string{ModelKindName(selected->kind)} +
                    " model and cannot be selected as the chat model");
  }
  return FromCatalog(loop, http, catalog);
}

Result<MagpieGateway> MagpieGateway::Create(EventLoop& loop,
                                            pike::HttpClient& http,
                                            Config config) {
  if (config.base_url.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "MagpieGateway requires a non-empty base_url");
  }
  if (config.session_affinity_header.empty()) {
    config.session_affinity_header = std::string{kDefaultSessionAffinityHeader};
  }

  PIKE_ASSIGN_OR_RETURN(config.models,
                        detail::ValidateGatewayModelList(config.models));

  MagpieGateway gateway;
  gateway.impl_ = std::make_unique<Impl>(loop, http, std::move(config));
  if (gateway.impl_->ManagedCatalog()) {
    if (!gateway.impl_->config.default_model.empty()) {
      gateway.impl_->active_model = gateway.impl_->config.default_model;
    } else if (const ModelInfo* first =
                   detail::FirstChatOrAnyModel(gateway.impl_->config.models);
               first != nullptr) {
      gateway.impl_->active_model = first->id;
    }
    PIKE_TRY(gateway.ValidateModel(gateway.impl_->active_model));
  } else {
    gateway.impl_->active_model = gateway.impl_->config.default_model;
  }
  return gateway;
}

Result<MagpieGateway> MagpieGateway::FromCatalog(EventLoop& loop,
                                                 pike::HttpClient& http,
                                                 const MagpieCatalog& catalog) {
  if (catalog.models.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "gateway catalog is empty");
  }
  if (catalog.base_url.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "gateway URL is empty");
  }
  return Create(loop, http,
                Config{
                    .base_url = catalog.base_url,
                    .api_key = catalog.api_key,
                    .session_affinity_header = catalog.session_affinity_header,
                    .cache_retention = catalog.cache_retention,
                    .models = catalog.models,
                    .default_model = catalog.default_model,
                });
}

MagpieGateway::~MagpieGateway() = default;
MagpieGateway::MagpieGateway(MagpieGateway&& other) noexcept = default;
MagpieGateway& MagpieGateway::operator=(MagpieGateway&& other) noexcept =
    default;

Result<pike::OpId> MagpieGateway::StartStream(const InferenceRequest& request,
                                              EventCallback on_event,
                                              CompletionCallback on_complete) {
  Impl& impl = *impl_;

  std::optional<CacheRetention> retention = request.cache_retention;
  if (!retention.has_value()) {
    retention = impl.config.cache_retention;
  }
  if (!retention.has_value()) {
    PIKE_ASSIGN_OR_RETURN(retention, detail::ResolveCacheRetentionFromEnv());
  }

  InferenceRequest effective = request;
  std::optional<ModelPricing> active_pricing{};
  if (impl.ManagedCatalog()) {
    const std::string_view id = request.model.empty()
                                    ? std::string_view{impl.active_model}
                                    : std::string_view{request.model};
    const ModelInfo* model = impl.FindModel(id);
    if (model == nullptr) {
      return Fail(ErrorCode::kNotFound,
                  "unknown model id '" + std::string{id} + "'");
    }
    effective.model = model->id;
    effective.thinking = model->ClampThinking(request.thinking);
    active_pricing = model->pricing;
  } else if (effective.model.empty() && !impl.active_model.empty()) {
    effective.model = impl.active_model;
  }

  PIKE_ASSIGN_OR_RETURN(
      std::string body_text,
      detail::BuildChatCompletionsRequestBody(
          effective, impl.config.session_affinity, retention));

  std::string url = detail::StripTrailingSlashes(impl.config.base_url);
  url += "/chat/completions";

  pike::HttpRequest http_req{
      .method = "POST",
      .url = std::move(url),
      .body = std::move(body_text),
      .total_timeout = impl.config.total_timeout,
      .idle_timeout = impl.config.idle_timeout,
  };
  detail::AppendGatewayRequestHeaders(http_req.headers, impl.config,
                                      "text/event-stream");

  auto state = std::make_shared<StreamState>(
      std::move(on_event), std::move(on_complete), std::move(active_pricing));
  const std::shared_ptr<bool> alive = impl.alive;
  Impl* raw_impl = &impl;
  pike::HttpClient::Handlers handlers;
  handlers.on_headers = [state](long status,
                                std::span<const pike::HttpHeader> headers) {
    state->http_status = status;
    state->headers.assign(headers.begin(), headers.end());
    if (const auto content_type = pike::FindHttpHeader(headers, "content-type");
        content_type.has_value() &&
        content_type->find("text/event-stream") != std::string_view::npos) {
      state->event_stream = true;
    }
  };
  handlers.on_body = [state](std::string_view chunk) {
    if (state->event_stream) {
      state->parser.Feed(chunk);
    } else {
      state->raw_body += chunk;
    }
  };
  handlers.on_complete = [state, alive, raw_impl](
                             OpId op, const pike::HttpTransferResult& result) {
    if (*alive) {
      raw_impl->EraseActiveOp(op);
    }
    state->transfer = result;
    Result<void> outcome = state->Finalize();
    CompletionCallback complete = std::move(state->on_complete);
    if (complete) {
      complete(std::move(outcome));
    }
  };

  PIKE_ASSIGN_OR_RETURN(
      const OpId op, impl.http.Start(std::move(http_req), std::move(handlers)));
  impl.active_ops.push_back(op);
  return op;
}

bool MagpieGateway::Cancel(pike::OpId op) {
  const auto it =
      std::find(impl_->active_ops.begin(), impl_->active_ops.end(), op);
  if (it == impl_->active_ops.end()) {
    return false;
  }
  return impl_->http.Cancel(op);
}

bool MagpieGateway::CancelActive() {
  if (impl_->active_ops.empty()) {
    return false;
  }
  const std::vector<OpId> ops = impl_->active_ops;
  bool cancelled = false;
  for (const OpId op : ops) {
    cancelled = impl_->http.Cancel(op) || cancelled;
  }
  return cancelled;
}

void MagpieGateway::SetSessionAffinity(std::string_view session_id) {
  impl_->config.session_affinity.assign(session_id.data(), session_id.size());
}

Result<void> MagpieGateway::ValidateModel(std::string_view model) const {
  if (!impl_->ManagedCatalog()) {
    return Ok();
  }
  if (model.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "model id must not be empty");
  }
  if (impl_->FindModel(model) == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "unknown model id '" + std::string{model} + "'");
  }
  return Ok();
}

Result<void> MagpieGateway::SelectModel(std::string_view model) {
  PIKE_TRY(ValidateModel(model));
  impl_->active_model.assign(model.data(), model.size());
  return Ok();
}

std::optional<ModelInfo> MagpieGateway::ResolveModel(
    std::string_view model) const {
  if (!impl_->ManagedCatalog()) {
    return std::nullopt;
  }
  const ModelInfo* info = impl_->FindModel(
      model.empty() ? std::string_view{impl_->active_model} : model);
  return info != nullptr ? std::optional<ModelInfo>{*info} : std::nullopt;
}

std::vector<ModelInfo> MagpieGateway::CatalogModels() const {
  return impl_->config.models;
}

Result<void> MagpieGateway::UpdateCatalog(const MagpieCatalog& catalog) {
  return impl_->UpdateCatalog(catalog);
}

pike::AsyncOp MagpieGateway::StartRefreshCatalog(
    CatalogRefreshCallback on_complete) {
  Impl* raw_impl = impl_.get();
  const std::shared_ptr<bool> alive = impl_->alive;
  const std::uint64_t refresh_id = impl_->next_refresh_id++;

  struct RefreshState {
    CatalogRefreshCallback on_complete{};
    pike::AsyncOp discover_op{};
    bool done{false};
  };
  auto state = std::make_shared<RefreshState>();
  state->on_complete = std::move(on_complete);

  GatewayDiscoveryOptions opts;
  opts.base_url = impl_->config.base_url;
  opts.api_key = impl_->config.api_key;
  opts.session_affinity_header = impl_->config.session_affinity_header;
  opts.cache_retention = impl_->config.cache_retention;

  pike::AsyncOp discover_op = StartDiscoverCatalog(
      impl_->loop, impl_->http,
      [raw_impl, alive, refresh_id,
       state](Result<MagpieCatalog> catalog) mutable {
        if (state->done) {
          return;
        }
        state->done = true;
        if (!*alive) {
          return;
        }
        raw_impl->EraseActiveRefresh(refresh_id);
        CatalogRefreshCallback cb = std::move(state->on_complete);
        if (!catalog.has_value()) {
          if (cb) {
            cb(std::unexpected(std::move(catalog.error())));
          }
          return;
        }
        const Result<void> updated = raw_impl->UpdateCatalog(*catalog);
        if (!updated.has_value()) {
          if (cb) {
            cb(std::unexpected(updated.error()));
          }
          return;
        }
        if (cb) {
          cb(raw_impl->config.models);
        }
      },
      std::move(opts));

  const pike::OpId op = discover_op.op;
  if (state->done) {
    return pike::AsyncOp{.op = op};
  }
  state->discover_op = std::move(discover_op);
  auto cancel_fn = [raw_impl, alive, refresh_id, state]() {
    if (state->done) {
      return;
    }
    state->done = true;
    state->on_complete = {};
    if (*alive) {
      raw_impl->EraseActiveRefresh(refresh_id);
    }
    state->discover_op.Cancel();
  };
  impl_->active_refreshes.emplace_back(refresh_id, cancel_fn);
  return pike::AsyncOp{
      .op = op,
      .cancel = std::move(cancel_fn),
  };
}

pike::AsyncOp MagpieGateway::StartClassify(std::string_view model,
                                           std::string_view request_json,
                                           std::chrono::milliseconds timeout,
                                           JsonCompletionCallback on_complete) {
  return StartModelJsonPost(impl_->config, impl_->http, impl_->alive,
                            "/classify", model, request_json, 8u << 20, timeout,
                            std::move(on_complete));
}

pike::AsyncOp MagpieGateway::StartGenerateImages(
    std::string_view model, std::string_view request_json,
    std::chrono::milliseconds timeout, JsonCompletionCallback on_complete) {
  return StartModelJsonPost(impl_->config, impl_->http, impl_->alive,
                            "/images/generations", model, request_json,
                            32u << 20, timeout, std::move(on_complete));
}

const std::vector<ModelInfo>& MagpieGateway::Models() const noexcept {
  return impl_->config.models;
}

std::string_view MagpieGateway::ActiveModel() const noexcept {
  return impl_->active_model;
}

bool MagpieGateway::Tracing() const noexcept { return impl_->http.Tracing(); }

}  // namespace pike::ai
