#pragma once

#include "pike/config/Diagnostics.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::config {

enum class ResourceScope : std::uint8_t {
  kUser = 0,
  kProject,
  kExplicit,
};

struct Skill {
  std::string name{};
  std::string description{};
  std::string display_name{};
  std::string short_description{};
  std::string file_path{};
  std::string base_dir{};
  ResourceScope scope{ResourceScope::kUser};
  bool disable_model_invocation{false};
  bool user_invocable{true};

  bool operator==(const Skill&) const = default;
};

// One skill as the model sees it in `<available_skills>`.
struct SkillEntry {
  std::string name{};
  std::string description{};
  std::string location{};

  bool operator==(const SkillEntry&) const = default;
};

struct LoadSkillsOptions {
  std::string cwd{};
  std::string config_dir{};
  // Authorized worktree suffix, cwd first. Empty for user-only discovery.
  std::span<const DirectoryIdentity> project_dirs{};
  bool include_defaults{true};
  // Additional skill paths from config.json `skill_dirs` (user and trusted
  // project).
  std::vector<std::string> project_skill_paths{};
  std::vector<std::string> settings_skill_paths{};
  // Explicit CLI `--skill <path>` paths (loaded even when include_defaults is
  // false).
  std::vector<std::string> explicit_skill_paths{};
};

struct LoadSkillsResult {
  std::vector<Skill> skills{};
  std::vector<ResourceDiagnostic> diagnostics{};
};

// Discovers and validates SKILL.md bundles from:
//   - trusted `<cwd>/.pike/skills`
//   - `.agents/skills` from cwd through the continuously trusted range,
//     excluding `$HOME/.agents/skills`
//   - `<agent-dir>/skills`
//   - `$HOME/.agents/skills`
//   - settings `skills` paths
//   - explicit `--skill` paths
// First-seen wins on name collisions and emits a collision diagnostic.
[[nodiscard]] LoadSkillsResult LoadSkills(const LoadSkillsOptions& options);

// Trims, sorts, and deduplicates `raw`, dropping blank names.
[[nodiscard]] std::vector<std::string> NormalizeSkillNames(
    std::span<const std::string> raw);

// `discovered` without the skills named in `disabled`, which must be
// normalized.
[[nodiscard]] std::vector<Skill> EnabledSkills(
    std::span<const Skill> discovered, std::span<const std::string> disabled);

// Formats one `<skill>` entry exactly as it appears in `<available_skills>`.
[[nodiscard]] std::string FormatSkillEntry(const SkillEntry& entry);

// Formats a bare `<available_skills>` list, without the usage instructions.
[[nodiscard]] std::string FormatSkillEntries(
    std::span<const SkillEntry> entries);

// Reads `skill.file_path`, strips YAML frontmatter, and formats the canonical
// `<skill name="..." location="...">...</skill>` block for structured
// `SubmitPrompt.invoked_skills[]` expansion.
[[nodiscard]] pike::Result<std::string> ExpandSkillBlock(const Skill& skill);

}  // namespace pike::config
