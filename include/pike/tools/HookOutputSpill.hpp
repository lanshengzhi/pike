#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace pike::tools {

// Aggregate Hook text allowance per outward business result (L4 Q491 / L6
// Q130): one fixed internal 10,000 B budget shared by all Hook contributions,
// separators and `<hook_context>` wrappers.
inline constexpr std::size_t kHookTextLimitBytes = 10'000U;

// Inputs locating the Output Spill directory and the optional filename prefix
// for spilled hook context files. Every file gets a Pike-generated random name
// component and is created exclusively (`0600`, refusing links and existing
// files), so reusing a context never overwrites an earlier file.
struct HookOutputSpillContext {
  // Base artifacts directory (e.g. `ToolPipeline::Config::artifacts_dir`).
  // Relative paths resolve against `cwd`. When empty, spilled files go to a
  // private `mkdtemp` directory under the system temp directory.
  std::string artifacts_dir{};
  // Session workspace working directory (resolves relative `artifacts_dir`).
  std::string cwd{};
  // Session identifier (sanitized into a per-session subdirectory under
  // `artifacts_dir`).
  std::string session_id{};
  // Optional human-readable prefix (sanitized to at most 64 `[A-Za-z0-9._-]`
  // bytes) before the Pike-generated random name component.
  std::string label{"hook_context"};

  bool operator==(const HookOutputSpillContext&) const = default;
};

// Budgets one combined Hook text batch against `limit_bytes` (default
// `kHookTextLimitBytes`, 10,000 B) using Pike's Output Spill directory/naming
// facilities.
//
// - Text within budget: returns `text` unchanged verbatim and writes no file.
// - Over budget: writes the FULL verbatim `text` bytes to a new unique spill
//   file and returns a UTF-8-safe head + marker + tail preview no larger than
//   `limit_bytes` in UTF-8 bytes. The marker contains the omitted byte count
//   and the recovery spill file path. Head and tail are non-empty for
//   reasonable budgets.
// - Spill write failure: degrades to a bounded head/tail preview stating full
//   output could not be persisted (still within budget; never throws).
[[nodiscard]] std::string BudgetHookText(
    std::string_view text, const HookOutputSpillContext& spill_ctx,
    std::size_t limit_bytes = kHookTextLimitBytes);

// Budgets a combined Hook context payload and wraps it in the canonical
// `<hook_context>\n...\n</hook_context>` boundary. The wrapper bytes count
// toward `limit_bytes`; text within budget is returned wrapped verbatim.
[[nodiscard]] std::string BudgetHookContextBlock(
    std::string_view raw_text, const HookOutputSpillContext& spill_ctx,
    std::size_t limit_bytes = kHookTextLimitBytes);

// Compatibility seam for callers/tests of the former per-hook token budget.
// Prefer `BudgetHookText`/`BudgetHookContextBlock`; production Hook events use
// one aggregate byte allowance per outward business result (L4 Q491).
[[nodiscard]] std::string BudgetHookAdditionalContext(
    std::string_view text, std::uint64_t limit_tokens,
    const HookOutputSpillContext& spill_ctx);

// Wraps budgeted hook context text in the canonical Lifecycle Hook context
// boundary `<hook_context>\n...\n</hook_context>`. Returns `""` when
// `budgeted_text` is empty so callers can append unconditionally.
[[nodiscard]] std::string WrapHookContextBlock(std::string_view budgeted_text);

// Appends non-empty `piece` to `dest` separated by a blank line (`"\n\n"`).
// Empty `piece` is a no-op. Shared by Lifecycle Hook context folds across
// `pike_tools` and `pike_session`.
void AppendHookContextPiece(std::string& dest, std::string_view piece);

}  // namespace pike::tools
