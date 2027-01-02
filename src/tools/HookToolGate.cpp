#include "ExecutionPolicyInternal.hpp"
#include "HookOutcomeBlocks.hpp"
#include "ToolPipelineImpl.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/HookOutputSpill.hpp"
#include "pike/tools/HookRunner.hpp"

#include <algorithm>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

namespace pre_hook_detail {

struct ArgumentChainState {
  std::string args_json{};
  bool any_rewrite{false};
};

std::string BuildPreToolContextRaw(const std::vector<HookRunOutcome>& outcomes,
                                   std::string* label) {
  std::string joined;
  for (const auto& o : outcomes) {
    if (o.additional_context.empty()) continue;
    if (label != nullptr && label->empty()) {
      *label = o.name + "-" + o.hook_run_id;
    }
    AppendHookContextPiece(joined, o.additional_context);
  }
  return joined;
}

struct FoldedHookDecision {
  HookDecision decision{HookDecision::kPass};
  std::string reason{};
};

FoldedHookDecision FoldPreToolOutcomes(
    const std::vector<HookRunOutcome>& outcomes) {
  bool any_ask = false;
  bool any_allow = false;
  std::string ask_reasons;

  for (const auto& o : outcomes) {
    if (o.decision == HookDecision::kDeny) {
      return {.decision = HookDecision::kDeny, .reason = o.reason};
    }
    if (o.decision == HookDecision::kAsk) {
      any_ask = true;
      if (!o.reason.empty()) {
        if (!ask_reasons.empty()) ask_reasons.append("; ");
        ask_reasons.append(o.reason);
      }
    } else if (o.decision == HookDecision::kAllow &&
               o.source != config::HookSource::kProject) {
      any_allow = true;
    }
  }

  if (any_ask) return {.decision = HookDecision::kAsk, .reason = ask_reasons};
  if (any_allow) return {.decision = HookDecision::kAllow, .reason = {}};
  return {};
}

ToolOutcome MakeHookDenyOutcome(const detail::ValidatedCall& call,
                                const std::string& reason) {
  std::string message = reason;
  if (message.empty()) {
    message = "Tool '" + call.request.name + "' denied by pre_tool_use hook.";
  }
  return detail::DeniedByPolicyOutcome(call.request, std::move(message),
                                       "hook_pre_tool_use_deny");
}

// Runs full `PrepareTarget` schema re-validation and `ResolveCallTargets`
// target re-resolution on a brand-new `ValidatedCall` (never reusing stale
// target vectors or `approved_target` from the pre-rewrite call).
template <typename ImplT>
std::expected<detail::ValidatedCall, ToolOutcome> RevalidateRewrittenCall(
    const ImplT& impl, const detail::ValidatedCall& original_call,
    const std::string& rewritten_json, detail::CallRoute route) {
  ToolCallRequest new_req = original_call.request;
  new_req.arguments = rewritten_json;

  auto fresh = impl.PrepareTarget(std::move(new_req), route);
  if (!fresh.has_value()) {
    ToolOutcome fail_out = std::move(fresh.error().outcome);
    fail_out.error.message =
        "pre_tool_use updated_arguments schema validation failed: " +
        fail_out.error.message;
    fail_out.resolved_arguments_json = rewritten_json;
    return std::unexpected(std::move(fail_out));
  }
  fresh->is_unwrapped_tool_call = original_call.is_unwrapped_tool_call;

  if (pike::Status st = impl.ResolveCallTargets(*fresh); !st.has_value()) {
    std::string msg =
        "pre_tool_use updated_arguments target resolution failed: " +
        st.error().message;
    ToolOutcome fail_out = detail::FailOutcome(
        fresh->request, pike::MakeError(st.error().code, std::move(msg)), {},
        pike::ai::ToolEffect::kNotStarted);
    fail_out.resolved_arguments_json = rewritten_json;
    return std::unexpected(std::move(fail_out));
  }
  return std::move(*fresh);
}

}  // namespace pre_hook_detail

void ToolPipeline::Impl::StoreNestedHookContext(std::string_view outer_call_id,
                                                std::string_view call_id,
                                                bool is_post_tool,
                                                std::string raw,
                                                std::string label) {
  if (raw.empty()) return;
  nested_hook_contexts[std::string{outer_call_id}].push_back(
      NestedHookContextItem{.call_id = std::string{call_id},
                            .is_post_tool = is_post_tool,
                            .raw = std::move(raw),
                            .label = std::move(label)});
}

std::vector<ToolPipeline::Impl::NestedHookContextItem>
ToolPipeline::Impl::TakeNestedHookContexts(std::string_view outer_call_id) {
  const auto it = nested_hook_contexts.find(std::string{outer_call_id});
  if (it == nested_hook_contexts.end()) return {};
  auto items = std::move(it->second);
  nested_hook_contexts.erase(it);
  std::stable_sort(items.begin(), items.end(),
                   [](const auto& a, const auto& b) {
                     if (a.call_id != b.call_id) return a.call_id < b.call_id;
                     return a.is_post_tool < b.is_post_tool;
                   });
  return items;
}

pike::Task<ToolPipeline::Impl::PreToolHookGate>
ToolPipeline::Impl::RunPreToolUseHooks(pike::WeakHandle<Impl> owner,
                                       detail::ValidatedCall call,
                                       detail::CallContext ctx,
                                       detail::CallRoute route,
                                       ToolApprovalRequest approval_request,
                                       pike::CancelToken token) {
  PreToolHookGate gate{};
  gate.approval_request = std::move(approval_request);
  gate.call = call;
  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    gate.early_outcome = detail::NotStartedCancelledOutcome(call.request);
    co_return gate;
  }
  if (HookRunner::HooksDisabledByDepth() || impl->hooks_config == nullptr ||
      impl->hooks_config->pre_tool_use.empty()) {
    co_return gate;
  }

  std::vector<config::HookDefinition> matched;
  for (const auto& def : impl->hooks_config->pre_tool_use) {
    if (def.Matches(call.request.name)) matched.push_back(def);
  }
  if (matched.empty()) co_return gate;

  HookRunRequest hreq{};
  hreq.event_kind = HookEventKind::kPreToolUse;
  hreq.hooks = std::move(matched);
  hreq.matcher_subject = call.request.name;
  hreq.tool_call_id = call.request.id;
  hreq.parent_tool_call_id = ctx.parent_call_id;
  hreq.route = std::string{hook_blocks::RouteWireName(route)};
  hreq.context.session_id = ctx.bash_env.session_id;
  hreq.context.turn_id = ctx.bash_env.turn_id;
  hreq.context.cwd = impl->config.workspace_root;
  if (!ctx.bash_env.session_locator.empty()) {
    hreq.context.session_locator = ctx.bash_env.session_locator;
  }
  hreq.context.model = ctx.bash_env.model;
  hreq.context.execution_policy = impl->execution_policy.preset;
  hreq.default_sandbox = impl->hooks_config->sandbox;
  // `canonical_roots` is canonical `[cwd, ...extra_roots]` recomputed on every
  // `SetExecutionPolicy` (never includes read-only `extra_read_roots`).
  hreq.sandbox_writable_roots = impl->canonical_roots;
  hreq.cancel_token = token;

  const auto chain = std::make_shared<pre_hook_detail::ArgumentChainState>();
  chain->args_json =
      hook_blocks::ValidArgumentsObjectJson(call.request.arguments);
  const std::string tool_name = call.request.name;
  const auto target_paths = gate.approval_request.target_paths;
  const bool read_only = gate.approval_request.read_only;
  hreq.write_event_fields = [tool_name, chain, target_paths,
                             read_only](pike::json::Writer& w) {
    w.BeginObject("tool");
    w.Field("name", tool_name);
    w.RawField("arguments", chain->args_json);
    w.StrArrayField("target_paths", target_paths);
    w.Field("read_only", read_only);
    w.EndObject();
  };
  hreq.on_hook_completed = [chain](const HookRunOutcome& o) {
    if (o.updated_arguments_json.has_value()) {
      chain->args_json = *o.updated_arguments_json;
      chain->any_rewrite = true;
    }
  };
  hreq.stop_when = [](const HookRunOutcome& o) {
    return o.decision == HookDecision::kDeny;
  };

  auto runner = impl->EnsureHookRunner();
  const HookRunSummary summary = co_await runner->RunSync(std::move(hreq));

  impl = owner.Get();
  if (impl == nullptr || token.IsCancelled() || summary.cancelled) {
    gate.early_outcome = detail::NotStartedCancelledOutcome(call.request);
    co_return gate;
  }
  if (ctx.skip_unstarted.IsCancelled()) {
    gate.early_outcome = detail::SkippedAfterDeclineOutcome(call.request);
    co_return gate;
  }

  gate.additional_context_raw = pre_hook_detail::BuildPreToolContextRaw(
      summary.outcomes, &gate.hook_label);

  const pre_hook_detail::FoldedHookDecision fold =
      pre_hook_detail::FoldPreToolOutcomes(summary.outcomes);
  if (fold.decision == HookDecision::kDeny) {
    ToolOutcome denied =
        pre_hook_detail::MakeHookDenyOutcome(call, fold.reason);
    gate.denial_text = denied.error.message;
    if (chain->any_rewrite) {
      denied.resolved_arguments_json = chain->args_json;
      gate.arguments_rewritten = true;
    }
    gate.early_outcome = std::move(denied);
    co_return gate;
  }

  if (chain->any_rewrite) {
    auto fresh = pre_hook_detail::RevalidateRewrittenCall(
        *impl, call, chain->args_json, route);
    if (!fresh.has_value()) {
      gate.arguments_rewritten = true;
      gate.early_outcome = std::move(fresh.error());
      co_return gate;
    }
    gate.call = std::move(*fresh);
    gate.arguments_rewritten = true;
    gate.approval_request = detail::BuildApprovalRequestForCall(
        gate.call, impl->canonical_roots, route == detail::CallRoute::kScript,
        ctx.parent_call_id);
  }

  const PolicyDisposition policy_only = detail::EvaluateToolApprovalRequest(
      impl->execution_policy, std::span<const SessionGrant>{},
      gate.approval_request);
  if (fold.decision == HookDecision::kAsk) {
    gate.approval_request.hook_forced = true;
    if (!fold.reason.empty()) {
      HookOutputSpillContext ask_spill{};
      ask_spill.artifacts_dir = impl->config.artifacts_dir;
      ask_spill.cwd = impl->config.workspace_root;
      ask_spill.session_id = ctx.bash_env.session_id;
      ask_spill.label = "hook_ask";
      gate.approval_request.reason = BudgetHookText(fold.reason, ask_spill);
    }
    if (policy_only == PolicyDisposition::kAllow) {
      gate.approval_request.proposed_session_grants.clear();
    }
    co_return gate;
  }
  if (fold.decision == HookDecision::kAllow &&
      policy_only != PolicyDisposition::kDeny) {
    gate.hook_allowed = true;
  }
  co_return gate;
}

}  // namespace pike::tools
