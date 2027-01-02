#pragma once

#include <cstdint>
#include <string_view>

namespace pike::session {

// Terminal outcome of one Prompt Run. A truncated reply retains its partial
// content and usage, and leaves queued input held.
enum class RunOutcome : std::uint8_t {
  kCompleted = 0,
  kAborted,
  kError,
  kTruncated,
};

[[nodiscard]] constexpr std::string_view RunOutcomeName(
    RunOutcome outcome) noexcept {
  switch (outcome) {
    case RunOutcome::kCompleted:
      return "completed";
    case RunOutcome::kAborted:
      return "aborted";
    case RunOutcome::kError:
      return "error";
    case RunOutcome::kTruncated:
      return "truncated";
  }
  return "error";
}

}  // namespace pike::session
