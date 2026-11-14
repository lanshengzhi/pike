#pragma once

#include "pike/ai/ModelMessage.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pike::ai {

struct SamplingParameters {
  std::optional<double> temperature{};
  std::optional<std::int32_t> max_tokens{};
};

// Standardized, product-neutral model input sent to a Provider Adapter.
// Session history types never appear here (see ADR-0004).
struct InferenceRequest {
  std::string model{};
  std::string system{};
  std::vector<ModelMessage> messages{};
  SamplingParameters sampling{};
};

}  // namespace pike::ai
