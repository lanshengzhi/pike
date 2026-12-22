#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace pike::config {

enum class DiagnosticSeverity : std::uint8_t {
  kWarning = 0,
  kError,
  kCollision,
};

struct ResourceCollision {
  std::string resource_type{};  // "skill" | "prompt" | "theme"
  std::string name{};
  std::string winner_path{};
  std::string loser_path{};

  bool operator==(const ResourceCollision&) const = default;
};

struct ResourceDiagnostic {
  DiagnosticSeverity severity{DiagnosticSeverity::kWarning};
  std::string scope{};  // "settings" | "trust" | "skill" | "prompt" | "theme" |
                        // "keybindings" | "mcp" | "hooks" | "config"
  std::string path{};
  std::string message{};
  std::optional<ResourceCollision> collision{};

  bool operator==(const ResourceDiagnostic&) const = default;
};

}  // namespace pike::config
