#pragma once

#include "BashSpill.hpp"
#include "CodemodeProtocol.hpp"
#include "pike/tools/ToolPipeline.hpp"

namespace pike::tools::codemode {

struct CodemodeRenderOptions {
  bash_kernel::BashBudget output_budget{};
  bash_kernel::RollingSpillConfig spill_config{};
};

// Projects a normalized Script Execution result into a ToolOutcome with
// Read Budget-aligned head+tail shaping, session-scoped Output Spill,
// body-free CodemodeDetailsWire structured metadata, and
// ToolErrorPresentation::kToolRenderedBody on failure.
[[nodiscard]] ToolOutcome RenderScriptOutcome(
    const ToolCallRequest& request, const ScriptRunResult& result,
    const CodemodeRenderOptions& options = {});

}  // namespace pike::tools::codemode
