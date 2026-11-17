#pragma once

#include "pike/ai/Thinking.hpp"

#include <cstdint>
#include <string>

namespace pike::ai {

struct ThinkingCapability {
  ThinkingLevel max_level{ThinkingLevel::kOff};
  bool operator==(const ThinkingCapability&) const = default;
};

// Model limits used by session compaction and thinking selection.
struct ModelInfo {
  std::string id{};
  std::int64_t context_window{0};
  std::int64_t max_output{0};
  ThinkingCapability thinking{};
  bool operator==(const ModelInfo&) const = default;
};

}  // namespace pike::ai
