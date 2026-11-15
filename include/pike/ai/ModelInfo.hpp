#pragma once

#include "pike/ai/Thinking.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace pike::ai {

// Provider protocol family of a routed model endpoint.
enum class ModelApi : std::uint8_t {
  kOpenAiCompat = 0,
  kAnthropic,
};

[[nodiscard]] constexpr std::string_view ModelApiName(
    ModelApi api) noexcept {
  switch (api) {
    case ModelApi::kOpenAiCompat:
      return "openai";
    case ModelApi::kAnthropic:
      return "anthropic";
  }
  return "openai";
}

[[nodiscard]] inline std::optional<ModelApi> ParseModelApi(
    std::string_view name) noexcept {
  using thinking_detail::EqualsIgnoreCase;
  if (EqualsIgnoreCase(name, "openai") ||
      EqualsIgnoreCase(name, "openai_compat") ||
      EqualsIgnoreCase(name, "openai-compatible") ||
      EqualsIgnoreCase(name, "chat_completions") ||
      EqualsIgnoreCase(name, "chat-completions")) {
    return ModelApi::kOpenAiCompat;
  }
  if (EqualsIgnoreCase(name, "anthropic") ||
      EqualsIgnoreCase(name, "anthropic_messages") ||
      EqualsIgnoreCase(name, "anthropic-messages") ||
      EqualsIgnoreCase(name, "messages")) {
    return ModelApi::kAnthropic;
  }
  return std::nullopt;
}

// Reasoning capability of one model endpoint. `max_level` is the highest
// unified thinking level the endpoint accepts; `wire_format` selects the
// provider parameter. A requested level above max_level is clamped by the
// Model Runtime unless `allow_downgrade` is false, in which case the request
// is rejected with kInvalidArgument.
struct ThinkingCapability {
  ThinkingLevel max_level{ThinkingLevel::kOff};
  ThinkingWireFormat wire_format{ThinkingWireFormat::kNone};
  bool allow_downgrade{true};
  bool operator==(const ThinkingCapability&) const = default;
};

// Stable, product-neutral description of one routable model. Routing keys on
// `id`; `endpoint` is the provider base URL and `auth_ref` names the
// environment variable a credential came from (never the secret itself).
// context_window/max_output are exposed to session compaction but are not
// enforced by the AI layer.
struct ModelInfo {
  std::string id{};
  ModelApi api{ModelApi::kOpenAiCompat};
  std::string endpoint{};
  std::string auth_ref{};
  std::int64_t context_window{0};
  std::int64_t max_output{0};
  ThinkingCapability thinking{};
  // True when the OpenAI-compatible endpoint is a Local LLM Router and needs
  // the Session Affinity correlation header.
  bool router{false};
  bool operator==(const ModelInfo&) const = default;
};

}  // namespace pike::ai
