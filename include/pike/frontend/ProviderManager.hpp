#pragma once

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::frontend {

// Explicit XDG / workspace directory overrides for `ProviderManager`.
// Empty fields resolve via `pike::config::Resolve{Config,Data,State}Dir()`.
struct ProviderManagerPaths {
  std::string cwd{};
  std::string config_dir{};
  std::string data_dir{};
  std::string state_dir{};
};

// Validated and normalized provider base URL metadata.
struct ProviderUrlCheck {
  std::string normalized_url{};
  bool is_loopback{false};
  bool is_insecure_http{false};

  bool operator==(const ProviderUrlCheck&) const = default;
};

// Authoritative listing of configured providers and built-in Provider Presets.
struct ProviderListReport {
  std::vector<pike::ai::ProviderStatus> providers{};
  std::vector<std::string> warnings{};
  std::optional<std::string> default_model{};
};

// Request parameters for probing a candidate or saved provider's `/models`
// endpoint asynchronously on `EventLoop`.
struct ProviderProbeRequest {
  std::string name{};
  pike::ai::ProviderProtocol protocol{
      pike::ai::ProviderProtocol::kOpenAiChatCompletions};
  std::string base_url{};
  std::string api_key_env{};
  // Direct inline key override (e.g. newly entered key during onboarding).
  std::string api_key{};
  // Stored key loaded from ProviderCredentialStore (below env var precedence).
  std::string stored_api_key{};
  std::map<std::string, std::string> extra_headers{};
  bool allow_insecure_http{false};
  // When true and `state_dir` is available, atomically updates
  // `model-catalog-cache.json` on success so discovered models are immediately
  // available offline and in active runtimes.
  bool save_cache{true};
  std::chrono::milliseconds connect_timeout{std::chrono::milliseconds{3000}};
  std::chrono::milliseconds total_timeout{std::chrono::milliseconds{10000}};
};

struct ProviderProbeResult {
  bool ok{false};
  std::string provider{};
  std::string endpoint_url{};
  long http_status{0};
  std::int64_t latency_ms{0};
  std::size_t model_count{0};
  std::vector<std::string> sample_model_ids{};
  std::vector<pike::ai::ModelInfo> models{};
  std::string error_message{};
  std::string cache_warning{};
};

enum class ProviderAuthMode : std::uint8_t {
  kStoredKey = 0,
  kEnvVar,
  kNoAuth,
};

// Request to atomically persist a provider route into `config.json` and
// (when `auth_mode == kStoredKey`) its secret exclusively into the mode-0600
// `ProviderCredentialStore`.
struct AddProviderRequest {
  std::string name{};
  // Optional for built-in Provider Presets (defaults to the preset base URL).
  std::string base_url{};
  // Optional: inferred from preset or URL when omitted.
  std::optional<pike::ai::ProviderProtocol> protocol{};
  ProviderAuthMode auth_mode{ProviderAuthMode::kNoAuth};
  // Saved exclusively to `0600` `ProviderCredentialStore` (never config.json).
  std::string api_key{};
  // Environment variable name saved to `providers.<name>.api_key_env`.
  std::string api_key_env{};
  std::map<std::string, std::string> extra_headers{};
  // Explicit opt-in required for non-loopback plaintext `http://` endpoints.
  bool allow_insecure_http{false};
  // Optional default model to persist in `config.json` (bare IDs are
  // qualified as `<name>/<id>`).
  std::optional<std::string> default_model{};
};

struct AddProviderResult {
  std::string name{};
  pike::ai::ProviderProtocol protocol{
      pike::ai::ProviderProtocol::kOpenAiChatCompletions};
  std::string base_url{};
  std::string config_path{};
  std::string credentials_path{};
  bool credential_saved{false};
  std::optional<std::string> default_model{};
};

struct RemoveProviderResult {
  bool removed_config{false};
  bool removed_credential{false};
  bool is_preset{false};
};

struct ModelDiscoveryOptions {
  bool offline{false};
  bool force_refresh{false};
};

struct ModelDiscoveryReport {
  std::vector<pike::ai::ModelInfo> models{};
  std::vector<pike::ai::ProviderStatus> provider_statuses{};
  std::vector<std::string> warnings{};
  bool using_mock_adapter{false};
};

// Shared deep provider-onboarding and credential-management engine backing
// `pike provider` CLI and TUI `/provider` (ADR-0008).
class ProviderManager {
 public:
  using ProbeCallback =
      std::move_only_function<void(pike::Result<ProviderProbeResult>)>;

  explicit ProviderManager(ProviderManagerPaths paths = {});

  // Trims whitespace and trailing slashes, validates `http://`/`https://`
  // scheme and non-empty host, checks loopback via `pike::ai::IsLoopbackUrl`,
  // and rejects non-loopback plaintext `http://` unless `allow_insecure_http`
  // is true.
  [[nodiscard]] static pike::Result<ProviderUrlCheck> ValidateAndNormalizeUrl(
      std::string_view raw_url, bool allow_insecure_http = false);

  // Validates a provider route name (non-empty safe identifier without
  // whitespace or `/`).
  [[nodiscard]] static pike::Status ValidateProviderName(std::string_view name);

  // Validates a POSIX environment variable name (`[A-Za-z_][A-Za-z0-9_]*`).
  [[nodiscard]] static pike::Status ValidateEnvVarName(std::string_view name);

  // Infers default wire protocol when omitted (preset protocol for built-in
  // Provider Presets; `openai_chat_completions` for custom gateways).
  [[nodiscard]] static pike::ai::ProviderProtocol InferDefaultProtocol(
      std::string_view provider_name, std::string_view normalized_url) noexcept;

  // Lists all configured providers and built-in Provider Presets with
  // authoritative protocol, endpoint, auth_source, readiness, model_count,
  // and missing_reason.
  [[nodiscard]] pike::Result<ProviderListReport> ListProviders() const;

  // Discovers available chat models and authoritative provider readiness
  // statuses through `ModelCatalog` (or `MockAdapter` when
  // `PIKE_PROVIDER=mock`). When `external_loop` is provided, runs HTTP
  // transfers on that EventLoop instead of creating a local one.
  [[nodiscard]] pike::Result<ModelDiscoveryReport> DiscoverCatalog(
      ModelDiscoveryOptions options = {},
      pike::EventLoop* external_loop = nullptr) const;

  // Resolves effective route & credential parameters to probe an existing
  // configured provider or built-in Provider Preset.
  [[nodiscard]] pike::Result<ProviderProbeRequest> BuildProbeRequestForProvider(
      std::string_view name, bool allow_insecure_http = true) const;

  // Probes `/models` asynchronously on `http.Loop()` via `HttpClient`.
  // Reports HTTP status, latency, discovered model count, up to 5 sample IDs,
  // full discovered models, and optional error message.
  [[nodiscard]] pike::AsyncOp StartProbe(pike::HttpClient& http,
                                         ProviderProbeRequest request,
                                         ProbeCallback on_complete) const;

  // Synchronous wrapper around `StartProbe` for CLI commands and tests.
  [[nodiscard]] pike::Result<ProviderProbeResult> ProbeProvider(
      ProviderProbeRequest request,
      pike::EventLoop* external_loop = nullptr) const;

  // Probes an existing configured provider or Provider Preset live against
  // `/models` and updates the disk catalog cache on success.
  [[nodiscard]] pike::AsyncOp StartTestProvider(
      pike::HttpClient& http, std::string_view name, ProbeCallback on_complete,
      bool allow_insecure_http = true) const;
  [[nodiscard]] pike::Result<ProviderProbeResult> TestProvider(
      std::string_view name, pike::EventLoop* external_loop = nullptr,
      bool allow_insecure_http = true) const;

  // Atomically persists route config to `config.json` (strictly secret-free)
  // and API key (when `auth_mode == kStoredKey`) to `0600`
  // `ProviderCredentialStore`.
  [[nodiscard]] pike::Result<AddProviderResult> AddProvider(
      const AddProviderRequest& request) const;

  // Stores an API key in `0600` `ProviderCredentialStore` for a configured
  // provider or built-in Provider Preset.
  [[nodiscard]] pike::Status LoginProvider(std::string_view name,
                                           std::string_view api_key) const;

  // Removes any stored API key for `name` from `ProviderCredentialStore`.
  [[nodiscard]] pike::Result<bool> LogoutProvider(std::string_view name) const;

  // Removes any `providers.<name>` config entry from `config.json` (and clears
  // `default_model` if it pointed to `<name>/...`) plus any stored credential
  // from `ProviderCredentialStore`.
  [[nodiscard]] pike::Result<RemoveProviderResult> RemoveProvider(
      std::string_view name) const;

  [[nodiscard]] const ProviderManagerPaths& Paths() const noexcept {
    return paths_;
  }

 private:
  ProviderManagerPaths paths_{};
};

}  // namespace pike::frontend
