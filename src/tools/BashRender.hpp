#pragma once

#include "BashKernelTypes.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace pike::tools::bash_kernel {

// Canonical `snake_case` wire name for `ExecutionStop`.
[[nodiscard]] std::string_view ExecutionStopName(
    const ExecutionStop& stop) noexcept;

// Maps a `ProcDriver::Outcome` (plus optional timeout/abort overrides for
// foreground and background execution) into a closed `ExecutionStop`.
[[nodiscard]] ExecutionStop MapProcOutcomeToExecutionStop(
    const pike::ProcDriver::Outcome& outcome,
    std::optional<std::uint64_t> timeout_ms = std::nullopt,
    bool force_timed_out = false, bool force_aborted = false);

// Builds the strictly body-free `BashDetailsWire` projection for an outcome.
[[nodiscard]] BashDetailsWire BuildDetailsWire(const BashOutcome& outcome);

// Serializes `BuildDetailsWire(outcome)` to compact JSON for
// `ToolOutcome::structured_json` -> `ToolExecutionRecord::details_json`.
[[nodiscard]] pike::Result<std::string> RenderStructuredJson(
    const BashOutcome& outcome);

// Stage 5 (Project): Projects `BashOutcome` into the model-facing `ToolOutcome`
// (zero-noise exit-0, bottom-anchored natural status with `kToolRenderedBody`
// on failures, `kFrameworkPrefix` on `SpawnFailed`, and body-free
// `structured_json` on every outcome).
[[nodiscard]] ToolOutcome RenderBashToolOutcome(const ToolCallRequest& request,
                                                const BashOutcome& outcome);

// Renders a `bash_stop` tool response from a completed (just-stopped or
// already-finished) Background Job, preserving body-free `BashDetailsWire`.
[[nodiscard]] ToolOutcome RenderBashStopToolOutcome(
    const ToolCallRequest& request, const BackgroundJobCompleted& completed,
    bool already_finished);

}  // namespace pike::tools::bash_kernel
