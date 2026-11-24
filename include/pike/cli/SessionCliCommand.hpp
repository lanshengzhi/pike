#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace pike::cli {

enum class SessionSubcommand : std::uint8_t {
  kList = 0,
  kSearch,
  kExport,
  kImport,
  kDelete,
};

struct SessionCliPlan {
  SessionSubcommand subcommand{SessionSubcommand::kList};
  bool all_workspaces{false};
  std::size_t limit{20};
  // Query (kSearch), session ID/locator/path (kExport, kDelete), or input JSONL
  // path (kImport).
  std::string target{};
  // Optional destination JSONL path for kExport.
  std::string output_path{};
  std::string session_dir{};
  std::string cwd{};
};

[[nodiscard]] std::string FormatSessionCliHelp();

// Executes `pike session <list|search|export|import|delete> [...]`.
[[nodiscard]] int RunSessionCliCommand(const SessionCliPlan& plan);

}  // namespace pike::cli
