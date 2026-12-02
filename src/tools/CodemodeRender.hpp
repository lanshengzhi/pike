#pragma once

#include "CodemodeProtocol.hpp"
#include "pike/tools/ToolPipeline.hpp"

namespace pike::tools::codemode {

// Projects a normalized Script Execution result into a ToolOutcome with
// body-free CodemodeDetailsWire structured metadata and
// ToolErrorPresentation::kToolRenderedBody on failure.
[[nodiscard]] ToolOutcome RenderScriptOutcome(const ToolCallRequest& request,
                                              const ScriptRunResult& result);

}  // namespace pike::tools::codemode
