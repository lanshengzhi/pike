#pragma once

#include "pike/config/Diagnostics.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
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

struct LoadSkillsOptions {
  std::string cwd{};
  std::string config_dir{};
  bool project_trusted{false};
  bool include_defaults{true};
  // Additional skill paths from config.json `skill_dirs` (user and trusted
  // project).
  std::vector<std::string> settings_skill_paths{};
  // Explicit CLI `--skill <path>` paths (loaded even when include_defaults is
  // false).
  std::vector<std::string> explicit_skill_paths{};
};

struct LoadSkillsResult {
  std::vector<Skill> skills{};
  std::vector<ResourceDiagnostic> diagnostics{};
};

enum class SkillFileReadTool : std::uint8_t {
  kRead = 0,
  kBash,
  kIndirect,
};

// Discovers and validates SKILL.md bundles from:
//   - trusted `<cwd>/.pike/skills`
//   - trusted ancestor `<dir>/.agents/skills` (up to git repo root or `/`,
//     excluding `$HOME/.agents/skills`)
//   - `<agent-dir>/skills`
//   - `$HOME/.agents/skills`
//   - settings `skills` paths
//   - explicit `--skill` paths
// First-seen wins on name collisions and emits a collision diagnostic.
[[nodiscard]] LoadSkillsResult LoadSkills(const LoadSkillsOptions& options);

// Formats visible skills (`!disable_model_invocation`) into the XML
// `<available_skills>` system prompt block.
[[nodiscard]] std::string FormatSkillsForPrompt(
    const std::vector<Skill>& skills,
    SkillFileReadTool file_read_tool = SkillFileReadTool::kRead);

// Reads `skill.file_path`, strips YAML frontmatter, and formats the canonical
// `<skill name="..." location="...">...</skill>` block for structured
// `SubmitPrompt.invoked_skills[]` expansion.
[[nodiscard]] pike::Result<std::string> ExpandSkillBlock(const Skill& skill);

}  // namespace pike::config
