#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace pike::tools {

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

// Budgets one hook's `additional_context` text against `limit_tokens` using
// Pike's Output Spill directory/naming facilities and read-kernel token
// estimation (`read_kernel::TokenQuarters`: ASCII 1/4 token, wide CJK/emoji
// 1 token, other non-ASCII 1/2 token; estimated tokens = `(quarters + 3) / 4`).
//
// - `limit_tokens == 0` (spilling disabled) or text within budget: returns
//   `text` unchanged verbatim and writes no file.
// - Over budget (`limit_tokens > 0`): writes the FULL verbatim `text` bytes
//   to a new unique spill file and returns a UTF-8-safe head + marker + tail
//   preview. The marker contains the omitted byte count and the recovery
//   spill file path. Both returned byte length (`<= limit_tokens * 4`) and
//   `TokenQuarters` sum (`<= limit_tokens * 4` quarters) stay within budget,
//   with a small reserve (32 quarters) left so wrapping in
//   `<hook_context>\n...\n</hook_context>` still fits the budget. Head and
//   tail are non-empty for reasonable budgets (e.g. >= ~80 tokens).
// - Spill write failure: degrades to a bounded head/tail preview stating full
//   output could not be persisted (still within budget; never throws).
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
