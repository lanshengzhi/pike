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
#include <vector>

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
  // Operator-declared models keyed by provider name (`declared` tier).
  std::map<std::string, std::vector<DeclaredModelEntry>> declared_models{};
  std::string default_provider{};
  std::string default_model{};
  // Default `--models` / `enabled_models` scope patterns.
  std::vector<std::string> enabled_models{};
  // Absolute path to `model-catalog-cache.json` (empty disables disk I/O).
  std::string cache_path{};
  std::chrono::seconds cache_ttl{kDefaultCacheTtl};
  // Injectable Unix-seconds clock for deterministic TTL testing.
  std::function<std::int64_t()> clock{};
  bool auto_load_cache{true};
  bool offline{false};
  // EventLoop-driven millisecond stream idle timeout (0 disables the
  // EventLoop guard and leaves libcurl's default transport timeout active).
  std::chrono::milliseconds idle_timeout{0};
  // Per-transfer HTTP timeouts and SSE/tool-argument overflow cap.
  std::chrono::milliseconds connect_timeout{10'000};
  std::chrono::milliseconds total_timeout{300'000};
  std::size_t max_sse_buffer_bytes{pike::SseParser::kDefaultMaxBufferBytes};
};

// Single concrete deep runtime module in `pike_ai` owning wire-protocol
// inference dispatch, stream idle-timeout enforcement, four-tier Model Catalog
// assembly, ETag/TTL disk caching, model/thinking selection, and deterministic
// offline mock execution (GLOSSARY: Model Runtime; ADR-0007, ADR-0008).
class ModelRuntime {
 public:
  static constexpr std::chrono::seconds kDefaultCacheTtl =
      pike::ai::RuntimeConfig::kDefaultCacheTtl;

  using EventCallback = std::function<void(const StreamEvent&)>;
  using ClockFn = std::function<std::int64_t()>;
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
        std::string_view active_model, ThinkingLevel active_thinking,
        bool backward = false) const;
    [[nodiscard]] std::optional<ThinkingLevel> PlanThinkingCycle(
        std::string_view active_model, ThinkingLevel active_thinking) const;

   private:
    friend class ModelRuntime;
    friend class CatalogView;
    explicit ConstCatalogView(const Impl* impl) noexcept : impl_(impl) {}
    const Impl* impl_{nullptr};
  };

  class CatalogView {
   public:
    // Implicit const narrowing.
    // NOLINTNEXTLINE(google-explicit-constructor,cppcoreguidelines-explicit-constructor)
    operator ConstCatalogView() const noexcept {
      return ConstCatalogView{impl_};
    }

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
    [[nodiscard]] std::vector<ThinkingLevel> AvailableThinkingLevels(
        std::string_view model) const;
    [[nodiscard]] std::vector<ModelInfo> FilterModels(
        std::string_view query) const;
    [[nodiscard]] bool HasReadyProvider() const noexcept;
    [[nodiscard]] bool IsOffline() const noexcept;
    [[nodiscard]] bool HasProviderCache(std::string_view provider) const;
    [[nodiscard]] bool IsProviderCacheStale(std::string_view provider) const;
    [[nodiscard]] CacheLoadReport LastCacheLoadReport() const;

    [[nodiscard]] pike::Result<std::optional<ModelInfo>> SelectModel(
        std::string_view spec) const;
    [[nodiscard]] pike::Result<ResolvedSelection> ResolveSelection(
        const SelectionSpec& spec) const;
    [[nodiscard]] std::vector<ScopedModel> ScopedModels() const;
    void SetScopedModels(std::vector<ScopedModel> scoped) const;
    [[nodiscard]] std::optional<ModelCyclePlan> PlanModelCycle(
        std::string_view active_model, ThinkingLevel active_thinking,
        bool backward = false) const;
    [[nodiscard]] std::optional<ThinkingLevel> PlanThinkingCycle(
        std::string_view active_model, ThinkingLevel active_thinking) const;

    // Asynchronously refreshes ready providers (or one provider when
    // `options.provider` is non-empty) with `record_trace = false`, ETag `304`
    // revalidation, TTL caching, and CancelToken + coroutine teardown RAII
    // cancellation. Broadcasts `CatalogUpdated` on change.
    [[nodiscard]] pike::Task<pike::Result<CatalogRefreshReport>> Refresh(
        CatalogRefreshOptions options = {}, pike::CancelToken token = {}) const;

    [[nodiscard]] CatalogSubscription SubscribeUpdated(
        std::function<void()> callback) const;

   private:
    friend class ModelRuntime;
    explicit CatalogView(Impl* impl) noexcept : impl_(impl) {}
    Impl* impl_{nullptr};
  };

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

 private:
  explicit ModelRuntime(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::ai
