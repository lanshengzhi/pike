#include "pike/tools/HookOutputSpill.hpp"

#include "SpillDir.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Utf8.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace pike::tools::hook_spill_detail {

constexpr std::string_view kContextPrefix = "<hook_context>\n";
constexpr std::string_view kContextSuffix = "\n</hook_context>";

std::string MakeMarker(bool unpersisted, std::size_t omitted_bytes,
                       const std::string& spill_path) {
  if (unpersisted) {
    return "\n... [truncated: " + std::to_string(omitted_bytes) +
           " bytes omitted; full output could not be persisted] ...\n";
  }
  return "\n... [truncated: " + std::to_string(omitted_bytes) +
         " bytes omitted; full output in " + spill_path + "] ...\n";
}

std::optional<std::string> WriteVerbatimSpillFile(
    std::string_view text, const HookOutputSpillContext& spill_ctx) {
  std::string fallback_dir;
  const std::string dir = pike::tools::spill::ResolveSessionSpillDir(
      spill_ctx.artifacts_dir, spill_ctx.cwd, spill_ctx.session_id,
      "pike-hook-spill", fallback_dir);
  if (dir.empty()) return std::nullopt;

  auto written = pike::WriteExclusivePrivateFile(
      dir, ".log", text, "hook text spill", spill_ctx.label);
  if (!written.has_value()) return std::nullopt;
  return *written;
}

std::string BuildPreview(std::string_view text, std::size_t budget_bytes,
                         const std::string& spill_path) {
  if (budget_bytes == 0U) return {};
  if (text.size() <= budget_bytes) return std::string{text};
  const bool unpersisted = spill_path.empty();
  // Reserve enough bytes for the longest possible marker (maximum omitted
  // count) so the final preview never exceeds the byte budget.
  const std::string reserve_marker = MakeMarker(
      unpersisted, std::numeric_limits<std::size_t>::max(), spill_path);
  if (budget_bytes <= reserve_marker.size() + 2U) {
    return std::string{
        text.substr(0U, pike::utf8::SafeCutHead(text, budget_bytes))};
  }
  const std::size_t remaining = budget_bytes - reserve_marker.size();
  const std::size_t head_budget = remaining / 2U;
  const std::size_t tail_budget = remaining - head_budget;
  const std::size_t head_end = pike::utf8::SafeCutHead(text, head_budget);
  std::size_t tail_start = pike::utf8::SafeCutTail(text, tail_budget);
  if (tail_start < head_end) tail_start = head_end;
  const std::size_t omitted = tail_start - head_end;
  const std::string marker = MakeMarker(unpersisted, omitted, spill_path);
  std::string out;
  out.reserve(head_end + marker.size() + (text.size() - tail_start));
  out.append(text.substr(0U, head_end));
  out.append(marker);
  out.append(text.substr(tail_start));
  return out;
}

std::size_t SaturatedBytes(std::uint64_t tokens) noexcept {
  constexpr std::uint64_t kMaxU64 = std::numeric_limits<std::uint64_t>::max();
  if (tokens > kMaxU64 / 4U) return std::numeric_limits<std::size_t>::max();
  const std::uint64_t bytes = tokens * 4U;
  if (bytes >
      static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
    return std::numeric_limits<std::size_t>::max();
  }
  return static_cast<std::size_t>(bytes);
}

}  // namespace pike::tools::hook_spill_detail

namespace pike::tools {

std::string BudgetHookText(std::string_view text,
                           const HookOutputSpillContext& spill_ctx,
                           std::size_t limit_bytes) {
  if (text.empty() || text.size() <= limit_bytes) return std::string{text};
  const auto spill_path =
      hook_spill_detail::WriteVerbatimSpillFile(text, spill_ctx);
  return hook_spill_detail::BuildPreview(text, limit_bytes,
                                         spill_path.value_or(std::string{}));
}

std::string BudgetHookContextBlock(std::string_view raw_text,
                                   const HookOutputSpillContext& spill_ctx,
                                   std::size_t limit_bytes) {
  if (raw_text.empty()) return {};
  const std::size_t wrapper_bytes = hook_spill_detail::kContextPrefix.size() +
                                    hook_spill_detail::kContextSuffix.size();
  if (wrapper_bytes + raw_text.size() <= limit_bytes) {
    return WrapHookContextBlock(raw_text);
  }
  if (limit_bytes <= wrapper_bytes) return {};
  const std::string preview =
      BudgetHookText(raw_text, spill_ctx, limit_bytes - wrapper_bytes);
  return WrapHookContextBlock(preview);
}

std::string BudgetHookAdditionalContext(
    std::string_view text, std::uint64_t limit_tokens,
    const HookOutputSpillContext& spill_ctx) {
  if (limit_tokens == 0U || text.empty()) return std::string{text};
  return BudgetHookText(text, spill_ctx,
                        hook_spill_detail::SaturatedBytes(limit_tokens));
}

std::string WrapHookContextBlock(std::string_view budgeted_text) {
  if (budgeted_text.empty()) return {};
  std::string out;
  out.reserve(hook_spill_detail::kContextPrefix.size() + budgeted_text.size() +
              hook_spill_detail::kContextSuffix.size());
  out.append(hook_spill_detail::kContextPrefix);
  out.append(budgeted_text);
  out.append(hook_spill_detail::kContextSuffix);
  return out;
}

void AppendHookContextPiece(std::string& dest, std::string_view piece) {
  if (piece.empty()) return;
  if (!dest.empty()) dest.append("\n\n");
  dest.append(piece);
}

}  // namespace pike::tools
