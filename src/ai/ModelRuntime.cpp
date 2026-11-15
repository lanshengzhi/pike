#include "pike/ai/ModelRuntime.hpp"

#include "pike/ai/AnthropicAdapter.hpp"
#include "pike/ai/OpenAiCompatAdapter.hpp"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::ai {

namespace {

struct Route {
  ModelInfo info{};
  ProviderAdapter* adapter{nullptr};
};

std::string AdapterKey(const ModelRouteConfig& route) {
  std::string key = std::string{ModelApiName(route.model.api)};
  key += '\n';
  key += route.model.endpoint;
  key += '\n';
  key += route.api_key;
  key += '\n';
  key += route.anthropic_version;
  key += route.model.router ? "\nrouter" : "\ndirect";
  return key;
}

ThinkingCapability NormalizeThinking(const ModelInfo& model) {
  ThinkingCapability thinking = model.thinking;
  if (thinking.max_level != ThinkingLevel::kOff &&
      thinking.wire_format == ThinkingWireFormat::kNone) {
    thinking.wire_format = model.api == ModelApi::kAnthropic
                               ? ThinkingWireFormat::kAnthropicBudget
                               : ThinkingWireFormat::kOpenAiEffort;
  }
  return thinking;
}

Result<ThinkingCapability> ValidatedThinking(const ModelInfo& model) {
  ThinkingCapability thinking = NormalizeThinking(model);
  if (thinking.wire_format == ThinkingWireFormat::kOpenAiEffort &&
      model.api != ModelApi::kOpenAiCompat) {
    return Fail(ErrorCode::kInvalidArgument,
                "model '" + model.id +
                    "' uses an OpenAI thinking format with an Anthropic "
                    "endpoint");
  }
  if (thinking.wire_format == ThinkingWireFormat::kAnthropicBudget &&
      model.api != ModelApi::kAnthropic) {
    return Fail(ErrorCode::kInvalidArgument,
                "model '" + model.id +
                    "' uses an Anthropic thinking format with an "
                    "OpenAI-compatible endpoint");
  }
  if (thinking.max_level == ThinkingLevel::kOff) {
    thinking.wire_format = ThinkingWireFormat::kNone;
  }
  return thinking;
}

}  // namespace

struct ModelRuntime::Impl {
  Impl(pike::EventLoop& loop_ref, HttpTransport* transport_ref,
       ModelRuntimeConfig config_ref)
      : loop(loop_ref),
        transport(transport_ref),
        config(std::move(config_ref)) {}

  Impl(pike::EventLoop& loop_ref, HttpTransport transport_ref,
       ModelRuntimeConfig config_ref)
      : loop(loop_ref),
        owned_transport(std::move(transport_ref)),
        transport(&*owned_transport),
        config(std::move(config_ref)) {}

  const Route* Find(std::string_view model) const {
    if (model.empty()) {
      return nullptr;
    }
    for (const Route& route : routes) {
      if (route.info.id == model) {
        return &route;
      }
    }
    return nullptr;
  }

  ProviderAdapter* FindAdapter(const std::string& key) const {
    for (const ReusableAdapter& candidate : reusable) {
      if (candidate.key == key) {
        return candidate.adapter;
      }
    }
    return nullptr;
  }

  Result<void> Build() {
    if (config.routes.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "model runtime requires at least one configured endpoint");
    }

    for (const ModelRouteConfig& route_config : config.routes) {
      const ModelInfo& model = route_config.model;
      if (model.id.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "model runtime route is missing a stable model id");
      }
      if (model.endpoint.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "model '" + model.id + "' is missing an endpoint");
      }
      if (Find(model.id) != nullptr) {
        return Fail(ErrorCode::kAlreadyExists,
                    "model id '" + model.id + "' is configured more than once");
      }
      PIKE_ASSIGN_OR_RETURN(ThinkingCapability thinking,
                            ValidatedThinking(model));

      const std::string key = AdapterKey(route_config);
      ProviderAdapter* adapter = FindAdapter(key);
      if (adapter == nullptr) {
        if (model.api == ModelApi::kOpenAiCompat) {
          auto created = OpenAiCompatAdapter::Create(
              loop, *transport,
              {.base_url = model.endpoint,
               .api_key = route_config.api_key,
               .router = model.router});
          if (!created.has_value()) {
            return std::unexpected(created.error());
          }
          adapters.push_back(
              std::make_unique<OpenAiCompatAdapter>(std::move(*created)));
        } else {
          if (route_config.api_key.empty()) {
            return Fail(
                ErrorCode::kInvalidArgument,
                "Anthropic model '" + model.id +
                    "' requires an API key" +
                    (model.auth_ref.empty()
                         ? std::string{}
                         : " (configured via " + model.auth_ref + ")"));
          }
          AnthropicAdapter::Config adapter_config;
          adapter_config.api_key = route_config.api_key;
          adapter_config.base_url = model.endpoint;
          adapter_config.anthropic_version = route_config.anthropic_version;
          adapters.push_back(std::make_unique<AnthropicAdapter>(
              loop, *transport, std::move(adapter_config)));
        }
        adapter = adapters.back().get();
        reusable.push_back(ReusableAdapter{.key = key, .adapter = adapter});
      }

      ModelInfo normalized = model;
      normalized.thinking = thinking;
      routes.push_back(Route{.info = std::move(normalized), .adapter = adapter});
      models.push_back(routes.back().info);
    }

    active_model = config.default_model;
    if (active_model.empty()) {
      active_model = routes.front().info.id;
    } else if (Find(active_model) == nullptr) {
      // Match Catalog::ResolveEndpoint compatibility: a stale default falls
      // back to the first configured endpoint rather than making the whole
      // process unusable.
      active_model = routes.front().info.id;
    }

    if (!session_affinity.empty()) {
      for (const auto& adapter : adapters) {
        adapter->SetSessionAffinity(session_affinity);
      }
    }
    return Ok();
  }

  pike::EventLoop& loop;
  std::optional<HttpTransport> owned_transport{};
  HttpTransport* transport{nullptr};
  ModelRuntimeConfig config;
  struct ReusableAdapter {
    std::string key{};
    ProviderAdapter* adapter{nullptr};
  };
  std::vector<ReusableAdapter> reusable{};
  std::vector<std::unique_ptr<ProviderAdapter>> adapters{};
  std::vector<Route> routes{};
  std::vector<ModelInfo> models{};
  std::string active_model{};
  std::string session_affinity{};
};

Result<ModelRuntime> ModelRuntime::Create(pike::EventLoop& loop,
                                          HttpTransport& transport,
                                          ModelRuntimeConfig config) {
  ModelRuntime runtime;
  runtime.impl_ =
      std::make_unique<Impl>(loop, &transport, std::move(config));
  PIKE_TRY(runtime.impl_->Build());
  return runtime;
}

Result<ModelRuntime> ModelRuntime::Create(pike::EventLoop& loop,
                                          ModelRuntimeConfig config) {
  PIKE_ASSIGN_OR_RETURN(HttpTransport transport,
                        HttpTransport::Create(loop));
  ModelRuntime runtime;
  runtime.impl_ = std::make_unique<Impl>(
      loop, std::move(transport), std::move(config));
  PIKE_TRY(runtime.impl_->Build());
  return runtime;
}

ModelRuntime::~ModelRuntime() = default;
ModelRuntime::ModelRuntime(ModelRuntime&& other) noexcept = default;
ModelRuntime& ModelRuntime::operator=(ModelRuntime&& other) noexcept = default;

Result<void> ModelRuntime::Stream(const InferenceRequest& request,
                                  EventCallback on_event) {
  Impl& impl = *impl_;
  const std::string_view requested_model =
      request.model.empty() ? std::string_view{impl.active_model}
                            : std::string_view{request.model};
  const Route* route = impl.Find(requested_model);
  if (route == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "unknown model id '" + std::string{requested_model} + "'");
  }

  const ThinkingLevel requested_level = request.thinking;
  const ThinkingLevel ceiling =
      route->info.thinking.wire_format == ThinkingWireFormat::kNone
          ? ThinkingLevel::kOff
          : route->info.thinking.max_level;
  const ThinkingLevel effective_level =
      ClampThinkingLevel(requested_level, ceiling);
  if (effective_level != requested_level &&
      !route->info.thinking.allow_downgrade) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "model '" + route->info.id + "' does not support thinking level '" +
            std::string{ThinkingLevelName(requested_level)} + "' (max '" +
            std::string{ThinkingLevelName(ceiling)} +
            "' and downgrade is disabled)");
  }
  if (request.model == route->info.id &&
      effective_level == request.thinking) {
    return route->adapter->Stream(request, std::move(on_event));
  }
  InferenceRequest effective = request;
  effective.model = route->info.id;
  effective.thinking = effective_level;
  return route->adapter->Stream(effective, std::move(on_event));
}

bool ModelRuntime::CancelActive() {
  bool cancelled = false;
  for (const auto& adapter : impl_->adapters) {
    cancelled = adapter->CancelActive() || cancelled;
  }
  return cancelled;
}

void ModelRuntime::SetSessionAffinity(std::string_view session_id) {
  impl_->session_affinity.assign(session_id.data(), session_id.size());
  for (const auto& adapter : impl_->adapters) {
    adapter->SetSessionAffinity(session_id);
  }
}

Result<void> ModelRuntime::ValidateModel(std::string_view model) const {
  if (model.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "model id must not be empty");
  }
  if (impl_->Find(model) == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "unknown model id '" + std::string{model} + "'");
  }
  return Ok();
}

Result<void> ModelRuntime::SelectModel(std::string_view model) {
  PIKE_TRY(ValidateModel(model));
  impl_->active_model.assign(model.data(), model.size());
  return Ok();
}

std::optional<ModelInfo> ModelRuntime::ResolveModel(
    std::string_view model) const {
  const std::string_view id =
      model.empty() ? std::string_view{impl_->active_model} : model;
  const Route* route = impl_->Find(id);
  if (route == nullptr) {
    return std::nullopt;
  }
  return route->info;
}

const std::vector<ModelInfo>& ModelRuntime::Models() const noexcept {
  return impl_->models;
}

std::string_view ModelRuntime::ActiveModel() const noexcept {
  return impl_->active_model;
}

std::size_t ModelRuntime::AdapterCount() const noexcept {
  return impl_->adapters.size();
}

ModelRuntimeConfig RuntimeConfigFromCatalog(const Catalog& catalog) {
  ModelRuntimeConfig config;
  config.default_model = catalog.default_model;
  config.routes.reserve(catalog.models.size());
  for (const ModelEndpoint& endpoint : catalog.models) {
    config.routes.push_back(ModelRouteConfig{
        .model =
            ModelInfo{
                .id = endpoint.id,
                .api = endpoint.api,
                .endpoint = endpoint.base_url,
                .auth_ref = endpoint.api_key_env,
                .context_window = endpoint.context_window,
                .max_output = endpoint.max_output,
                .thinking = endpoint.thinking,
                .router = endpoint.router,
            },
        .api_key = endpoint.api_key,
    });
  }
  return config;
}

}  // namespace pike::ai
