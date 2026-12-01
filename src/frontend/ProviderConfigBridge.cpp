#include "ProviderConfigBridge.hpp"

#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

namespace pike::frontend::detail {

pike::ai::DeclaredModelEntry ConvertDeclaredModel(
    const pike::config::DeclaredModelConfig& src) {
  pike::ai::DeclaredModelEntry out{};
  out.id = src.id;
  out.name = src.name;
  out.context_window = src.context_window;
  out.max_output_tokens = src.max_output_tokens;
  for (const std::string& raw_mod : src.input_modalities) {
    if (const auto parsed = pike::ai::ParseInputModality(raw_mod);
        parsed.has_value() &&
        std::find(out.input_modalities.begin(), out.input_modalities.end(),
                  *parsed) == out.input_modalities.end()) {
      out.input_modalities.push_back(*parsed);
    }
  }
  if (src.reasoning_levels.has_value()) {
    std::vector<pike::ai::ThinkingLevel> parsed_levels;
    for (const std::string& raw_lvl : *src.reasoning_levels) {
      if (const auto parsed = pike::ai::ParseThinkingLevel(raw_lvl);
          parsed.has_value() && *parsed != pike::ai::ThinkingLevel::kOff &&
          std::find(parsed_levels.begin(), parsed_levels.end(), *parsed) ==
              parsed_levels.end()) {
        parsed_levels.push_back(*parsed);
      }
    }
    std::sort(parsed_levels.begin(), parsed_levels.end(),
              [](pike::ai::ThinkingLevel a, pike::ai::ThinkingLevel b) {
                return static_cast<std::uint8_t>(a) <
                       static_cast<std::uint8_t>(b);
              });
    out.reasoning_levels = std::move(parsed_levels);
  }
  if (src.pricing.has_value()) {
    out.pricing = pike::ai::ModelPricing{
        .input_per_million = src.pricing->input_per_million,
        .output_per_million = src.pricing->output_per_million,
        .cache_read_per_million = src.pricing->cache_read_per_million,
        .cache_write_per_million = src.pricing->cache_write_per_million,
        .cache_write_1h_per_million = src.pricing->cache_write_1h_per_million,
    };
  }
  return out;
}

pike::Result<std::map<std::string, std::string>> LoadStoredApiKeys(
    std::string_view data_dir) {
  std::map<std::string, std::string> out;
  if (data_dir.empty()) {
    return out;
  }
  const pike::config::ProviderCredentialStore store{data_dir};
  PIKE_ASSIGN_OR_RETURN(const auto creds, store.LoadAll());
  for (const auto& [name, cred] : creds) {
    if (!cred.api_key.empty()) {
      out.emplace(name, cred.api_key);
    }
  }
  return out;
}

bool IsOfflineEnv() noexcept {
  const char* raw = std::getenv("PIKE_OFFLINE");
  if (raw == nullptr || *raw == '\0') {
    return false;
  }
  const std::string lower = pike::ToLowerAscii(pike::TrimAscii(raw));
  return lower == "1" || lower == "true" || lower == "yes" || lower == "on";
}

}  // namespace pike::frontend::detail
