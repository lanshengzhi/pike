#include "pike/ai/Catalog.hpp"

namespace pike::ai {

const ModelInfo* ResolveModel(const Catalog& catalog,
                                     std::string_view model) noexcept {
  const std::string_view wanted = model.empty() ? std::string_view{catalog.default_model} : model;
  if (!wanted.empty()) {
    for (const auto& endpoint : catalog.models) {
      if (endpoint.id == wanted) return &endpoint;
    }
    return nullptr;
  }
  return catalog.models.empty() ? nullptr : &catalog.models.front();
}

}  // namespace pike::ai
