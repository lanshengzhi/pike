#pragma once

#include "pike/agents/AgentPool.hpp"

namespace pike::cli {

using AgentsOptions = pike::agents::AgentPoolOptions;

// Reads independent agent tasks as JSONL from stdin and writes one agent_result
// JSON object per task to stdout.
int RunAgentsMode(const AgentsOptions& options);

}  // namespace pike::cli
