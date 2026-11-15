#include "pike/ai/Catalog.hpp"

#include <glaze/glaze.hpp>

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

void UpsertModel(Catalog& catalog, ModelEndpoint endpoint) {
  for (auto& existing : catalog.models) {
    if (existing.id == endpoint.id) {
      existing = std::move(endpoint);
      return;
    }
  }
  catalog.models.push_back(std::move(endpoint));
}

void ApplyEnvDiscovery(Catalog& catalog) {
  const char* model_env = std::getenv("PIKE_MODEL");
  const std::string model_name =
      model_env != nullptr && model_env[0] != '\0' ? model_env : "";

  const char* api_key_env = std::getenv("PIKE_API_KEY");
  const bool has_api_key = api_key_env != nullptr && api_key_env[0] != '\0';

  if (const char* base_url = std::getenv("PIKE_BASE_URL");
      base_url != nullptr && base_url[0] != '\0') {
    ModelEndpoint direct{
        .id = model_name.empty() ? "default" : model_name,
        .base_url = base_url,
        .router = false,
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
    };
    if (has_api_key) {
      router.api_key = api_key_env;
      router.api_key_env = "PIKE_API_KEY";
    }
    UpsertModel(catalog, std::move(router));
  }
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

  ApplyEnvDiscovery(catalog);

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
