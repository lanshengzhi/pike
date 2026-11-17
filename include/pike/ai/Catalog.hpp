#pragma once

#include "pike/ai/ModelInfo.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

// A snapshot of models served by one magpie gateway.
struct Catalog {
  std::vector<ModelInfo> models{};
  std::string default_model{};
  std::string base_url{};
  std::string api_key{};
};

[[nodiscard]] const ModelInfo* ResolveModel(const Catalog& catalog,
                                            std::string_view model) noexcept;

}  // namespace pike::ai
