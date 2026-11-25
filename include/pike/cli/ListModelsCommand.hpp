#pragma once

#include <optional>
#include <string_view>

namespace pike::cli {

// Implements `pike models [search]` table output (`provider`, `model`,
// `context`, `max-out`, `thinking`, `images`) with optional fuzzy search
// filtering.
[[nodiscard]] int RunListModels(
    std::optional<std::string_view> search_pattern = std::nullopt,
    bool offline = false);

}  // namespace pike::cli
