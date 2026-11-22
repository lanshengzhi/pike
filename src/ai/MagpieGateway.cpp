#include "pike/ai/MagpieGateway.hpp"

#include "pike/ai/OpenAiStreamDecoder.hpp"
#include "pike/ai/SseParser.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::ai {

// Wire shapes for local Model Gateway discovery and OpenAI-compatible Chat
// Completions (ADR-0011). Named (not anonymous): glaze reflection requires
// external linkage under Clang.
namespace magpie_gateway_wire {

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

struct WireImageUrl {
  std::string url{};
};

struct WireContentPart {
  std::string type{};
  std::optional<std::string> text{};
  std::optional<WireImageUrl> image_url{};
};

struct WireToolCallFunction {
  std::string name{};
  std::string arguments{};
};

struct WireToolCall {
  std::string id{};
  std::string type{"function"};
  WireToolCallFunction function{};
};

struct WireMessage {
  std::string role{};
  // JSON string (text-only) or JSON array of WireContentPart (multimodal).
  std::optional<glz::raw_json> content{};
  std::optional<std::string> text_signature{};
  std::optional<std::string> reasoning_content{};
  std::optional<std::string> reasoning_signature{};
  std::optional<glz::raw_json> reasoning_details{};
  std::optional<std::vector<WireToolCall>> tool_calls{};
  std::optional<std::string> tool_call_id{};
};

struct WireToolFunction {
  std::string name{};
  std::string description{};
  glz::raw_json parameters{};
};

struct WireTool {
  std::string type{"function"};
  WireToolFunction function{};
};

struct WireStreamOptions {
  bool include_usage{true};
};

struct WireRequestBody {
  std::string model{};
  std::vector<WireMessage> messages{};
  bool stream{true};
  WireStreamOptions stream_options{};
  std::optional<double> temperature{};
  std::optional<std::int32_t> max_tokens{};
  std::optional<std::string> reasoning_effort{};
  std::optional<std::string> prompt_cache_key{};
  std::optional<std::string> prompt_cache_retention{};
  std::optional<std::vector<WireTool>> tools{};
};

}  // namespace magpie_gateway_wire

namespace {

using namespace magpie_gateway_wire;

constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};

std::string_view ReasoningEffortName(ThinkingLevel level) noexcept {
  if (level == ThinkingLevel::kOff) {
    return {};
  }
  return ThinkingLevelName(level);
}

std::string_view RoleName(MessageRole role) noexcept {
  switch (role) {
    case MessageRole::kSystem:
      return "system";
    case MessageRole::kUser:
      return "user";
    case MessageRole::kAssistant:
      return "assistant";
    case MessageRole::kTool:
      return "tool";
  }
  return "user";
}

std::string StripTrailingSlashes(std::string value) {
  while (!value.empty() && value.back() == '/') {
    value.pop_back();
  }
  return value;
}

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

// ---- Discovery helpers ----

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

Result<ResolvedGatewayEndpoint> ResolveGatewayEndpoint(
    const GatewayDiscoveryOptions& options) {
  PIKE_ASSIGN_OR_RETURN(const std::optional<CacheRetention> env_retention,
                        ResolveCacheRetentionFromEnv());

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
    configured_url = StripTrailingSlashes(gateway_url);
    magpie_default_mode = false;
  } else if (magpie_url != nullptr && *magpie_url != '\0') {
    configured_url = StripTrailingSlashes(magpie_url);
    magpie_default_mode = true;
  } else if (!options.base_url.empty()) {
    configured_url = StripTrailingSlashes(options.base_url);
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
        const std::string text{std::istreambuf_iterator<char>{file}, {}};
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

Result<std::string> GetFromGateway(pike::HttpClient& http, std::string url,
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

  auto response = http.Send(std::move(request));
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

std::optional<ModelPricing> ParseCatalogPricing(const CatalogModelWire& model) {
  auto parse_pricing_wire =
      [](const CatalogPricingWire& wire) -> std::optional<ModelPricing> {
    const bool has_numeric =
        wire.input.has_value() || wire.output.has_value() ||
        wire.cache_read.has_value() || wire.cacheRead.has_value() ||
        wire.cache_write.has_value() || wire.cacheWrite.has_value() ||
        wire.cache_write_1h.has_value() || wire.cacheWrite1h.has_value();
    if (has_numeric) {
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
        pricing.cache_write_1h_per_million = *wire.cache_write_1h;
      } else if (wire.cacheWrite1h.has_value()) {
        pricing.cache_write_1h_per_million = *wire.cacheWrite1h;
      }
      return pricing;
    }

    const bool has_per_token = wire.prompt.has_value() ||
                               wire.completion.has_value() ||
                               wire.input_cache_read.has_value() ||
                               wire.input_cache_write.has_value() ||
                               wire.input_cache_write_1h.has_value();
    if (has_per_token) {
      ModelPricing pricing{};
      if (wire.prompt.has_value()) {
        if (const auto v = ParseNonNegativeDouble(*wire.prompt)) {
          pricing.input_per_million = *v * 1'000'000.0;
        }
      }
      if (wire.completion.has_value()) {
        if (const auto v = ParseNonNegativeDouble(*wire.completion)) {
          pricing.output_per_million = *v * 1'000'000.0;
        }
      }
      if (wire.input_cache_read.has_value()) {
        if (const auto v = ParseNonNegativeDouble(*wire.input_cache_read)) {
          pricing.cache_read_per_million = *v * 1'000'000.0;
        }
      }
      if (wire.input_cache_write.has_value()) {
        if (const auto v = ParseNonNegativeDouble(*wire.input_cache_write)) {
          pricing.cache_write_per_million = *v * 1'000'000.0;
        }
      }
      if (wire.input_cache_write_1h.has_value()) {
        if (const auto v = ParseNonNegativeDouble(*wire.input_cache_write_1h)) {
          pricing.cache_write_1h_per_million = *v * 1'000'000.0;
        }
      }
      return pricing;
    }
    return std::nullopt;
  };

  if (model.cost.has_value()) {
    if (auto parsed = parse_pricing_wire(*model.cost); parsed.has_value()) {
      return parsed;
    }
  }
  if (model.pricing.has_value()) {
    if (auto parsed = parse_pricing_wire(*model.pricing); parsed.has_value()) {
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

  if (wire.kind.has_value()) {
    if (const auto parsed = ParseModelKind(*wire.kind); parsed.has_value()) {
      info.kind = *parsed;
    }
  } else if (wire.type.has_value()) {
    if (const auto parsed = ParseModelKind(*wire.type); parsed.has_value()) {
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

  // Parse input modalities with text-only fallback when omitted.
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
  info.input_modalities = std::move(modalities);

  // Parse supported reasoning levels losslessly (preserving xhigh/max).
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
  if (!info.reasoning_levels.empty()) {
    info.thinking.max_level = info.reasoning_levels.back();
  } else if (wire.reasoning.value_or(false) ||
             (wire.capabilities.has_value() &&
              wire.capabilities->supports_reasoning.value_or(false))) {
    info.thinking.max_level = ThinkingLevel::kHigh;
  }

  info.pricing = ParseCatalogPricing(wire);
  info.prompt_cache = ParsePromptCacheMetadata(wire);
  return info;
}

// ---- Chat Completions wire helpers ----

Result<glz::raw_json> EncodeJsonString(const std::string& value) {
  const auto encoded = glz::write_json(value);
  if (!encoded.has_value()) {
    return Fail(ErrorCode::kInternal,
                "Failed to encode message content string: " +
                    glz::format_error(encoded.error(), ""));
  }
  return glz::raw_json{*encoded};
}

Result<glz::raw_json> EncodeContentParts(
    const std::vector<WireContentPart>& parts) {
  const auto encoded = glz::write_json(parts);
  if (!encoded.has_value()) {
    return Fail(ErrorCode::kInternal,
                "Failed to encode multimodal content array: " +
                    glz::format_error(encoded.error(), ""));
  }
  return glz::raw_json{*encoded};
}

bool IsJsonArray(std::string_view text) {
  std::size_t pos = 0;
  while (pos < text.size() &&
         std::isspace(static_cast<unsigned char>(text[pos])) != 0) {
    ++pos;
  }
  if (pos >= text.size() || text[pos] != '[') {
    return false;
  }
  glz::generic parsed{};
  return !static_cast<bool>(glz::read_json(parsed, text)) && parsed.is_array();
}

// Clamps prompt_cache_key to at most 64 UTF-8 code points (OpenAI limit,
// matching pi's clampOpenAIPromptCacheKey).
std::string ClampPromptCacheKey(std::string_view key) {
  constexpr std::size_t kMaxCodePoints = 64;
  std::size_t code_points = 0;
  std::size_t byte_index = 0;
  while (byte_index < key.size() && code_points < kMaxCodePoints) {
    const unsigned char lead = static_cast<unsigned char>(key[byte_index]);
    std::size_t width = 1;
    if ((lead & 0x80U) == 0) {
      width = 1;
    } else if ((lead & 0xE0U) == 0xC0U) {
      width = 2;
    } else if ((lead & 0xF0U) == 0xE0U) {
      width = 3;
    } else if ((lead & 0xF8U) == 0xF0U) {
      width = 4;
    }
    if (byte_index + width > key.size()) {
      break;
    }
    byte_index += width;
    ++code_points;
  }
  return std::string{key.substr(0, byte_index)};
}

Result<std::optional<glz::raw_json>> EncodeUserOrToolContent(
    const ModelMessage& message) {
  if (message.content_blocks.empty()) {
    PIKE_ASSIGN_OR_RETURN(glz::raw_json encoded,
                          EncodeJsonString(message.content));
    return std::optional<glz::raw_json>{std::move(encoded)};
  }

  bool has_image = false;
  bool has_text_block = false;
  for (const ContentBlock& block : message.content_blocks) {
    if (std::holds_alternative<ImageBlock>(block)) {
      has_image = true;
    } else if (std::holds_alternative<TextBlock>(block)) {
      has_text_block = true;
    }
  }

  if (!has_image) {
    std::string combined;
    if (!message.content.empty() && !has_text_block) {
      combined = message.content;
    }
    for (const ContentBlock& block : message.content_blocks) {
      if (const auto* text = std::get_if<TextBlock>(&block)) {
        combined += text->text;
      }
    }
    PIKE_ASSIGN_OR_RETURN(glz::raw_json encoded, EncodeJsonString(combined));
    return std::optional<glz::raw_json>{std::move(encoded)};
  }

  std::vector<WireContentPart> parts;
  parts.reserve(message.content_blocks.size() +
                (!message.content.empty() && !has_text_block ? 1 : 0));
  if (!message.content.empty() && !has_text_block) {
    parts.push_back(WireContentPart{.type = "text", .text = message.content});
  }
  for (const ContentBlock& block : message.content_blocks) {
    std::optional<Error> block_error{};
    std::visit(
        [&parts, &block_error](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, TextBlock>) {
            if (!item.text.empty()) {
              parts.push_back(
                  WireContentPart{.type = "text", .text = item.text});
            }
          } else if constexpr (std::is_same_v<T, ImageBlock>) {
            if (item.mime_type.empty() || item.data.empty()) {
              block_error = MakeError(
                  ErrorCode::kInvalidArgument,
                  "ImageBlock requires non-empty mime_type and base64 data");
              return;
            }
            parts.push_back(WireContentPart{
                .type = "image_url",
                .image_url =
                    WireImageUrl{
                        .url =
                            "data:" + item.mime_type + ";base64," + item.data,
                    },
            });
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled content block");
          }
        },
        block);
    if (block_error.has_value()) {
      return std::unexpected(std::move(*block_error));
    }
  }
  PIKE_ASSIGN_OR_RETURN(glz::raw_json encoded, EncodeContentParts(parts));
  return std::optional<glz::raw_json>{std::move(encoded)};
}

Result<std::string> BuildRequestBody(
    const InferenceRequest& request, std::string_view session_affinity,
    std::optional<CacheRetention> cache_retention) {
  WireRequestBody body{.model = request.model};
  if (!request.system.empty()) {
    PIKE_ASSIGN_OR_RETURN(glz::raw_json sys_content,
                          EncodeJsonString(request.system));
    body.messages.push_back(
        WireMessage{.role = "system", .content = std::move(sys_content)});
  }
  body.messages.reserve(body.messages.size() + request.messages.size());
  for (const ModelMessage& message : request.messages) {
    WireMessage wire{.role = std::string{RoleName(message.role)}};
    if (message.role == MessageRole::kAssistant) {
      std::string assistant_text = message.content;
      std::string block_text;
      for (const AssistantBlock& block : message.blocks) {
        std::visit(
            [&wire, &block_text](const auto& item) {
              using T = std::decay_t<decltype(item)>;
              if constexpr (std::is_same_v<T, ThinkingBlock>) {
                if (!item.thinking.empty()) {
                  if (!wire.reasoning_content.has_value()) {
                    wire.reasoning_content.emplace();
                  }
                  *wire.reasoning_content += item.thinking;
                }
                if (!item.signature.empty()) {
                  if (IsJsonArray(item.signature)) {
                    wire.reasoning_details = glz::raw_json{item.signature};
                  } else {
                    if (!wire.reasoning_signature.has_value()) {
                      wire.reasoning_signature.emplace();
                    }
                    *wire.reasoning_signature += item.signature;
                  }
                }
              } else if constexpr (std::is_same_v<T, TextBlock>) {
                block_text += item.text;
                if (!item.signature.empty()) {
                  if (!wire.text_signature.has_value()) {
                    wire.text_signature.emplace();
                  }
                  *wire.text_signature += item.signature;
                }
              } else if constexpr (std::is_same_v<T, ToolUseBlock>) {
                // Tool calls are serialized via message.tool_calls below.
              } else {
                static_assert(kAlwaysFalse<T>, "unhandled assistant block");
              }
            },
            block);
      }
      if (assistant_text.empty() && !block_text.empty()) {
        assistant_text = std::move(block_text);
      }
      if (!assistant_text.empty() || message.tool_calls.empty()) {
        PIKE_ASSIGN_OR_RETURN(glz::raw_json encoded,
                              EncodeJsonString(assistant_text));
        wire.content = std::move(encoded);
      }
    } else if (message.role == MessageRole::kUser ||
               message.role == MessageRole::kTool) {
      PIKE_ASSIGN_OR_RETURN(wire.content, EncodeUserOrToolContent(message));
    } else {
      PIKE_ASSIGN_OR_RETURN(glz::raw_json encoded,
                            EncodeJsonString(message.content));
      wire.content = std::move(encoded);
    }

    if (!message.tool_calls.empty()) {
      std::vector<WireToolCall> calls;
      calls.reserve(message.tool_calls.size());
      for (const ToolCallRef& call : message.tool_calls) {
        calls.push_back(WireToolCall{
            .id = call.id,
            .function = WireToolCallFunction{.name = call.name,
                                             .arguments = call.arguments},
        });
      }
      wire.tool_calls = std::move(calls);
    }
    if (!message.tool_call_id.empty()) {
      wire.tool_call_id = message.tool_call_id;
    } else if (!message.tool_use_id.empty()) {
      wire.tool_call_id = message.tool_use_id;
    }
    body.messages.push_back(std::move(wire));
  }
  body.temperature = request.sampling.temperature;
  body.max_tokens = request.sampling.max_tokens;
  const std::string_view effort = ReasoningEffortName(request.thinking);
  if (!effort.empty()) {
    body.reasoning_effort = std::string{effort};
  }

  if (cache_retention.has_value()) {
    if (*cache_retention == CacheRetention::kLong) {
      body.prompt_cache_retention = "24h";
      if (!session_affinity.empty()) {
        body.prompt_cache_key = ClampPromptCacheKey(session_affinity);
      }
    } else if (*cache_retention == CacheRetention::kShort) {
      if (!session_affinity.empty()) {
        body.prompt_cache_key = ClampPromptCacheKey(session_affinity);
      }
    }
    // CacheRetention::kNone intentionally omits prompt_cache_retention and
    // prompt_cache_key.
  }

  if (!request.tools.empty()) {
    body.tools.emplace();
    body.tools->reserve(request.tools.size());
    for (const ToolSchema& schema : request.tools) {
      glz::generic parameters;
      if (const auto ec = glz::read_json(parameters, schema.parameters_json);
          ec) {
        return Fail(ErrorCode::kInternal,
                    "Tool '" + schema.name +
                        "' parameters_json is not valid JSON: " +
                        glz::format_error(ec, schema.parameters_json));
      }
      body.tools->push_back(WireTool{
          .function =
              WireToolFunction{
                  .name = schema.name,
                  .description = schema.description,
                  .parameters = glz::raw_json{schema.parameters_json},
              },
      });
    }
  }

  const auto text = glz::write_json(body);
  if (!text.has_value()) {
    return Fail(ErrorCode::kInternal,
                "Failed to encode OpenAI chat completions request: " +
                    glz::format_error(text.error(), ""));
  }
  return *text;
}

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
  return FirstChatOrAnyModel(models);
}

struct MagpieGateway::Impl {
  Impl(EventLoop& loop_ref, pike::HttpClient& http_ref, Config cfg)
      : loop(loop_ref), http(http_ref), config(std::move(cfg)) {}

  ~Impl() {
    *alive = false;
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

  EventLoop& loop;
  pike::HttpClient& http;
  Config config;
  std::string active_model{};
  std::vector<OpId> active_ops{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
};

Result<MagpieCatalog> MagpieGateway::DiscoverCatalog(
    pike::HttpClient& http, GatewayDiscoveryOptions options) {
  PIKE_ASSIGN_OR_RETURN(ResolvedGatewayEndpoint endpoint,
                        ResolveGatewayEndpoint(options));

  if (endpoint.verify_magpie_hello) {
    PIKE_ASSIGN_OR_RETURN(
        std::string hello_text,
        GetFromGateway(http, endpoint.root_base_url + "/api/hello",
                       endpoint.api_key));
    HelloWire hello;
    if (glz::read<kReadOpts>(hello, hello_text) || hello.name != "magpie") {
      return Fail(ErrorCode::kParseError,
                  "Gateway at " + endpoint.root_base_url + " is not magpie");
    }
  }

  PIKE_ASSIGN_OR_RETURN(std::string models_text,
                        GetFromGateway(http, endpoint.api_base_url + "/models",
                                       endpoint.api_key));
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
  } else if (const ModelInfo* first = FirstChatOrAnyModel(catalog.models);
             first != nullptr) {
    catalog.default_model = first->id;
  }
  return catalog;
}

Result<MagpieCatalog> MagpieGateway::DiscoverCatalog(
    EventLoop& loop, GatewayDiscoveryOptions options) {
  PIKE_ASSIGN_OR_RETURN(pike::HttpClient http, pike::HttpClient::Create(loop));
  return DiscoverCatalog(http, std::move(options));
}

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

  std::vector<ModelInfo> validated;
  validated.reserve(config.models.size());
  for (const ModelInfo& model : config.models) {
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
  config.models = std::move(validated);

  MagpieGateway gateway;
  gateway.impl_ = std::make_unique<Impl>(loop, http, std::move(config));
  if (gateway.impl_->ManagedCatalog()) {
    if (!gateway.impl_->config.default_model.empty()) {
      gateway.impl_->active_model = gateway.impl_->config.default_model;
    } else if (const ModelInfo* first =
                   FirstChatOrAnyModel(gateway.impl_->config.models);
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
    PIKE_ASSIGN_OR_RETURN(retention, ResolveCacheRetentionFromEnv());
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
      BuildRequestBody(effective, impl.config.session_affinity, retention));

  std::string url = StripTrailingSlashes(impl.config.base_url);
  url += "/chat/completions";

  pike::HttpRequest http_req{
      .method = "POST",
      .url = std::move(url),
      .body = std::move(body_text),
      .total_timeout = impl.config.total_timeout,
      .idle_timeout = impl.config.idle_timeout,
  };
  http_req.headers.push_back(
      pike::HttpHeader{.name = "User-Agent", .value = "pike/0.1"});
  http_req.headers.push_back(
      pike::HttpHeader{.name = "Content-Type", .value = "application/json"});
  http_req.headers.push_back(
      pike::HttpHeader{.name = "Accept", .value = "text/event-stream"});
  if (!impl.config.api_key.empty()) {
    http_req.headers.push_back(pike::HttpHeader{
        .name = "Authorization",
        .value = "Bearer " + impl.config.api_key,
    });
  }
  if (!impl.config.session_affinity.empty()) {
    const std::string_view header_name =
        impl.config.session_affinity_header.empty()
            ? kDefaultSessionAffinityHeader
            : std::string_view{impl.config.session_affinity_header};
    http_req.headers.push_back(pike::HttpHeader{
        .name = std::string{header_name},
        .value = impl.config.session_affinity,
    });
  }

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

namespace {

std::string InjectModelField(std::string_view model,
                             std::string_view request_json) {
  if (model.empty()) {
    return std::string{request_json};
  }
  glz::generic doc{};
  if (request_json.empty()) {
    doc = glz::generic::object_t{};
  } else if (glz::read<glz::opts{.error_on_unknown_keys = false}>(
                 doc, request_json) ||
             !doc.is_object()) {
    return std::string{request_json};
  }
  doc.get_object()["model"] = std::string{model};
  auto dumped = doc.dump();
  return dumped.has_value() ? std::move(*dumped) : std::string{request_json};
}

ProviderAdapter::ModelCallOp StartModelJsonPost(
    const MagpieGateway::Config& config, pike::HttpClient& http,
    const std::shared_ptr<bool>& alive, std::string_view endpoint_path,
    std::string_view model, std::string_view request_json,
    std::size_t max_response_bytes, std::chrono::milliseconds timeout,
    ProviderAdapter::JsonCompletionCallback on_complete) {
  pike::HttpRequest http_req{
      .method = "POST",
      .url = StripTrailingSlashes(config.base_url) + std::string{endpoint_path},
      .body = InjectModelField(model, request_json),
      .connect_timeout = timeout,
      .total_timeout = timeout,
  };
  http_req.headers.push_back(
      pike::HttpHeader{.name = "User-Agent", .value = "pike/0.1"});
  http_req.headers.push_back(
      pike::HttpHeader{.name = "Content-Type", .value = "application/json"});
  if (!config.api_key.empty()) {
    http_req.headers.push_back(pike::HttpHeader{
        .name = "Authorization",
        .value = "Bearer " + config.api_key,
    });
  }
  if (!config.session_affinity.empty()) {
    const std::string_view header_name =
        config.session_affinity_header.empty()
            ? kDefaultSessionAffinityHeader
            : std::string_view{config.session_affinity_header};
    http_req.headers.push_back(pike::HttpHeader{
        .name = std::string{header_name},
        .value = config.session_affinity,
    });
  }
  auto cb_holder = std::make_shared<ProviderAdapter::JsonCompletionCallback>(
      std::move(on_complete));
  auto started = http.StartBuffered(
      std::move(http_req), max_response_bytes,
      [cb_holder](Result<pike::HttpResponse> resp) {
        auto cb = std::move(*cb_holder);
        if (!cb) return;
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
    if (cb) cb(std::unexpected(std::move(started.error())));
    return {};
  }
  const pike::OpId op = *started;
  pike::HttpClient* raw_http = &http;
  return ProviderAdapter::ModelCallOp{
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

ProviderAdapter::ModelCallOp MagpieGateway::StartClassify(
    std::string_view model, std::string_view request_json,
    std::chrono::milliseconds timeout, JsonCompletionCallback on_complete) {
  return StartModelJsonPost(impl_->config, impl_->http, impl_->alive,
                            "/classify", model, request_json, 8u << 20, timeout,
                            std::move(on_complete));
}

ProviderAdapter::ModelCallOp MagpieGateway::StartGenerateImages(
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
