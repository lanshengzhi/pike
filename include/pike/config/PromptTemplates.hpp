#pragma once

#include "pike/config/Diagnostics.hpp"
#include "pike/config/Skills.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::config {

struct PromptTemplate {
  std::string name{};
  std::string description{};
  std::optional<std::string> argument_hint{};
  std::string content{};
  std::string file_path{};
  ResourceScope scope{ResourceScope::kUser};

  bool operator==(const PromptTemplate&) const = default;
};

struct LoadPromptTemplatesOptions {
  std::string cwd{};
  std::string config_dir{};
  bool project_trusted{false};
  // Continuous authorized project range (cwd first) when resolved by trust.
  std::span<const DirectoryIdentity> project_dirs{};
  bool include_defaults{true};
  std::vector<std::string> project_prompt_paths{};
  std::vector<std::string> settings_prompt_paths{};
  std::vector<std::string> explicit_prompt_paths{};
};

struct LoadPromptTemplatesResult {
  std::vector<PromptTemplate> templates{};
  std::vector<ResourceDiagnostic> diagnostics{};
};

// Bash-style argument tokenizer: handles single/double quotes,
// backslash-escaped quotes, empty quoted strings, and unclosed quotes treated
// as literal text.
[[nodiscard]] std::vector<std::string> ParseCommandArgs(
    std::string_view args_string);

// Single-pass (non-recursive) placeholder substitution:
//   - `$1`, `$2`, ...
//   - `$@`, `$ARGUMENTS`
//   - `${N:-default}`, `${@:-default}`, `${ARGUMENTS:-default}`
//   - `${@:N}`, `${@:N:L}`
[[nodiscard]] std::string SubstituteTemplateArgs(
    std::string_view content, const std::vector<std::string>& args);

// Discovers `prompts/*.md` from `<agent-dir>/prompts`, trusted
// `<cwd>/.pike/prompts`, settings `prompts` paths, and explicit
// `--prompt-template` paths. First-seen wins on name collisions.
[[nodiscard]] LoadPromptTemplatesResult LoadPromptTemplates(
    const LoadPromptTemplatesOptions& options);

// Expands `/<name> [args]` when `<name>` matches a loaded prompt template;
// otherwise returns `text` unchanged.
[[nodiscard]] std::string ExpandPromptTemplate(
    std::string_view text, const std::vector<PromptTemplate>& templates);

}  // namespace pike::config
