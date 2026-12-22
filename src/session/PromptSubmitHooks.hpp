#pragma once

#include "pike/tools/HookRunner.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::json {
class Writer;
}  // namespace pike::json

namespace pike::session::prompt_hook_detail {

struct UserPromptHookInput {
  std::string prompt{};
  std::string delivery{"normal"};
  std::optional<std::string> template_name{};
  std::vector<std::string> invoked_skills{};
};

struct UserPromptHookFold {
  bool cancelled{false};
  bool denied{false};
  std::string reason{};
  std::string context_block{};
};

[[nodiscard]] bool HasMatchingUserPromptHooks(
    const pike::tools::HookRunner* runner,
    const pike::config::HooksConfig* hooks) noexcept;

void WriteUserPromptHookFields(pike::json::Writer& w,
                               const UserPromptHookInput& input);

[[nodiscard]] std::vector<std::string> BuildHookSandboxWritableRoots(
    const std::string& cwd, const std::vector<std::string>& extra_roots);

[[nodiscard]] UserPromptHookFold FoldUserPromptSubmitOutcomes(
    const std::vector<pike::tools::HookRunOutcome>& outcomes,
    std::string_view cwd, std::string_view session_id);

}  // namespace pike::session::prompt_hook_detail
