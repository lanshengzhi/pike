#include "ExecutionPolicyInternal.hpp"
#include "ToolPipelineImpl.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/HookRunner.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

namespace pre_hook_detail {

std::string_view RouteWireName(detail::CallRoute route) noexcept {
  switch (route) {
    case detail::CallRoute::kDirect:
      return "direct";
    case detail::CallRoute::kToolCall:
      return "tool_call";
    case detail::CallRoute::kScript:
      return "script";
  }
  return "direct";
}

std::string ValidArgumentsObjectJson(std::string_view args_json) {
  const auto doc = pike::json::ParseDoc(args_json);
  if (doc.has_value() && doc->Root().IsObject()) {
    return doc->Root().AsRawJson();
  }
  return "{}";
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

}  // namespace pre_hook_detail

pike::Task<ToolPipeline::Impl::PreToolHookGate>
ToolPipeline::Impl::RunPreToolUseHooks(pike::WeakHandle<Impl> owner,
                                       detail::ValidatedCall call,
                                       detail::CallContext ctx,
                                       detail::CallRoute route,
                                       ToolApprovalRequest approval_request,
                                       pike::CancelToken token) {
  PreToolHookGate gate{};
  gate.approval_request = std::move(approval_request);
  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    gate.early_outcome = detail::CancelledOutcome(call.request);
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
  hreq.route = std::string{pre_hook_detail::RouteWireName(route)};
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

  const std::string tool_name = call.request.name;
  const std::string args_raw =
      pre_hook_detail::ValidArgumentsObjectJson(call.request.arguments);
  const auto target_paths = gate.approval_request.target_paths;
  const bool read_only = gate.approval_request.read_only;
  hreq.write_event_fields = [tool_name, args_raw, target_paths,
                             read_only](pike::json::Writer& w) {
    w.BeginObject("tool");
    w.Field("name", tool_name);
    w.RawField("arguments", args_raw);
    w.StrArrayField("target_paths", target_paths);
    w.Field("read_only", read_only);
    w.EndObject();
  };
  hreq.stop_when = [](const HookRunOutcome& o) {
    return o.decision == HookDecision::kDeny;
  };

  auto runner = impl->EnsureHookRunner();
  const HookRunSummary summary = co_await runner->RunSync(std::move(hreq));

  impl = owner.Get();
  if (impl == nullptr || token.IsCancelled() || summary.cancelled) {
    gate.early_outcome = detail::CancelledOutcome(call.request);
    co_return gate;
  }
  if (ctx.skip_unstarted.IsCancelled()) {
    gate.early_outcome = detail::SkippedAfterDeclineOutcome(call.request);
    co_return gate;
  }

  const pre_hook_detail::FoldedHookDecision fold =
      pre_hook_detail::FoldPreToolOutcomes(summary.outcomes);
  switch (fold.decision) {
    case HookDecision::kDeny: {
      std::string message = fold.reason;
      if (message.empty()) {
        message =
            "Tool '" + call.request.name + "' denied by pre_tool_use hook.";
      }
      gate.early_outcome = detail::DeniedByPolicyOutcome(
          call.request, std::move(message), "hook_pre_tool_use_deny");
      co_return gate;
    }
    case HookDecision::kAsk: {
      gate.approval_request.hook_forced = true;
      if (!fold.reason.empty()) gate.approval_request.reason = fold.reason;
      const PolicyDisposition policy_only = detail::EvaluateToolApprovalRequest(
          impl->execution_policy, std::span<const SessionGrant>{},
          gate.approval_request);
      if (policy_only == PolicyDisposition::kAllow) {
        gate.approval_request.proposed_session_grants.clear();
      }
      co_return gate;
    }
    case HookDecision::kAllow: {
      const PolicyDisposition policy_only = detail::EvaluateToolApprovalRequest(
          impl->execution_policy, std::span<const SessionGrant>{},
          gate.approval_request);
      if (policy_only == PolicyDisposition::kDeny) {
        co_return gate;
      }
      gate.hook_allowed = true;
      co_return gate;
    }
    case HookDecision::kPass:
      co_return gate;
  }
  co_return gate;
}

}  // namespace pike::tools
