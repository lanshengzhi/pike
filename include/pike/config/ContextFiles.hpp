#pragma once

#include "pike/config/Skills.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::config {

struct ContextFile {
  std::string path{};
  std::string content{};

  bool operator==(const ContextFile&) const = default;
};

// Discovers Context Files:
//   - Per directory precedence: AGENTS.override.md > AGENTS.md > AGENTS.MD >
//     CLAUDE.md > CLAUDE.MD (first regular file wins for that directory).
//   - Order: `<config_dir>` first, then filesystem root down to `cwd`.
//   - Deduplicates by path and skips main-repo files shadowed by a nested
//     linked git worktree's own context file.
// Always runs regardless of Project Trust (caller skips when
// `--no-context-files` / `-nc` is set).
[[nodiscard]] std::vector<ContextFile> DiscoverContextFiles(
    std::string_view cwd, std::string_view config_dir);

// Discovers `SYSTEM.md`: trusted `<cwd>/.pike/SYSTEM.md` wins over
// `<config_dir>/SYSTEM.md`.
[[nodiscard]] std::optional<std::string> DiscoverSystemPromptFile(
    std::string_view cwd, std::string_view config_dir, bool project_trusted);

// Discovers `APPEND_SYSTEM.md`: trusted `<cwd>/.pike/APPEND_SYSTEM.md` wins
// over `<config_dir>/APPEND_SYSTEM.md`.
[[nodiscard]] std::optional<std::string> DiscoverAppendSystemPromptFile(
    std::string_view cwd, std::string_view config_dir, bool project_trusted);

// Resolves a CLI `--system-prompt` or `--append-system-prompt` value: if
// `input` names an existing regular file on disk, reads its content (with UTF-8
// BOM stripped); otherwise returns `input` verbatim as literal text.
struct ResolvedPromptInput {
  std::string text{};
  std::optional<std::string> source_path{};
};

[[nodiscard]] ResolvedPromptInput ResolvePromptInput(std::string_view input,
                                                     std::string_view cwd = {});

// Ordered structured system prompt section: `preamble` is untagged; every other
// section is wrapped as `<name>\ncontent\n</name>`.
struct SystemPromptSection {
  std::string name{};
  std::string text{};

  bool operator==(const SystemPromptSection&) const = default;
};

struct SystemPromptSectionDelta {
  std::string name{};
  std::optional<std::string> value{};

  bool operator==(const SystemPromptSectionDelta&) const = default;
};

struct BuildSystemPromptOptions {
  // Custom prompt from `--system-prompt` or `SYSTEM.md` (replaces default
  // preamble/tools/rules).
  std::optional<std::string> custom_prompt{};
  // Appended text from `--append-system-prompt` or `APPEND_SYSTEM.md`.
  std::string append_system_prompt{};
  // Static host-supplied instructions frozen in Session Genesis under
  // `<host_instructions>`.
  std::string host_instructions{};
  // Tool names selected for the session (including tools hidden from top-level
  // declarations, e.g. under codemode `only`).
  std::vector<std::string> selected_tools{};
  // Selected tools omitted from top-level declarations (reachable only through
  // another tool such as codemode). Excluded from `<tools>` and `<rules>`.
  std::vector<std::string> hidden_tools{};
  // Optional one-line descriptions keyed by tool name.
  std::map<std::string, std::string> tool_snippets{};
  // Guideline bullets contributed by each tool, keyed by tool name.
  std::map<std::string, std::vector<std::string>> tool_guidelines{};
  // Optional additional guidelines.
  std::vector<std::string> prompt_guidelines{};
  // True when direct MCP server tools (`mcp__*`) are declared top-level.
  bool has_direct_mcp_tools{false};
  // Optional pre-rendered codemode catalog section for `<codemode>`.
  std::string codemode_section{};
  // Optional pre-rendered MCP servers summary section for `<mcp_servers>`.
  std::string mcp_servers_section{};
  // Optional active model identity rendered as `<model>`.
  std::string model_name{};
  std::string model_id{};
  std::string model_provider{};
  // Used to render repository Context File and Skill paths relative to cwd.
  // The cwd itself is delivered as an uncached system suffix, outside the
  // frozen system prompt, so equivalent workspaces share their cacheable
  // prefix.
  std::string cwd{};
  std::vector<ContextFile> context_files{};
  std::vector<Skill> skills{};
};

// The model-visible contents of the `<skills>` section `options` would produce.
// Empty when no skill is visible or no tool can read skill files.
struct SkillCatalog {
  // Usage instructions preceding the list.
  std::string instructions{};
  std::vector<SkillEntry> entries{};
};
[[nodiscard]] SkillCatalog BuildSkillCatalog(
    const BuildSystemPromptOptions& options);

// Builds ordered system prompt sections from resolved configuration and
// workspace resources.
[[nodiscard]] std::vector<SystemPromptSection> BuildSystemPromptSections(
    const BuildSystemPromptOptions& options);

// Renders ordered system prompt sections into one plain string (joined by
// "\n\n").
[[nodiscard]] std::string RenderSystemPromptSections(
    const std::vector<SystemPromptSection>& sections);

// Computes incremental section deltas between `previous` (currently replayed in
// transcript) and `current` (desired). Removed sections emit `std::nullopt`.
[[nodiscard]] std::vector<SystemPromptSectionDelta> DiffSystemPromptSections(
    const std::vector<SystemPromptSection>& previous,
    const std::vector<SystemPromptSection>& current);

}  // namespace pike::config
