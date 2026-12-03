#pragma once

#include <optional>
#include <string_view>

namespace pike::cli {

struct ListModelsOptions {
  std::optional<std::string_view> search_pattern{};
  bool offline{false};
  bool refresh{false};
  bool all{false};
};

// Implements `pike --list-models [search] [--offline] [--refresh] [--all]`
// table output (`provider`, `model`, `context`, `max-out`, `thinking`,
// `images`, `source`) through the discovered `ModelCatalog` engine.
[[nodiscard]] int RunListModels(const ListModelsOptions& options);

}  // namespace pike::cli
