#pragma once

#include "pike/ai/ModelCatalog.hpp"
#include "pike/config/Settings.hpp"
#include "pike/support/Result.hpp"

#include <map>
#include <string>
#include <string_view>

namespace pike::frontend::detail {

// Converts one `config.json` `providers.<name>.models[]` wire entry into a
// `ModelCatalog` declared-tier entry. Preserves `std::optional` engagement on
// `reasoning_levels` so explicit `"reasoning_levels": []` overrides
// discovered/cached/heuristic reasoning to disabled while absent falls through.
[[nodiscard]] pike::ai::DeclaredModelEntry ConvertDeclaredModel(
    const pike::config::DeclaredModelConfig& src);

// Loads non-empty stored API keys keyed by provider name from the mode-0600
// `ProviderCredentialStore` under `data_dir`.
[[nodiscard]] pike::Result<std::map<std::string, std::string>>
LoadStoredApiKeys(std::string_view data_dir);

// Returns true when `PIKE_OFFLINE` is set to a truthy flag (`1`, `true`, `yes`,
// `on`, ASCII case-insensitive, trimmed).
[[nodiscard]] bool IsOfflineEnv() noexcept;

}  // namespace pike::frontend::detail
