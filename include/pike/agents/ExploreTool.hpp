#pragma once

#include "pike/agents/AgentPool.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>

namespace pike::agents {

struct ExploreToolConfig {
  AgentPoolOptions pool_options{};
  ExploreOptions explore_options{};
  std::size_t max_queries{8};
  std::size_t max_chars_per_branch{kDefaultExploreSummaryMaxBranchChars};
};

// Builds an opt-in (`default_active = false`), strictly read-only
// (`read_only = true`) DynamicTool named `explore_parallel` that executes
// independent read-only exploration branches via AgentPool::StartReadOnlyFanOut
// on the caller's EventLoop without calling EventLoop::RunUntil() re-entrantly.
// Callers must keep `loop` and `models` alive for the lifetime of the returned
// tool and any in-flight tool calls.
[[nodiscard]] pike::tools::DynamicTool MakeExploreParallelTool(
    pike::EventLoop& loop, pike::ai::ModelRuntime& models,
    ExploreToolConfig config = {});

}  // namespace pike::agents
