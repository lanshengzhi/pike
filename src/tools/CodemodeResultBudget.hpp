#pragma once

#include <cstdint>
#include <string_view>

namespace pike::tools::codemode {

struct HostReply;

namespace result_budget {

inline constexpr std::uint64_t kMaxCumulativeResultBytes =
    std::uint64_t{64} * 1024U * 1024U;

// Tracks logical result bytes delivered to one script across nested tool
// results and discovery replies (structure included).
struct ResultBudgetState {
  std::uint64_t delivered_bytes{0};
};

// Charges `reply.value` (UTF-8 bytes) to `state`. A result that would exceed
// the 64 MiB cumulative script result allowance is written verbatim to a new
// Output Spill file in `spill_dir` and replaced by a bounded summary carrying
// the recovery path. Plain text keeps its success/error disposition and
// resolves as a string marker; structured JSON (`is_json`) becomes a catchable
// delivery failure rather than being cut mid-value. Effects are not modified.
void ChargeOrSpillResult(ResultBudgetState& state, HostReply& reply,
                         std::string_view spill_dir);

}  // namespace result_budget

}  // namespace pike::tools::codemode
