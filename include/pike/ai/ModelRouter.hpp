#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/support/HttpClient.hpp"

#include <cstdint>
#include <map>
#include <memory>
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
  std::map<std::string, std::string> extra_headers{};
  std::vector<ModelInfo> extra_models{};
};

// Offline built-in model catalog with context windows, output limits,
// modalities, reasoning capabilities, and pricing so `pike models`, `/model`,
// thinking clamping, and cost computation work 100% offline with zero daemon.
[[nodiscard]] const std::vector<ModelInfo>& BuiltinCatalog();

// Zero-daemon multi-provider router dispatching `<provider>/<model>` (or bare
// catalog model IDs) to `AnthropicAdapter`, `OpenAiResponsesAdapter`,
// `GeminiAdapter`, or `OpenAiCompatAdapter` with lazy API key resolution on
// stream dispatch (ADR-0001).
class ModelRouter final : public ProviderAdapter {
 public:
  struct Config {
    std::map<std::string, ProviderRouteConfig> providers{};
    std::string default_provider{};
    std::string default_model{"anthropic/claude-sonnet-4-5"};
    std::vector<ModelInfo> catalog_overrides{};
  };

  ModelRouter(pike::HttpClient& http, Config config);
  explicit ModelRouter(pike::HttpClient& http);
  ~ModelRouter() override;

  ModelRouter(const ModelRouter&) = delete;
  ModelRouter& operator=(const ModelRouter&) = delete;
  ModelRouter(ModelRouter&&) noexcept;
  ModelRouter& operator=(ModelRouter&&) noexcept;

  [[nodiscard]] std::string_view ActiveProvider() const noexcept;
  [[nodiscard]] std::string_view ActiveModel() const noexcept;

  [[nodiscard]] pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, EventCallback on_event,
      CompletionCallback on_complete) override;

  bool Cancel(pike::OpId op) override;
  bool CancelActive() override;
  void SetSessionAffinity(std::string_view session_id) override;
  [[nodiscard]] pike::Result<void> ValidateModel(
      std::string_view model) const override;
  [[nodiscard]] pike::Result<void> SelectModel(std::string_view model) override;
  [[nodiscard]] std::optional<ModelInfo> ResolveModel(
      std::string_view model) const override;
  [[nodiscard]] std::vector<ModelInfo> CatalogModels() const override;
  [[nodiscard]] pike::AsyncOp StartRefreshCatalog(
      CatalogRefreshCallback on_complete) override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::ai
