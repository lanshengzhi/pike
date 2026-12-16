#pragma once

#include "pike/ai/InferenceRequest.hpp"

#include <cstddef>
#include <optional>

namespace pike::session {

// Policy parameters for prefix-preserving stale tool-result observation
// masking. During normal turns below the context-pressure watermark, masking
// stays inactive so the upstream KV-cache prefix remains 100% byte-identical.
struct ObservationMaskingConfig {
  bool enabled{true};
  // Number of most recent assistant turns whose tool results are kept verbatim.
  std::size_t keep_recent_turns{6};
  // Minimum tool-result text body byte size required before masking.
  std::size_t min_mask_bytes{4096};
  // Context-pressure watermark as a fraction of `context_window_tokens`
  // (e.g., 0.75 = activate once estimated tokens reach >= 75% of the window).
  double trigger_ratio{0.75};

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

// Returns true when `estimated_tokens` meets or exceeds the pressure watermark
// `trigger_ratio * context_window_tokens`. Returns false when disabled,
// `context_window_tokens == 0`, or `trigger_ratio <= 0.0`.
[[nodiscard]] bool ShouldMaskObservations(
    std::size_t estimated_tokens, std::size_t context_window_tokens,
    const ObservationMaskingConfig& config = {}) noexcept;

// Deterministically masks stale oversized tool-result messages in `request`
// when active.
//
// Activation:
// - If `active_override` is engaged, it directly controls activation.
// - Otherwise, activates only when `ShouldMaskObservations(...)` is true for
//   `estimated_tokens` (or `request`'s estimated token count when omitted) and
//   `context_window_tokens`.
//
// When inactive: strict no-op; `request` is 100% byte-identical.
// When active: for every `MessageRole::kTool` message strictly older than the
// last `config.keep_recent_turns` assistant turns whose text body exceeds
// `config.min_mask_bytes`, replaces the text body with:
//   [masked stale tool output: <tool_name> (<bytes> bytes, <lines> lines) —
//   re-read file or inspect spill log if needed]
// Never masks system prompt, user messages, assistant messages, or tool results
// within the recent turn window, and preserves `tool_call_id` pairing metadata.
ObservationMaskingResult MaskStaleToolOutputs(
    pike::ai::InferenceRequest& request,
    const ObservationMaskingConfig& config = {},
    std::size_t context_window_tokens = 0,
    std::optional<std::size_t> estimated_tokens = std::nullopt,
    std::optional<bool> active_override = std::nullopt);

}  // namespace pike::session
