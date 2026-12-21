#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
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

// Wire API identifier emitted by `--mode json` / `--mode host` model payloads
// (`"anthropic-messages"`, `"openai-responses"`, `"google-generative-ai"`,
// `"openai-completions"`).
[[nodiscard]] std::string_view ProtocolWireApiName(
    ProviderProtocol protocol) noexcept;

// Built-in protocol and default-endpoint template for a well-known model
// vendor. Carries zero compiled-in model IDs or pricing and remains
// inactive until credentialed or explicitly configured.
struct ProviderPreset {
  std::string_view name{};
  ProviderProtocol protocol{ProviderProtocol::kOpenAiChatCompletions};
  std::string_view default_base_url{};
  std::string_view primary_api_key_env{};
  std::string_view fallback_api_key_env{};
};

// Canonical table of built-in Provider Presets (`anthropic`, `openai`,
// `gemini`, `openrouter`).
[[nodiscard]] std::span<const ProviderPreset> ProviderPresets() noexcept;

// Looks up a built-in Provider Preset by canonical name (exact match).
[[nodiscard]] const ProviderPreset* FindProviderPreset(
    std::string_view name) noexcept;

// Default base URL associated with a wire protocol family.
[[nodiscard]] std::string_view DefaultBaseUrlForProtocol(
    ProviderProtocol protocol) noexcept;

struct ProviderUrlCheck {
  std::string normalized_url{};
  bool is_loopback{false};
  bool is_insecure_http{false};

  bool operator==(const ProviderUrlCheck&) const = default;
};

// Validates a provider name (non-empty, no leading/trailing whitespace,
// ASCII letters/digits/'-'/'_'/'.' only).
[[nodiscard]] pike::Status ValidateProviderName(std::string_view name);

// Validates a POSIX-style environment variable identifier.
[[nodiscard]] pike::Status ValidateEnvVarName(std::string_view name);

// Validates and normalizes an http(s) provider base URL (refusing plaintext
// http:// for non-loopback hosts unless `allow_insecure_http` is true).
[[nodiscard]] pike::Result<ProviderUrlCheck> ValidateAndNormalizeUrl(
    std::string_view raw_url, bool allow_insecure_http = false);

// Infers a sensible default wire protocol from a provider name or normalized
// endpoint URL (checking built-in presets first, then well-known vendor hosts,
// falling back to OpenAI Chat Completions).
[[nodiscard]] ProviderProtocol InferDefaultProtocol(
    std::string_view provider_name, std::string_view normalized_url) noexcept;

// Infers a canonical built-in Provider Preset name (`"anthropic"`, `"openai"`,
// `"gemini"`) from a bare model family prefix (`claude-*`, `gpt-*`, `o1*`,
// `o3*`, `o4*`, `codex-*`, `gemini-*`), or empty if unrecognized.
[[nodiscard]] std::string_view InferProviderPresetFromModelId(
    std::string_view model_id) noexcept;

enum class RouteAuthMode : std::uint8_t {
  kStaticApiKey = 0,
  kOAuthBearer,
};

struct OAuthCredentialData {
  std::string access_token{};
  std::string refresh_token{};
  std::int64_t expires_at_unix_sec{0};
  std::string token_endpoint{};
  std::string client_id{};
  std::string scope{};
  std::string account_id{};
  bool is_subscription{false};

  [[nodiscard]] bool NeedsRefresh(std::int64_t now_unix_sec,
                                  std::int64_t skew_sec = 300) const noexcept {
    return !refresh_token.empty() && !token_endpoint.empty() &&
           expires_at_unix_sec > 0 &&
           (expires_at_unix_sec - now_unix_sec) < skew_sec;
  }

  bool operator==(const OAuthCredentialData&) const = default;
};

[[nodiscard]] inline bool IsOpenAiCodexOAuthCredential(
    const OAuthCredentialData& credential) noexcept {
  return credential.is_subscription &&
         credential.token_endpoint.find("/api/accounts/oauth/token") ==
             std::string::npos &&
         credential.scope == "openid profile email offline_access";
}

// (`sk-ant-oat...`), which must be sent as `Authorization: Bearer` instead of
// `x-api-key`.
[[nodiscard]] inline bool IsAnthropicOAuthToken(
    std::string_view token) noexcept {
  return token.find("sk-ant-oat") != std::string_view::npos;
}

// The scope a protocol gets when nothing configures one.
[[nodiscard]] constexpr PromptCacheScope DefaultPromptCacheScope(
    std::optional<ProviderProtocol> protocol) noexcept {
  return protocol == ProviderProtocol::kOpenAiResponses
             ? PromptCacheScope::kSession
             : PromptCacheScope::kPrefix;
}

struct ProviderRouteConfig {
  // Engaged for valid protocols; `std::nullopt` represents an invalid
  // `config.json` protocol string whose raw value is preserved in
  // `protocol_name` so the runtime marks the route unready without guessing.
  std::optional<ProviderProtocol> protocol{
      ProviderProtocol::kOpenAiChatCompletions};
  std::string protocol_name{};
  std::string base_url{};
  std::string api_key_env{};
  std::string api_key{};
  std::string stored_api_key{};
  std::map<std::string, std::string> extra_headers{};
  PromptCacheScope prompt_cache_scope{PromptCacheScope::kPrefix};
  // `prompt_cache_scope` came from `config.json`, not from the protocol.
  bool prompt_cache_scope_configured{false};
  ProviderCompat compat{};
  RouteAuthMode auth_mode{RouteAuthMode::kStaticApiKey};
  bool is_subscription{false};
  std::optional<OAuthCredentialData> stored_oauth{};
};

[[nodiscard]] inline bool IsOpenAiCodexOAuthRoute(
    const ProviderRouteConfig& route) noexcept {
  return route.protocol == ProviderProtocol::kOpenAiResponses &&
         route.stored_oauth.has_value() &&
         IsOpenAiCodexOAuthCredential(*route.stored_oauth);
}

enum class ProviderAuthMode : std::uint8_t {
  kStoredKey = 0,
  kEnvVar,
  kNoAuth,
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
  RouteAuthMode auth_mode{RouteAuthMode::kStaticApiKey};
  bool is_subscription{false};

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

// Operator-declared model entry injected into Model Catalog (`declared` tier).
// Omitted/zero/empty fields fall through to discovered -> cached -> heuristic
// -> unknown.
struct DeclaredModelEntry {
  std::string id{};
  std::string name{};
  ModelKind kind{ModelKind::kChat};
  std::int64_t context_window{0};
  std::int64_t max_output_tokens{0};
  // Non-empty overrides discovered/cached modalities.
  std::vector<InputModality> input_modalities{};
  // When engaged (even empty), overrides discovered/cached/heuristic reasoning.
  std::optional<std::vector<ThinkingLevel>> reasoning_levels{};
  std::optional<ModelPricing> pricing{};
  std::optional<PromptCacheMetadata> prompt_cache{};
  std::optional<ProviderCompat> compat{};

  bool operator==(const DeclaredModelEntry&) const = default;
};

// Authoritative readiness and metadata status for a configured provider or
// built-in Provider Preset (shared by `pike --list-models --all`, `pike
// provider list`, and TUI `/login`).
struct ProviderStatus {
  std::string name{};
  // Engaged for valid protocols; `std::nullopt` when `config.json` specified
  // an unknown/invalid protocol string (preserved verbatim in `protocol_name`).
  std::optional<ProviderProtocol> protocol{
      ProviderProtocol::kOpenAiChatCompletions};
  std::string protocol_name{};
  std::string base_url{};
  std::string endpoint_url{};
  bool is_preset{false};
  bool configured{false};
  bool ready{false};
  bool has_stored_key{false};
  ProviderAuthSource auth_source{ProviderAuthSource::kMissing};
  RouteAuthMode auth_mode{RouteAuthMode::kStaticApiKey};
  std::string missing_reason{};
  std::size_t model_count{0};
  bool has_cache{false};
  bool cache_stale{false};
  std::int64_t cache_fetched_at_unix_sec{0};

  bool operator==(const ProviderStatus&) const = default;
};

// Wire API identifier and effective base URL resolved for a provider route.
struct ProviderWireInfo {
  std::string api{};
  std::string base_url{};

  bool operator==(const ProviderWireInfo&) const = default;
};

// Deterministic next-model plan computed by `Catalog().PlanModelCycle(...)`.
struct ModelCyclePlan {
  ModelInfo model{};
  std::string model_key{};
  // Level named beside the model in the scoped list (`model:level`).
  std::optional<ThinkingLevel> scoped_thinking{};
  bool is_scoped{false};

  bool operator==(const ModelCyclePlan&) const = default;
};

// Outcome of synchronously loading the per-provider disk cache. Missing or
// corrupted cache files degrade cleanly to an empty cache without failing
// startup.
struct CacheLoadReport {
  bool loaded{false};
  bool missing{false};
  bool corrupted{false};
  std::size_t provider_count{0};
  std::string warning{};

  bool operator==(const CacheLoadReport&) const = default;
};

struct CatalogRefreshOptions {
  // Optional single provider name to refresh; empty refreshes all ready
  // providers.
  std::string provider{};
  // Bypasses cache TTL and sends a conditional HTTP request (still attaching
  // `If-None-Match` when a cached ETag exists for the same endpoint URL).
  bool force_refresh{false};
  // Zero uses default timeouts (connect 1500ms, total 10000ms).
  std::chrono::milliseconds connect_timeout{0};
  std::chrono::milliseconds total_timeout{0};
  // Persists updated disk cache atomically when any provider refreshed.
  bool save_cache{true};
};

enum class ProviderRefreshOutcome : std::uint8_t {
  kSkippedFresh = 0,
  kSkippedNotReady,
  kNotModified,
  kUpdated,
  kFailed,
};

struct ProviderRefreshResult {
  std::string provider{};
  ProviderRefreshOutcome outcome{ProviderRefreshOutcome::kFailed};
  long http_status{0};
  std::size_t model_count{0};
  std::string error_message{};

  bool operator==(const ProviderRefreshResult&) const = default;
};

struct CatalogRefreshReport {
  std::vector<ModelInfo> models{};
  std::vector<ProviderRefreshResult> providers{};
  std::string cache_save_error{};
};

}  // namespace pike::ai
