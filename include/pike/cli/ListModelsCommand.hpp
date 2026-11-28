#pragma once

#include "pike/support/EventLoop.hpp"

#include <optional>
#include <string>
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
[[nodiscard]] int RunListModels(const ListModelsOptions& options,
                                std::string* out = nullptr,
                                std::string* err = nullptr,
                                pike::EventLoop* external_loop = nullptr);

[[nodiscard]] inline int RunListModels(
    std::optional<std::string_view> search_pattern = std::nullopt,
    bool offline = false, bool refresh = false, bool all = false) {
  return RunListModels(ListModelsOptions{
      .search_pattern = search_pattern,
      .offline = offline,
      .refresh = refresh,
      .all = all,
  });
}

}  // namespace pike::cli
