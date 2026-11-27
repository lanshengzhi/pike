#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelRouter.hpp"
#include "pike/support/HttpClient.hpp"

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai::detail {

inline constexpr std::size_t kMaxCatalogResponseBytes =
    std::size_t{8} * 1024U * 1024U;

struct ParsedCatalogEntry {
  ModelInfo info{};
  bool has_explicit_name{false};
  bool has_explicit_modalities{false};
  bool has_explicit_reasoning{false};
};

[[nodiscard]] std::string ToLowerAscii(std::string_view s);
[[nodiscard]] std::string_view TrimAscii(std::string_view s) noexcept;

// Resolves the `/models` endpoint URL for `route` based on its wire protocol
// and base URL (falling back to the protocol's default base URL).
[[nodiscard]] std::string ResolveModelsEndpointUrl(
    const ProviderRouteConfig& route);

// Parses a remote `/models` JSON response (`data[]`, `models[]`, or root array)
// across all four wire protocols. Populates `reasoning_levels` and
// `input_modalities` only from explicitly advertised fields; sets the
// `has_explicit_*` booleans so callers can distinguish explicit empty/values
// from absent metadata.
[[nodiscard]] std::optional<std::vector<ParsedCatalogEntry>>
ParseRemoteCatalogPayload(std::string_view provider_name,
                          ProviderProtocol protocol, std::string_view body);

// Legacy fallback reasoning helper used by `ModelRouter` before cutover (#33).
[[nodiscard]] std::vector<ThinkingLevel> InferFallbackReasoning(
    std::string_view model_id, ProviderProtocol protocol);

// Builds an authenticated GET `/models` HTTP request for `route` when
// credentials (or loopback/header auth) are ready. Returns `std::nullopt` when
// credentials are missing.
[[nodiscard]] std::optional<pike::HttpRequest> BuildCatalogRefreshRequest(
    std::string_view provider_name, const ProviderRouteConfig& route,
    std::string_view if_none_match = {},
    std::chrono::milliseconds connect_timeout = std::chrono::milliseconds{0},
    std::chrono::milliseconds total_timeout = std::chrono::milliseconds{0});

}  // namespace pike::ai::detail
