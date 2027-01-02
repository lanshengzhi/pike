#include "PromptSubmitHooks.hpp"

#include "pike/support/Json.hpp"
#include "pike/tools/HookOutputSpill.hpp"

#include <utility>

namespace pike::session::prompt_hook_detail {

bool HasMatchingUserPromptHooks(
    const pike::tools::HookRunner* runner,
    const pike::config::HooksConfig* hooks) noexcept {
  if (runner == nullptr || hooks == nullptr ||
      hooks->user_prompt_submit.empty() ||
      pike::tools::HookRunner::HooksDisabledByDepth()) {
    return false;
  }
  for (const auto& def : hooks->user_prompt_submit) {
    if (def.Matches("")) {
      return true;
    }
  }
  return false;
}

void WriteUserPromptHookFields(pike::json::Writer& w,
                               const UserPromptHookInput& input) {
  w.Field("prompt", input.prompt);
  w.Field("delivery", input.delivery);
  if (input.template_name.has_value() && !input.template_name->empty()) {
    w.Field("template_name", *input.template_name);
  }
  w.StrArrayField("invoked_skills", input.invoked_skills);
}

UserPromptHookFold FoldUserPromptSubmitOutcomes(
    const std::vector<pike::tools::HookRunOutcome>& outcomes,
    std::string_view cwd, std::string_view session_id,
    std::string_view artifacts_dir) {
  UserPromptHookFold fold{};
  pike::tools::HookOutputSpillContext base_spill{};
  base_spill.artifacts_dir = std::string{artifacts_dir};
  base_spill.cwd = std::string{cwd};
  base_spill.session_id = std::string{session_id};
  base_spill.label = "user_prompt_submit";

  std::string joined;
  for (const auto& o : outcomes) {
    if (o.cancelled) continue;
    if (o.decision == pike::tools::HookDecision::kDeny) {
      fold.denied = true;
      fold.reason = o.reason.empty()
                        ? std::string{"blocked by user_prompt_submit hook"}
                        : pike::tools::BudgetHookText(o.reason, base_spill);
      fold.context_block.clear();
      return fold;
    }
    if (o.additional_context.empty()) continue;
    pike::tools::AppendHookContextPiece(joined, o.additional_context);
  }
  fold.context_block = pike::tools::BudgetHookContextBlock(joined, base_spill);
  return fold;
}

}  // namespace pike::session::prompt_hook_detail
