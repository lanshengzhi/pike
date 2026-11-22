#pragma once

#include <optional>
#include <string_view>

namespace pike::cli {

// Implements `--list-models [search]` matching pi's CLI table layout
// (`provider`, `model`, `context`, `max-out`, `thinking`, `images`) with
// optional fuzzy search filtering.
[[nodiscard]] int RunListModels(
    std::optional<std::string_view> search_pattern = std::nullopt,
    bool offline = false);

}  // namespace pike::cli
