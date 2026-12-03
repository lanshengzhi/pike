#pragma once

#include <cstdint>

namespace pike::session {

// Terminal outcome of one Prompt Run (`completed | aborted | error`). Aborted
// is the operator-interrupted ending, a peer of Error and not a failure.
// `pike::Result` stays two-channel and keeps kCancelled as its reserved layer-0
// cancellation code; this enum is the contract-layer word for how the run ended
// (ADR-0003).
enum class RunOutcome : std::uint8_t {
  kCompleted = 0,
  kAborted,
  kError,
};

}  // namespace pike::session
