#pragma once

#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/Thinking.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

// Prompt-cache retention policy requested on an Inference Request.
enum class CacheRetention : std::uint8_t {
  kNone = 0,
  kShort,
  kLong,
};

[[nodiscard]] constexpr std::string_view CacheRetentionName(
    CacheRetention retention) noexcept {
  switch (retention) {
    case CacheRetention::kNone:
      return "none";
    case CacheRetention::kShort:
      return "short";
    case CacheRetention::kLong:
      return "long";
  }
  return "short";
}

[[nodiscard]] inline std::optional<CacheRetention> ParseCacheRetention(
    std::string_view name) noexcept {
  using ai_detail::EqualsIgnoreCase;
  if (EqualsIgnoreCase(name, "none")) {
    return CacheRetention::kNone;
  }
  if (EqualsIgnoreCase(name, "short")) {
    return CacheRetention::kShort;
  }
  if (EqualsIgnoreCase(name, "long")) {
    return CacheRetention::kLong;
  }
  return std::nullopt;
}

// Routing-key scope for OpenAI `prompt_cache_key` projection.
enum class PromptCacheScope : std::uint8_t {
  kPrefix = 0,
  kSession,
  kOff,
};

[[nodiscard]] constexpr std::string_view PromptCacheScopeName(
    PromptCacheScope scope) noexcept {
  switch (scope) {
    case PromptCacheScope::kPrefix:
      return "prefix";
    case PromptCacheScope::kSession:
      return "session";
    case PromptCacheScope::kOff:
      return "off";
  }
  return "prefix";
}

[[nodiscard]] inline std::optional<PromptCacheScope> ParsePromptCacheScope(
    std::string_view name) noexcept {
  using ai_detail::EqualsIgnoreCase;
  if (EqualsIgnoreCase(name, "prefix")) {
    return PromptCacheScope::kPrefix;
  }
  if (EqualsIgnoreCase(name, "session")) {
    return PromptCacheScope::kSession;
  }
  if (EqualsIgnoreCase(name, "off")) {
    return PromptCacheScope::kOff;
  }
  return std::nullopt;
}

// Provider-neutral prompt-cache breakpoint plan computed by ContextCompiler
// and projected onto provider-native cache primitives (e.g., Anthropic
// `cache_control` breakpoints and OpenAI `prompt_cache_key`).
struct CachePlan {
  CacheRetention retention{CacheRetention::kShort};
  bool cache_system{true};
  bool cache_tools{true};
  std::vector<std::size_t> message_breakpoints{};
  // Deterministic sticky-routing identifier projected onto OpenAI
  // `prompt_cache_key` (empty omits `prompt_cache_key`).
  std::string routing_key{};
  // Optional session-level routing-scope override; when engaged, overrides the
  // provider route's configured `prompt_cache_scope` for this request.
  std::optional<PromptCacheScope> scope_override{};

  bool operator==(const CachePlan&) const = default;
};

struct SamplingParameters {
  std::optional<double> temperature{};
  std::optional<std::int32_t> max_tokens{};

  bool operator==(const SamplingParameters&) const = default;
};

// Declarative wire-compatibility overrides resolved from provider/model config
// and threaded into protocol adapters.
enum class ToolUpdateMode { kSnapshot, kAdditions, kChanges };
struct ProviderCompat {
  // "" (default) | "max_tokens" | "max_completion_tokens"
  std::string max_tokens_field{};
  // "" (default "openai") | "openai" | "openrouter" | "deepseek" | "qwen" |
  // "zai" | "none"
  std::string thinking_format{};
  std::optional<bool> supports_developer_role{};
  std::optional<bool> supports_store{};
  std::optional<bool> supports_usage_in_streaming{};
  // "" (default "none") | "none" | "anthropic"
  std::string cache_control_format{};
  std::optional<bool> force_adaptive_thinking{};
  // Responses gateways opt in to "additions" or "changes". Unknown values use
  // snapshots.
  std::optional<ToolUpdateMode> tool_updates{};

  bool operator==(const ProviderCompat&) const = default;
};

[[nodiscard]] inline ProviderCompat MergeProviderCompat(
    const ProviderCompat& base, const ProviderCompat& override_compat) {
  ProviderCompat out = base;
  if (override_compat.tool_updates)
    out.tool_updates = override_compat.tool_updates;
  if (!override_compat.max_tokens_field.empty()) {
    out.max_tokens_field = override_compat.max_tokens_field;
  }
  if (!override_compat.thinking_format.empty()) {
    out.thinking_format = override_compat.thinking_format;
  }
  if (override_compat.supports_developer_role.has_value()) {
    out.supports_developer_role = override_compat.supports_developer_role;
  }
  if (override_compat.supports_store.has_value()) {
    out.supports_store = override_compat.supports_store;
  }
  if (override_compat.supports_usage_in_streaming.has_value()) {
    out.supports_usage_in_streaming =
        override_compat.supports_usage_in_streaming;
  }
  if (!override_compat.cache_control_format.empty()) {
    out.cache_control_format = override_compat.cache_control_format;
  }
  if (override_compat.force_adaptive_thinking.has_value()) {
    out.force_adaptive_thinking = override_compat.force_adaptive_thinking;
  }
  return out;
}

// Product-neutral descriptor of one tool the model may call. `parameters_json`
// holds a complete JSON Schema object for function-calling arguments;
// `openai_lark_grammar`, when present, enables grammar-constrained freeform
// custom-tool input on supporting OpenAI Responses Provider Adapters.
struct ToolSchema {
  std::string name{};
  std::string description{};
  std::string parameters_json{};
  std::optional<std::string> openai_lark_grammar{};
  bool operator==(const ToolSchema&) const = default;
};

// Structured JSON Schema constraint encoded natively across all four protocol
// adapters (OpenAI Responses `text.format`, OpenAI Chat Completions
// `response_format`, Gemini `generationConfig.responseJsonSchema`, Anthropic
// `output_config.format`).
struct OutputSchema {
  std::string name{};
  std::string json_schema{};
  bool strict{true};
  bool operator==(const OutputSchema&) const = default;
};

// Standardized, product-neutral model input sent to a Provider Adapter.
// Session history types never appear here.
struct InferenceRequest {
  std::string model{};
  // Directory-independent instructions covered by the system cache breakpoint.
  std::string system{};
  // Per-run context placed after the cacheable (system, tools) prefix so all
  // four wire protocols keep system instructions and tool schemas
  // byte-identical across working directories and subagents. Anthropic
  // projects this as an uncached trailing system block, OpenAI Responses emits
  // a leading developer input item, and Gemini / OpenAI Chat Completions
  // prepend it to the leading user turn without including it in routing keys.
  std::string system_suffix{};
  std::vector<ModelMessage> messages{};
  SamplingParameters sampling{};
  // Caller's estimate of the input size; 0 when it has none. With it, a request
  // that must state an output limit and has no `sampling.max_tokens` asks for
  // all the output that the model has and the context window leaves room for.
  std::size_t input_tokens_estimate{0};
  // Tool descriptors advertised for this request; empty when tool-less.
  std::vector<ToolSchema> tools{};
  // Consecutive suffixes of tools, anchored before the indicated message.
  // A removal or redefinition folds previous changes into the base snapshot.
  struct ToolAddition {
    std::size_t message_index{};
    std::size_t first_tool{};
    bool operator==(const ToolAddition&) const = default;
  };
  std::vector<ToolAddition> tool_additions{};
  std::string tool_prefix_key{};
  // Native changes require the original declarations, including withdrawals.
  struct ToolChange {
    std::size_t message_index{};
    std::vector<ToolSchema> added{};
    std::vector<std::string> removed{};
  };
  std::vector<ToolSchema> initial_tools{};
  std::vector<ToolChange> tool_changes{};
  // Unified thinking level clamped against the routed model's capabilities.
  ThinkingLevel thinking{ThinkingLevel::kOff};
  // Optional token-budget overrides for budget-based reasoning models.
  ThinkingBudgets thinking_budgets{};
  // Stable session correlation key used for deterministic prompt-cache routing.
  std::string session_id{};
  // Monotonic prefix cache plan computed by ContextCompiler.
  CachePlan cache{};
  // Resolved limits of the routed model; 0 when unknown.
  std::int64_t context_window{0};
  std::int64_t max_output_tokens{0};
  // Resolved wire-compatibility overrides (provider -> model -> request).
  ProviderCompat compat{};
  // Optional structured JSON Schema output constraint.
  std::optional<OutputSchema> output_schema{};
};

}  // namespace pike::ai
