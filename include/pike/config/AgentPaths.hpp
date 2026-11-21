#pragma once

#include "pike/support/Result.hpp"

#include <string>
#include <string_view>

namespace pike::config {

// Canonical project-local config directory name (ADR-0008).
inline constexpr std::string_view kProjectConfigDirName = ".pike";

// Expands a leading `~` or `~/...` against `$HOME` (if set).
[[nodiscard]] std::string ExpandTilde(std::string_view path);

// Normalizes a filesystem path: expands leading `~`, resolves relative paths
// against `base_dir` (or process cwd when `base_dir` is empty), and lexically
// normalizes `.` and `..` segments without requiring the target to exist.
[[nodiscard]] std::string ResolvePath(std::string_view path,
                                      std::string_view base_dir = {});

// Canonicalizes an existing path via `realpath` (or returns the resolved
// lexical path when the path does not yet exist on disk).
[[nodiscard]] std::string CanonicalizePath(std::string_view path);

// True when `candidate` is equal to or nested inside `root` (comparing resolved
// paths on directory boundaries).
[[nodiscard]] bool IsPathWithin(std::string_view root,
                                std::string_view candidate);

// Resolves the single Agent Directory (ADR-0008):
//   1. explicit `override_dir` if non-empty
//   2. `$PIKE_AGENT_DIR` if non-empty (with `~` expansion)
//   3. `$HOME/.pike/agent`
// Fails with kNotFound only when neither override, PIKE_AGENT_DIR, nor HOME is
// available.
[[nodiscard]] pike::Result<std::string> ResolveAgentDir(
    std::string_view override_dir = {});

// Convenience wrapper equivalent to ResolveAgentDir({}).
[[nodiscard]] pike::Result<std::string> DefaultAgentDir();

// Returns `<cwd>/.pike` (after resolving `cwd`).
[[nodiscard]] std::string ProjectConfigDir(std::string_view cwd);

// Standard Agent Directory and project-local file/directory locations.
[[nodiscard]] std::string UserSettingsPath(std::string_view agent_dir);
[[nodiscard]] std::string ProjectSettingsPath(std::string_view cwd);
[[nodiscard]] std::string TrustStorePath(std::string_view agent_dir);
[[nodiscard]] std::string UserMcpConfigPath(std::string_view agent_dir);
[[nodiscard]] std::string ProjectMcpConfigPath(std::string_view cwd);
[[nodiscard]] std::string McpCredentialsPath(std::string_view agent_dir);
[[nodiscard]] std::string KeybindingsPath(std::string_view agent_dir);
[[nodiscard]] std::string UserSkillsDir(std::string_view agent_dir);
[[nodiscard]] std::string ProjectSkillsDir(std::string_view cwd);
[[nodiscard]] std::string UserAgentsSkillsDir();
[[nodiscard]] std::string UserPromptsDir(std::string_view agent_dir);
[[nodiscard]] std::string ProjectPromptsDir(std::string_view cwd);
[[nodiscard]] std::string UserThemesDir(std::string_view agent_dir);
[[nodiscard]] std::string ProjectThemesDir(std::string_view cwd);

}  // namespace pike::config
