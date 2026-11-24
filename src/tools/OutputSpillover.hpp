#pragma once

#include "pike/tools/ToolPipeline.hpp"

#include <string_view>

namespace pike::tools::detail {

// Applies >16 KiB (or `config.spillover_threshold_bytes`) artifact spillover
// when `config.artifacts_dir` is non-empty. Writes `raw_output` to
// `<artifacts_dir>/<session_id>/<call_id>.log`, populates
// `outcome.spilled_output_path` and `outcome.raw_byte_size`, and replaces
// `outcome.content` with 6 KiB head + omission notice + 6 KiB tail.
void MaybeSpillToolOutput(ToolOutcome& outcome, std::string_view raw_output,
                          const ToolPipeline::Config& config,
                          std::string_view session_id);

}  // namespace pike::tools::detail
