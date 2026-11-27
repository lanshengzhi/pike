#pragma once

#include "pike/ai/ModelInfo.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

// Wire protocol family spoken by a configured provider route in `pike_ai`.
enum class ProviderProtocol : std::uint8_t {
  kAnthropicMessages = 0,
  kOpenAiResponses,
  kGeminiGenerateContent,
  kOpenAiChatCompletions,
};

[[nodiscard]] std::string_view ProviderProtocolName(
    ProviderProtocol protocol) noexcept;
[[nodiscard]] std::optional<ProviderProtocol> ParseProviderProtocol(
    std::string_view value) noexcept;
[[nodiscard]] bool IsBuiltinProvider(std::string_view name) noexcept;

struct ProviderRouteConfig {
  ProviderProtocol protocol{ProviderProtocol::kOpenAiChatCompletions};
  std::string base_url{};
  std::string api_key_env{};
  std::string api_key{};
  std::string stored_api_key{};
  std::map<std::string, std::string> extra_headers{};
  std::vector<ModelInfo> extra_models{};
};

enum class ProviderAuthSource : std::uint8_t {
  kMissing = 0,
  kDirect,
  kEnv,
  kStored,
  kHeader,
  kLoopback,
};

[[nodiscard]] std::string_view ProviderAuthSourceName(
    ProviderAuthSource source) noexcept;

struct ProviderAuthResolution {
  std::string api_key{};
  bool required{true};
  ProviderAuthSource source{ProviderAuthSource::kMissing};
  std::string missing_hint{};

  [[nodiscard]] bool IsReady() const noexcept {
    return !required || !api_key.empty();
  }
};

// Returns true iff `url` is an http(s) URL targeting localhost, 127.0.0.1, or
// [::1] with strict host and delimiter parsing.
[[nodiscard]] bool IsLoopbackUrl(std::string_view url) noexcept;

// Returns true iff `extra_headers` carries a non-empty explicit authentication
// header (`authorization`, `x-api-key`, `x-goog-api-key`, or `api-key`).
[[nodiscard]] bool HasExplicitAuthHeader(
    const std::map<std::string, std::string>& extra_headers) noexcept;

// Resolves credentials uniformly across all four wire protocols in priority
// order: direct inline override > explicit env var > stored_api_key >
// explicit auth header in extra_headers > unauthenticated loopback.
[[nodiscard]] ProviderAuthResolution ResolveProviderAuth(
    std::string_view provider_name, const ProviderRouteConfig& route);

}  // namespace pike::ai
