#pragma once

#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/Thinking.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pike::ai {

struct SamplingParameters {
  std::optional<double> temperature{};
  std::optional<std::int32_t> max_tokens{};
};

// Product-neutral descriptor of one tool the model may call, in JSON-Schema
// shape (OpenAI function-calling compatible). `parameters_json` holds a
// complete JSON Schema object for the arguments.
struct ToolSchema {
  std::string name{};
  std::string description{};
  std::string parameters_json{};
};

// Standardized, product-neutral model input sent to a Provider Adapter.
// Session history types never appear here (see ADR-0004).
struct InferenceRequest {
  std::string model{};
  std::string system{};
  std::vector<ModelMessage> messages{};
  SamplingParameters sampling{};
  // Tool descriptors advertised for this request; empty when the run is
  // tool-less.
  std::vector<ToolSchema> tools{};
  // Unified thinking level. The Model Runtime lowers this to the routed
  // model's capability before dispatch; adapters only translate the level.
  ThinkingLevel thinking{ThinkingLevel::kOff};
};

}  // namespace pike::ai
