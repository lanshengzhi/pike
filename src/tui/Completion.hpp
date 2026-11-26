#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

// Single source of truth for built-in interactive `/` commands: shared by
// slash completion, `/help`, and running-vs-idle admission in TuiController.
struct SlashCommandSpec {
  std::string_view name{};
  std::string_view description{};
  bool allow_while_running{false};
};

[[nodiscard]] std::span<const SlashCommandSpec> BuiltinSlashCommands() noexcept;

[[nodiscard]] const SlashCommandSpec* FindBuiltinSlashCommand(
    std::string_view name) noexcept;

[[nodiscard]] std::string FormatSlashHelpLine();

struct CompletionItem {
  std::string label{};   // rendered in the selector
  std::string insert{};  // text replacing the recognised token on accept
  bool directory{false};
};

// Fuzzy match outcome (lower score = better).
struct FuzzyMatchResult {
  bool matches{false};
  double score{0.0};
};

[[nodiscard]] FuzzyMatchResult FuzzyMatch(std::string_view query,
                                          std::string_view text);

// A completion context detected under the caret.
struct CompletionRequest {
  enum class Kind : std::uint8_t {
    kSlashCommand = 0,
    kFilePath,
  };

  Kind kind{Kind::kSlashCommand};
  // Typed prefix used for matching. For file paths this is the text after the
  // '@' (or '@"') marker.
  std::string token{};
  // Byte range replaced when a candidate is accepted. It always covers the
  // whole token (not just the typed prefix) so accepting never duplicates the
  // suffix the caret happened to sit inside.
  std::size_t replace_begin{0};
  std::size_t replace_end{0};
  bool quoted{false};
};

struct CompletionInsertion {
  std::string text{};
  std::size_t cursor_offset{0};
};

// Formats the accepted completion replacement text and caret offset within it
// (wrapping file paths containing whitespace or originating from `@"` in
// quotes, and keeping the caret inside the closing quote for directories).
[[nodiscard]] CompletionInsertion FormatCompletionInsertion(
    const CompletionRequest& request, const CompletionItem& item);

// Traversal bounds for @path completion. Traversal stops after max_entries
// directory entries (capped at 10,000), never descends past max_depth, and
// returns at most max_results candidates.
struct FileSearchLimits {
  int max_entries{10000};
  int max_depth{8};
  std::size_t max_results{50};
};

// Detects the completion context at `cursor`. Slash commands only match a
// token that starts at buffer offset 0; @path and @"path" tokens match
// anywhere.
[[nodiscard]] std::optional<CompletionRequest> DetectCompletion(
    std::string_view text, std::size_t cursor);

// Existing interactive slash commands matching `prefix` (which includes the
// leading '/'), including any optional resource prompt/skill commands in
// `extra_commands`, ranked by FuzzyMatch score (with bare `skill:` matches
// ordered alongside non-skill commands before `skill:`-prefix-only matches;
// ties broken lexicographically).
struct ExtraSlashCommand {
  std::string_view name{};
  std::string_view description{};
};

[[nodiscard]] std::vector<CompletionItem> CompleteSlashCommands(
    std::string_view prefix,
    std::span<const ExtraSlashCommand> extra_commands = {});

// Bounded, workspace-confined relative path completion. Directory symlinks are
// listed but never followed, heavy build/dependency directories are skipped,
// workspace scans are cached briefly by steady_clock TTL, and results are
// ranked by FuzzyMatch score (ties broken lexicographically) and capped at
// limits.max_results.
[[nodiscard]] std::vector<CompletionItem> CompleteFilePaths(
    std::string_view prefix, const std::string& workspace_root,
    const FileSearchLimits& limits);

// Deterministic test hooks for workspace completion scan caching.
void ClearFileCompletionCacheForTest() noexcept;
[[nodiscard]] std::uint64_t FileCompletionWalkCountForTest() noexcept;

}  // namespace pike::tui
