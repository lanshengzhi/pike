#include "CodemodeResultBudget.hpp"

#include "CodemodeExecutor.hpp"
#include "pike/support/FileUtils.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace pike::tools::codemode::result_budget {

void ChargeOrSpillResult(ResultBudgetState& state, HostReply& reply,
                         std::string_view spill_dir) {
  const std::uint64_t logical_bytes =
      static_cast<std::uint64_t>(reply.value.size());
  if (logical_bytes <= kMaxCumulativeResultBytes &&
      state.delivered_bytes <= kMaxCumulativeResultBytes - logical_bytes) {
    state.delivered_bytes += logical_bytes;
    return;
  }

  std::string spill_path;
  if (!spill_dir.empty() && !reply.value.empty()) {
    auto written = pike::WriteExclusivePrivateFile(
        std::string{spill_dir}, ".log", reply.value, "codemode result spill");
    if (written.has_value()) spill_path = std::move(*written);
  }
  std::string summary =
      "\n... [result omitted: " + std::to_string(logical_bytes) +
      " bytes omitted; full output ";
  if (spill_path.empty()) {
    summary += "could not be persisted] ...\n";
  } else {
    summary += "in " + spill_path + "] ...\n";
  }
  if (reply.is_json) {
    reply.ok = false;
    reply.is_json = false;
  }
  reply.value = std::move(summary);
}

}  // namespace pike::tools::codemode::result_budget
