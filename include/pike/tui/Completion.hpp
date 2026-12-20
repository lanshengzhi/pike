#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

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
  std::string label{};
  std::string insert{};
  bool directory{false};
};

struct FuzzyMatchResult {
  bool matches{false};
  double score{0.0};
};

[[nodiscard]] FuzzyMatchResult FuzzyMatch(std::string_view query,
                                          std::string_view text);

struct CompletionRequest {
  enum class Kind : std::uint8_t { kSlashCommand = 0, kFilePath, kSkill };
  Kind kind{Kind::kSlashCommand};
  std::string token{};
  std::size_t replace_begin{0};
  std::size_t replace_end{0};
  bool quoted{false};
  bool at_prefix{false};
};

struct CompletionInsertion {
  std::string text{};
  std::size_t cursor_offset{0};
};

[[nodiscard]] CompletionInsertion FormatCompletionInsertion(
    const CompletionRequest& request, const CompletionItem& item);

struct FileSearchLimits {
  int max_entries{10000};
  int max_depth{8};
  std::size_t max_results{50};
};

struct WorkspaceFileEntry {
  std::string relative{};
  std::string insert{};
  bool directory{false};
};

struct WorkspaceFileIndex {
  std::string root{};
  int max_entries{0};
  int max_depth{0};
  std::vector<WorkspaceFileEntry> entries{};
};

[[nodiscard]] std::optional<CompletionRequest> DetectCompletion(
    std::string_view text, std::size_t cursor);

struct ExtraSlashCommand {
  std::string_view name{};
  std::string_view description{};
};

struct SkillCompletionOption {
  std::string_view name{};
  std::string_view description{};
};

[[nodiscard]] std::vector<CompletionItem> CompleteSlashCommands(
    std::string_view prefix,
    std::span<const ExtraSlashCommand> extra_commands = {});

[[nodiscard]] std::vector<CompletionItem> CompleteSkills(
    std::string_view prefix, std::span<const SkillCompletionOption> skills);

// Scans a prompt for inline `$skill-name` mentions outside double quotes and
// shell `$$` expansions. Returns matching option names in order of first
// appearance, deduplicated; unmatched `$VAR` tokens are left as plain text.
[[nodiscard]] std::vector<std::string> ExtractSkillMentions(
    std::string_view text, std::span<const SkillCompletionOption> skills);

// Pure filesystem scan respecting `.gitignore` / `.ignore` rules. Safe to run
// off the UI thread on `pike::OffloadPool`.
[[nodiscard]] WorkspaceFileIndex ScanWorkspaceFiles(
    std::string_view workspace_root, const FileSearchLimits& limits);

// Pure fuzzy ranking against a pre-scanned workspace index.
[[nodiscard]] std::vector<CompletionItem> FilterWorkspaceFiles(
    std::string_view query, const WorkspaceFileIndex& index,
    std::size_t max_results);

[[nodiscard]] std::vector<CompletionItem> CompleteFilePaths(
    std::string_view prefix, const std::string& workspace_root,
    const FileSearchLimits& limits);

}  // namespace pike::tui
