#pragma once

#include <cstdint>

namespace pike::session {

// Terminal outcome of one Prompt Run. A truncated reply retains its partial
// content and usage, and leaves queued input held.
enum class RunOutcome : std::uint8_t {
  kCompleted = 0,
  kAborted,
  kError,
  kTruncated,
};

}  // namespace pike::session
