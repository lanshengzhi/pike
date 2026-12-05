#pragma once

#include "pike/frontend/SessionChannel.hpp"

#include <cstddef>

namespace pike::cli {

struct AgentsOptions {
  pike::frontend::SessionChannel::Options runtime{};
  std::size_t max_concurrency{4};
};

// Reads independent agent tasks as JSONL from stdin and writes one agent_result
// JSON object per task to stdout.
int RunAgentsMode(const AgentsOptions& options);

}  // namespace pike::cli
