#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/support/Result.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

// One resolvable model endpoint. `api_key` is the resolved credential
// (empty for unauthenticated local routers); `api_key_env` records the
// environment variable it was resolved from, if any, so listings can show
// the source without ever printing the secret.
struct ModelEndpoint {
  std::string id{};
  std::string base_url{};
  std::string api_key{};
  std::string api_key_env{};
  // True when requests route through a Local LLM Router (e.g. Magpie): the
  // adapter then attaches the stable Session Affinity correlation header.
  bool router{false};
  // Protocol family and model metadata consumed by the in-process Model
  // Runtime. File entries default to OpenAI-compatible; env-discovered
  // Anthropic endpoints set kAnthropic.
  ModelApi api{ModelApi::kOpenAiCompat};
  std::int64_t context_window{0};
  std::int64_t max_output{0};
  ThinkingCapability thinking{};
  bool operator==(const ModelEndpoint&) const = default;
};

// The XDG model catalog: endpoints from $XDG_CONFIG_HOME/pike/models.json
// overlaid with environment-discovered endpoints.
struct Catalog {
  std::vector<ModelEndpoint> models{};
  std::string default_model{};
};

// Loads the catalog:
//   file:    $XDG_CONFIG_HOME/pike/models.json (fallback $HOME/.config/pike/)
//            {"default_model": "...", "models": [{"id", "base_url",
//             "api_key_env" | "api_key", "router"?, "api"?: "openai" |
//             "anthropic", "context_window"?, "max_output"?,
//             "reasoning"?: "off"|"minimal"|"low"|"medium"|"high"|"xhigh"|
//             "max", "thinking_format"?, "thinking_downgrade"?}]}
//            A missing or empty file is an empty catalog, not an error; a
//            malformed file or an entry missing id/base_url fails fast.
//   env:     PIKE_BASE_URL(+PIKE_API_KEY) discover a direct endpoint,
//            PIKE_ROUTER_URL discovers a Local LLM Router endpoint; both are
//            named PIKE_MODEL (default ids: "default", "router") and replace
//            a file entry with the same id. ANTHROPIC_API_KEY plus
//            ANTHROPIC_MODEL (and optional ANTHROPIC_BASE_URL) additionally
//            registers a native Anthropic endpoint in the same catalog.
// Legacy ~/.pi paths are never consulted.
[[nodiscard]] pike::Result<Catalog> LoadCatalog();

// Selects the endpoint for an inference request: exact model id match first,
// then the catalog default, then the first entry. nullptr when the catalog
// cannot satisfy the request.
[[nodiscard]] const ModelEndpoint* ResolveEndpoint(const Catalog& catalog,
                                                   std::string_view model) noexcept;

}  // namespace pike::ai
