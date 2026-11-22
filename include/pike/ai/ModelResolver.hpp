#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/Thinking.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

// One resolved model entry in a model-cycling scope (`--models` /
// `enabledModels`), optionally carrying a pinned thinking level from
// `<pattern>:<thinking>`.
struct ScopedModel {
  ModelInfo model{};
  std::optional<ThinkingLevel> thinking_level{};

  bool operator==(const ScopedModel&) const = default;
};

struct CliModelResolution {
  std::optional<ModelInfo> model{};
  std::optional<ThinkingLevel> thinking_level{};
  std::string warning{};
  std::string error{};
};

struct ModelScopeResolution {
  std::vector<ScopedModel> scoped_models{};
  std::vector<std::string> warnings{};
};

// Resolves a single CLI `--model <pattern>[:<thinking>]` selector against the
// available chat models, matching pi's model-resolver.ts:
//   - exact id or `provider/id` (case-insensitive)
//   - fuzzy substring match on id or display name (preferring aliases over
//     dated `-YYYYMMDD` versions, then lexicographically latest)
//   - optional `:<thinking>` shorthand split only when the full text does not
//     match a literal model id (e.g. `qwen/qwen3-coder:exacto`).
[[nodiscard]] CliModelResolution ResolveCliModel(
    std::string_view pattern, std::span<const ModelInfo> models,
    std::optional<ThinkingLevel> explicit_thinking = std::nullopt);

// Resolves `--models <patterns>` / `enabledModels` patterns (supporting globs
// `*`, `?`, `[...]` against `<provider>/<id>` and `<id>`, exact/fuzzy matches,
// and optional `:<thinking>` suffixes). Deduplicates models while preserving
// first-seen order.
[[nodiscard]] ModelScopeResolution ResolveModelScope(
    std::span<const std::string> patterns, std::span<const ModelInfo> models);

// Case-insensitive fuzzy subsequence / substring filter matching pi's
// `--list-models [search]` over `"<provider> <id>"`.
[[nodiscard]] std::vector<ModelInfo> FuzzyFilterModels(
    std::span<const ModelInfo> models, std::string_view search_query);

// Returns the ordered list of selectable thinking levels for `model`
// (always starting with kOff, followed by supported reasoning levels).
[[nodiscard]] std::vector<ThinkingLevel> AvailableThinkingLevels(
    const std::optional<ModelInfo>& model);

// Formats a token count concisely for `--list-models` (`200000` -> `"200K"`,
// `1000000` -> `"1M"`).
[[nodiscard]] std::string FormatTokenCount(std::int64_t count);

}  // namespace pike::ai
