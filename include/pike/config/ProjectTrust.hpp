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

// Three-valued Project Trust entry stored in `<agent-dir>/trust.json`.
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

// Returns true when `cwd` has project-local resources gated by Project Trust:
//   - `<cwd>/.pike/{settings.json, mcp.json, skills, prompts, themes,
//                   SYSTEM.md, APPEND_SYSTEM.md}`
//   - `<dir>/.agents/skills` in `cwd` or any ancestor directory, excluding
//     `$HOME/.agents/skills` (which is always a trusted user resource).
[[nodiscard]] bool HasTrustRequiringProjectResources(std::string_view cwd);

// Returns the canonical parent folder of `cwd`, or std::nullopt at `/`.
[[nodiscard]] std::optional<std::string> GetProjectTrustParentPath(
    std::string_view cwd);

// Builds the standard interactive trust choices matching pi's
// getProjectTrustOptions().
[[nodiscard]] std::vector<ProjectTrustOption> GetProjectTrustOptions(
    std::string_view cwd, bool include_session_only = true);

// Persistent `<agent-dir>/trust.json` store matching pi's ProjectTrustStore.
class ProjectTrustStore {
 public:
  explicit ProjectTrustStore(std::string_view agent_dir);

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
  std::string agent_dir{};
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
  std::string matched_trust_path{};
  std::vector<ResourceDiagnostic> diagnostics{};
};

// Resolves effective Project Trust following pi's exact precedence:
//   1. CLI override (`--approve` / `--no-approve`)
//   2. No trust-requiring project resources -> saved decision if set, else true
//   3. Saved decision in `<agent-dir>/trust.json` (nearest ancestor)
//   4. `defaultProjectTrust`: "always" -> true, "never" -> false, "ask" ->
//      prompt if `has_ui`, else false.
[[nodiscard]] ResolvedProjectTrust ResolveProjectTrust(
    const ResolveProjectTrustOptions& options);

}  // namespace pike::config
