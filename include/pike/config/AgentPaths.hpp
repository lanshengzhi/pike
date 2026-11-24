#pragma once

#include "pike/support/Result.hpp"

#include <string>
#include <string_view>

namespace pike::config {

// Canonical project-local config directory name (ADR-0014).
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

// ---- XDG Base Directory Resolution (ADR-0014) ----
//
//   config_dir : override -> $PIKE_CONFIG_DIR  -> $XDG_CONFIG_HOME/pike  ->
//   ~/.config/pike data_dir   : override -> $PIKE_DATA_DIR    ->
//   $XDG_DATA_HOME/pike    -> ~/.local/share/pike state_dir  : override ->
//   $PIKE_STATE_DIR   -> $XDG_STATE_HOME/pike   -> ~/.local/state/pike
//   runtime_dir: override -> $PIKE_RUNTIME_DIR -> $XDG_RUNTIME_DIR/pike  ->
//   /tmp/pike-<uid>

[[nodiscard]] pike::Result<std::string> ResolveConfigDir(
    std::string_view override_dir = {});
[[nodiscard]] pike::Result<std::string> DefaultConfigDir();

[[nodiscard]] pike::Result<std::string> ResolveDataDir(
    std::string_view override_dir = {});
[[nodiscard]] pike::Result<std::string> DefaultDataDir();

[[nodiscard]] pike::Result<std::string> ResolveStateDir(
    std::string_view override_dir = {});
[[nodiscard]] pike::Result<std::string> DefaultStateDir();

[[nodiscard]] pike::Result<std::string> ResolveRuntimeDir(
    std::string_view override_dir = {});
[[nodiscard]] pike::Result<std::string> DefaultRuntimeDir();

// Returns `<cwd>/.pike` (after resolving `cwd`).
[[nodiscard]] std::string ProjectConfigDir(std::string_view cwd);

// Standard XDG and project-local file/directory locations.
[[nodiscard]] std::string UserConfigPath(std::string_view config_dir);
[[nodiscard]] std::string ProjectConfigPath(std::string_view cwd);
[[nodiscard]] std::string TrustStorePath(std::string_view config_dir);
[[nodiscard]] std::string UserMcpConfigPath(std::string_view config_dir);
[[nodiscard]] std::string ProjectMcpConfigPath(std::string_view cwd);
[[nodiscard]] std::string KeybindingsPath(std::string_view config_dir);
[[nodiscard]] std::string UserSkillsDir(std::string_view config_dir);
[[nodiscard]] std::string ProjectSkillsDir(std::string_view cwd);
[[nodiscard]] std::string UserAgentsSkillsDir();
[[nodiscard]] std::string UserPromptsDir(std::string_view config_dir);
[[nodiscard]] std::string ProjectPromptsDir(std::string_view cwd);
[[nodiscard]] std::string UserThemesDir(std::string_view config_dir);
[[nodiscard]] std::string ProjectThemesDir(std::string_view cwd);

// Data / State / Runtime locations.
[[nodiscard]] std::string DatabasePath(std::string_view data_dir);
[[nodiscard]] std::string McpCredentialsPath(std::string_view data_dir);
[[nodiscard]] std::string ArtifactsDir(std::string_view state_dir);
[[nodiscard]] std::string SnapshotsDir(std::string_view state_dir);
[[nodiscard]] std::string DaemonSocketPath(std::string_view runtime_dir);

}  // namespace pike::config
