#include "pike/tools/HookOutputSpill.hpp"

#include "BashSpill.hpp"
#include "ReadKernel.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/support/Utf8.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace pike::tools::hook_spill_detail {

constexpr std::uint64_t kWrapperReserveQuarters = 32U;
constexpr std::uint64_t kWrapperReserveSkipBelow = 64U;
constexpr std::size_t kMaxLabelStemBytes = 64U;

std::uint64_t EstimateQuarters(std::string_view text) noexcept {
  return read_kernel::MeasureUtf8Segment(text).token_quarters;
}

std::uint64_t SaturatedMul4(std::uint64_t v) noexcept {
  return v > std::numeric_limits<std::uint64_t>::max() / 4U
             ? std::numeric_limits<std::uint64_t>::max()
             : v * 4U;
}

std::size_t PrefixBytesWithin(std::string_view text, std::uint64_t max_q,
                              std::size_t max_bytes) noexcept {
  const auto slice = read_kernel::SliceUtf8ToBudget(
      text, std::numeric_limits<std::uint64_t>::max(), max_q);
  const std::string_view prefix = text.substr(0, slice.byte_len);
  return pike::utf8::SafeCutHead(prefix, max_bytes);
}

std::size_t SuffixStartWithin(std::string_view text, std::uint64_t max_q,
                              std::size_t max_bytes) noexcept {
  std::size_t cur = text.size();
  const std::size_t min_byte_pos = cur > max_bytes ? cur - max_bytes : 0U;
  std::uint64_t used_q = 0U;
  while (cur > min_byte_pos) {
    std::size_t prev = cur - 1U;
    std::size_t cont = 0U;
    while (prev > 0U &&
           pike::utf8::IsContinuationByte(
               static_cast<unsigned char>(text[prev])) &&
           cont < 3U) {
      --prev;
      ++cont;
    }
    std::size_t next = prev;
    char32_t cp = 0xFFFDU;
    if (!pike::utf8::DecodeNext(text, next, cp) || next != cur) {
      prev = cur - 1U;
      cp = 0xFFFDU;
    }
    const std::uint64_t q = read_kernel::TokenQuarters(cp);
    if (used_q + q > max_q) break;
    used_q += q;
    cur = prev;
  }
  if (cur < min_byte_pos) {
    return pike::utf8::SafeCutTail(text, max_bytes);
  }
  return cur;
}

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
  const std::string dir = bash_kernel::ResolveSessionSpillDir(
      spill_ctx.artifacts_dir, spill_ctx.cwd, spill_ctx.session_id,
      "pike-hook-spill", fallback_dir);
  if (dir.empty()) return std::nullopt;
  if (!pike::MakeDirectories(dir, 0700, false, "hook spill directory")
           .has_value()) {
    return std::nullopt;
  }

  std::string stem =
      bash_kernel::SanitizeSpillSegment(spill_ctx.label, "hook_context");
  if (stem.size() > kMaxLabelStemBytes) {
    stem.resize(kMaxLabelStemBytes);
  }
  const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const std::string unique_base = stem + "-" + std::to_string(now_ns);

  for (int attempt = 0; attempt < 32; ++attempt) {
    const std::string name =
        unique_base + "-" + std::to_string(attempt) + ".log";
    const std::string full_path =
        (std::filesystem::path{dir} / name).generic_string();
    pike::UniqueFd fd{
        ::open(full_path.c_str(),
               O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)};
    if (!fd) {
      if (errno == EEXIST) continue;
      return std::nullopt;
    }
    const pike::Status written =
        pike::WriteAllFd(fd.Get(), text, "hook additional_context spill");
    const int close_rc = fd.Close();
    if (!written.has_value() || close_rc != 0) {
      (void)::unlink(full_path.c_str());
      return std::nullopt;
    }
    return full_path;
  }
  return std::nullopt;
}

std::string BuildHeadTailPreview(std::string_view text, std::uint64_t budget_q,
                                 std::size_t max_bytes,
                                 const std::string& spill_path) {
  const bool unpersisted = spill_path.empty();
  const std::uint64_t usable_q = budget_q > kWrapperReserveSkipBelow
                                     ? budget_q - kWrapperReserveQuarters
                                     : budget_q;
  const std::size_t usable_b =
      max_bytes > kWrapperReserveQuarters
          ? max_bytes - static_cast<std::size_t>(kWrapperReserveQuarters)
          : max_bytes;

  const std::string reserve_marker = MakeMarker(
      unpersisted, std::numeric_limits<std::size_t>::max(), spill_path);
  const std::uint64_t reserve_q = EstimateQuarters(reserve_marker);
  const std::size_t reserve_b = reserve_marker.size();
  if (reserve_q > usable_q || reserve_b > usable_b) {
    const std::size_t head_only = PrefixBytesWithin(text, budget_q, max_bytes);
    return std::string{text.substr(0, head_only)};
  }

  const std::uint64_t rem_q = usable_q - reserve_q;
  const std::size_t rem_b = usable_b - reserve_b;
  const std::uint64_t head_q = rem_q / 2U;
  const std::uint64_t tail_q = rem_q - head_q;
  const std::size_t head_b = rem_b / 2U;
  const std::size_t tail_b = rem_b - head_b;

  const std::size_t head_end = PrefixBytesWithin(text, head_q, head_b);
  std::size_t tail_start = SuffixStartWithin(text, tail_q, tail_b);
  if (tail_start < head_end) tail_start = head_end;

  const std::size_t omitted = tail_start - head_end;
  const std::string marker = MakeMarker(unpersisted, omitted, spill_path);
  std::string out;
  out.reserve(head_end + marker.size() + (text.size() - tail_start));
  out.append(text.substr(0, head_end));
  out.append(marker);
  out.append(text.substr(tail_start));
  return out;
}

}  // namespace pike::tools::hook_spill_detail

namespace pike::tools {

std::string BudgetHookAdditionalContext(
    std::string_view text, std::uint64_t limit_tokens,
    const HookOutputSpillContext& spill_ctx) {
  if (limit_tokens == 0U || text.empty()) return std::string{text};
  const std::uint64_t budget_q = hook_spill_detail::SaturatedMul4(limit_tokens);
  if (hook_spill_detail::EstimateQuarters(text) <= budget_q) {
    return std::string{text};
  }

  const std::size_t max_bytes =
      budget_q > static_cast<std::uint64_t>(
                     std::numeric_limits<std::size_t>::max())
          ? std::numeric_limits<std::size_t>::max()
          : static_cast<std::size_t>(budget_q);

  const auto spill_path =
      hook_spill_detail::WriteVerbatimSpillFile(text, spill_ctx);
  return hook_spill_detail::BuildHeadTailPreview(
      text, budget_q, max_bytes, spill_path.value_or(std::string{}));
}

std::string WrapHookContextBlock(std::string_view budgeted_text) {
  if (budgeted_text.empty()) return {};
  std::string out;
  out.reserve(budgeted_text.size() + 32U);
  out.append("<hook_context>\n");
  out.append(budgeted_text);
  out.append("\n</hook_context>");
  return out;
}

void AppendHookContextPiece(std::string& dest, std::string_view piece) {
  if (piece.empty()) return;
  if (!dest.empty()) dest.append("\n\n");
  dest.append(piece);
}

}  // namespace pike::tools
