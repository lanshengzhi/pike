#include "pike/ai/Catalog.hpp"

#include <glaze/glaze.hpp>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <utility>

namespace pike::ai {

// Wire shape of $XDG_CONFIG_HOME/pike/models.json. Unknown keys are ignored;
// nullable/missing fields map to std::optional.
//
// Named (not anonymous): glaze's reflection instantiates cross-TU templates
// over these types, which requires linkage.
namespace catalog_file {

struct FileModel {
  std::optional<std::string> id{};
  std::optional<std::string> base_url{};
  std::optional<std::string> api_key{};
  std::optional<std::string> api_key_env{};
  std::optional<bool> router{};
  std::optional<std::string> api{};
  std::optional<std::string> provider{};
  std::optional<std::int64_t> context_window{};
  std::optional<std::int64_t> max_output{};
  std::optional<std::string> reasoning{};
  std::optional<std::string> thinking{};
  std::optional<std::string> max_thinking{};
  std::optional<std::string> thinking_level{};
  std::optional<std::string> reasoning_format{};
  std::optional<std::string> thinking_format{};
  std::optional<bool> thinking_downgrade{};
  std::optional<bool> allow_thinking_downgrade{};
};

struct FileCatalog {
  std::optional<std::string> default_model{};
  std::optional<std::vector<FileModel>> models{};
};

}  // namespace catalog_file

namespace {

using namespace catalog_file;

// Resolves the XDG config home. Returns "" when neither XDG_CONFIG_HOME nor
// HOME is set; the catalog then comes from the environment alone. Legacy
// ~/.pi paths are deliberately not part of this resolution.
std::string ConfigHome() {
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME");
      xdg != nullptr && xdg[0] != '\0') {
    return xdg;
  }
  if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
    return std::string{home} + "/.config";
  }
  return {};
}

Result<std::string> ReadConfigFile(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) {
    // Missing catalog is the common case on fresh hosts: not an error.
    return std::string{};
  }
  std::string content;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
    content.append(buf, n);
  }
  const bool read_error = std::ferror(f) != 0;
  std::fclose(f);
  if (read_error) {
    return Fail(ErrorCode::kIoError, "Failed to read model catalog: " + path);
  }
  return content;
}

Result<std::int64_t> ParseByteCount(const std::string& model_id,
                                     std::string_view field,
                                     const std::optional<std::int64_t>& value) {
  const std::int64_t parsed = value.value_or(0);
  if (parsed < 0) {
    return Fail(ErrorCode::kInvalidArgument,
                "models.json entry '" + model_id + "' has a negative \"" +
                    std::string{field} + "\"");
  }
  return parsed;
}

Result<ModelEndpoint> FileEntryToEndpoint(const FileModel& entry,
                                          std::size_t position) {
  if (!entry.id.has_value() || entry.id->empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "models.json entry #" + std::to_string(position) +
                    " is missing \"id\"");
  }
  if (!entry.base_url.has_value() || entry.base_url->empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "models.json entry '" + *entry.id + "' is missing \"base_url\"");
  }

  ModelEndpoint endpoint{
      .id = *entry.id,
      .base_url = *entry.base_url,
      .router = entry.router.value_or(false),
  };

  std::optional<ModelApi> explicit_api;
  if (entry.api.has_value()) {
    explicit_api = ParseModelApi(*entry.api);
    if (!explicit_api.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "models.json entry '" + endpoint.id +
                      "' has unknown api '" + *entry.api + "'");
    }
  }
  if (entry.provider.has_value()) {
    const auto provider_api = ParseModelApi(*entry.provider);
    if (!provider_api.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "models.json entry '" + endpoint.id +
                      "' has unknown provider '" + *entry.provider + "'");
    }
    if (explicit_api.has_value() && *explicit_api != *provider_api) {
      return Fail(ErrorCode::kInvalidArgument,
                  "models.json entry '" + endpoint.id +
                      "' sets conflicting \"api\" and \"provider\" values");
    }
    explicit_api = *provider_api;
  }
  if (explicit_api.has_value()) {
    endpoint.api = *explicit_api;
  }

  PIKE_ASSIGN_OR_RETURN(endpoint.context_window,
                        ParseByteCount(endpoint.id, "context_window",
                                       entry.context_window));
  PIKE_ASSIGN_OR_RETURN(endpoint.max_output,
                        ParseByteCount(endpoint.id, "max_output",
                                       entry.max_output));

  const std::optional<std::string>& level_name =
      entry.reasoning.has_value()
          ? entry.reasoning
          : (entry.thinking.has_value()
                 ? entry.thinking
                 : (entry.max_thinking.has_value() ? entry.max_thinking
                                                   : entry.thinking_level));
  if (level_name.has_value()) {
    const auto level = ParseThinkingLevel(*level_name);
    if (!level.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "models.json entry '" + endpoint.id +
                      "' has unknown reasoning level '" + *level_name + "'");
    }
    endpoint.thinking.max_level = *level;
    if (*level != ThinkingLevel::kOff) {
      endpoint.thinking.wire_format =
          endpoint.api == ModelApi::kAnthropic
              ? ThinkingWireFormat::kAnthropicBudget
              : ThinkingWireFormat::kOpenAiEffort;
    }
  }

  const std::optional<std::string>& format_name =
      entry.thinking_format.has_value() ? entry.thinking_format
                                        : entry.reasoning_format;
  if (format_name.has_value()) {
    const auto format = ParseThinkingWireFormat(*format_name);
    if (!format.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "models.json entry '" + endpoint.id +
                      "' has unknown thinking_format '" + *format_name + "'");
    }
    endpoint.thinking.wire_format = *format;
  }

  if (entry.thinking_downgrade.has_value()) {
    endpoint.thinking.allow_downgrade = *entry.thinking_downgrade;
  } else if (entry.allow_thinking_downgrade.has_value()) {
    endpoint.thinking.allow_downgrade = *entry.allow_thinking_downgrade;
  }

  if (entry.api_key.has_value()) {
    endpoint.api_key = *entry.api_key;
  } else if (entry.api_key_env.has_value()) {
    endpoint.api_key_env = *entry.api_key_env;
    if (const char* value = std::getenv(endpoint.api_key_env.c_str());
        value != nullptr) {
      endpoint.api_key = value;
    }
  }
  return endpoint;
}

Result<ThinkingCapability> ThinkingFromEnv(ModelApi api) {
  ThinkingCapability capability;
  const char* level_name = std::getenv("PIKE_THINKING_MAX");
  if (level_name == nullptr || level_name[0] == '\0') {
    level_name = std::getenv("PIKE_REASONING_MAX");
  }
  if (level_name != nullptr && level_name[0] != '\0') {
    const auto level = ParseThinkingLevel(level_name);
    if (!level.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  std::string{"Unknown PIKE_THINKING_MAX value: '"} +
                      level_name + "'");
    }
    capability.max_level = *level;
    if (*level != ThinkingLevel::kOff) {
      capability.wire_format = api == ModelApi::kAnthropic
                                   ? ThinkingWireFormat::kAnthropicBudget
                                   : ThinkingWireFormat::kOpenAiEffort;
    }
  }
  if (const char* downgrade = std::getenv("PIKE_THINKING_DOWNGRADE");
      downgrade != nullptr && downgrade[0] != '\0') {
    const std::string_view value{downgrade};
    if (value == "0" || value == "false" || value == "off") {
      capability.allow_downgrade = false;
    } else if (value == "1" || value == "true" || value == "on") {
      capability.allow_downgrade = true;
    } else {
      return Fail(ErrorCode::kInvalidArgument,
                  std::string{"Unknown PIKE_THINKING_DOWNGRADE value: '"} +
                      downgrade + "'");
    }
  }
  return capability;
}

void UpsertModel(Catalog& catalog, ModelEndpoint endpoint) {
  for (auto& existing : catalog.models) {
    if (existing.id == endpoint.id) {
      existing = std::move(endpoint);
      return;
    }
  }
  catalog.models.push_back(std::move(endpoint));
}

Result<void> ApplyEnvDiscovery(Catalog& catalog) {
  const char* model_env = std::getenv("PIKE_MODEL");
  const std::string model_name =
      model_env != nullptr && model_env[0] != '\0' ? model_env : "";

  const char* api_key_env = std::getenv("PIKE_API_KEY");
  const bool has_api_key = api_key_env != nullptr && api_key_env[0] != '\0';

  PIKE_ASSIGN_OR_RETURN(ThinkingCapability thinking,
                        ThinkingFromEnv(ModelApi::kOpenAiCompat));

  if (const char* base_url = std::getenv("PIKE_BASE_URL");
      base_url != nullptr && base_url[0] != '\0') {
    ModelEndpoint direct{
        .id = model_name.empty() ? "default" : model_name,
        .base_url = base_url,
        .router = false,
        .thinking = thinking,
    };
    if (has_api_key) {
      direct.api_key = api_key_env;
      direct.api_key_env = "PIKE_API_KEY";
    }
    UpsertModel(catalog, std::move(direct));
  }

  if (const char* router_url = std::getenv("PIKE_ROUTER_URL");
      router_url != nullptr && router_url[0] != '\0') {
    ModelEndpoint router{
        .id = model_name.empty() ? "router" : model_name,
        .base_url = router_url,
        .router = true,
        .thinking = thinking,
    };
    if (has_api_key) {
      router.api_key = api_key_env;
      router.api_key_env = "PIKE_API_KEY";
    }
    UpsertModel(catalog, std::move(router));
  }
  return Ok();
}

// Registers one native Anthropic endpoint when ANTHROPIC_API_KEY and an
// explicit ANTHROPIC_MODEL are both present. PIKE_MODEL is deliberately not
// used here: in a mixed OpenAI+Anthropic process it usually names the OpenAI
// route, and silently reinterpreting it as Anthropic would invent a route.
// The explicit PIKE_PROVIDER=anthropic path in AppWiring keeps its historical
// PIKE_MODEL / PIKE_API_KEY fallbacks.
Result<void> ApplyAnthropicEnvDiscovery(Catalog& catalog) {
  const char* api_key = std::getenv("ANTHROPIC_API_KEY");
  if (api_key == nullptr || api_key[0] == '\0') {
    return Ok();
  }
  const char* model_env = std::getenv("ANTHROPIC_MODEL");
  if (model_env == nullptr || model_env[0] == '\0') {
    return Ok();
  }

  std::string base_url{"https://api.anthropic.com"};
  if (const char* configured = std::getenv("ANTHROPIC_BASE_URL");
      configured != nullptr && configured[0] != '\0') {
    base_url = configured;
  }

  PIKE_ASSIGN_OR_RETURN(ThinkingCapability thinking,
                        ThinkingFromEnv(ModelApi::kAnthropic));
  ModelEndpoint endpoint{
      .id = model_env,
      .base_url = std::move(base_url),
      .api_key = api_key,
      .api_key_env = "ANTHROPIC_API_KEY",
      .api = ModelApi::kAnthropic,
      .thinking = thinking,
  };
  for (const ModelEndpoint& existing : catalog.models) {
    if (existing.id != endpoint.id) {
      continue;
    }
    if (existing.api == ModelApi::kAnthropic &&
        existing.base_url == endpoint.base_url) {
      return Ok();  // Same endpoint already came from models.json.
    }
    return Fail(ErrorCode::kInvalidArgument,
                "model id '" + endpoint.id +
                    "' is configured by both an OpenAI-compatible entry and "
                    "ANTHROPIC_MODEL; give the endpoints distinct ids");
  }
  catalog.models.push_back(std::move(endpoint));
  return Ok();
}
}  // namespace

Result<Catalog> LoadCatalog() {
  Catalog catalog;

  const std::string config_home = ConfigHome();
  if (!config_home.empty()) {
    PIKE_ASSIGN_OR_RETURN(std::string text,
                          ReadConfigFile(config_home + "/pike/models.json"));
    if (!text.empty()) {
      constexpr auto kWireOpts = glz::opts{.error_on_unknown_keys = false};
      FileCatalog file_catalog;
      if (const auto err_ctx = glz::read<kWireOpts>(file_catalog, text); err_ctx) {
        return Fail(ErrorCode::kParseError,
                    "Malformed model catalog " + config_home +
                        "/pike/models.json: " + glz::format_error(err_ctx, text));
      }
      if (file_catalog.default_model.has_value()) {
        catalog.default_model = *file_catalog.default_model;
      }
      if (file_catalog.models.has_value()) {
        for (std::size_t i = 0; i < file_catalog.models->size(); ++i) {
          PIKE_ASSIGN_OR_RETURN(
              ModelEndpoint endpoint,
              FileEntryToEndpoint((*file_catalog.models)[i], i));
          catalog.models.push_back(std::move(endpoint));
        }
      }
    }
  }

  PIKE_TRY(ApplyEnvDiscovery(catalog));
  PIKE_TRY(ApplyAnthropicEnvDiscovery(catalog));

  // Default model precedence: explicit env selection, then the file's
  // declared default, then the first configured endpoint.
  if (const char* model_env = std::getenv("PIKE_MODEL");
      model_env != nullptr && model_env[0] != '\0') {
    catalog.default_model = model_env;
  } else if (catalog.default_model.empty() && !catalog.models.empty()) {
    catalog.default_model = catalog.models.front().id;
  }

  return catalog;
}

const ModelEndpoint* ResolveEndpoint(const Catalog& catalog,
                                     std::string_view model) noexcept {
  if (!model.empty()) {
    for (const auto& endpoint : catalog.models) {
      if (endpoint.id == model) {
        return &endpoint;
      }
    }
    return nullptr;
  }
  if (!catalog.default_model.empty()) {
    for (const auto& endpoint : catalog.models) {
      if (endpoint.id == catalog.default_model) {
        return &endpoint;
      }
    }
  }
  if (!catalog.models.empty()) {
    return &catalog.models.front();
  }
  return nullptr;
}

}  // namespace pike::ai
