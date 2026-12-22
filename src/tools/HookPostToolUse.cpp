#include "ToolPipelineImpl.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/HookOutputSpill.hpp"
#include "pike/tools/HookRunner.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

namespace post_hook_detail {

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

void AppendBlock(std::string& content, std::string_view block) {
  if (block.empty()) return;
  if (!content.empty()) content.append("\n\n");
  content.append(block);
}

std::string ValidArgumentsObjectJson(std::string_view args_json) {
  const auto doc = pike::json::ParseDoc(args_json);
  if (doc.has_value() && doc->Root().IsObject()) {
    return doc->Root().AsRawJson();
  }
  return "{}";
}

std::optional<std::string> StructuredOutputText(
    const std::optional<std::string>& structured_json) {
  if (!structured_json.has_value() ||
      pike::TrimAscii(*structured_json).empty()) {
    return std::nullopt;
  }
  const auto parsed = pike::json::Parse(*structured_json);
  if (!parsed.has_value()) return std::nullopt;
  const auto* obj = parsed->AsObject();
  if (obj == nullptr) return std::nullopt;
  const auto it = obj->find("output");
  if (it == obj->end()) return std::nullopt;
  const auto* s = it->second.AsString();
  if (s == nullptr) return std::nullopt;
  return *s;
}

// Initial `tool.output` seen by the first post hook: for nested Script
// Execution `bash` the text lives pre-wrap inside `structured_json.output`
// (`NestedBashResultWire`), while `outcome.content` is empty. For other tools
// use the outcome text body (falling back to the error message on empty-body
// failures so failure analyzers receive diagnostic text).
std::string InitialToolOutput(const ToolOutcome& outcome) {
  if (auto nested_out = StructuredOutputText(outcome.structured_json);
      nested_out.has_value()) {
    return *nested_out;
  }
  if (!outcome.content.empty()) return outcome.content;
  if (!outcome.success) return outcome.error.message;
  return outcome.content;
}

std::optional<std::string> ValidStructuredObjectJson(
    const std::optional<std::string>& structured_json) {
  if (!structured_json.has_value() ||
      pike::TrimAscii(*structured_json).empty()) {
    return std::nullopt;
  }
  const auto parsed = pike::json::Parse(*structured_json);
  if (!parsed.has_value() || parsed->AsObject() == nullptr) {
    return std::nullopt;
  }
  return pike::json::Write(*parsed);
}

// Applies an `updated_output` rewrite to structured JSON so neither nested
// `script_json` nor `ToolExecutionRecord.details_json` serves unredacted
// output or stale `spill_path` references. For nested `bash`
// (`NestedBashResultWire` has an `output` member) the object shape is kept so
// scripts still receive `{output, exit_code, ...}`. For dynamic structured
// results without an `output` member, disengages `structured_json` so
// `TakeScriptJson` falls back to the rewritten text body.
void ApplyRewriteToStructuredJson(std::optional<std::string>& structured_json,
                                  std::string_view rewritten, bool is_dynamic) {
  if (!structured_json.has_value()) return;
  auto parsed = pike::json::Parse(*structured_json);
  if (!parsed.has_value()) {
    structured_json.reset();
    return;
  }
  auto* obj = parsed->AsObject();
  if (obj == nullptr) {
    structured_json.reset();
    return;
  }
  obj->erase("spill_path");
  if (obj->find("output") != obj->end()) {
    obj->insert_or_assign("output", pike::json::Value(std::string{rewritten}));
  } else if (is_dynamic) {
    structured_json.reset();
    return;
  }
  std::string serialized = pike::json::Write(*parsed);
  if (!serialized.empty()) {
    structured_json = std::move(serialized);
  } else if (is_dynamic) {
    structured_json.reset();
  }
}

struct PostToolChainState {
  std::string current_output{};
  std::optional<std::string> current_structured_json{};
  bool output_rewritten{false};
};

std::string BuildPostToolContextBlock(
    const std::vector<HookRunOutcome>& outcomes, std::string_view artifacts_dir,
    std::string_view workspace_root, std::string_view session_id) {
  HookOutputSpillContext base_spill{};
  base_spill.artifacts_dir = std::string{artifacts_dir};
  base_spill.cwd = std::string{workspace_root};
  base_spill.session_id = std::string{session_id};

  std::string joined;
  for (const auto& o : outcomes) {
    if (o.cancelled) continue;
    HookOutputSpillContext sctx = base_spill;
    sctx.label = o.name + "-" + o.hook_run_id;
    if (!o.additional_context.empty()) {
      const std::string piece = BudgetHookAdditionalContext(
          o.additional_context, o.additional_context_limit, sctx);
      AppendBlock(joined, piece);
    }
    if (!o.feedback.empty()) {
      HookOutputSpillContext fb_sctx = sctx;
      fb_sctx.label.append("-feedback");
      const std::string fb_piece = BudgetHookAdditionalContext(
          o.feedback, o.additional_context_limit, fb_sctx);
      AppendBlock(joined, fb_piece);
    }
  }
  return WrapHookContextBlock(joined);
}

template <typename ImplT>
bool HasMatchingPostHook(const ImplT& impl, std::string_view tool_name) {
  if (HookRunner::HooksDisabledByDepth() || impl.hooks_config == nullptr ||
      impl.hooks_config->post_tool_use.empty()) {
    return false;
  }
  for (const auto& def : impl.hooks_config->post_tool_use) {
    if (def.Matches(tool_name)) return true;
  }
  return false;
}

void ApplyFinalRewrite(ToolOutcome& outcome, const PostToolChainState& chain) {
  if (!chain.output_rewritten) return;
  outcome.content = chain.current_output;
  outcome.spilled_output_path.reset();
  outcome.raw_byte_size = chain.current_output.size();
  outcome.structured_json = chain.current_structured_json;
  if (!outcome.success) {
    outcome.error_presentation = ToolErrorPresentation::kToolRenderedBody;
    outcome.error.message = chain.current_output;
  }
}

}  // namespace post_hook_detail

void ToolPipeline::Impl::ApplyPostToolHookContext(
    const detail::CallContext& ctx, std::string_view call_id,
    const std::string& context_block, ToolOutcome& outcome) {
  if (context_block.empty()) return;
  if (ctx.result_for == detail::ResultFor::kScript &&
      !ctx.parent_call_id.empty()) {
    post_tool_nested_contexts[ctx.parent_call_id].emplace_back(
        std::string{call_id}, context_block);
    return;
  }
  post_hook_detail::AppendBlock(outcome.content, context_block);
}

void ToolPipeline::Impl::DrainPostToolNestedContext(
    std::string_view outer_call_id, std::string& out_content) {
  const auto it = post_tool_nested_contexts.find(std::string{outer_call_id});
  if (it == post_tool_nested_contexts.end()) return;
  auto items = std::move(it->second);
  post_tool_nested_contexts.erase(it);
  std::sort(items.begin(), items.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  std::string joined;
  for (const auto& item : items) {
    post_hook_detail::AppendBlock(joined, item.second);
  }
  post_hook_detail::AppendBlock(out_content, joined);
}

pike::Task<ToolOutcome> ToolPipeline::Impl::RunPostToolUseHooks(
    pike::WeakHandle<Impl> owner, detail::ValidatedCall call,
    detail::CallContext ctx, detail::CallRoute route, ToolOutcome outcome,
    pike::CancelToken token) {
  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled() ||
      outcome.error.code == pike::ErrorCode::kCancelled) {
    co_return outcome;
  }
  if (!post_hook_detail::HasMatchingPostHook(*impl, call.request.name)) {
    co_return outcome;
  }

  const ToolApprovalRequest approval = detail::BuildApprovalRequestForCall(
      call, impl->canonical_roots, route == detail::CallRoute::kScript,
      ctx.parent_call_id);

  HookRunRequest hreq{};
  hreq.event_kind = HookEventKind::kPostToolUse;
  hreq.hooks = impl->hooks_config->post_tool_use;
  hreq.matcher_subject = call.request.name;
  hreq.tool_call_id = call.request.id;
  hreq.parent_tool_call_id = ctx.parent_call_id;
  hreq.route = std::string{post_hook_detail::RouteWireName(route)};
  hreq.context.session_id = ctx.bash_env.session_id;
  hreq.context.turn_id = ctx.bash_env.turn_id;
  hreq.context.cwd = impl->config.workspace_root;
  if (!ctx.bash_env.session_locator.empty()) {
    hreq.context.session_locator = ctx.bash_env.session_locator;
  }
  hreq.context.model = ctx.bash_env.model;
  hreq.context.execution_policy = impl->execution_policy.preset;
  hreq.default_sandbox = impl->hooks_config->sandbox;
  hreq.sandbox_writable_roots = impl->canonical_roots;
  hreq.cancel_token = token;

  const auto chain = std::make_shared<post_hook_detail::PostToolChainState>();
  chain->current_output = post_hook_detail::InitialToolOutput(outcome);
  chain->current_structured_json =
      post_hook_detail::ValidStructuredObjectJson(outcome.structured_json);

  const std::string tool_name = call.request.name;
  const std::string args_json = post_hook_detail::ValidArgumentsObjectJson(
      outcome.resolved_arguments_json.value_or(call.request.arguments));
  const std::vector<std::string> target_paths = approval.target_paths;
  const bool read_only = approval.read_only;
  const bool tool_success = outcome.success;
  const std::string error_code{
      outcome.success ? std::string{}
                      : std::string{pike::ErrorCodeName(outcome.error.code)}};
  const std::string error_message = outcome.error.message;
  const std::string initial_spill_path =
      outcome.spilled_output_path.value_or("");
  const bool is_dynamic = call.spec == nullptr;

  hreq.write_event_fields = [tool_name, args_json, target_paths, read_only,
                             tool_success, error_code, error_message,
                             initial_spill_path, chain](pike::json::Writer& w) {
    w.BeginObject("tool");
    w.Field("name", tool_name);
    w.RawField("arguments", args_json);
    w.StrArrayField("target_paths", target_paths);
    w.Field("read_only", read_only);
    w.Field("success", tool_success);
    if (!tool_success) {
      w.BeginObject("error");
      w.Field("code", error_code);
      w.Field("message", error_message);
      w.EndObject();
    }
    w.Field("output", chain->current_output);
    if (!chain->output_rewritten && !initial_spill_path.empty()) {
      w.Field("spilled_output_path", initial_spill_path);
    }
    if (chain->current_structured_json.has_value() &&
        !pike::TrimAscii(*chain->current_structured_json).empty()) {
      w.RawField("structured_output", *chain->current_structured_json);
    }
    w.EndObject();
  };
  hreq.on_hook_completed = [chain, is_dynamic](const HookRunOutcome& o) {
    if (o.updated_output.has_value()) {
      chain->current_output = *o.updated_output;
      chain->output_rewritten = true;
      post_hook_detail::ApplyRewriteToStructuredJson(
          chain->current_structured_json, chain->current_output, is_dynamic);
    }
  };
  // `post_tool_use` never control-denies an already-completed execution:
  // all matching synchronous hooks run sequentially in canonical order.
  hreq.stop_when = {};

  const std::string artifacts_dir = impl->config.artifacts_dir;
  const std::string workspace_root = impl->config.workspace_root;
  const std::string session_id = ctx.bash_env.session_id;

  auto runner = impl->EnsureHookRunner();
  const HookRunSummary summary = co_await runner->RunSync(std::move(hreq));

  // Re-check owner liveness across the hook suspension before touching `Impl`.
  // `outcome` and `chain` are owned by this frame / shared_ptr and stay valid.
  post_hook_detail::ApplyFinalRewrite(outcome, *chain);
  const std::string context_block = post_hook_detail::BuildPostToolContextBlock(
      summary.outcomes, artifacts_dir, workspace_root, session_id);
  if (Impl* cur = owner.Get(); cur != nullptr) {
    cur->ApplyPostToolHookContext(ctx, call.request.id, context_block, outcome);
  }
  co_return outcome;
}

}  // namespace pike::tools
