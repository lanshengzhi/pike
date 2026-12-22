#include "PromptSubmitHooks.hpp"

#include "pike/config/AgentPaths.hpp"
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

std::vector<std::string> BuildHookSandboxWritableRoots(
    const std::string& cwd, const std::vector<std::string>& extra_roots) {
  std::vector<std::string> roots;
  roots.reserve(1U + extra_roots.size());
  if (!cwd.empty()) roots.push_back(cwd);
  for (const auto& r : extra_roots) {
    roots.push_back(r);
  }
  return roots;
}

namespace {

std::string ResolveHookSpillArtifactsDir() {
  if (auto state_dir = pike::config::ResolveStateDir();
      state_dir.has_value() && !state_dir->empty()) {
    return pike::config::ArtifactsDir(*state_dir);
  }
  return {};
}

void AppendJoined(std::string& joined, std::string_view piece) {
  if (piece.empty()) return;
  if (!joined.empty()) joined.append("\n\n");
  joined.append(piece);
}

}  // namespace

UserPromptHookFold FoldUserPromptSubmitOutcomes(
    const std::vector<pike::tools::HookRunOutcome>& outcomes,
    std::string_view cwd, std::string_view session_id) {
  UserPromptHookFold fold{};
  pike::tools::HookOutputSpillContext base_spill{};
  base_spill.artifacts_dir = ResolveHookSpillArtifactsDir();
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
                        : o.reason;
      fold.context_block.clear();
      return fold;
    }
    if (o.additional_context.empty()) continue;
    const std::string budgeted = pike::tools::BudgetHookAdditionalContext(
        o.additional_context, o.additional_context_limit, base_spill);
    AppendJoined(joined, budgeted);
  }
  fold.context_block = pike::tools::WrapHookContextBlock(joined);
  return fold;
}

}  // namespace pike::session::prompt_hook_detail
