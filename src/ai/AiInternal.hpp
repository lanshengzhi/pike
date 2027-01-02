#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/SseParser.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace pike::ai::detail {

using StreamEventCallback = std::function<void(const StreamEvent&)>;
using StreamCompletionCallback = std::move_only_function<void(pike::Status)>;

enum class AuthHeaderStyle : std::uint8_t { kRaw = 0, kBearer };

struct ProtocolSpec {
  ProviderProtocol protocol{ProviderProtocol::kOpenAiChatCompletions};
  std::string_view display_name{};
  std::string_view default_base_url{};
  std::string_view version_prefix{};
  std::string_view stream_path{};
  std::string_view models_path{};
  std::string_view auth_header_name{};
  AuthHeaderStyle auth_style{AuthHeaderStyle::kBearer};
  std::string_view default_api_version_header{};
  std::string_view default_api_version_value{};
  std::string_view missing_key_error{};
};

inline constexpr std::array<ProtocolSpec, 4> kProtocolSpecs = {{
    {ProviderProtocol::kAnthropicMessages, "Anthropic",
     "https://api.anthropic.com", "/v1", "/messages", "/models", "x-api-key",
     AuthHeaderStyle::kRaw, "anthropic-version", "2023-06-01",
     "Missing Anthropic API key: set ANTHROPIC_API_KEY or configure "
     "providers.anthropic.api_key_env in config.json"},
    {ProviderProtocol::kOpenAiResponses, "OpenAI", "https://api.openai.com",
     "/v1", "/responses", "/models", "authorization", AuthHeaderStyle::kBearer,
     "", "",
     "Missing OpenAI API key: set OPENAI_API_KEY or configure "
     "providers.openai.api_key_env in config.json"},
    {ProviderProtocol::kGeminiGenerateContent, "Gemini",
     "https://generativelanguage.googleapis.com", "/v1beta", "", "/models",
     "x-goog-api-key", AuthHeaderStyle::kRaw, "", "",
     "Missing Gemini API key: set GEMINI_API_KEY or GOOGLE_API_KEY, or "
     "configure providers.gemini.api_key_env in config.json"},
    {ProviderProtocol::kOpenAiChatCompletions, "",
     "https://openrouter.ai/api/v1", "/v1", "/chat/completions", "/models",
     "authorization", AuthHeaderStyle::kBearer, "", "", ""},
}};

[[nodiscard]] inline constexpr const ProtocolSpec& ProtocolSpecFor(
    ProviderProtocol protocol) noexcept {
  for (const auto& s : kProtocolSpecs) {
    if (s.protocol == protocol) return s;
  }
  return kProtocolSpecs.back();
}

[[nodiscard]] inline std::string FormatProtocolAuthValue(
    const ProtocolSpec& spec, std::string_view api_key) {
  if (api_key.empty()) return {};
  return spec.auth_style == AuthHeaderStyle::kBearer
             ? ("Bearer " + std::string{api_key})
             : std::string{api_key};
}

[[nodiscard]] std::string BuildEndpointUrl(std::string_view base_url,
                                           std::string_view default_base,
                                           std::string_view version_prefix,
                                           std::string_view endpoint_path);

inline void PushUniqueModality(std::vector<InputModality>& dst,
                               std::string_view raw) {
  if (const auto m = ParseInputModality(raw);
      m && std::ranges::find(dst, *m) == dst.end()) {
    dst.push_back(*m);
  }
}

inline void PushUniqueReasoning(std::vector<ThinkingLevel>& dst,
                                std::string_view raw) {
  if (const auto lvl = ParseThinkingLevel(raw);
      lvl && *lvl != ThinkingLevel::kOff &&
      std::ranges::find(dst, *lvl) == dst.end()) {
    dst.push_back(*lvl);
  }
}

inline void SortReasoningLevels(std::vector<ThinkingLevel>& dst) {
  std::ranges::sort(
      dst, {}, [](ThinkingLevel l) { return static_cast<std::uint8_t>(l); });
}

class InternalProviderAdapter {
 public:
  virtual ~InternalProviderAdapter() = default;
  [[nodiscard]] virtual pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, StreamEventCallback on_event,
      StreamCompletionCallback on_complete) = 0;
  virtual bool Cancel(pike::OpId op) = 0;
};

struct ProtocolAdapterConfig {
  std::string provider_name{}, base_url{}, api_key{};
  bool require_api_key{true};
  RouteAuthMode auth_mode{RouteAuthMode::kStaticApiKey};
  bool is_subscription{false};
  bool openai_codex{false};
  std::string oauth_account_id{};
  std::string anthropic_version{"2023-06-01"};
  std::map<std::string, std::string> extra_headers{};
  std::optional<ModelPricing> pricing{};
  bool allow_prompt_cache_key{true};
  std::chrono::milliseconds connect_timeout{10'000};
  std::chrono::milliseconds total_timeout{300'000};
  // AI valid-activity idle and nonrenewable semantic tail clocks (Q195–Q197).
  std::chrono::milliseconds idle_timeout{120'000};
  std::chrono::milliseconds tail_timeout{5'000};
  pike::TimerHooks timer_hooks{};
  std::size_t max_sse_buffer_bytes{pike::SseParser::kDefaultMaxBufferBytes};
};

[[nodiscard]] std::unique_ptr<InternalProviderAdapter> CreateProtocolAdapter(
    ProviderProtocol protocol, pike::HttpClient& http,
    ProtocolAdapterConfig config);

class InternalMockAdapter : public InternalProviderAdapter {
 public:
  [[nodiscard]] virtual std::span<const InferenceRequest> RecordedRequests()
      const noexcept = 0;
  [[nodiscard]] virtual const std::vector<ModelInfo>& Models()
      const noexcept = 0;
};

[[nodiscard]] std::unique_ptr<InternalMockAdapter> CreateInternalMockAdapter(
    MockScript script);

struct ParsedCatalogEntry {
  ModelInfo info{};
  bool has_explicit_name{false}, has_explicit_modalities{false},
      has_explicit_reasoning{false};
};

class CatalogEngine {
 public:
  static constexpr std::chrono::seconds kDefaultCacheTtl{3600};
  using ClockFn = std::function<std::int64_t()>;
  using RefreshCallback =
      std::move_only_function<void(pike::Result<CatalogRefreshReport>)>;

  struct Config {
    std::map<std::string, ProviderRouteConfig> providers{};
    std::map<std::string, std::string> stored_api_keys{};
    std::map<std::string, OAuthCredentialData> stored_oauth_credentials{};
    std::map<std::string, std::vector<DeclaredModelEntry>> declared_models{};
    std::string cache_path{};
    std::chrono::seconds cache_ttl{kDefaultCacheTtl};
    ClockFn clock{};
  };

  CatalogEngine(pike::HttpClient& http, Config config);
  ~CatalogEngine();
  CatalogEngine(const CatalogEngine&) = delete;
  CatalogEngine& operator=(const CatalogEngine&) = delete;
  CatalogEngine(CatalogEngine&&) = delete;
  CatalogEngine& operator=(CatalogEngine&&) = delete;

  void UpdateConfig(Config config);
  CacheLoadReport LoadCache();
  [[nodiscard]] pike::Status SaveCache() const;
  bool ImportProviderRemote(std::string_view provider_name,
                            const CatalogEngine& source);

  [[nodiscard]] bool HasProviderCache(std::string_view provider_name) const;
  [[nodiscard]] bool IsProviderCacheStale(std::string_view provider_name) const;
  [[nodiscard]] std::string EndpointUrlForProvider(
      std::string_view provider_name) const;
  [[nodiscard]] std::optional<ProviderRouteConfig> EffectiveRoute(
      std::string_view provider_name) const;

  [[nodiscard]] std::vector<ModelInfo> ReadyModels() const;
  [[nodiscard]] std::vector<ModelInfo> ModelsForProvider(
      std::string_view provider_name, bool include_unready = false) const;
  [[nodiscard]] std::optional<ModelInfo> ResolveModel(
      std::string_view provider_name, std::string_view model_id) const;
  [[nodiscard]] ModelInfo ResolveModelWithHeuristics(
      std::string_view provider_name, std::string_view model_id) const;

  [[nodiscard]] std::vector<ProviderStatus> ProviderStatuses() const;
  [[nodiscard]] std::optional<ProviderStatus> FindProviderStatus(
      std::string_view provider_name) const;

  [[nodiscard]] pike::AsyncOp StartRefreshAll(
      RefreshCallback on_complete, CatalogRefreshOptions options = {});
  [[nodiscard]] pike::AsyncOp StartRefreshProvider(
      std::string_view provider_name, RefreshCallback on_complete,
      CatalogRefreshOptions options = {});

 private:
  struct ProviderRemoteState {
    std::string endpoint_url{}, etag{};
    std::int64_t fetched_at_unix_sec{0};
    MetadataProvenance provenance{MetadataProvenance::kCached};
    std::vector<ParsedCatalogEntry> entries{};
  };
  struct FetchSpec {
    std::size_t result_index{0};
    std::string provider_name{}, endpoint_url{};
    ProviderRouteConfig route{};
    pike::HttpRequest request{};
  };

  [[nodiscard]] std::int64_t NowUnixSec() const;
  [[nodiscard]] std::vector<std::string> AllKnownProviderNames() const;
  [[nodiscard]] const ProviderRemoteState* ActiveRemoteFor(
      std::string_view provider_name,
      const std::string& current_endpoint) const;
  [[nodiscard]] bool IsRemoteStale(const ProviderRemoteState* remote) const;
  [[nodiscard]] std::vector<ModelInfo> AssembleProviderModels(
      std::string_view provider_name, const ProviderRouteConfig& route) const;
  bool ApplyRefreshResponse(const std::string& prov_name,
                            const ProviderRouteConfig& route,
                            const std::string& endpoint_url,
                            const pike::Result<pike::HttpResponse>& resp,
                            ProviderRefreshResult& slot);
  void PlanRefreshTarget(const std::string& name,
                         const CatalogRefreshOptions& options,
                         std::vector<ProviderRefreshResult>& results,
                         std::vector<FetchSpec>& fetches);
  [[nodiscard]] pike::AsyncOp StartRefreshTargets(
      const std::vector<std::string>& targets, RefreshCallback on_complete,
      CatalogRefreshOptions options);

  pike::HttpClient& http_;
  Config config_;
  std::map<std::string, ProviderRemoteState> remote_by_provider_{};
  pike::LifetimeOwner<CatalogEngine> lifetime_{this};
  std::unordered_set<pike::OpId> active_refresh_ops_{};
};

}  // namespace pike::ai::detail
