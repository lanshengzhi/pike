#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/SseParser.hpp"
#include "pike/support/Task.hpp"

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
#include <utility>
#include <variant>
#include <vector>

namespace pike {
struct TimerHooks;
}

namespace pike::config {
struct Settings;
struct ProviderCredential;
}  // namespace pike::config

namespace pike::ai {

// Controls delivered to a `MockStreamHook` so concurrency and interrupt tests
// can emit events mid-flight, suspend streams across turns, delegate selective
// turns back to scripted replay, or settle streams with an explicit Status.
struct MockStreamControl {
  std::function<void(const StreamEvent&)> emit{};
  std::function<void(pike::Status)> finish{};
  std::size_t turn_index{0};
  std::function<void()> replay_scripted{};
};

// Optional cancellation callback returned by a `MockStreamHook`; invoked when
// a suspended mock stream is cancelled via `CancelToken` or coroutine teardown.
using MockCancelCallback = std::move_only_function<void()>;

// Optional interception hook mounted on `MockScript` to drive manual streaming,
// mid-flight suspension, and cancellation without any virtual test double.
using MockStreamHook = std::function<MockCancelCallback(const InferenceRequest&,
                                                        MockStreamControl)>;

// One deterministic turn in a `MockScript`, replaying raw SSE bytes through
// the real `pike::SseParser` and Chat Completions decoder or emitting scripted
// `StreamEvent`s, optionally followed by a structured terminal error.
struct MockTurn {
  std::string sse_replay{};  // Recorded SSE bytes (takes precedence).
  std::vector<StreamEvent>
      events{};  // Scripted events when sse_replay is empty.
  std::optional<pike::Error> terminal_error{};

  [[nodiscard]] static MockTurn Text(std::string text,
                                     FinishReason reason = FinishReason::kStop);
  [[nodiscard]] static MockTurn ToolCall(std::string id, std::string name,
                                         std::string arguments,
                                         std::string leading_text = {});
  [[nodiscard]] static MockTurn Fail(pike::Error error);
  [[nodiscard]] static MockTurn Fail(pike::ErrorCode code, std::string message);
  [[nodiscard]] static MockTurn Sse(std::string sse_replay_bytes);
};

struct MockScript {
  std::string sse_replay{};  // Recorded SSE bytes (takes precedence).
  std::vector<StreamEvent>
      events{};  // Scripted events when sse_replay is empty.
  std::optional<pike::Error> terminal_error{};
  // When non-empty, each Stream() call consumes the next turn in order and
  // the flat fields above are ignored (single-turn scripts leave this empty).
  std::vector<MockTurn> turns{};
  // Optional catalog of models advertised in mock mode (e.g., via
  // PIKE_MOCK_MODELS). When empty, mock mode accepts any model id.
  std::vector<ModelInfo> models{};
  // Optional stream hook overriding turn execution for manual/suspended tests.
  MockStreamHook hook{};
};

// Builds a MockScript from the environment:
//   PIKE_MOCK_SSE=<path>           replay a recorded .sse fixture
//   PIKE_MOCK_SSE_DIR=<dir>        replay dir/turn-0.sse, dir/turn-1.sse, ...
//                                  as one turn per Stream() call (conflicts
//                                  with PIKE_MOCK_SSE)
//   PIKE_MOCK_ERROR=<Code[:msg]>   terminal structured error (Code =
//   ErrorCodeName);
//                                  with a turn directory it fails the last turn
//   PIKE_MOCK_CAPTURE_DIR=<dir>    write request-<n>.json for every Stream()
//                                  call (test/diagnostic seam)
//   PIKE_MOCK_MODELS=<json|path>   optional JSON array of mock catalog models
//   (neither set)                  canned deterministic greeting
[[nodiscard]] pike::Result<MockScript> MockScriptFromEnv();

// Input criteria for resolving initial or operator-requested model, thinking
// level, and cycling scope against `ModelRuntime::Catalog()`.
struct SelectionSpec {
  std::string model_pattern{};
  std::optional<ThinkingLevel> explicit_thinking{};
  std::vector<std::string> scope_patterns{};
  std::string provider_hint{};
};

// Outcome of `Catalog().ResolveSelection(...)`.
struct ResolvedSelection {
  std::optional<ModelInfo> model{};
  std::string model_key{};
  std::string provider{};
  std::optional<ThinkingLevel> thinking_level{};
  std::vector<ScopedModel> scoped_models{};
  std::vector<std::string> warnings{};
};

// RAII handle returned by `Catalog().SubscribeUpdated(...)`. Backed by
// `pike::WeakHandle`, safe to destroy after `ModelRuntime` or reset
// re-entrantly from inside a subscriber callback.
class CatalogSubscription {
 public:
  CatalogSubscription() noexcept = default;
  ~CatalogSubscription();

  CatalogSubscription(const CatalogSubscription&) = delete;
  CatalogSubscription& operator=(const CatalogSubscription&) = delete;
  CatalogSubscription(CatalogSubscription&& other) noexcept;
  CatalogSubscription& operator=(CatalogSubscription&& other) noexcept;

  [[nodiscard]] explicit operator bool() const noexcept {
    return unsubscribe_ != nullptr && id_ != 0;
  }

  void Reset() noexcept;

 private:
  friend class ModelRuntime;
  CatalogSubscription(std::move_only_function<void(std::uint64_t)> unsubscribe,
                      std::uint64_t id) noexcept
      : unsubscribe_(std::move(unsubscribe)), id_(id) {}

  std::move_only_function<void(std::uint64_t)> unsubscribe_{};
  std::uint64_t id_{0};
};

// Pure in-memory runtime configuration for `ModelRuntime::FromConfig`.
struct RuntimeConfig {
  static constexpr std::chrono::seconds kDefaultCacheTtl{3600};

  std::map<std::string, ProviderRouteConfig> providers{};
  // Stored API keys (keyed by provider name). Applied to configured routes
  // with empty `stored_api_key` and activates matching Provider Presets.
  std::map<std::string, std::string> stored_api_keys{};
  // Stored OAuth credentials (keyed by provider name). Enables OAuth Bearer
  // authentication and automatic pre-expiry token refresh.
  std::map<std::string, OAuthCredentialData> stored_oauth_credentials{};
  // Optional data directory backing `provider-credentials.json` for persisting
  // rotated OAuth tokens under `flock` (populated automatically by `Open()`).
  std::string credentials_data_dir{};
  // Operator-declared models keyed by provider name (`declared` tier).
  std::map<std::string, std::vector<DeclaredModelEntry>> declared_models{};
  std::string default_provider{};
  std::string default_model{};
  // Default `--models` / `enabled_models` scope patterns.
  std::vector<std::string> enabled_models{};
  // Optional user/project token-budget overrides for budget-based reasoning.
  ThinkingBudgets thinking_budgets{};
  // Absolute path to `model-catalog-cache.json` (empty disables disk I/O).
  std::string cache_path{};
  std::chrono::seconds cache_ttl{kDefaultCacheTtl};
  // Injectable Unix-seconds clock for deterministic TTL testing.
  std::function<std::int64_t()> clock{};
  bool offline{false};
  // AI valid-activity idle limit for inference streams: ends a stream after
  // this much time without valid origin headers, complete SSE comments or
  // heartbeats, or valid decoded events (L4 Q195–Q196). Non-positive values
  // fall back to the 120 s default; partial bytes never count as activity.
  std::chrono::milliseconds idle_timeout{120'000};
  // Per-transfer HTTP timeouts: connect defaults to 10 s and total single
  // transfer defaults to 300 s (nonrenewable by activity, Q195).
  std::chrono::milliseconds connect_timeout{10'000};
  std::chrono::milliseconds total_timeout{300'000};
  std::size_t max_sse_buffer_bytes{pike::SseParser::kDefaultMaxBufferBytes};
};

// The model access part of `settings`. Everything that opens a `ModelRuntime`
// from `config.json` goes through here, so all of them see the same providers.
// Directories, the environment, and command-line overrides are the caller's.
[[nodiscard]] RuntimeConfig RuntimeConfigFromSettings(
    const pike::config::Settings& settings,
    const std::map<std::string, pike::config::ProviderCredential>& credentials);

// Directory and CLI/env overrides for disk-backed `ModelRuntime::Open`.
struct OpenOptions {
  std::string cwd{};
  std::string config_dir{};
  std::string data_dir{};
  std::string state_dir{};
  // When disengaged, resolves saved Project Trust without interactive prompts.
  std::optional<bool> project_trusted{};
  std::string provider_override{};
  std::string api_key_override{};
  std::string model_pattern{};
  std::vector<std::string> model_scope_patterns{};
  bool offline{false};
  bool allow_env_mock{false};
  std::chrono::seconds cache_ttl{RuntimeConfig::kDefaultCacheTtl};
};

// Options for `Catalog().PrepareForExecution(...)`.
struct ExecCatalogOptions {
  std::string provider{};
  std::string model_pattern{};
  std::chrono::milliseconds cold_probe_timeout{std::chrono::milliseconds{1500}};
};

// Target selecting an existing configured provider or built-in Provider Preset
// for `Providers().Probe(...)`.
struct SavedProviderTarget {
  std::string name{};
  bool allow_insecure_http{true};
};

// Target describing an unsaved/candidate provider endpoint for
// `Providers().Probe(...)`.
struct CandidateProviderTarget {
  std::string name{};
  std::optional<ProviderProtocol> protocol{};
  std::string base_url{};
  std::string api_key_env{};
  std::string api_key{};
  std::string stored_api_key{};
  std::map<std::string, std::string> extra_headers{};
  bool allow_insecure_http{false};
};

using ProbeTarget = std::variant<SavedProviderTarget, CandidateProviderTarget>;

struct ProbeOptions {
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
  std::vector<ModelInfo> models{};
  std::string error_message{};
  std::string cache_warning{};
};

// Request to atomically persist a provider route into `config.json` (secret-
// free) and, when `auth_mode == kStoredKey`, its API key strictly in the mode-
// `0600` Provider Credential Store, immediately hot-reloading the runtime.
struct AddProviderRequest {
  std::string name{};
  std::string base_url{};
  std::optional<ProviderProtocol> protocol{};
  ProviderAuthMode auth_mode{ProviderAuthMode::kNoAuth};
  std::string api_key{};
  std::string api_key_env{};
  std::map<std::string, std::string> extra_headers{};
  bool allow_insecure_http{false};
  std::optional<std::string> default_model{};
};

struct AddProviderResult {
  std::string name{};
  ProviderProtocol protocol{ProviderProtocol::kOpenAiChatCompletions};
  std::string base_url{};
  std::string config_path{};
  std::string credentials_path{};
  bool credential_saved{false};
  std::optional<std::string> default_model{};
};

struct LoginProviderResult {
  std::string name{};
  std::string credentials_path{};
  bool ready{false};
};

struct RemoveProviderResult {
  bool removed_config{false};
  bool removed_credential{false};
  bool is_preset{false};
};

struct ReloadOptions {
  bool refresh_catalog{false};
  bool force_refresh{false};
  std::chrono::milliseconds connect_timeout{0};
  std::chrono::milliseconds total_timeout{0};
};

struct ReloadReport {
  std::vector<ModelInfo> models{};
  std::vector<ProviderStatus> provider_statuses{};
  std::vector<std::string> diagnostics{};
  std::optional<CatalogRefreshReport> refresh{};
};

// Single concrete deep runtime module in `pike_ai` owning wire-protocol
// inference dispatch, stream idle-timeout enforcement, four-tier Model Catalog
// assembly, ETag/TTL disk caching, model/thinking selection, and deterministic
// offline mock execution.
class ModelRuntime {
 public:
  static constexpr std::chrono::seconds kDefaultCacheTtl =
      pike::ai::RuntimeConfig::kDefaultCacheTtl;

  using EventCallback = std::function<void(const StreamEvent&)>;
  using RuntimeConfig = pike::ai::RuntimeConfig;

  struct Impl;

  class ConstInferenceView {
   public:
    [[nodiscard]] std::span<const InferenceRequest> RecordedRequests()
        const noexcept;
    [[nodiscard]] bool IsMock() const noexcept;

   private:
    friend class ModelRuntime;
    friend class InferenceView;
    explicit ConstInferenceView(const Impl* impl) noexcept : impl_(impl) {}
    const Impl* impl_{nullptr};
  };

  class InferenceView {
   public:
    // Implicit const narrowing.
    // NOLINTNEXTLINE(google-explicit-constructor,cppcoreguidelines-explicit-constructor)
    operator ConstInferenceView() const noexcept {
      return ConstInferenceView{impl_};
    }

    // Streams an Inference Request with lazy credential resolution, thinking
    // clamping, EventLoop millisecond idle-timeout enforcement, accurate
    // `partial_output_emitted` tagging, and cooperative CancelToken + coroutine
    // teardown RAII cancellation.
    [[nodiscard]] pike::Task<pike::Status> Stream(
        InferenceRequest request, EventCallback on_event,
        pike::CancelToken token = {}) const;

    [[nodiscard]] std::span<const InferenceRequest> RecordedRequests()
        const noexcept;
    [[nodiscard]] bool IsMock() const noexcept;

   private:
    friend class ModelRuntime;
    explicit InferenceView(Impl* impl) noexcept : impl_(impl) {}
    Impl* impl_{nullptr};
  };

  class ConstCatalogView {
   public:
    [[nodiscard]] std::vector<ModelInfo> AvailableModels() const;
    [[nodiscard]] std::vector<ProviderStatus> ProviderStatuses() const;
    [[nodiscard]] std::optional<ProviderStatus> FindProvider(
        std::string_view name) const;
    [[nodiscard]] std::vector<std::string> Diagnostics() const;
    [[nodiscard]] std::string DefaultModel() const;
    [[nodiscard]] std::optional<ModelInfo> ResolveModel(
        std::string_view spec) const;
    [[nodiscard]] pike::Status ValidateModel(std::string_view spec) const;
    [[nodiscard]] ProviderWireInfo ResolveWireInfo(
        std::string_view provider) const;
    [[nodiscard]] std::string ExtractProviderPrefix(
        std::string_view spec) const;
    [[nodiscard]] PromptCacheScope PromptCacheScopeFor(
        std::string_view spec, std::string_view provider_hint = {}) const;
    // The scope that route has when `config.json` sets none.
    [[nodiscard]] PromptCacheScope DefaultPromptCacheScopeFor(
        std::string_view spec, std::string_view provider_hint = {}) const;
    [[nodiscard]] std::vector<ThinkingLevel> AvailableThinkingLevels(
        std::string_view model) const;
    [[nodiscard]] std::vector<ModelInfo> FilterModels(
        std::string_view query) const;
    [[nodiscard]] bool HasReadyProvider() const noexcept;
    [[nodiscard]] bool IsOffline() const noexcept;
    [[nodiscard]] bool HasProviderCache(std::string_view provider) const;
    [[nodiscard]] bool IsProviderCacheStale(std::string_view provider) const;
    [[nodiscard]] CacheLoadReport LastCacheLoadReport() const;

    [[nodiscard]] pike::Result<ResolvedSelection> ResolveSelection(
        const SelectionSpec& spec) const;
    [[nodiscard]] std::vector<ScopedModel> ScopedModels() const;
    [[nodiscard]] std::optional<ModelCyclePlan> PlanModelCycle(
        std::string_view active_model, bool backward = false) const;
    [[nodiscard]] std::optional<ThinkingLevel> PlanThinkingCycle(
        std::string_view active_model, ThinkingLevel active_thinking) const;

   protected:
    friend class ModelRuntime;
    explicit ConstCatalogView(Impl* impl) noexcept : impl_(impl) {}
    [[nodiscard]] const Impl* ConstImpl() const noexcept { return impl_; }
    [[nodiscard]] Impl* MutableImpl() const noexcept { return impl_; }

   private:
    [[nodiscard]] std::optional<ProviderRouteConfig> EffectiveRouteFor(
        std::string_view spec, std::string_view provider_hint) const;

    Impl* impl_{nullptr};
  };

  class CatalogView : public ConstCatalogView {
   public:
    class PreparedModel {
     private:
      friend class CatalogView;
      explicit PreparedModel(const Impl* owner) : owner_(owner) {}
      const Impl* owner_;
      std::string provider_;
      std::string model_;
      std::optional<ModelInfo> info_;
    };

    // Resolve a choice without changing the default route. Activate it on the
    // same catalog after the caller has saved the selection.
    [[nodiscard]] pike::Result<PreparedModel> PrepareModel(
        std::string_view spec) const;
    void ActivateModel(PreparedModel choice) const;
    [[nodiscard]] pike::Result<std::optional<ModelInfo>> SelectModel(
        std::string_view spec) const;
    void SetScopedModels(std::vector<ScopedModel> scoped) const;

    // Asynchronously refreshes ready providers (or one provider when
    // `options.provider` is non-empty) with `record_trace = false`, ETag `304`
    // revalidation, TTL caching, and CancelToken + coroutine teardown RAII
    // cancellation. Broadcasts `CatalogUpdated` on change.
    [[nodiscard]] pike::Task<pike::Result<CatalogRefreshReport>> Refresh(
        CatalogRefreshOptions options = {}, pike::CancelToken token = {}) const;

    // Prepares headless execution readiness: 0ms warm cache, non-blocking
    // background ETag `304` revalidation when stale, bounded cold `/models`
    // probe when uncached and online, zero network I/O when offline, and an
    // actionable error when zero providers are ready.
    [[nodiscard]] pike::Task<pike::Status> PrepareForExecution(
        ExecCatalogOptions options = {}, pike::CancelToken token = {}) const;

    [[nodiscard]] CatalogSubscription SubscribeUpdated(
        std::function<void()> callback) const;

   private:
    friend class ModelRuntime;
    explicit CatalogView(Impl* impl) noexcept : ConstCatalogView(impl) {}
  };

  class ProviderAdminView {
   public:
    // Probes either a saved provider/preset or a candidate endpoint over the
    // shared `HttpClient` with `record_trace = false` and optional atomic cache
    // persistence.
    [[nodiscard]] pike::Task<pike::Result<ProviderProbeResult>> Probe(
        ProbeTarget target, ProbeOptions options = {},
        pike::CancelToken token = {}) const;

    // Atomically persists provider route/credential changes to disk (secret-
    // free `config.json`, `0600` Provider Credential Store), immediately hot-
    // reloads in-memory routing/catalog state, and broadcasts `CatalogUpdated`.
    // Fails with `ErrorCode::kInvalidArgument` on non-disk (`FromConfig` /
    // `CreateMock`) instances.
    [[nodiscard]] pike::Result<AddProviderResult> Add(
        const AddProviderRequest& request) const;
    [[nodiscard]] pike::Result<LoginProviderResult> Login(
        std::string_view name, std::string_view api_key) const;
    [[nodiscard]] pike::Result<LoginProviderResult> LoginOAuth(
        std::string_view name, const OAuthCredentialData& credential) const;
    [[nodiscard]] pike::Result<bool> Logout(std::string_view name) const;
    [[nodiscard]] pike::Result<RemoveProviderResult> Remove(
        std::string_view name) const;

    // Reloads the providers for the project at `cwd`. The session calls it when
    // its directory or the trust decision changes. Does nothing on non-disk
    // instances.
    [[nodiscard]] pike::Status SetProject(std::string cwd,
                                          bool project_trusted) const;

    // Does a configured provider use this environment name for a key or header?
    [[nodiscard]] bool UsesCredentialEnvironment(std::string_view name) const;

    // Resolves a static API key for `name` (evaluating `$VAR` and `!command`
    // values asynchronously and rejecting OAuth-only providers).
    [[nodiscard]] pike::Task<pike::Result<std::string>> ResolveApiKey(
        std::string_view name, pike::CancelToken token = {}) const;

    // Reloads disk config, `0600` credentials, and catalog cache in place with
    // optional remote refresh, broadcasting `CatalogUpdated`. Fails with
    // `ErrorCode::kInvalidArgument` on non-disk instances.
    [[nodiscard]] pike::Task<pike::Result<ReloadReport>> Reload(
        ReloadOptions options = {}, pike::CancelToken token = {}) const;

   private:
    friend class ModelRuntime;
    explicit ProviderAdminView(Impl* impl) noexcept : impl_(impl) {}
    Impl* impl_{nullptr};
  };

  // Disk-backed runtime reading `config.json`, `0600` Provider Credential
  // Store, and `model-catalog-cache.json` from explicit directory overrides or
  // XDG paths.
  [[nodiscard]] static pike::Result<ModelRuntime> Open(
      pike::HttpClient& http, OpenOptions options = {});

  // Pure in-memory runtime backed by `http` with zero implicit `config.json`
  // reads.
  [[nodiscard]] static ModelRuntime FromConfig(pike::HttpClient& http,
                                               RuntimeConfig config = {});

  // Pure offline deterministic runtime requiring no `HttpClient` or
  // `EventLoop`.
  [[nodiscard]] static ModelRuntime CreateMock(MockScript script = {});

  ~ModelRuntime();

  ModelRuntime(const ModelRuntime&) = delete;
  ModelRuntime& operator=(const ModelRuntime&) = delete;
  ModelRuntime(ModelRuntime&&) noexcept;
  ModelRuntime& operator=(ModelRuntime&&) noexcept;

  [[nodiscard]] InferenceView Inference() noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] ConstInferenceView Inference() const noexcept
      PIKE_LIFETIMEBOUND;
  [[nodiscard]] CatalogView Catalog() noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] ConstCatalogView Catalog() const noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] ProviderAdminView Providers() noexcept PIKE_LIFETIMEBOUND;

 private:
  friend void SetModelRuntimeTimerHooksForTests(ModelRuntime& runtime,
                                                pike::TimerHooks hooks);

  explicit ModelRuntime(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::ai
