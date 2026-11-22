#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools::detail {

inline constexpr std::size_t kDefaultToolSearchLimit = 8;

struct ToolSearchDocument {
  std::string name{};
  // Description, schema descriptions, and property names.
  std::string text{};
  // Namespace name, description, and instructions.
  std::string namespace_text{};
};

struct ToolSearchMatch {
  std::string name{};
  double score{0.0};
};

// Identifier-aware tokenization matching pi's tool-search/tool.ts:
// splits camelCase / PascalCase / punctuation, lowercases, drops English stop
// words, and applies simple singular stemming.
[[nodiscard]] std::vector<std::string> TokenizeToolSearch(
    std::string_view text);

// Extracts searchable text (description + recursive schema property names and
// descriptions) for BM25 indexing.
[[nodiscard]] ToolSearchDocument CreateToolSearchDocument(
    std::string_view name, std::string_view description,
    std::string_view parameters_json, std::string_view namespace_name = {},
    std::string_view namespace_description = {},
    std::string_view namespace_instructions = {});

// Okapi BM25 ranker matching pi's Bm25Ranker (exact name match > coverage >
// BM25 score + full local-name bonus; ties preserve document order).
[[nodiscard]] std::vector<ToolSearchMatch> RankToolSearch(
    std::string_view query, const std::vector<ToolSearchDocument>& documents,
    std::size_t limit = kDefaultToolSearchLimit, double k1 = 1.2,
    double b = 0.75);

// Converts any tool name to a valid JS identifier (replacing characters outside
// [A-Za-z0-9_$] with '_', prefixing '_' if starting with a digit).
[[nodiscard]] std::string ToCodemodeIdentifier(std::string_view name);

// Wildcard matcher where '*' matches any sequence of characters (used by
// --tools, --exclude-tools, and MCP toolExposure).
[[nodiscard]] bool MatchesToolPattern(std::string_view pattern,
                                      std::string_view name) noexcept;

}  // namespace pike::tools::detail
