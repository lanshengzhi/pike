#pragma once

#include "pike/config/Diagnostics.hpp"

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
  std::string file_path{};
  std::string base_dir{};
  ResourceScope scope{ResourceScope::kUser};
  bool disable_model_invocation{false};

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

// Formats visible skills (`!disable_model_invocation`) into pi's XML
// `<available_skills>` system prompt block.
[[nodiscard]] std::string FormatSkillsForPrompt(
    const std::vector<Skill>& skills,
    SkillFileReadTool file_read_tool = SkillFileReadTool::kRead);

// Expands `/skill:<name> [args]` into the full `<skill ...>...</skill>` block
// (reading `skill.file_path` on demand and stripping frontmatter). Returns the
// original text unchanged when `text` is not a `/skill:` command or no skill
// matches.
[[nodiscard]] std::string ExpandSkillCommand(
    std::string_view text, const std::vector<Skill>& skills,
    std::vector<ResourceDiagnostic>* diagnostics = nullptr);

}  // namespace pike::config
