#include "MagpieCatalog.hpp"

#include "pike/ai/MagpieGateway.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::ai {

// Wire shapes for local Model Gateway discovery and /v1/models catalog parsing
// (ADR-0011). Named (not anonymous): glaze reflection requires external linkage
// under Clang.
namespace magpie_catalog_wire {

struct SettingsWire {
  std::optional<int> port{};
};

struct HelloWire {
  std::string name{};
};

struct CatalogReasoningLevelWire {
  std::optional<std::string> effort{};
};

struct CatalogModalitiesWire {
  std::optional<std::vector<std::string>> input{};
  std::optional<std::vector<std::string>> output{};
};

struct CatalogCapabilitiesWire {
  std::optional<bool> supports_vision{};
  std::optional<bool> supports_reasoning{};
  std::optional<std::vector<std::string>> reasoning_effort{};
};

struct CatalogPricingWire {
  // Per-token decimal strings.
  std::optional<std::string> prompt{};
  std::optional<std::string> completion{};
  std::optional<std::string> input_cache_read{};
  std::optional<std::string> input_cache_write{};
  std::optional<std::string> input_cache_write_1h{};
  // Direct per-million numeric rates.
  std::optional<double> input{};
  std::optional<double> output{};
  std::optional<double> cache_read{};
  std::optional<double> cacheRead{};
  std::optional<double> cache_write{};
  std::optional<double> cacheWrite{};
  std::optional<double> cache_write_1h{};
  std::optional<double> cacheWrite1h{};
};

struct CatalogModelWire {
  std::string id{};
  std::optional<std::string> display_name{};
  std::optional<std::string> name{};
  std::optional<std::string> magpie_label{};
  std::optional<std::string> provider{};
  std::optional<std::string> owned_by{};
  std::optional<std::string> group{};
  std::optional<std::string> kind{};
  std::optional<std::string> type{};
  std::optional<bool> reasoning{};
  std::optional<std::int64_t> context_window{};
  std::optional<std::int64_t> context_length{};
  std::optional<std::int64_t> max_input_tokens{};
  std::optional<std::int64_t> max_output_tokens{};
  std::optional<std::int64_t> max_tokens{};
  std::optional<std::vector<std::string>> reasoning_levels{};
  std::optional<std::vector<CatalogReasoningLevelWire>>
      supported_reasoning_levels{};
  std::optional<std::vector<std::string>> input_modalities{};
  std::optional<std::vector<std::string>> input{};
  std::optional<CatalogModalitiesWire> modalities{};
  std::optional<CatalogCapabilitiesWire> capabilities{};
  std::optional<CatalogPricingWire> pricing{};
  std::optional<CatalogPricingWire> cost{};
  std::optional<glz::raw_json> prompt_cache{};
  std::optional<glz::raw_json> promptCache{};
};

struct CatalogWire {
  std::vector<CatalogModelWire> data{};
};

}  // namespace magpie_catalog_wire

namespace detail {

std::string StripTrailingSlashes(std::string value) {
  while (!value.empty() && value.back() == '/') {
    value.pop_back();
  }
  return value;
}

Result<std::optional<CacheRetention>> ResolveCacheRetentionFromEnv() {
  const char* raw = std::getenv("PIKE_CACHE_RETENTION");
  if (raw == nullptr || *raw == '\0') {
    return std::optional<CacheRetention>{std::nullopt};
  }
  const std::optional<CacheRetention> parsed = ParseCacheRetention(raw);
  if (!parsed.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "PIKE_CACHE_RETENTION must be none, short, or long");
  }
  return parsed;
}

const ModelInfo* FirstChatOrAnyModel(
    std::span<const ModelInfo> models) noexcept {
  for (const ModelInfo& model : models) {
    if (model.kind == ModelKind::kChat) {
      return &model;
    }
  }
  return models.empty() ? nullptr : &models.front();
}

Result<std::vector<ModelInfo>> ValidateGatewayModelList(
    const std::vector<ModelInfo>& models) {
  std::vector<ModelInfo> validated;
  validated.reserve(models.size());
  for (const ModelInfo& model : models) {
    if (model.id.empty()) {
      return Fail(ErrorCode::kInvalidArgument, "gateway model id is empty");
    }
    for (const ModelInfo& existing : validated) {
      if (existing.id == model.id) {
        return Fail(ErrorCode::kAlreadyExists,
                    "duplicate gateway model id '" + model.id + "'");
      }
    }
    validated.push_back(model);
  }
  return validated;
}

}  // namespace detail

namespace {

using namespace magpie_catalog_wire;

constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};

bool EndsWithV1(std::string_view url) noexcept {
  return url.size() >= 3 && url.ends_with("/v1");
}

struct ResolvedGatewayEndpoint {
  std::string root_base_url{};
  std::string api_base_url{};
  std::string api_key{};
  std::string session_affinity_header{kDefaultSessionAffinityHeader};
  std::optional<CacheRetention> cache_retention{};
  bool verify_magpie_hello{true};
};

Result<ResolvedGatewayEndpoint> ResolveGatewayEndpoint(
    const GatewayDiscoveryOptions& options) {
  PIKE_ASSIGN_OR_RETURN(const std::optional<CacheRetention> env_retention,
                        detail::ResolveCacheRetentionFromEnv());

  ResolvedGatewayEndpoint endpoint;
  endpoint.session_affinity_header =
      options.session_affinity_header.empty()
          ? std::string{kDefaultSessionAffinityHeader}
          : options.session_affinity_header;
  endpoint.cache_retention =
      env_retention.has_value() ? env_retention : options.cache_retention;

  const char* gateway_url = std::getenv("PIKE_GATEWAY_URL");
  const char* magpie_url = std::getenv("PIKE_MAGPIE_URL");

  std::string configured_url{};
  bool magpie_default_mode = false;
  if (gateway_url != nullptr && *gateway_url != '\0') {
    configured_url = detail::StripTrailingSlashes(gateway_url);
    magpie_default_mode = false;
  } else if (magpie_url != nullptr && *magpie_url != '\0') {
    configured_url = detail::StripTrailingSlashes(magpie_url);
    magpie_default_mode = true;
  } else if (!options.base_url.empty()) {
    configured_url = detail::StripTrailingSlashes(options.base_url);
    magpie_default_mode = false;
  } else {
    // Auto-discover local magpie gateway ($XDG_CONFIG_HOME/magpie/settings.json
    // port, fallback http://127.0.0.1:3425).
    std::string home;
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME");
        xdg != nullptr && *xdg != '\0') {
      home = xdg;
    } else if (const char* user_home = std::getenv("HOME");
               user_home != nullptr && *user_home != '\0') {
      home = std::string{user_home} + "/.config";
    }
    int port = 3425;
    if (!home.empty()) {
      std::ifstream file(home + "/magpie/settings.json");
      if (file) {
        std::ostringstream buffer;
        buffer << file.rdbuf();
        const std::string text = buffer.str();
        SettingsWire settings;
        if (const auto ec = glz::read<kReadOpts>(settings, text); ec) {
          return Fail(ErrorCode::kParseError, "Invalid magpie settings.json: " +
                                                  glz::format_error(ec, text));
        }
        if (settings.port.has_value()) {
          port = *settings.port;
        }
      }
    }
    if (port < 1 || port > 65535) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Invalid port in magpie settings.json");
    }
    configured_url = "http://127.0.0.1:" + std::to_string(port);
    magpie_default_mode = true;
  }

  if (EndsWithV1(configured_url)) {
    endpoint.api_base_url = configured_url;
    endpoint.root_base_url =
        configured_url.substr(0, configured_url.size() - 3);
  } else {
    endpoint.root_base_url = configured_url;
    endpoint.api_base_url = configured_url + "/v1";
  }

  endpoint.verify_magpie_hello =
      options.verify_magpie_hello.value_or(magpie_default_mode);

  const char* gateway_key = std::getenv("PIKE_GATEWAY_KEY");
  const char* magpie_key = std::getenv("PIKE_MAGPIE_KEY");
  if (gateway_key != nullptr && *gateway_key != '\0') {
    endpoint.api_key = gateway_key;
  } else if (magpie_key != nullptr && *magpie_key != '\0') {
    endpoint.api_key = magpie_key;
  } else if (!options.api_key.empty()) {
    endpoint.api_key = options.api_key;
  } else if (endpoint.verify_magpie_hello) {
    endpoint.api_key = "magpie-pike";
  }

  return endpoint;
}

pike::HttpRequest BuildGatewayGetRequest(std::string url,
                                         std::string_view api_key) {
  pike::HttpRequest request{
      .method = "GET",
      .url = std::move(url),
      .connect_timeout = std::chrono::seconds{3},
      .total_timeout = std::chrono::seconds{5},
  };
  if (!api_key.empty()) {
    request.headers.push_back(
        {.name = "Authorization", .value = "Bearer " + std::string{api_key}});
  }
  request.headers.push_back({.name = "User-Agent", .value = "pike/0.1"});
  return request;
}

Result<std::string> ExtractGatewayResponseBody(
    Result<pike::HttpResponse> response) {
  if (!response.has_value()) {
    return Fail(
        response.error().code,
        "Cannot reach local model gateway: " + response.error().message +
            "; start magpie serve or configure PIKE_GATEWAY_URL");
  }
  if (response->http_status < 200 || response->http_status >= 300) {
    return Fail(
        ErrorCode::kNetworkError,
        "Model gateway returned HTTP " + std::to_string(response->http_status));
  }
  return std::move(response->body);
}

Result<std::string> GetFromGateway(pike::HttpClient& http, std::string url,
                                   std::string_view api_key) {
  return ExtractGatewayResponseBody(
      http.Send(BuildGatewayGetRequest(std::move(url), api_key)));
}

Status ValidateMagpieHello(std::string_view root_base_url,
                           std::string_view hello_text) {
  HelloWire hello;
  if (glz::read<kReadOpts>(hello, hello_text) || hello.name != "magpie") {
    return Fail(ErrorCode::kParseError,
                "Gateway at " + std::string{root_base_url} + " is not magpie");
  }
  return Ok();
}

std::optional<double> ParseNonNegativeDouble(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  const std::string copy{text};
  char* end = nullptr;
  const double value = std::strtod(copy.c_str(), &end);
  if (end == copy.c_str() || *end != '\0' || !std::isfinite(value) ||
      value < 0.0) {
    return std::nullopt;
  }
  return value;
}

std::optional<ModelPricing> ParseNumericPricingWire(
    const CatalogPricingWire& wire) {
  const bool has_numeric =
      wire.input.has_value() || wire.output.has_value() ||
      wire.cache_read.has_value() || wire.cacheRead.has_value() ||
      wire.cache_write.has_value() || wire.cacheWrite.has_value() ||
      wire.cache_write_1h.has_value() || wire.cacheWrite1h.has_value();
  if (!has_numeric) {
    return std::nullopt;
  }
  ModelPricing pricing{};
  pricing.input_per_million = wire.input.value_or(0.0);
  pricing.output_per_million = wire.output.value_or(0.0);
  pricing.cache_read_per_million = wire.cache_read.has_value()
                                       ? *wire.cache_read
                                       : wire.cacheRead.value_or(0.0);
  pricing.cache_write_per_million = wire.cache_write.has_value()
                                        ? *wire.cache_write
                                        : wire.cacheWrite.value_or(0.0);
  if (wire.cache_write_1h.has_value()) {
    pricing.cache_write_1h_per_million = wire.cache_write_1h;
  } else if (wire.cacheWrite1h.has_value()) {
    pricing.cache_write_1h_per_million = wire.cacheWrite1h;
  }
  return pricing;
}

void ApplyPerTokenRate(const std::optional<std::string>& raw, double& target) {
  if (raw.has_value()) {
    if (const auto v = ParseNonNegativeDouble(*raw)) {
      target = *v * 1'000'000.0;
    }
  }
}

std::optional<ModelPricing> ParsePerTokenPricingWire(
    const CatalogPricingWire& wire) {
  const bool has_per_token =
      wire.prompt.has_value() || wire.completion.has_value() ||
      wire.input_cache_read.has_value() || wire.input_cache_write.has_value() ||
      wire.input_cache_write_1h.has_value();
  if (!has_per_token) {
    return std::nullopt;
  }
  ModelPricing pricing{};
  ApplyPerTokenRate(wire.prompt, pricing.input_per_million);
  ApplyPerTokenRate(wire.completion, pricing.output_per_million);
  ApplyPerTokenRate(wire.input_cache_read, pricing.cache_read_per_million);
  ApplyPerTokenRate(wire.input_cache_write, pricing.cache_write_per_million);
  if (wire.input_cache_write_1h.has_value()) {
    if (const auto v = ParseNonNegativeDouble(*wire.input_cache_write_1h)) {
      pricing.cache_write_1h_per_million = *v * 1'000'000.0;
    }
  }
  return pricing;
}

std::optional<ModelPricing> ParsePricingWire(const CatalogPricingWire& wire) {
  if (auto numeric = ParseNumericPricingWire(wire); numeric.has_value()) {
    return numeric;
  }
  return ParsePerTokenPricingWire(wire);
}

std::optional<ModelPricing> ParseCatalogPricing(const CatalogModelWire& model) {
  if (model.cost.has_value()) {
    if (auto parsed = ParsePricingWire(*model.cost); parsed.has_value()) {
      return parsed;
    }
  }
  if (model.pricing.has_value()) {
    if (auto parsed = ParsePricingWire(*model.pricing); parsed.has_value()) {
      return parsed;
    }
  }
  return std::nullopt;
}

std::optional<PromptCacheMetadata> ParsePromptCacheMetadata(
    const CatalogModelWire& model) {
  const std::optional<glz::raw_json>& raw =
      model.prompt_cache.has_value() ? model.prompt_cache : model.promptCache;
  if (!raw.has_value() || raw->str.empty() || raw->str == "null") {
    return std::nullopt;
  }
  glz::generic obj{};
  if (glz::read_json(obj, raw->str) || !obj.is_object()) {
    return std::nullopt;
  }
  PromptCacheMetadata meta{};
  if (obj.contains("short") && obj["short"].is_number()) {
    const double v = obj["short"].get_number();
    if (v > 0.0) {
      meta.short_ttl_seconds = static_cast<std::int64_t>(v);
    }
  }
  if (obj.contains("long") && obj["long"].is_number()) {
    const double v = obj["long"].get_number();
    if (v > 0.0) {
      meta.long_ttl_seconds = static_cast<std::int64_t>(v);
    }
  }
  if (!meta.short_ttl_seconds.has_value() &&
      !meta.long_ttl_seconds.has_value()) {
    return std::nullopt;
  }
  return meta;
}

std::vector<InputModality> ParseCatalogModalities(
    const CatalogModelWire& wire) {
  std::vector<InputModality> modalities;
  auto add_modality = [&modalities](InputModality modality) {
    if (std::find(modalities.begin(), modalities.end(), modality) ==
        modalities.end()) {
      modalities.push_back(modality);
    }
  };
  auto parse_modality_list = [&add_modality](
                                 const std::vector<std::string>& raw) {
    for (const std::string& item : raw) {
      if (const auto parsed = ParseInputModality(item); parsed.has_value()) {
        add_modality(*parsed);
      }
    }
  };
  if (wire.input_modalities.has_value()) {
    parse_modality_list(*wire.input_modalities);
  } else if (wire.modalities.has_value() &&
             wire.modalities->input.has_value()) {
    parse_modality_list(*wire.modalities->input);
  } else if (wire.input.has_value()) {
    parse_modality_list(*wire.input);
  }
  if (wire.capabilities.has_value() &&
      wire.capabilities->supports_vision.value_or(false)) {
    add_modality(InputModality::kText);
    add_modality(InputModality::kImage);
  }
  if (modalities.empty()) {
    modalities.push_back(InputModality::kText);
  }
  return modalities;
}

void ParseCatalogReasoning(const CatalogModelWire& wire, ModelInfo& info) {
  auto add_level = [&info](std::string_view name) {
    const auto parsed = ParseThinkingLevel(name);
    if (!parsed.has_value() || *parsed == ThinkingLevel::kOff) {
      return;
    }
    if (std::find(info.reasoning_levels.begin(), info.reasoning_levels.end(),
                  *parsed) == info.reasoning_levels.end()) {
      info.reasoning_levels.push_back(*parsed);
    }
  };
  if (wire.reasoning_levels.has_value()) {
    for (const std::string& name : *wire.reasoning_levels) {
      add_level(name);
    }
  } else if (wire.supported_reasoning_levels.has_value()) {
    for (const CatalogReasoningLevelWire& entry :
         *wire.supported_reasoning_levels) {
      if (entry.effort.has_value()) {
        add_level(*entry.effort);
      }
    }
  } else if (wire.capabilities.has_value() &&
             wire.capabilities->reasoning_effort.has_value()) {
    for (const std::string& name : *wire.capabilities->reasoning_effort) {
      add_level(name);
    }
  }
  std::sort(info.reasoning_levels.begin(), info.reasoning_levels.end(),
            [](ThinkingLevel lhs, ThinkingLevel rhs) {
              return static_cast<std::uint8_t>(lhs) <
                     static_cast<std::uint8_t>(rhs);
            });
  if (info.reasoning_levels.empty() &&
      (wire.reasoning.value_or(false) ||
       (wire.capabilities.has_value() &&
        wire.capabilities->supports_reasoning.value_or(false)))) {
    info.reasoning_levels = ThinkingLevelsUpTo(ThinkingLevel::kHigh);
  }
}

ModelInfo ParseCatalogModel(const CatalogModelWire& wire) {
  ModelInfo info;
  info.id = wire.id;

  if (wire.display_name.has_value() && !wire.display_name->empty()) {
    info.name = *wire.display_name;
  } else if (wire.name.has_value() && !wire.name->empty()) {
    info.name = *wire.name;
  } else if (wire.magpie_label.has_value() && !wire.magpie_label->empty()) {
    info.name = *wire.magpie_label;
  } else {
    info.name = wire.id;
  }

  if (wire.provider.has_value() && !wire.provider->empty()) {
    info.provider = *wire.provider;
  } else if (wire.owned_by.has_value() && !wire.owned_by->empty()) {
    info.provider = *wire.owned_by;
  } else if (wire.group.has_value() && !wire.group->empty()) {
    info.provider = *wire.group;
  } else if (const auto slash = wire.id.find('/');
             slash != std::string::npos && slash > 0) {
    info.provider = wire.id.substr(0, slash);
  }

  const std::optional<std::string>& raw_kind =
      wire.kind.has_value() ? wire.kind : wire.type;
  if (raw_kind.has_value()) {
    if (const auto parsed = ParseModelKind(*raw_kind); parsed.has_value()) {
      info.kind = *parsed;
    }
  }

  if (wire.context_window.has_value()) {
    info.context_window = *wire.context_window;
  } else if (wire.context_length.has_value()) {
    info.context_window = *wire.context_length;
  } else if (wire.max_input_tokens.has_value()) {
    info.context_window = *wire.max_input_tokens;
  }

  if (wire.max_output_tokens.has_value()) {
    info.max_output_tokens = *wire.max_output_tokens;
  } else if (wire.max_tokens.has_value()) {
    info.max_output_tokens = *wire.max_tokens;
  }

  info.input_modalities = ParseCatalogModalities(wire);
  ParseCatalogReasoning(wire, info);
  info.pricing = ParseCatalogPricing(wire);
  info.prompt_cache = ParsePromptCacheMetadata(wire);
  return info;
}

Result<MagpieCatalog> ParseMagpieCatalogPayload(
    ResolvedGatewayEndpoint endpoint, std::string_view models_text) {
  CatalogWire wire;
  if (const auto ec = glz::read<kReadOpts>(wire, models_text); ec) {
    return Fail(ErrorCode::kParseError, "Invalid gateway model catalog: " +
                                            glz::format_error(ec, models_text));
  }

  MagpieCatalog catalog;
  catalog.base_url = std::move(endpoint.api_base_url);
  catalog.api_key = std::move(endpoint.api_key);
  catalog.session_affinity_header = std::move(endpoint.session_affinity_header);
  catalog.cache_retention = endpoint.cache_retention;
  catalog.models.reserve(wire.data.size());
  for (const CatalogModelWire& model : wire.data) {
    if (model.id.empty()) {
      return Fail(ErrorCode::kParseError,
                  "Gateway returned a model without an id");
    }
    catalog.models.push_back(ParseCatalogModel(model));
  }

  if (const char* model = std::getenv("PIKE_MODEL");
      model != nullptr && *model != '\0') {
    catalog.default_model = model;
  } else if (const ModelInfo* first =
                 detail::FirstChatOrAnyModel(catalog.models);
             first != nullptr) {
    catalog.default_model = first->id;
  }
  return catalog;
}

}  // namespace

const ModelInfo* MagpieCatalog::FindModel(
    std::string_view model) const noexcept {
  const std::string_view wanted =
      model.empty() ? std::string_view{default_model} : model;
  if (!wanted.empty()) {
    for (const ModelInfo& entry : models) {
      if (entry.id == wanted) {
        return &entry;
      }
    }
    return nullptr;
  }
  return detail::FirstChatOrAnyModel(models);
}

Result<MagpieCatalog> MagpieGateway::DiscoverCatalog(
    pike::HttpClient& http, GatewayDiscoveryOptions options) {
  PIKE_ASSIGN_OR_RETURN(ResolvedGatewayEndpoint endpoint,
                        ResolveGatewayEndpoint(options));

  if (endpoint.verify_magpie_hello) {
    PIKE_ASSIGN_OR_RETURN(
        std::string hello_text,
        GetFromGateway(http, endpoint.root_base_url + "/api/hello",
                       endpoint.api_key));
    PIKE_TRY(ValidateMagpieHello(endpoint.root_base_url, hello_text));
  }

  PIKE_ASSIGN_OR_RETURN(std::string models_text,
                        GetFromGateway(http, endpoint.api_base_url + "/models",
                                       endpoint.api_key));
  return ParseMagpieCatalogPayload(std::move(endpoint), models_text);
}

Result<MagpieCatalog> MagpieGateway::DiscoverCatalog(
    EventLoop& loop, GatewayDiscoveryOptions options) {
  PIKE_ASSIGN_OR_RETURN(pike::HttpClient http, pike::HttpClient::Create(loop));
  return DiscoverCatalog(http, std::move(options));
}

pike::AsyncOp MagpieGateway::StartDiscoverCatalog(
    EventLoop& loop, pike::HttpClient& http, CatalogCallback on_complete,
    GatewayDiscoveryOptions options) {
  const pike::OpId op = loop.CreateOp();
  auto resolved = ResolveGatewayEndpoint(options);
  if (!resolved.has_value()) {
    if (on_complete) {
      on_complete(std::unexpected(std::move(resolved.error())));
    }
    loop.Complete(op);
    return pike::AsyncOp{.op = op};
  }

  struct DiscoverState : std::enable_shared_from_this<DiscoverState> {
    EventLoop& loop;
    pike::HttpClient& http;
    ResolvedGatewayEndpoint endpoint;
    CatalogCallback on_complete;
    pike::OpId op{0};
    std::optional<pike::OpId> active_http_op{};
    bool done{false};

    DiscoverState(EventLoop& loop_ref, pike::HttpClient& http_ref,
                  ResolvedGatewayEndpoint ep, CatalogCallback cb,
                  pike::OpId op_id)
        : loop(loop_ref),
          http(http_ref),
          endpoint(std::move(ep)),
          on_complete(std::move(cb)),
          op(op_id) {}

    void Finish(Result<MagpieCatalog> result) {
      if (done) {
        return;
      }
      done = true;
      active_http_op.reset();
      CatalogCallback cb = std::move(on_complete);
      if (cb) {
        cb(std::move(result));
      }
      loop.Complete(op);
    }

    void StartModelsRequest() {
      if (done) {
        return;
      }
      auto self = shared_from_this();
      auto started = http.StartBuffered(
          BuildGatewayGetRequest(endpoint.api_base_url + "/models",
                                 endpoint.api_key),
          16u << 20, [self](Result<pike::HttpResponse> response) mutable {
            if (self->done) {
              return;
            }
            self->active_http_op.reset();
            auto body = ExtractGatewayResponseBody(std::move(response));
            if (!body.has_value()) {
              self->Finish(std::unexpected(std::move(body.error())));
              return;
            }
            self->Finish(
                ParseMagpieCatalogPayload(std::move(self->endpoint), *body));
          });
      if (!started.has_value()) {
        Finish(std::unexpected(std::move(started.error())));
        return;
      }
      if (!done) {
        active_http_op = *started;
      }
    }

    void Start() {
      if (!endpoint.verify_magpie_hello) {
        StartModelsRequest();
        return;
      }
      auto self = shared_from_this();
      auto started = http.StartBuffered(
          BuildGatewayGetRequest(endpoint.root_base_url + "/api/hello",
                                 endpoint.api_key),
          1u << 20, [self](Result<pike::HttpResponse> response) mutable {
            if (self->done) {
              return;
            }
            self->active_http_op.reset();
            auto body = ExtractGatewayResponseBody(std::move(response));
            if (!body.has_value()) {
              self->Finish(std::unexpected(std::move(body.error())));
              return;
            }
            if (const Status st =
                    ValidateMagpieHello(self->endpoint.root_base_url, *body);
                !st.has_value()) {
              self->Finish(std::unexpected(st.error()));
              return;
            }
            self->StartModelsRequest();
          });
      if (!started.has_value()) {
        Finish(std::unexpected(std::move(started.error())));
        return;
      }
      if (!done) {
        active_http_op = *started;
      }
    }
  };

  auto state = std::make_shared<DiscoverState>(loop, http, std::move(*resolved),
                                               std::move(on_complete), op);
  state->Start();

  return pike::AsyncOp{
      .op = op,
      .cancel =
          [state]() {
            if (state->done) {
              return;
            }
            state->done = true;
            if (state->active_http_op.has_value()) {
              const pike::OpId http_op = *state->active_http_op;
              state->active_http_op.reset();
              (void)state->http.Cancel(http_op);
            }
            state->on_complete = {};
            state->loop.Complete(state->op);
          },
  };
}

}  // namespace pike::ai
