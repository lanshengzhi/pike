#pragma once

#include "pike/ai/InferenceRequest.hpp"

#include <cstddef>
#include <optional>

namespace pike::session {

// Policy parameters for epoch-quantized causal dead-observation pruning.
// During normal turns below the pressure watermark or between epoch
// boundaries, pruning stays inactive or holds a frozen cutoff frontier so the
// upstream KV-cache prefix remains byte-identical.
struct ObservationMaskingConfig {
  bool enabled{true};
  // Number of most recent assistant turns whose tool results are kept verbatim.
  std::size_t keep_recent_turns{6};
  // Quantization step (in assistant turns) for advancing the mask frontier.
  // Values <= 1 advance every turn; values > 1 freeze the cutoff in multiples
  // of `epoch_step_turns` so intermediate turns never mutate earlier messages.
  std::size_t epoch_step_turns{12};
  // Absolute soft token trigger; 0 disables the soft trigger and relies solely
  // on `trigger_ratio * context_window_tokens`.
  std::size_t soft_trigger_tokens{64'000};
  // Context-pressure watermark as a fraction of `context_window_tokens`
  // (e.g., 0.75 = activate once estimated tokens reach >= 75% of the window).
  double trigger_ratio{0.75};
  // Minimum aggregate bytes saved across candidates before committing mutations
  // when `active_override` is not engaged; 0 disables the net-savings gate.
  std::size_t min_batch_saved_bytes{32'768};
  // General stale tool-result text body byte threshold before masking.
  std::size_t min_mask_bytes{4'096};
  // Threshold for `read` outputs whose target path was subsequently modified
  // by a succeeding non-error `edit` or `write`.
  std::size_t min_superseded_read_bytes{512};
  // Threshold for `bash` outputs followed by at least one later `bash`
  // execution.
  std::size_t min_superseded_bash_bytes{2'048};

  bool operator==(const ObservationMaskingConfig&) const = default;
};

// Summary telemetry from one `MaskStaleToolOutputs` pass.
struct ObservationMaskingResult {
  bool active{false};
  std::size_t masked_count{0};
  std::size_t bytes_before{0};
  std::size_t bytes_after{0};

  bool operator==(const ObservationMaskingResult&) const = default;
};

// Returns true when observation pruning should activate: `config.enabled` is
// true and either `config.soft_trigger_tokens > 0 && estimated_tokens >=
// config.soft_trigger_tokens`, or `context_window_tokens > 0 &&
// config.trigger_ratio > 0.0 && estimated_tokens >= trigger_ratio *
// context_window_tokens`.
[[nodiscard]] bool ShouldMaskObservations(
    std::size_t estimated_tokens, std::size_t context_window_tokens,
    const ObservationMaskingConfig& config = {}) noexcept;

// Deterministically prunes dead/stale tool-result messages in `request` when
// active, using an epoch-quantized cutoff frontier and causal-lossless folding.
//
// Activation:
// - If `active_override` is engaged, it directly controls activation.
// - Otherwise, activates only when `ShouldMaskObservations(...)` is true for
//   `estimated_tokens` (or `request`'s estimated token count when omitted) and
//   `context_window_tokens`, and aggregate savings meet
//   `config.min_batch_saved_bytes` (when > 0).
//
// When inactive or before the first epoch boundary: strict no-op; `request` is
// 100% byte-identical. Never masks system prompt, user messages, assistant
// messages, or tool results within the recent turn window, and preserves
// `tool_call_id` pairing metadata and multimodal media blocks.
ObservationMaskingResult MaskStaleToolOutputs(
    pike::ai::InferenceRequest& request,
    const ObservationMaskingConfig& config = {},
    std::size_t context_window_tokens = 0,
    std::optional<std::size_t> estimated_tokens = std::nullopt,
    std::optional<bool> active_override = std::nullopt);

}  // namespace pike::session
