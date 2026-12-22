#pragma once

#include "pike/config/Settings.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::config {

// Three-valued Project Trust entry stored in `<config_dir>/trust.json`.
// `kUndecided` corresponds to absent or `null` (clears a saved decision).
enum class TrustDecision : std::uint8_t {
  kUndecided = 0,
  kTrusted,
  kUntrusted,
};

struct ProjectTrustEntry {
  std::string path{};
  bool decision{false};

  bool operator==(const ProjectTrustEntry&) const = default;
};

struct ProjectTrustUpdate {
  std::string path{};
  TrustDecision decision{TrustDecision::kUndecided};

  bool operator==(const ProjectTrustUpdate&) const = default;
};

struct ProjectTrustOption {
  std::string label{};
  bool trusted{false};
  std::vector<ProjectTrustUpdate> updates{};
  std::optional<std::string> saved_path{};

  bool operator==(const ProjectTrustOption&) const = default;
};

// Returns sorted relative/canonical descriptors of project-local resources
// gated by Project Trust (empty when none exist):
//   - `.pike/{config.json, mcp.json, hooks.json, skills, prompts, themes,
//             SYSTEM.md, APPEND_SYSTEM.md}`
//   - `<dir>/.agents/skills` in `cwd` or any ancestor directory, excluding
//     `$HOME/.agents/skills` (which is always a trusted user resource).
[[nodiscard]] std::vector<std::string> DetectTrustRequiringProjectResources(
    std::string_view cwd);

// Returns true when `cwd` has project-local resources gated by Project Trust.
[[nodiscard]] bool HasTrustRequiringProjectResources(std::string_view cwd);

// Returns the canonical parent folder of `cwd`, or std::nullopt at `/`.
[[nodiscard]] std::optional<std::string> GetProjectTrustParentPath(
    std::string_view cwd);

// Builds the standard interactive trust choices.
[[nodiscard]] std::vector<ProjectTrustOption> GetProjectTrustOptions(
    std::string_view cwd, bool include_session_only = true);

// Persistent `<config_dir>/trust.json` store.
class ProjectTrustStore {
 public:
  explicit ProjectTrustStore(std::string_view config_dir);

  [[nodiscard]] const std::string& path() const noexcept { return trust_path_; }

  // Looks up the nearest ancestor decision for `cwd` (walking up to `/`).
  [[nodiscard]] pike::Result<std::optional<ProjectTrustEntry>> GetEntry(
      std::string_view cwd) const;

  [[nodiscard]] pike::Result<TrustDecision> Get(std::string_view cwd) const;

  // Persists a single decision (kUndecided removes the entry).
  [[nodiscard]] pike::Status Set(std::string_view cwd,
                                 TrustDecision decision) const;

  // Persists multiple updates atomically under a sorted JSON object.
  [[nodiscard]] pike::Status SetMany(
      const std::vector<ProjectTrustUpdate>& updates) const;

 private:
  std::string trust_path_{};
};

struct ResolveProjectTrustOptions {
  std::string cwd{};
  std::string config_dir{};
  // CLI `--approve`/`-a` -> true, `--no-approve`/`-na` -> false.
  std::optional<bool> trust_override{};
  DefaultProjectTrust default_project_trust{DefaultProjectTrust::kAsk};
  // Interactive prompt callback invoked only when `default_project_trust ==
  // kAsk`, `has_ui == true`, no override, no saved decision, and
  // HasTrustRequiringProjectResources(cwd) == true.
  bool has_ui{false};
  std::function<std::optional<ProjectTrustOption>(
      std::string_view cwd, const std::vector<ProjectTrustOption>& options)>
      prompt{};
};

struct ResolvedProjectTrust {
  bool trusted{false};
  bool has_trust_requiring_resources{false};
  TrustDecision saved_decision{TrustDecision::kUndecided};
  // Effective three-valued Project Trust state: "trusted", "untrusted", or
  // "undecided" (when no override/saved decision exists under default `ask`).
  std::string state{"undecided"};
  std::vector<std::string> detected_local_resources{};
  std::string matched_trust_path{};
  std::vector<ResourceDiagnostic> diagnostics{};
};

// Resolves effective Project Trust precedence:
//   1. CLI override (`--approve` / `--no-approve`)
//   2. No trust-requiring project resources -> saved decision if set, else true
//   3. Saved decision in `<config_dir>/trust.json` (nearest ancestor)
//   4. `default_project_trust`: "always" -> true, "never" -> false, "ask" ->
//      prompt if `has_ui`, else false.
[[nodiscard]] ResolvedProjectTrust ResolveProjectTrust(
    const ResolveProjectTrustOptions& options);

}  // namespace pike::config
