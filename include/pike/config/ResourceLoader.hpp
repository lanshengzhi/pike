#pragma once

#include "pike/config/ContextFiles.hpp"
#include "pike/config/Diagnostics.hpp"
#include "pike/config/HooksConfig.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/PromptTemplates.hpp"
#include "pike/config/Settings.hpp"
#include "pike/config/Skills.hpp"
#include "pike/support/Glob.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::config {

// Hierarchical `.gitignore` / `.ignore` / `.fdignore` matcher shared by
// workspace resource discovery and file-path completion.
class GitIgnoreStack {
 public:
  // Loads ancestor ignore files up to the enclosing git root (or `stop_dir`
  // when `stop_dir` is non-empty and an ancestor of `scan_root`), plus
  // `.git/info/exclude` when inside a git repository. When `stop_dir` bounds
  // the walk, ignore files are read only beneath that root.
  void LoadAncestors(std::string_view scan_root,
                     std::string_view stop_dir = {});

  // Pushes `.gitignore`, `.ignore`, and `.fdignore` found directly inside
  // `dir` (whose path relative to `scan_root` is `rel_dir`). Returns the
  // number of layers pushed (0 or 1) to pass to `Pop`.
  [[nodiscard]] std::size_t PushDirectory(std::string_view dir,
                                          std::string_view rel_dir);

  void Pop(std::size_t count) noexcept;

  [[nodiscard]] bool IsIgnored(std::string_view rel_path,
                               std::string_view basename, bool is_dir) const;

 private:
  using Rule = pike::GitIgnoreRule;
  struct Layer {
    std::string sub_prefix{};
    std::string ancestor_rel{};
    std::vector<Rule> rules{};
  };

  std::string project_root_{};
  std::vector<Layer> layers_{};
};

struct ThemeResource {
  std::string name{};
  std::string file_path{};
  ResourceScope scope{ResourceScope::kUser};

  bool operator==(const ThemeResource&) const = default;
};

struct KeybindingsResource {
  std::string file_path{};
  bool exists{false};
  std::string raw_json{};

  bool operator==(const KeybindingsResource&) const = default;
};

// Single declarative Headless Slash Command Registry entry exposed via both
// ReadResources (`ReadModel`) and `daemon_workspace_snapshot` /
// `pike probe --json` (ADR-0009).
struct SlashCommandDescriptor {
  std::string name{};
  std::string description{};
  std::optional<std::string> input_hint{};
  // "builtin" | "template"
  std::string source{};
  // "builtin" | "user" | "project" | "explicit"
  std::string scope{};
  std::string file_path{};

  bool operator==(const SlashCommandDescriptor&) const = default;
};

struct BuiltSlashCommandRegistry {
  std::vector<SlashCommandDescriptor> commands{};
  std::vector<ResourceDiagnostic> diagnostics{};
};

// Returns true when `name` (without leading '/') is a built-in headless
// session slash command (`compact`, `trust`, `reload`).
[[nodiscard]] bool IsBuiltinHeadlessSlashCommand(
    std::string_view name) noexcept;

// Builds the declarative Headless Slash Command Registry from built-in session
// commands plus loaded Prompt Templates. Built-in commands take strict
// precedence over same-named Prompt Templates (emitting a warning diagnostic),
// and collisions between Prompt Templates and user-invocable Skills also emit
// a warning diagnostic.
[[nodiscard]] BuiltSlashCommandRegistry BuildSlashCommandRegistry(
    const std::vector<PromptTemplate>& prompt_templates,
    const std::vector<Skill>& skills);

struct ResourceLoaderOptions {
  std::string cwd{};
  std::string config_dir{};
  // CLI trust override (`--approve`/`-a` -> true, `--no-approve`/`-na` ->
  // false).
  std::optional<bool> project_trust_override{};
  bool has_ui{false};
  std::function<std::optional<ProjectTrustOption>(
      std::string_view cwd, const std::vector<ProjectTrustOption>& options)>
      trust_prompt{};
  // Context & system prompt CLI flags.
  bool no_context_files{false};
  std::optional<std::string> system_prompt{};
  std::vector<std::string> append_system_prompt{};
  // Skills CLI flags.
  bool no_skills{false};
  std::vector<std::string> additional_skill_paths{};
  // Skill names excluded from loaded resources and Session Genesis `<skills>`.
  std::vector<std::string> disabled_skills{};
  // Prompt Templates CLI flags.
  bool no_prompt_templates{false};
  std::vector<std::string> additional_prompt_template_paths{};
  // Themes CLI flags.
  bool no_themes{false};
  std::vector<std::string> additional_theme_paths{};
  // Lifecycle Hooks (`hooks.json` user + Project Trust-gated project):
  // `no_hooks` disables all hooks; non-empty `hooks_config_path` is an
  // explicit override file replacing discovery (fail-fast on error).
  bool no_hooks{false};
  std::string hooks_config_path{};
  std::vector<std::string> registered_tool_names{};
};

struct ResourceSnapshot {
  std::string cwd{};
  std::string config_dir{};
  ResolvedProjectTrust trust{};
  LoadedSettings settings{};
  std::vector<ContextFile> context_files{};
  std::optional<std::string> system_prompt{};
  std::optional<std::string> system_prompt_source_path{};
  std::vector<std::string> append_system_prompt{};
  std::vector<std::string> append_system_prompt_source_paths{};
  // Unfiltered skills discovered from disk (before applying disabled_skills).
  std::vector<Skill> discovered_skills{};
  // Enabled skills after filtering out disabled_skills.
  std::vector<Skill> skills{};
  std::vector<PromptTemplate> prompt_templates{};
  std::vector<SlashCommandDescriptor> slash_commands{};
  std::vector<ThemeResource> themes{};
  KeybindingsResource keybindings{};
  HooksConfig hooks{};
  std::vector<ResourceDiagnostic> diagnostics{};
};

// Unified owner of configuration, Project Trust, Context Files, Skills, Prompt
// Templates, Themes, and Keybindings lifecycle (including atomic Reload()).
class ResourceLoader {
 public:
  explicit ResourceLoader(ResourceLoaderOptions options);

  // Resolves or re-resolves all resources from disk.
  // Reports the observed trust decision even when later validation fails.
  pike::Result<ResourceSnapshot> Reload(bool* project_trusted = nullptr);

  void SetSessionTrustOverride(std::optional<bool> trusted);
  // Clear an affirmative CLI override after a saved decision. A launch
  // refusal remains in effect for the lifetime of the process.
  void ClearCliTrustApproval();
  void SetDisabledSkills(std::vector<std::string> disabled_skills);
  [[nodiscard]] const ResourceSnapshot& snapshot() const noexcept {
    return snapshot_;
  }
  [[nodiscard]] const ResourceLoaderOptions& options() const noexcept {
    return options_;
  }

 private:
  ResourceLoaderOptions options_{};
  std::optional<bool> session_trust_override_{};
  ResourceSnapshot snapshot_{};
};

}  // namespace pike::config
