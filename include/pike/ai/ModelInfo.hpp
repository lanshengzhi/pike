#pragma once

#include "pike/ai/Thinking.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

// Model catalog entry kind.
enum class ModelKind : std::uint8_t {
  kChat = 0,
  kClassifier,
  kImage,
};

[[nodiscard]] constexpr std::string_view ModelKindName(
    ModelKind kind) noexcept {
  switch (kind) {
    case ModelKind::kChat:
      return "chat";
    case ModelKind::kClassifier:
      return "classifier";
    case ModelKind::kImage:
      return "image";
  }
  return "chat";
}

[[nodiscard]] inline std::optional<ModelKind> ParseModelKind(
    std::string_view name) noexcept {
  using ai_detail::EqualsIgnoreCase;
  if (EqualsIgnoreCase(name, "chat")) {
    return ModelKind::kChat;
  }
  if (EqualsIgnoreCase(name, "classifier") ||
      EqualsIgnoreCase(name, "decision")) {
    return ModelKind::kClassifier;
  }
  if (EqualsIgnoreCase(name, "image")) {
    return ModelKind::kImage;
  }
  return std::nullopt;
}

enum class InputModality : std::uint8_t {
  kText = 0,
  kImage,
  kDocument,
};

[[nodiscard]] constexpr std::string_view InputModalityName(
    InputModality modality) noexcept {
  switch (modality) {
    case InputModality::kText:
      return "text";
    case InputModality::kImage:
      return "image";
    case InputModality::kDocument:
      return "document";
  }
  return "text";
}

[[nodiscard]] inline std::optional<InputModality> ParseInputModality(
    std::string_view name) noexcept {
  using ai_detail::EqualsIgnoreCase;
  if (EqualsIgnoreCase(name, "text")) {
    return InputModality::kText;
  }
  if (EqualsIgnoreCase(name, "image")) {
    return InputModality::kImage;
  }
  if (EqualsIgnoreCase(name, "document")) {
    return InputModality::kDocument;
  }
  return std::nullopt;
}

// Per-million-token USD rates advertised by the Model Gateway.
struct ModelPricing {
  double input_per_million{0.0};
  double output_per_million{0.0};
  double cache_read_per_million{0.0};
  double cache_write_per_million{0.0};
  // Optional 1h cache-write rate when advertised separately by the gateway;
  // defaults to `cache_write_per_million` when absent.
  std::optional<double> cache_write_1h_per_million{};

  [[nodiscard]] bool IsFree() const noexcept {
    return input_per_million == 0.0 && output_per_million == 0.0 &&
           cache_read_per_million == 0.0 && cache_write_per_million == 0.0 &&
           cache_write_1h_per_million.value_or(0.0) == 0.0;
  }

  bool operator==(const ModelPricing&) const = default;
};

// Best-effort prompt cache lifetimes in seconds for short and long retention
// tiers when advertised by the Model Gateway.
struct PromptCacheMetadata {
  std::optional<std::int64_t> short_ttl_seconds{};
  std::optional<std::int64_t> long_ttl_seconds{};
  bool operator==(const PromptCacheMetadata&) const = default;
};

// Recorded origin of a Model Catalog entry or metadata field.
enum class MetadataProvenance : std::uint8_t {
  kUnknown = 0,
  kDeclared,
  kDiscovered,
  kCached,
  kHeuristic,
};

[[nodiscard]] constexpr std::string_view MetadataProvenanceName(
    MetadataProvenance provenance) noexcept {
  switch (provenance) {
    case MetadataProvenance::kUnknown:
      return "unknown";
    case MetadataProvenance::kDeclared:
      return "declared";
    case MetadataProvenance::kDiscovered:
      return "discovered";
    case MetadataProvenance::kCached:
      return "cached";
    case MetadataProvenance::kHeuristic:
      return "heuristic";
  }
  return "unknown";
}

[[nodiscard]] inline std::optional<MetadataProvenance> ParseMetadataProvenance(
    std::string_view name) noexcept {
  using ai_detail::EqualsIgnoreCase;
  if (EqualsIgnoreCase(name, "unknown")) {
    return MetadataProvenance::kUnknown;
  }
  if (EqualsIgnoreCase(name, "declared")) {
    return MetadataProvenance::kDeclared;
  }
  if (EqualsIgnoreCase(name, "discovered")) {
    return MetadataProvenance::kDiscovered;
  }
  if (EqualsIgnoreCase(name, "cached")) {
    return MetadataProvenance::kCached;
  }
  if (EqualsIgnoreCase(name, "heuristic")) {
    return MetadataProvenance::kHeuristic;
  }
  return std::nullopt;
}

// Rich Model Catalog entry describing capabilities, limits, and optional
// pricing/cache metadata.
struct ModelInfo {
  std::string id{};
  std::string name{};
  std::string provider{};
  ModelKind kind{ModelKind::kChat};
  std::vector<InputModality> input_modalities{InputModality::kText};
  std::vector<ThinkingLevel> reasoning_levels{};
  std::int64_t context_window{0};
  std::int64_t max_output_tokens{0};
  std::optional<ModelPricing> pricing{};
  std::optional<PromptCacheMetadata> prompt_cache{};
  MetadataProvenance provenance{MetadataProvenance::kUnknown};
  MetadataProvenance input_modalities_provenance{MetadataProvenance::kUnknown};
  MetadataProvenance context_window_provenance{MetadataProvenance::kUnknown};
  MetadataProvenance pricing_provenance{MetadataProvenance::kUnknown};
  MetadataProvenance reasoning_provenance{MetadataProvenance::kUnknown};

  [[nodiscard]] bool SupportsModality(InputModality modality) const noexcept {
    for (const InputModality entry : input_modalities) {
      if (entry == modality) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] bool SupportsImageInput() const noexcept {
    return SupportsModality(InputModality::kImage);
  }

  [[nodiscard]] bool SupportsDocumentInput() const noexcept {
    return SupportsModality(InputModality::kDocument);
  }

  [[nodiscard]] bool SupportsReasoning() const noexcept {
    return MaxThinkingLevel() != ThinkingLevel::kOff;
  }

  [[nodiscard]] ThinkingLevel MaxThinkingLevel() const noexcept {
    ThinkingLevel best = ThinkingLevel::kOff;
    for (const ThinkingLevel level : reasoning_levels) {
      if (static_cast<std::uint8_t>(level) > static_cast<std::uint8_t>(best)) {
        best = level;
      }
    }
    return best;
  }

  [[nodiscard]] ThinkingLevel ClampThinking(
      ThinkingLevel requested) const noexcept {
    return ClampThinkingLevel(requested, reasoning_levels);
  }

  bool operator==(const ModelInfo&) const = default;
};

}  // namespace pike::ai
