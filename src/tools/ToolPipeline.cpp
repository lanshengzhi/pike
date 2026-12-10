#include "pike/tools/ToolPipeline.hpp"

#include "BashSpill.hpp"
#include "ToolPipelineImpl.hpp"
#include "ToolSearchRanker.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/config/Settings.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/PathUtils.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/StringUtils.hpp"

#include <limits.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools {
namespace {

using SingleToolCallback = std::move_only_function<void(ToolOutcome)>;

bool CliAllModifiers(const std::vector<std::string>& cli) noexcept {
  return std::all_of(cli.begin(), cli.end(), [](const std::string& e) {
    return pike::config::IsToolModifier(e);
  });
}

bool CliMatchesPositive(const std::vector<std::string>& cli,
                        std::string_view name) noexcept {
  return std::any_of(cli.begin(), cli.end(), [&](const std::string& pat) {
    return !pike::config::IsToolModifier(pat) &&
           detail::MatchesToolPattern(pat, name);
  });
}

void ApplyCliModifierOverrides(const std::vector<std::string>& cli,
                               std::string_view name, bool& active) noexcept {
  for (const std::string& entry : cli) {
    if (pike::config::IsToolModifier(entry) && entry.size() > 1U &&
        detail::MatchesToolPattern(std::string_view{entry}.substr(1U), name)) {
      active = (entry[0] == '+');
    }
  }
}

std::vector<std::string> ResolveDefaultTools(
    const std::vector<std::string>& entries, bool background_tasks_enabled) {
  std::vector<std::string> explicit_base;
  bool has_explicit = false, has_modifier = false;
  for (const std::string& raw : entries) {
    const std::string_view trimmed = pike::TrimAscii(raw);
    if (trimmed.empty()) continue;
    if (pike::config::IsToolModifier(trimmed)) {
      has_modifier = true;
    } else {
      has_explicit = true;
      if (std::find(explicit_base.begin(), explicit_base.end(), trimmed) ==
          explicit_base.end()) {
        explicit_base.emplace_back(trimmed);
      }
    }
  }
  if (!has_explicit) {
    if (!has_modifier) return {};
    const auto defaults =
        detail::DefaultActiveToolNames(background_tasks_enabled);
    std::vector<std::string> base(defaults.begin(), defaults.end());
    return pike::config::ApplyToolModifiers(base, entries);
  }
  return pike::config::ApplyToolModifiers(explicit_base, entries);
}

using detail::CancelledOutcome;
using detail::RunMaybeOffloaded;

std::vector<ToolOutcome> CancelledOutcomes(
    std::span<const ToolCallRequest> calls) {
  std::vector<ToolOutcome> out;
  out.reserve(calls.size());
  for (const ToolCallRequest& req : calls) out.push_back(CancelledOutcome(req));
  return out;
}

ToolOutcome DynamicResultToOutcome(const ToolCallRequest& req,
                                   pike::Result<DynamicToolResult> res) {
  if (!res.has_value()) {
    return res.error().code == pike::ErrorCode::kCancelled
               ? CancelledOutcome(req)
               : detail::FailOutcome(req, std::move(res.error()));
  }
  ToolOutcome out =
      res->is_error ? detail::FailOutcome(
                          req,
                          pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                          res->content),
                          res->content)
                    : detail::OkOutcome(req, std::move(res->content));
  out.content_blocks = std::move(res->content_blocks);
  out.structured_json = std::move(res->structured_json);
  return out;
}

bool IsReadOnlyCall(const detail::ValidatedCall& call) noexcept {
  return call.spec != nullptr
             ? call.spec->read_only
             : (call.dynamic != nullptr && call.dynamic->read_only);
}

template <typename StartFn>
auto AwaitAsyncTool(
    ToolCallRequest request, StartFn&& start_fn, pike::CancelToken token,
    pike::AsyncCancelMode cancel_mode = pike::AsyncCancelMode::kImmediate) {
  return pike::AwaitAsyncOp<ToolOutcome>(
      std::forward<StartFn>(start_fn),
      [request = std::move(request)]() { return CancelledOutcome(request); },
      std::move(token), cancel_mode);
}

template <typename OwnerT, typename StartFn>
auto AwaitOwnedAsyncTool(
    pike::WeakHandle<OwnerT> owner, ToolCallRequest request, StartFn&& start_fn,
    pike::CancelToken token,
    pike::AsyncCancelMode cancel_mode = pike::AsyncCancelMode::kImmediate) {
  return pike::AwaitAsyncOp<ToolOutcome>(
      std::move(owner), std::forward<StartFn>(start_fn),
      [request = std::move(request)]() { return CancelledOutcome(request); },
      std::move(token), cancel_mode);
}

template <typename ImplT>
bool ShouldDeclareTopLevel(const ImplT& impl, ToolExposure exposure) noexcept {
  if (exposure == ToolExposure::kHidden) return false;
  if (!impl.IsCodemodeOnlyActive()) return true;
  return exposure == ToolExposure::kModelOnly;
}

template <typename ImplT>
pike::ai::ToolSchema BuildBuiltinSchema(const ImplT& impl,
                                        const detail::ToolSpec& spec) {
  std::string description =
      spec.kind == detail::ToolKind::kCodemode
          ? impl.BuildCodemodeToolDescription()
          : impl.DecorateDescriptionForCodemode(spec.name, spec.description);
  pike::ai::ToolSchema schema{
      .name = std::string{spec.name},
      .description = std::move(description),
      .parameters_json = std::string{impl.ParametersSchemaFor(spec)},
  };
  if (spec.kind == detail::ToolKind::kCodemode) {
    schema.openai_lark_grammar =
        std::string{detail::CodemodeFreeformLarkGrammar()};
  }
  return schema;
}

template <typename ImplT>
pike::ai::ToolSchema BuildDynamicSchema(const ImplT& impl,
                                        const DynamicTool& dyn) {
  pike::ai::ToolSchema schema = dyn.schema;
  schema.description = impl.DecorateDescriptionForCodemode(
      dyn.schema.name, dyn.schema.description);
  return schema;
}

template <typename ImplT>
std::expected<detail::ValidatedCall, ToolOutcome> ValidateToolCallWrapper(
    const ImplT& impl, const ToolCallRequest& wrapper_call,
    const detail::ToolCallArgs& wrapper_args) {
  auto fail_wrapper = [&](pike::Error err) {
    return std::unexpected(detail::FailOutcome(wrapper_call, std::move(err)));
  };
  const std::string& target_name = wrapper_args.name;
  if (impl.selection.no_tools) {
    return fail_wrapper(pike::MakeError(
        pike::ErrorCode::kToolValidationFailed,
        "tool '" + target_name + "' is disabled by tool selection"));
  }
  if (impl.IsExcludedBySelection(target_name)) {
    return fail_wrapper(pike::MakeError(
        pike::ErrorCode::kToolValidationFailed,
        "tool '" + target_name + "' is excluded by tool selection"));
  }
  const detail::ToolSpec* target_spec = impl.FindBuiltin(target_name);
  const DynamicTool* target_dyn =
      target_spec == nullptr ? impl.FindDynamic(target_name) : nullptr;
  if (target_spec == nullptr && target_dyn == nullptr) {
    return fail_wrapper(pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                                        "unknown tool '" + target_name + "'"));
  }

  const std::string target_args =
      wrapper_args.arguments.has_value() &&
              !wrapper_args.arguments->raw_json.empty()
          ? wrapper_args.arguments->raw_json
          : std::string{"{}"};
  ToolCallRequest target_req{
      .id = wrapper_call.id,
      .name = target_name,
      .arguments = target_args,
  };
  auto fail_target = [&](pike::Error err, std::string detail = {}) {
    ToolOutcome out =
        detail::FailOutcome(target_req, std::move(err), std::move(detail));
    out.resolved_arguments_json = target_req.arguments;
    return std::unexpected(std::move(out));
  };

  if (target_spec != nullptr) {
    if (target_spec->exposure == ToolExposure::kHidden) {
      return fail_target(
          pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                          "tool '" + target_name + "' is hidden"));
    }
    if (target_spec->exposure == ToolExposure::kModelOnly) {
      return fail_target(pike::MakeError(
          pike::ErrorCode::kToolValidationFailed,
          "tool '" + target_name +
              "' is model-only and cannot be invoked via tool_call"));
    }
    if (impl.selection.no_builtin_tools &&
        detail::IsCoreBuiltinToolName(
            target_spec->name, impl.config.bash.background_tasks_enabled)) {
      return fail_target(pike::MakeError(
          pike::ErrorCode::kToolValidationFailed,
          "tool '" + target_name + "' is disabled by tool selection"));
    }
    if (impl.IsExcludedByCliTools(target_spec->name, false)) {
      return fail_target(pike::MakeError(
          pike::ErrorCode::kToolValidationFailed,
          "tool '" + target_name + "' is excluded by tool selection"));
    }
    if (!impl.IsActiveTool(target_spec->name)) {
      return fail_target(
          pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                          "tool '" + target_name + "' is not active"));
    }
    auto checked = detail::ValidateBuiltinArguments(
        target_spec->kind, target_req,
        detail::BuiltinValidationOptions{
            .background_tasks_enabled =
                impl.config.bash.background_tasks_enabled});
    if (!checked.has_value()) {
      return fail_target(
          std::move(checked.error()),
          "Expected inputSchema:\n" +
              std::string{impl.ParametersSchemaFor(*target_spec)});
    }
    return detail::ValidatedCall{
        .request = std::move(target_req),
        .spec = target_spec,
        .args = std::move(*checked),
        .is_unwrapped_tool_call = true,
    };
  }

  if (target_dyn->exposure == ToolExposure::kHidden) {
    return fail_target(pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                                       "tool '" + target_name + "' is hidden"));
  }
  if (target_dyn->exposure == ToolExposure::kModelOnly) {
    return fail_target(pike::MakeError(
        pike::ErrorCode::kToolValidationFailed,
        "tool '" + target_name +
            "' is model-only and cannot be invoked via tool_call"));
  }
  if (impl.IsExcludedByCliTools(
          target_dyn->schema.name,
          target_dyn->exposure == ToolExposure::kDeferred)) {
    return fail_target(pike::MakeError(
        pike::ErrorCode::kToolValidationFailed,
        "tool '" + target_name + "' is excluded by tool selection"));
  }
  if (target_dyn->exposure == ToolExposure::kDirect &&
      !impl.IsActiveTool(target_dyn->schema.name)) {
    return fail_target(
        pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                        "tool '" + target_name + "' is not active"));
  }
  if (const pike::Status st = detail::ValidateDynamicArgumentsAgainstSchema(
          target_dyn->schema.name, target_req.arguments,
          target_dyn->schema.parameters_json);
      !st.has_value()) {
    return fail_target(st.error(), "Expected inputSchema:\n" +
                                       target_dyn->schema.parameters_json);
  }
  return detail::ValidatedCall{
      .request = std::move(target_req),
      .dynamic = target_dyn,
      .args = detail::ReadArgs{},
      .is_unwrapped_tool_call = true,
  };
}

template <typename ImplT>
std::expected<detail::ValidatedCall, ToolOutcome> ValidateCall(
    const ImplT& impl, const ToolCallRequest& call) {
  const detail::ToolSpec* spec = impl.FindBuiltin(call.name);
  if (spec == nullptr) {
    const DynamicTool* dynamic = impl.FindDynamic(call.name);
    if (dynamic == nullptr) {
      return std::unexpected(detail::FailOutcome(
          call, pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                                "unknown tool '" + call.name + "'")));
    }
    if (dynamic->exposure == ToolExposure::kHidden) {
      return std::unexpected(detail::FailOutcome(
          call, pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                                "tool '" + call.name + "' is hidden")));
    }
    if (const pike::Status st =
            detail::ValidateDynamicArgumentsJson(call.name, call.arguments);
        !st.has_value()) {
      return std::unexpected(detail::FailOutcome(call, st.error()));
    }
    return detail::ValidatedCall{
        .request = call, .dynamic = dynamic, .args = detail::ReadArgs{}};
  }
  auto args = detail::ValidateBuiltinArguments(
      spec->kind, call,
      detail::BuiltinValidationOptions{
          .background_tasks_enabled =
              impl.config.bash.background_tasks_enabled});
  if (!args.has_value()) {
    return std::unexpected(detail::FailOutcome(call, std::move(args.error())));
  }
  if (spec->kind == detail::ToolKind::kToolCall) {
    return ValidateToolCallWrapper(impl, call,
                                   std::get<detail::ToolCallArgs>(*args));
  }
  return detail::ValidatedCall{
      .request = call, .spec = spec, .args = std::move(*args)};
}

template <typename ImplT>
ToolOutcome ExecuteToolSearch(const ImplT& impl, const ToolCallRequest& request,
                              const detail::ToolSearchArgs& args) {
  std::unordered_set<std::string> active_set(impl.active_tools.begin(),
                                             impl.active_tools.end());
  std::vector<detail::ToolSearchDocument> docs;
  std::unordered_map<std::string_view, const DynamicTool*> by_name;
  for (const auto& entry : impl.dynamic_tools) {
    if (entry->exposure != ToolExposure::kDeferred ||
        active_set.contains(entry->schema.name) ||
        impl.IsExcludedBySelection(entry->schema.name) ||
        impl.IsExcludedByCliTools(entry->schema.name, true)) {
      continue;
    }
    const auto& ns = entry->tool_namespace;
    docs.push_back(detail::CreateToolSearchDocument(
        entry->schema.name, entry->schema.description,
        entry->schema.parameters_json, ns ? ns->name : std::string_view{},
        ns ? ns->description : std::string_view{},
        ns ? ns->instructions : std::string_view{}));
    by_name.emplace(entry->schema.name, entry.get());
  }

  const auto matches = detail::RankToolSearch(
      args.query, docs, static_cast<std::size_t>(args.limit));
  if (matches.empty()) {
    return detail::OkOutcome(request, "No matching tools found.");
  }

  pike::json::Writer w;
  w.BeginObject();
  w.BeginArray("tools");
  for (const auto& m : matches) {
    const auto it = by_name.find(m.name);
    if (it == by_name.end() || it->second == nullptr) continue;
    const DynamicTool& dyn = *it->second;
    w.BeginObject();
    w.Field("name", dyn.schema.name);
    w.Field("description", dyn.schema.description);
    w.RawField("inputSchema",
               dyn.schema.parameters_json.empty()
                   ? std::string_view{R"({"type":"object"})"}
                   : std::string_view{dyn.schema.parameters_json});
    if (dyn.output_schema_json.has_value() &&
        !dyn.output_schema_json->empty()) {
      w.RawField("outputSchema", *dyn.output_schema_json);
    }
    w.EndObject();
  }
  w.EndArray();
  w.Field("usage",
          "Invoke any returned tool via tool_call({\"name\": \"<tool_name>\", "
          "\"arguments\": {...}}).");
  w.EndObject();
  std::string body = w.Finish();
  ToolOutcome out = detail::OkOutcome(request, body);
  out.structured_json = std::move(body);
  return out;
}

struct BatchGateState {
  bool declined{false};
  pike::CancelSource skip_queued{};
};

template <typename ImplT>
pike::Task<ToolOutcome> ExecuteSingleCall(
    pike::WeakHandle<ImplT> owner, const detail::ValidatedCall& call,
    const BashSessionEnv& bash_env, detail::ReadExecutionOptions read_options,
    pike::CancelToken token,
    std::shared_ptr<BatchGateState> batch_gate = nullptr,
    const std::map<std::string, std::string>* codemode_store = nullptr) {
  const ToolCallRequest req = call.request;
  auto finish = [&](ToolOutcome out) {
    if (call.is_unwrapped_tool_call &&
        !out.resolved_arguments_json.has_value()) {
      out.resolved_arguments_json = req.arguments;
    }
    return out;
  };
  auto* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    co_return finish(CancelledOutcome(req));
  }
  if (batch_gate != nullptr && batch_gate->declined) {
    co_return finish(detail::SkippedAfterDeclineOutcome(req));
  }
  if (auto obs = impl->config.observer) {
    obs(req, ToolPipeline::ExecutionPhase::kStarted);
  }
  impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    if (impl != nullptr) {
      if (auto obs = impl->config.observer) {
        obs(req, ToolPipeline::ExecutionPhase::kFinished);
      }
    }
    co_return finish(CancelledOutcome(req));
  }

  // Link the batch's external CancelToken with `batch_gate->skip_queued` so an
  // earlier decline in a parallel wave wakes queued siblings immediately.
  pike::CancelSource linked_cancel{};
  pike::CancelToken::Registration ext_reg{};
  pike::CancelToken::Registration skip_reg{};
  if (token.CanBeCancelled()) {
    ext_reg = token.OnCancel([&linked_cancel]() { linked_cancel.Cancel(); });
  }
  if (batch_gate != nullptr) {
    skip_reg = batch_gate->skip_queued.Token().OnCancel(
        [&linked_cancel]() { linked_cancel.Cancel(); });
  }

  const ToolApprovalRequest approval_req =
      detail::BuildApprovalRequestForCall(call, impl->canonical_roots);
  const auto gate = co_await ImplT::GateAndAuthorizeCall(owner, approval_req,
                                                         linked_cancel.Token());
  ext_reg.Reset();
  skip_reg.Reset();

  ToolOutcome outcome{};
  if (batch_gate != nullptr && batch_gate->declined && !token.IsCancelled() &&
      gate.kind == ImplT::GateOutcomeKind::kCancelled) {
    outcome = detail::SkippedAfterDeclineOutcome(req);
  } else {
    switch (gate.kind) {
      case ImplT::GateOutcomeKind::kAllow:
        if (!owner.Alive() || token.IsCancelled()) {
          outcome = CancelledOutcome(req);
        } else if (batch_gate != nullptr && batch_gate->declined) {
          outcome = detail::SkippedAfterDeclineOutcome(req);
        } else {
          outcome = co_await ImplT::RunToolBody(owner, call, bash_env,
                                                std::move(read_options), token,
                                                codemode_store);
        }
        break;
      case ImplT::GateOutcomeKind::kDeniedByPolicy:
        outcome =
            detail::DeniedByPolicyOutcome(req, gate.message, gate.reason_code);
        break;
      case ImplT::GateOutcomeKind::kDeclinedByUser:
        if (batch_gate != nullptr) {
          batch_gate->declined = true;
          batch_gate->skip_queued.Cancel();
        }
        outcome = detail::DeclinedByUserOutcome(req, gate.feedback);
        break;
      case ImplT::GateOutcomeKind::kSkippedAfterDecline:
        outcome = detail::SkippedAfterDeclineOutcome(req);
        break;
      case ImplT::GateOutcomeKind::kCancelled:
        outcome = CancelledOutcome(req);
        break;
    }
  }
  if (auto* cur = owner.Get(); cur != nullptr) {
    if (auto obs = cur->config.observer) {
      obs(req, ToolPipeline::ExecutionPhase::kFinished);
    }
  }
  co_return finish(std::move(outcome));
}

}  // namespace

// ---- ToolPipeline::Impl -----------------------------------------------------

ToolPipeline::Impl::Impl(pike::EventLoop& loop_ref, Config cfg)
    : loop(loop_ref),
      config(std::move(cfg)),
      procs(loop_ref),
      bash_executor(loop_ref, config.bash, config.workspace_root,
                    config.artifacts_dir, std::move(config.output_observer),
                    std::move(config.background_job_started_observer),
                    std::move(config.background_job_completed_observer)),
      codemode_executor(loop_ref, procs, config.codemode, config.workspace_root,
                        config.artifacts_dir,
                        std::move(config.progress_observer)),
      execution_policy(config.execution_policy),
      plan_mode(config.plan_mode),
      approval_handler(std::move(config.approval_handler)),
      question_handler(std::move(config.question_handler)),
      selection(config.selection) {
  ApplyWorkspaceRoot(std::move(config.workspace_root));
  if (!config.initial_active_tools.empty()) {
    SetActiveTools(config.initial_active_tools);
  } else {
    RecomputeActiveTools();
  }
}

ToolPipeline::Impl::~Impl() {
  lifetime.Invalidate();
  auto batches = std::move(active_batches);
  active_batches.clear();
  for (const auto& batch : batches) {
    batch->cancelled = true;
    batch->task_op.Cancel();
    batch->cancel.Cancel();
  }
}

void ToolPipeline::Impl::ApplyWorkspaceRoot(std::string root) {
  config_error.reset();
  config.workspace_root = std::move(root);
  if (config.workspace_root.empty()) {
    config_error = pike::MakeError(pike::ErrorCode::kInvalidArgument,
                                   "tool pipeline requires a workspace_root");
  } else {
    std::array<char, PATH_MAX> resolved{};
    if (::realpath(config.workspace_root.c_str(), resolved.data()) == nullptr) {
      config_error = pike::MakeError(
          pike::ErrorCode::kInvalidArgument,
          "workspace_root '" + config.workspace_root +
              "' is not an existing directory: " + std::strerror(errno));
    } else {
      config.workspace_root = resolved.data();
    }
  }
  bash_executor.UpdateWorkspaceRoot(config.workspace_root);
  codemode_executor.UpdateWorkspaceRoot(config.workspace_root);
  RecomputeAllowedRoots();
}

void ToolPipeline::Impl::RecomputeAllowedRoots() {
  if (config_error.has_value()) {
    canonical_roots.clear();
    return;
  }
  canonical_roots = detail::CanonicalizeAllowedRoots(
      config.workspace_root, execution_policy.extra_roots);
}

PolicyDisposition ToolPipeline::Impl::EvaluateApprovalRequest(
    const ToolApprovalRequest& request) const {
  return detail::EvaluateToolApprovalRequest(execution_policy, session_grants,
                                             request, plan_mode);
}

pike::Task<ToolPipeline::Impl::GateResult>
ToolPipeline::Impl::GateAndAuthorizeCall(pike::WeakHandle<Impl> owner,
                                         ToolApprovalRequest request,
                                         pike::CancelToken token,
                                         ApprovalWaitObserver on_wait_changed) {
  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    co_return GateResult{.kind = GateOutcomeKind::kCancelled,
                         .message = "Operation aborted"};
  }
  const detail::PolicyEvaluation eval =
      detail::EvaluateToolApprovalRequestDetailed(impl->execution_policy,
                                                  impl->session_grants, request,
                                                  impl->plan_mode);
  if (eval.disposition == PolicyDisposition::kAllow) {
    co_return GateResult{.kind = GateOutcomeKind::kAllow};
  }
  if (eval.disposition == PolicyDisposition::kDeny) {
    if (eval.denied_by_plan_mode) {
      co_return GateResult{
          .kind = GateOutcomeKind::kDeniedByPolicy,
          .message = "Tool '" + request.tool_name +
                     "' is denied in Plan Mode (read-only).",
          .reason_code = "plan_mode_deny",
      };
    }
    co_return GateResult{
        .kind = GateOutcomeKind::kDeniedByPolicy,
        .message =
            "Tool '" + request.tool_name + "' is denied by execution policy.",
        .reason_code = "execution_policy_deny",
    };
  }
  auto handler = impl->approval_handler;
  if (!handler) {
    co_return GateResult{
        .kind = GateOutcomeKind::kDeniedByPolicy,
        .message = "Tool '" + request.tool_name +
                   "' requires approval, but no interaction handler is "
                   "attached.",
        .reason_code = "no_interaction_handler",
    };
  }

  struct WaitGuard {
    ApprovalWaitObserver observer;
    bool notified{false};
    explicit WaitGuard(ApprovalWaitObserver obs) : observer(std::move(obs)) {
      if (observer) {
        notified = true;
        observer(true);
      }
    }
    WaitGuard(const WaitGuard&) = delete;
    WaitGuard& operator=(const WaitGuard&) = delete;
    WaitGuard(WaitGuard&&) = delete;
    WaitGuard& operator=(WaitGuard&&) = delete;
    ~WaitGuard() {
      if (notified && observer) {
        observer(false);
      }
    }
  } wait_guard{std::move(on_wait_changed)};

  pike::Result<ToolApprovalDecision> res = co_await handler(request, token);

  Impl* cur = owner.Get();
  if (cur == nullptr || token.IsCancelled()) {
    co_return GateResult{.kind = GateOutcomeKind::kCancelled,
                         .message = "Operation aborted"};
  }
  if (!res.has_value()) {
    if (res.error().code == pike::ErrorCode::kCancelled) {
      co_return GateResult{.kind = GateOutcomeKind::kCancelled,
                           .message = "Operation aborted"};
    }
    co_return GateResult{
        .kind = GateOutcomeKind::kDeniedByPolicy,
        .message = res.error().message.empty()
                       ? ("Tool '" + request.tool_name +
                          "' denied by execution policy.")
                       : res.error().message,
        .reason_code = "execution_policy_deny",
    };
  }

  switch (res->kind) {
    case ToolApprovalDecisionKind::kAccept:
      co_return GateResult{.kind = GateOutcomeKind::kAllow};
    case ToolApprovalDecisionKind::kAcceptForSession:
      if (!res->session_grants.empty()) {
        detail::AppendUniqueSessionGrants(cur->session_grants,
                                          res->session_grants);
      } else {
        detail::AppendUniqueSessionGrants(cur->session_grants,
                                          request.proposed_session_grants);
      }
      co_return GateResult{.kind = GateOutcomeKind::kAllow};
    case ToolApprovalDecisionKind::kDecline:
      co_return GateResult{
          .kind = GateOutcomeKind::kDeclinedByUser,
          .message = detail::FormatDeclinedMessage(res->feedback),
          .feedback = std::move(res->feedback),
      };
    case ToolApprovalDecisionKind::kCancel:
      co_return GateResult{.kind = GateOutcomeKind::kCancelled,
                           .message = "Operation aborted"};
  }
  co_return GateResult{.kind = GateOutcomeKind::kDeniedByPolicy,
                       .message = "Tool '" + request.tool_name + "' denied.",
                       .reason_code = "unknown_decision"};
}

const detail::ToolSpec* ToolPipeline::Impl::FindBuiltin(
    std::string_view name) const noexcept {
  return detail::FindTool(name, config.bash.background_tasks_enabled);
}

std::string_view ToolPipeline::Impl::ParametersSchemaFor(
    const detail::ToolSpec& spec) const noexcept {
  return spec.kind == detail::ToolKind::kBash
             ? detail::BashParametersSchema(
                   config.bash.background_tasks_enabled)
             : spec.parameters_schema;
}

const DynamicTool* ToolPipeline::Impl::FindDynamic(
    std::string_view name) const {
  for (const auto& entry : dynamic_tools) {
    if (entry->schema.name == name) return entry.get();
  }
  return nullptr;
}

DynamicTool* ToolPipeline::Impl::FindDynamicMutable(std::string_view name) {
  for (const auto& tool : dynamic_tools) {
    if (tool->schema.name == name) return tool.get();
  }
  return nullptr;
}

bool ToolPipeline::Impl::IsExcludedBySelection(std::string_view name) const {
  return std::any_of(selection.exclude_tools.begin(),
                     selection.exclude_tools.end(), [&](const std::string& p) {
                       return detail::MatchesToolPattern(p, name);
                     });
}

bool ToolPipeline::Impl::IsExcludedByCliTools(
    std::string_view name, bool enforce_positive_allowlist) const {
  if (!selection.cli_tools.has_value() || selection.cli_tools->empty()) {
    return false;
  }
  const auto& cli = *selection.cli_tools;
  bool allowed = (!enforce_positive_allowlist || CliAllModifiers(cli))
                     ? true
                     : CliMatchesPositive(cli, name);
  ApplyCliModifierOverrides(cli, name, allowed);
  return !allowed;
}

bool ToolPipeline::Impl::IsActiveTool(std::string_view name) const {
  return std::find(active_tools.begin(), active_tools.end(), name) !=
         active_tools.end();
}

bool ToolPipeline::Impl::IsCodemodeActive() const {
  return IsActiveTool("codemode");
}

bool ToolPipeline::Impl::IsCodemodeOnlyActive() const {
  return config.codemode.mode == CodemodeMode::kOnly && IsCodemodeActive();
}

void ToolPipeline::Impl::SetActiveTools(std::vector<std::string> names) {
  active_tools.clear();
  std::unordered_set<std::string> seen;
  for (std::string& name : names) {
    const DynamicTool* dyn = FindDynamic(name);
    if (FindBuiltin(name) == nullptr &&
        (dyn == nullptr || dyn->exposure == ToolExposure::kHidden)) {
      continue;
    }
    if (seen.insert(name).second) active_tools.push_back(std::move(name));
  }
}

std::vector<pike::ai::ToolSchema> ToolPipeline::Impl::ActivateTools(
    std::span<const std::string> names) {
  std::vector<pike::ai::ToolSchema> added;
  std::unordered_set<std::string> existing(active_tools.begin(),
                                           active_tools.end());
  for (const std::string& name : names) {
    if (existing.contains(name)) continue;
    if (const detail::ToolSpec* spec = FindBuiltin(name)) {
      active_tools.push_back(name);
      existing.insert(name);
      if (ShouldDeclareTopLevel(*this, spec->exposure)) {
        added.push_back(BuildBuiltinSchema(*this, *spec));
      }
    } else if (const DynamicTool* dyn = FindDynamic(name);
               dyn != nullptr && dyn->exposure != ToolExposure::kHidden) {
      active_tools.push_back(name);
      existing.insert(name);
      if (ShouldDeclareTopLevel(*this, dyn->exposure)) {
        added.push_back(BuildDynamicSchema(*this, *dyn));
      }
    }
  }
  return added;
}

void ToolPipeline::Impl::RecomputeActiveTools() {
  if (selection.no_tools) {
    active_tools.clear();
    return;
  }
  std::vector<std::string> base;
  if (!selection.no_builtin_tools) {
    if (selection.settings_default_tools.has_value()) {
      base = ResolveDefaultTools(*selection.settings_default_tools,
                                 config.bash.background_tasks_enabled);
    } else {
      const auto defs =
          detail::DefaultActiveToolNames(config.bash.background_tasks_enabled);
      base.assign(defs.begin(), defs.end());
    }
  }
  for (const auto& entry : dynamic_tools) {
    if (entry->exposure == ToolExposure::kDirect) {
      base.push_back(entry->schema.name);
    }
  }

  std::vector<std::string> result;
  if (selection.cli_tools.has_value() && !selection.cli_tools->empty()) {
    const auto& cli = *selection.cli_tools;
    if (CliAllModifiers(cli)) {
      result = pike::config::ApplyToolModifiers(base, cli);
    } else {
      const bool mentions_mcp = std::any_of(
          cli.begin(), cli.end(),
          [](const std::string& e) { return e.starts_with("mcp__"); });
      for (const detail::ToolSpec& spec : detail::BuiltinToolSpecs()) {
        if (spec.requires_background_tasks &&
            !config.bash.background_tasks_enabled) {
          continue;
        }
        if (selection.no_builtin_tools &&
            detail::IsCoreBuiltinToolName(
                spec.name, config.bash.background_tasks_enabled)) {
          continue;
        }
        if (CliMatchesPositive(cli, spec.name)) result.emplace_back(spec.name);
      }
      for (const auto& entry : dynamic_tools) {
        if (entry->exposure == ToolExposure::kHidden) continue;
        const bool keep_mcp = !mentions_mcp &&
                              entry->exposure == ToolExposure::kDirect &&
                              detail::IsMcpToolName(entry->schema.name);
        if (CliMatchesPositive(cli, entry->schema.name) || keep_mcp) {
          result.push_back(entry->schema.name);
        }
      }
      result = pike::config::ApplyToolModifiers(result, cli);
    }
  } else {
    result = std::move(base);
  }
  if (selection.implicit_activate_codemode && !selection.no_builtin_tools &&
      !IsExcludedByCliTools("codemode", /*enforce_positive_allowlist=*/false) &&
      std::find(result.begin(), result.end(), "codemode") == result.end()) {
    result.emplace_back("codemode");
  }
  std::erase_if(result, [this](const std::string& name) {
    return IsExcludedBySelection(name);
  });
  SetActiveTools(std::move(result));
}

std::vector<pike::ai::ToolSchema> ToolPipeline::Impl::ToolSchemas() const {
  std::vector<pike::ai::ToolSchema> schemas;
  schemas.reserve(active_tools.size());
  for (const std::string& name : active_tools) {
    if (const detail::ToolSpec* spec = FindBuiltin(name)) {
      if (ShouldDeclareTopLevel(*this, spec->exposure)) {
        schemas.push_back(BuildBuiltinSchema(*this, *spec));
      }
    } else if (const DynamicTool* dyn = FindDynamic(name);
               dyn != nullptr && ShouldDeclareTopLevel(*this, dyn->exposure)) {
      schemas.push_back(BuildDynamicSchema(*this, *dyn));
    }
  }
  return schemas;
}

pike::Status ToolPipeline::Impl::ResolveCallTargets(
    detail::ValidatedCall& call) const {
  if (call.spec == nullptr) return pike::Ok();
  auto resolve = [&](std::string_view raw_path) -> pike::Status {
    PIKE_ASSIGN_OR_RETURN(
        call.resolved_path,
        pike::ResolvePathToCwd(raw_path, config.workspace_root));
    return pike::Ok();
  };
  auto opt_or_dot = [](const std::optional<std::string>& p) {
    return (p.has_value() && !p->empty()) ? std::string_view{*p}
                                          : std::string_view{"."};
  };
  switch (call.spec->kind) {
    case detail::ToolKind::kRead:
      return resolve(std::get<detail::ReadArgs>(call.args).path);
    case detail::ToolKind::kWrite:
    case detail::ToolKind::kEdit: {
      const std::string& raw = call.spec->kind == detail::ToolKind::kWrite
                                   ? std::get<detail::WriteArgs>(call.args).path
                                   : std::get<detail::EditArgs>(call.args).path;
      PIKE_TRY(resolve(raw));
      PIKE_ASSIGN_OR_RETURN(call.authorized_identity,
                            detail::InspectFileTarget(call.resolved_path, raw));
      return pike::Ok();
    }
    case detail::ToolKind::kGrep:
      return resolve(opt_or_dot(std::get<detail::GrepParams>(call.args).path));
    case detail::ToolKind::kFind:
      return resolve(opt_or_dot(std::get<detail::FindParams>(call.args).path));
    case detail::ToolKind::kLs:
      return resolve(opt_or_dot(std::get<detail::LsParams>(call.args).path));
    default:
      return pike::Ok();
  }
}

pike::Task<ToolOutcome> ToolPipeline::Impl::RunToolBody(
    pike::WeakHandle<Impl> owner, const detail::ValidatedCall& call,
    const BashSessionEnv& bash_env, detail::ReadExecutionOptions read_options,
    pike::CancelToken token,
    const std::map<std::string, std::string>* codemode_store) {
  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    co_return CancelledOutcome(call.request);
  }
  if (call.spec == nullptr) {
    const DynamicTool* dyn = impl->FindDynamic(call.request.name);
    if (dyn == nullptr || !dyn->start) {
      co_return detail::FailOutcome(
          call.request, pike::MakeError(pike::ErrorCode::kInternal,
                                        "dynamic tool '" + call.request.name +
                                            "' has no registry entry"));
    }
    auto start_fn = dyn->start;
    const ToolCallRequest req = call.request;
    co_return co_await AwaitAsyncTool(
        req,
        [start_fn = std::move(start_fn),
         req](SingleToolCallback done) mutable -> pike::AsyncOp {
          return start_fn(req,
                          [req, done = std::move(done)](
                              pike::Result<DynamicToolResult> res) mutable {
                            if (done)
                              done(DynamicResultToOutcome(req, std::move(res)));
                          });
        },
        std::move(token));
  }

  pike::OffloadPool* pool = impl->config.offload_pool;
  switch (call.spec->kind) {
    case detail::ToolKind::kRead:
      co_return co_await RunMaybeOffloaded(
          pool, call.request, token,
          [req = call.request, args = std::get<detail::ReadArgs>(call.args),
           resolved = call.resolved_path, read_options,
           stop = token]() -> pike::Result<ToolOutcome> {
            return detail::ExecuteRead(req, args, resolved, read_options, stop);
          });
    case detail::ToolKind::kLs:
      co_return co_await RunMaybeOffloaded(
          pool, call.request, std::move(token),
          [req = call.request, resolved = call.resolved_path,
           limit = std::get<detail::LsParams>(call.args).limit]()
              -> pike::Result<ToolOutcome> {
            auto ls_res = detail::ExecuteLs(resolved, limit);
            return ls_res.has_value()
                       ? detail::OkOutcome(req, std::move(*ls_res))
                       : detail::FailOutcome(req, std::move(ls_res.error()));
          });
    case detail::ToolKind::kWrite:
      co_return co_await RunMaybeOffloaded(
          pool, call.request, std::move(token),
          [req = call.request, args = std::get<detail::WriteArgs>(call.args),
           resolved = call.resolved_path,
           auth_id = call.authorized_identity]() -> pike::Result<ToolOutcome> {
            return detail::ExecuteWrite(req, args, resolved, auth_id);
          });
    case detail::ToolKind::kEdit:
      co_return co_await RunMaybeOffloaded(
          pool, call.request, std::move(token),
          [req = call.request, args = std::get<detail::EditArgs>(call.args),
           resolved = call.resolved_path,
           max_read = impl->config.max_read_bytes,
           auth_id = call.authorized_identity]() -> pike::Result<ToolOutcome> {
            return detail::ExecuteEdit(req, args, resolved, max_read, auth_id);
          });
    case detail::ToolKind::kToolSearch:
      co_return ExecuteToolSearch(*impl, call.request,
                                  std::get<detail::ToolSearchArgs>(call.args));
    case detail::ToolKind::kToolCall:
      co_return detail::FailOutcome(
          call.request,
          pike::MakeError(pike::ErrorCode::kInternal,
                          "tool_call must be unwrapped during validation"));
    case detail::ToolKind::kCodemode:
      co_return co_await AwaitOwnedAsyncTool(
          std::move(owner), call.request,
          [&call, parent_id = call.request.id, bash_env,
           initial_store = codemode_store != nullptr
                               ? *codemode_store
                               : std::map<std::string, std::string>{}](
              Impl& cur, SingleToolCallback done) mutable -> pike::AsyncOp {
            return cur.codemode_executor.StartScript(
                call.request, std::get<detail::CodemodeArgs>(call.args),
                bash_env.session_id,
                cur.BuildCodemodeHost(parent_id, bash_env,
                                      std::move(initial_store)),
                std::move(done));
          },
          std::move(token), pike::AsyncCancelMode::kGracefulSettle);
    case detail::ToolKind::kUpdateTodo: {
      const auto& args = std::get<detail::UpdateTodoArgs>(call.args);
      pike::json::Writer w;
      w.BeginObject();
      w.Field("kind", "todo_list");
      w.OptField("explanation", args.explanation);
      w.BeginArray("items");
      for (const auto& item : args.items) {
        w.BeginObject();
        w.OptField("id", item.id);
        w.Field("text", item.text);
        w.Field("status", item.status);
        w.EndObject();
      }
      w.EndArray();
      w.EndObject();
      ToolOutcome out = detail::OkOutcome(
          call.request, "Updated task checklist (" +
                            std::to_string(args.items.size()) +
                            (args.items.size() == 1U ? " item)." : " items)."));
      out.structured_json = w.Finish();
      co_return out;
    }
    case detail::ToolKind::kProposePlan: {
      const auto& args = std::get<detail::ProposePlanArgs>(call.args);
      pike::json::Writer w;
      w.BeginObject();
      w.Field("kind", "proposed_plan");
      w.Field("plan_id", call.request.id);
      w.OptField("title", args.title);
      w.Field("plan_markdown", args.plan_markdown);
      w.EndObject();
      ToolOutcome out = detail::OkOutcome(
          call.request,
          "Proposed plan captured (plan_id: " + call.request.id +
              "). Stop here and wait for operator feedback or next-turn "
              "implementation instructions before making changes.");
      out.structured_json = w.Finish();
      co_return out;
    }
    case detail::ToolKind::kGrep:
    case detail::ToolKind::kFind: {
      const bool is_grep = (call.spec->kind == detail::ToolKind::kGrep);
      const bool structured_grep =
          is_grep && std::get<detail::GrepParams>(call.args).structured;
      const ToolCallRequest req = call.request;
      const std::string session_id_copy = bash_env.session_id;
      ToolOutcome outcome = co_await AwaitAsyncTool(
          req,
          [impl, &call, is_grep,
           req](SingleToolCallback done) -> pike::AsyncOp {
            auto finish = [req, done = std::move(done)](
                              pike::Result<std::string> res) mutable {
              if (!done) return;
              if (res.has_value()) {
                done(detail::OkOutcome(req, std::move(*res)));
              } else if (res.error().code == pike::ErrorCode::kCancelled) {
                done(CancelledOutcome(req));
              } else {
                done(detail::FailOutcome(req, std::move(res.error())));
              }
            };
            return is_grep ? detail::StartGrep(
                                 impl->loop, impl->procs,
                                 std::get<detail::GrepParams>(call.args),
                                 call.resolved_path, std::move(finish),
                                 impl->config.offload_pool,
                                 impl->config.workspace_root)
                           : detail::StartFind(
                                 impl->loop,
                                 std::get<detail::FindParams>(call.args),
                                 call.resolved_path, std::move(finish),
                                 impl->config.offload_pool,
                                 impl->config.workspace_root);
          },
          std::move(token));
      if (Impl* cur = owner.Get();
          cur != nullptr && outcome.success && is_grep && !structured_grep) {
        bash_kernel::MaybeSpillToolOutput(outcome, outcome.content, cur->config,
                                          session_id_copy);
      }
      co_return outcome;
    }
    case detail::ToolKind::kBash:
      co_return co_await AwaitOwnedAsyncTool(
          std::move(owner), call.request,
          [&call, &bash_env](Impl& cur,
                             SingleToolCallback done) -> pike::AsyncOp {
            return cur.bash_executor.StartBash(
                call.request, std::get<detail::BashArgs>(call.args), bash_env,
                std::move(done));
          },
          std::move(token), pike::AsyncCancelMode::kGracefulSettle);
    case detail::ToolKind::kBashStop:
      co_return co_await AwaitOwnedAsyncTool(
          std::move(owner), call.request,
          [req = call.request,
           id = std::get<detail::BashStopArgs>(call.args).id](
              Impl& cur, SingleToolCallback done) -> pike::AsyncOp {
            return cur.bash_executor.StartStopJob(
                id, [req, done = std::move(done)](
                        pike::Result<detail::BashExecutor::StopResult>
                            res) mutable {
                  if (!done) return;
                  done(res.has_value()
                           ? bash_kernel::RenderBashStopToolOutcome(
                                 req, res->completed, res->already_finished)
                           : detail::FailOutcome(req, std::move(res.error())));
                });
          },
          std::move(token));
    case detail::ToolKind::kAskUser: {
      auto handler = impl->question_handler;
      if (!handler) {
        ToolOutcome out = detail::FailOutcome(
            call.request,
            pike::MakeError(
                pike::ErrorCode::kPermissionDenied,
                "ask_user is unavailable in non-interactive sessions; "
                "proceed with reasonable assumptions or state what "
                "information is needed."));
        pike::json::Writer w;
        w.BeginObject();
        w.Field("error", "non_interactive");
        w.Field("message", out.error.message);
        w.EndObject();
        out.structured_json = w.Finish();
        co_return out;
      }
      StructuredQuestionRequest qreq{
          .tool_call_id = call.request.id,
          .questions = std::get<detail::AskUserArgs>(call.args).questions,
      };
      const pike::Result<StructuredQuestionResponse> resp =
          co_await handler(std::move(qreq), token);
      if (token.IsCancelled() || !owner.Alive()) {
        co_return CancelledOutcome(call.request);
      }
      if (!resp.has_value()) {
        if (resp.error().code == pike::ErrorCode::kCancelled) {
          co_return CancelledOutcome(call.request);
        }
        co_return detail::FailOutcome(call.request, resp.error());
      }
      if (resp->outcome == StructuredQuestionOutcome::kCancelled) {
        co_return CancelledOutcome(call.request);
      }
      pike::json::Writer sw;
      sw.BeginObject();
      sw.Field("kind", "structured_question");
      sw.Field("outcome", StructuredQuestionOutcomeName(resp->outcome));
      sw.BeginArray("answers");
      for (const auto& ans : resp->answers) {
        sw.BeginObject();
        sw.Field("question_id", ans.question_id);
        sw.StrArrayField("selected_values", ans.selected_values);
        sw.OptField("custom_text", ans.custom_text);
        sw.EndObject();
      }
      sw.EndArray();
      sw.EndObject();
      std::string structured = sw.Finish();
      ToolOutcome out = detail::OkOutcome(call.request, structured);
      out.structured_json = std::move(structured);
      co_return out;
    }
  }
  co_return detail::FailOutcome(
      call.request,
      pike::MakeError(pike::ErrorCode::kInternal, "unreachable tool kind"));
}

namespace {

struct BatchStep {
  bool read_group;
  std::size_t begin;
  std::size_t end;
};

std::vector<BatchStep> BuildBatchSchedule(
    const std::vector<std::optional<detail::ValidatedCall>>& validated) {
  std::vector<BatchStep> schedule;
  for (std::size_t i = 0; i < validated.size();) {
    const auto& cur_opt = validated[i];
    if (!cur_opt.has_value()) {
      ++i;
      continue;
    }
    if (IsReadOnlyCall(*cur_opt)) {
      const std::size_t begin = i;
      while (i < validated.size()) {
        const auto& next_opt = validated[i];
        if (!next_opt.has_value() || !IsReadOnlyCall(*next_opt)) break;
        ++i;
      }
      schedule.push_back({true, begin, i});
    } else {
      schedule.push_back({false, i, i + 1});
      ++i;
    }
  }
  return schedule;
}

void ApplyCodemodeStoreWrites(std::map<std::string, std::string>& store,
                              const ToolOutcome& outcome) {
  if (!outcome.success || outcome.codemode_store_writes.empty()) {
    return;
  }
  for (const auto& [k, v] : outcome.codemode_store_writes) {
    if (v.has_value()) {
      store.insert_or_assign(k, *v);
    } else {
      store.erase(k);
    }
  }
}

void CancelValidatedRange(
    std::vector<std::optional<detail::ValidatedCall>>& validated,
    std::vector<ToolOutcome>& outcomes, std::size_t begin, std::size_t end) {
  for (std::size_t i = begin; i < end; ++i) {
    if (const auto& opt = validated[i]; opt.has_value()) {
      outcomes[i] = CancelledOutcome(opt->request);
      if (opt->is_unwrapped_tool_call) {
        outcomes[i].resolved_arguments_json = opt->request.arguments;
      }
    }
  }
}

void SkipValidatedRangeAfterDecline(
    std::vector<std::optional<detail::ValidatedCall>>& validated,
    std::vector<ToolOutcome>& outcomes, std::size_t begin, std::size_t end) {
  for (std::size_t i = begin; i < end; ++i) {
    if (const auto& opt = validated[i]; opt.has_value()) {
      outcomes[i] = detail::SkippedAfterDeclineOutcome(opt->request);
      if (opt->is_unwrapped_tool_call) {
        outcomes[i].resolved_arguments_json = opt->request.arguments;
      }
    }
  }
}

template <typename ImplT>
void ResolveValidatedTargetsRange(
    ImplT& cur, std::vector<std::optional<detail::ValidatedCall>>& validated,
    std::vector<ToolOutcome>& outcomes, std::size_t begin, std::size_t end) {
  for (std::size_t i = begin; i < end; ++i) {
    auto& opt = validated[i];
    if (!opt.has_value()) continue;
    if (const pike::Status res = cur.ResolveCallTargets(*opt);
        !res.has_value()) {
      outcomes[i] = detail::FailOutcome(opt->request, res.error());
      if (opt->is_unwrapped_tool_call) {
        outcomes[i].resolved_arguments_json = opt->request.arguments;
      }
      opt.reset();
    }
  }
}

}  // namespace

pike::Task<std::vector<ToolOutcome>> ToolPipeline::Impl::RunBatchCore(
    pike::WeakHandle<Impl> owner, std::vector<ToolCallRequest> calls,
    ToolBatchContext context, pike::CancelToken token) {
  std::vector<ToolOutcome> outcomes(calls.size());
  if (calls.empty()) co_return outcomes;
  Impl* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    co_return CancelledOutcomes(calls);
  }
  if (impl->config_error.has_value()) {
    for (std::size_t i = 0; i < calls.size(); ++i) {
      outcomes[i] = detail::FailOutcome(calls[i], *impl->config_error);
    }
    co_return outcomes;
  }

  std::vector<std::optional<detail::ValidatedCall>> validated(calls.size());
  for (std::size_t i = 0; i < calls.size(); ++i) {
    auto checked = ValidateCall(*impl, calls[i]);
    if (!checked.has_value()) {
      outcomes[i] = std::move(checked.error());
    } else {
      validated[i] = std::move(*checked);
    }
  }

  const std::vector<BatchStep> schedule = BuildBatchSchedule(validated);

  const BashSessionEnv bash_env = context.bash_session_env.has_value()
                                      ? *context.bash_session_env
                                      : impl->config.bash_session_env;
  const detail::ReadExecutionOptions read_options{
      .supports_image_input = context.supports_image_input};
  std::map<std::string, std::string> codemode_store =
      std::move(context.codemode_store);
  auto batch_gate = std::make_shared<BatchGateState>();

  for (const BatchStep& step : schedule) {
    Impl* cur = owner.Get();
    if (cur == nullptr || token.IsCancelled()) {
      CancelValidatedRange(validated, outcomes, step.begin, step.end);
      continue;
    }
    if (batch_gate->declined) {
      SkipValidatedRangeAfterDecline(validated, outcomes, step.begin, step.end);
      continue;
    }
    ResolveValidatedTargetsRange(*cur, validated, outcomes, step.begin,
                                 step.end);
    if (!step.read_group) {
      if (const auto& opt = validated[step.begin]; opt.has_value()) {
        outcomes[step.begin] =
            co_await ExecuteSingleCall(owner, *opt, bash_env, read_options,
                                       token, batch_gate, &codemode_store);
        ApplyCodemodeStoreWrites(codemode_store, outcomes[step.begin]);
      }
      continue;
    }
    std::vector<std::size_t> indices;
    for (std::size_t i = step.begin; i < step.end; ++i) {
      if (validated[i].has_value()) indices.push_back(i);
    }
    if (indices.size() == 1) {
      if (const auto& opt = validated[indices[0]]; opt.has_value()) {
        outcomes[indices[0]] = co_await ExecuteSingleCall(
            owner, *opt, bash_env, read_options, token, batch_gate);
      }
    } else if (indices.size() > 1) {
      std::vector<pike::Task<ToolOutcome>> tasks;
      tasks.reserve(indices.size());
      std::vector<std::size_t> launched;
      launched.reserve(indices.size());
      for (const std::size_t idx : indices) {
        if (const auto& opt = validated[idx]; opt.has_value()) {
          launched.push_back(idx);
          tasks.push_back(ExecuteSingleCall(owner, *opt, bash_env, read_options,
                                            token, batch_gate));
        }
      }
      auto wave_out = co_await pike::WhenAll(std::move(tasks));
      for (std::size_t k = 0; k < launched.size(); ++k) {
        outcomes[launched[k]] = std::move(wave_out[k]);
      }
    }
  }
  co_return outcomes;
}

pike::Task<std::vector<ToolOutcome>> ToolPipeline::Impl::ExecuteBatchCoroutine(
    pike::WeakHandle<Impl> owner, std::vector<ToolCallRequest> calls,
    ToolBatchContext context, pike::CancelToken external_token) {
  if (calls.empty()) co_return std::vector<ToolOutcome>{};
  Impl* impl = owner.Get();
  if (impl == nullptr || external_token.IsCancelled()) {
    co_return CancelledOutcomes(calls);
  }
  auto active = std::make_shared<ActiveBatch>();
  impl->active_batches.push_back(active);

  struct ActiveBatchGuard {
    pike::WeakHandle<Impl> owner;
    std::shared_ptr<ActiveBatch> batch;
    pike::CancelToken::Registration ext_reg{};
    bool completed{false};
    ActiveBatchGuard(pike::WeakHandle<Impl> o, std::shared_ptr<ActiveBatch> b)
        : owner(std::move(o)), batch(std::move(b)) {}
    ActiveBatchGuard(const ActiveBatchGuard&) = delete;
    ActiveBatchGuard& operator=(const ActiveBatchGuard&) = delete;
    ActiveBatchGuard(ActiveBatchGuard&&) = delete;
    ActiveBatchGuard& operator=(ActiveBatchGuard&&) = delete;
    ~ActiveBatchGuard() {
      ext_reg.Reset();
      if (!completed && batch != nullptr && !batch->cancelled) {
        batch->cancelled = true;
        batch->cancel.Cancel();
      }
      if (Impl* cur = owner.Get(); cur != nullptr && batch != nullptr) {
        std::erase(cur->active_batches, batch);
      }
    }
  } guard{owner, active};

  if (external_token.CanBeCancelled()) {
    guard.ext_reg = external_token.OnCancel([active]() {
      if (!active->cancelled) {
        active->cancelled = true;
        active->cancel.Cancel();
      }
    });
  }
  auto outcomes = co_await RunBatchCore(
      owner, std::move(calls), std::move(context), active->cancel.Token());
  guard.completed = true;
  co_return outcomes;
}

// ---- ToolPipeline public facade ---------------------------------------------

ToolPipeline::ToolPipeline(pike::EventLoop& loop, Config config)
    : impl_(std::make_unique<Impl>(loop, std::move(config))) {}
ToolPipeline::~ToolPipeline() = default;

void ToolPipeline::SetExecutionObserver(ExecutionObserver observer) {
  impl_->config.observer = std::move(observer);
}
void ToolPipeline::SetOutputObserver(OutputObserver observer) {
  impl_->bash_executor.SetOutputObserver(std::move(observer));
}
void ToolPipeline::SetProgressObserver(ProgressObserver observer) {
  impl_->codemode_executor.SetProgressObserver(std::move(observer));
}
void ToolPipeline::SetBackgroundJobStartedObserver(
    BackgroundJobStartedObserver observer) {
  impl_->bash_executor.SetStartedObserver(std::move(observer));
}
void ToolPipeline::SetBackgroundJobCompletedObserver(
    BackgroundJobCompletedObserver observer) {
  impl_->bash_executor.SetCompletedObserver(std::move(observer));
}
void ToolPipeline::SetApprovalHandler(ToolApprovalHandler handler) {
  impl_->approval_handler = std::move(handler);
}
void ToolPipeline::SetQuestionHandler(StructuredQuestionHandler handler) {
  impl_->question_handler = std::move(handler);
}
void ToolPipeline::SetExecutionPolicy(ExecutionPolicy policy) {
  impl_->execution_policy = std::move(policy);
  impl_->session_grants.clear();
  impl_->RecomputeAllowedRoots();
}
void ToolPipeline::SetPlanMode(bool enabled) { impl_->plan_mode = enabled; }
bool ToolPipeline::PlanMode() const noexcept { return impl_->plan_mode; }
void ToolPipeline::AddSessionGrants(std::span<const SessionGrant> grants) {
  detail::AppendUniqueSessionGrants(impl_->session_grants, grants);
}
void ToolPipeline::ClearSessionGrants() { impl_->session_grants.clear(); }
PolicyDisposition ToolPipeline::EvaluateApprovalRequest(
    const ToolApprovalRequest& request) const {
  return impl_->EvaluateApprovalRequest(request);
}
bool ToolPipeline::HasActiveBackgroundJobs() const {
  return impl_->bash_executor.HasActiveJobs();
}
std::vector<BackgroundJobSnapshot> ToolPipeline::ActiveBackgroundJobs() const {
  return impl_->bash_executor.ActiveSnapshots();
}
pike::Task<pike::Result<BackgroundJobCompleted>>
ToolPipeline::StopBackgroundJob(std::string job_id) {
  return impl_->bash_executor.StopJob(std::move(job_id));
}
pike::Task<std::vector<BackgroundJobCompleted>>
ToolPipeline::StopAllBackgroundJobs() {
  return impl_->bash_executor.StopAllJobs();
}
std::vector<BackgroundJobSnapshot>
ToolPipeline::TerminateAllBackgroundJobsForTeardown(bool reset_ids) {
  return impl_->bash_executor.TerminateAllForTeardown(reset_ids);
}
void ToolPipeline::UpdateWorkspaceRoot(std::string workspace_root) {
  impl_->ApplyWorkspaceRoot(std::move(workspace_root));
}
const std::string& ToolPipeline::WorkspaceRoot() const noexcept {
  return impl_->config.workspace_root;
}

bool ToolPipeline::Cancel(pike::OpId batch_op) {
  if (batch_op == 0) return false;
  for (const auto& batch : impl_->active_batches) {
    if (batch->op == batch_op) {
      if (!batch->cancelled) {
        batch->cancelled = true;
        batch->cancel.Cancel();
      }
      return true;
    }
  }
  return false;
}

std::size_t ToolPipeline::CancelActive() {
  std::size_t cancelled = 0;
  const auto weak = impl_->lifetime.Weak();
  if (!impl_->active_batches.empty()) {
    const auto batches = impl_->active_batches;
    for (const auto& batch : batches) {
      if (!batch->cancelled) {
        batch->cancelled = true;
        ++cancelled;
        batch->cancel.Cancel();
      }
    }
  }
  if (Impl* cur = weak.Get()) cancelled += cur->procs.CancelAll();
  return cancelled;
}

std::vector<pike::ai::ToolSchema> ToolPipeline::ToolSchemas() const {
  return impl_->ToolSchemas();
}
std::vector<std::string> ToolPipeline::ActiveToolNames() const {
  return impl_->active_tools;
}

std::vector<std::string> ToolPipeline::AllToolNames() const {
  const auto builtins = detail::BuiltinToolSpecs();
  std::vector<std::string> names;
  names.reserve(builtins.size() + impl_->dynamic_tools.size());
  for (const detail::ToolSpec& spec : builtins) {
    if (!spec.requires_background_tasks ||
        impl_->config.bash.background_tasks_enabled) {
      names.emplace_back(spec.name);
    }
  }
  for (const auto& entry : impl_->dynamic_tools) {
    names.push_back(entry->schema.name);
  }
  return names;
}

void ToolPipeline::SetActiveTools(std::vector<std::string> names) {
  impl_->SetActiveTools(std::move(names));
}
std::vector<pike::ai::ToolSchema> ToolPipeline::ActivateTools(
    std::span<const std::string> names) {
  return impl_->ActivateTools(names);
}
void ToolPipeline::ConfigureToolSelection(const ToolSelectionOptions& options) {
  impl_->selection = options;
  impl_->RecomputeActiveTools();
}
void ToolPipeline::ApplyMcpAutoActivation(bool has_deferred_mcp,
                                          bool respect_allowlist) {
  if (!impl_->selection.no_tools && has_deferred_mcp &&
      (!respect_allowlist || !impl_->selection.no_builtin_tools)) {
    std::vector<std::string> to_activate;
    if (!impl_->IsExcludedBySelection("tool_search") &&
        !impl_->IsExcludedByCliTools("tool_search", respect_allowlist)) {
      to_activate.emplace_back("tool_search");
    }
    if (!impl_->IsExcludedBySelection("tool_call") &&
        !impl_->IsExcludedByCliTools("tool_call", respect_allowlist)) {
      to_activate.emplace_back("tool_call");
    }
    if (!to_activate.empty()) {
      (void)impl_->ActivateTools(to_activate);
    }
  }
}

Status ToolPipeline::RegisterTool(DynamicTool tool) {
  if (tool.schema.name.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "ToolPipeline::RegisterTool requires a non-empty tool name");
  }
  if (!tool.start) {
    return Fail(ErrorCode::kInvalidArgument,
                "ToolPipeline::RegisterTool requires a start callback for '" +
                    tool.schema.name + "'");
  }
  if (detail::FindTool(tool.schema.name, true) != nullptr) {
    return Fail(ErrorCode::kAlreadyExists,
                "dynamic tool '" + tool.schema.name +
                    "' conflicts with a built-in tool");
  }
  if (impl_->FindDynamic(tool.schema.name) != nullptr) {
    return Fail(ErrorCode::kAlreadyExists, "dynamic tool '" + tool.schema.name +
                                               "' is already registered");
  }
  if (tool.schema.parameters_json.empty()) {
    tool.schema.parameters_json = R"({"type":"object"})";
  }
  PIKE_TRY(detail::ValidateDynamicParametersSchema(
      tool.schema.name, tool.schema.parameters_json));

  const std::string name = tool.schema.name;
  const ToolExposure exposure = tool.exposure;
  impl_->dynamic_tools.push_back(
      std::make_unique<DynamicTool>(std::move(tool)));

  if (exposure != ToolExposure::kHidden && !impl_->selection.no_tools &&
      !impl_->IsExcludedBySelection(name)) {
    bool should_activate = (exposure == ToolExposure::kDirect);
    if (const auto& cli_opt = impl_->selection.cli_tools;
        cli_opt.has_value() && !cli_opt->empty()) {
      const auto& cli = *cli_opt;
      if (!CliAllModifiers(cli)) {
        const bool mentions_mcp = std::any_of(
            cli.begin(), cli.end(),
            [](const std::string& e) { return e.starts_with("mcp__"); });
        if (CliMatchesPositive(cli, name)) {
          should_activate = true;
        } else if (mentions_mcp || !detail::IsMcpToolName(name)) {
          should_activate = false;
        }
      }
      ApplyCliModifierOverrides(cli, name, should_activate);
    }
    if (should_activate && !impl_->IsActiveTool(name)) {
      impl_->active_tools.push_back(name);
    }
  }
  return Ok();
}

bool ToolPipeline::UnregisterTool(std::string_view name) {
  for (auto it = impl_->dynamic_tools.begin(); it != impl_->dynamic_tools.end();
       ++it) {
    if ((*it)->schema.name == name) {
      impl_->dynamic_tools.erase(it);
      std::erase(impl_->active_tools, name);
      return true;
    }
  }
  return false;
}

bool ToolPipeline::UpdateToolExposure(std::string_view name,
                                      ToolExposure exposure) {
  DynamicTool* entry = impl_->FindDynamicMutable(name);
  if (entry == nullptr) return false;
  entry->exposure = exposure;
  if (exposure == ToolExposure::kDirect && !impl_->selection.no_tools &&
      !impl_->IsExcludedBySelection(name)) {
    if (!impl_->IsActiveTool(name)) impl_->active_tools.emplace_back(name);
  } else {
    std::erase(impl_->active_tools, name);
  }
  return true;
}

bool ToolPipeline::HasTool(std::string_view name) const {
  return impl_->FindBuiltin(name) != nullptr ||
         impl_->FindDynamic(name) != nullptr;
}

pike::OpId ToolPipeline::StartBatch(std::span<const ToolCallRequest> calls,
                                    BatchCallback on_complete) {
  return StartBatch(calls, ToolBatchContext{}, std::move(on_complete));
}

pike::Task<std::vector<ToolOutcome>> ToolPipeline::ExecuteBatch(
    std::span<const ToolCallRequest> calls, ToolBatchContext context,
    pike::CancelToken token) {
  return Impl::ExecuteBatchCoroutine(
      impl_->lifetime.Weak(),
      std::vector<ToolCallRequest>(calls.begin(), calls.end()),
      std::move(context), std::move(token));
}

pike::OpId ToolPipeline::StartBatch(std::span<const ToolCallRequest> calls,
                                    ToolBatchContext context,
                                    BatchCallback on_complete) {
  auto active = std::make_shared<Impl::ActiveBatch>();
  const auto weak = impl_->lifetime.Weak();
  impl_->active_batches.push_back(active);
  pike::AsyncOp started = pike::StartTask(
      impl_->loop,
      Impl::RunBatchCore(
          weak, std::vector<ToolCallRequest>(calls.begin(), calls.end()),
          std::move(context), active->cancel.Token()),
      [weak, active,
       cb = std::move(on_complete)](std::vector<ToolOutcome> outcomes) mutable {
        Impl* cur = weak.Get();
        if (cur == nullptr) return;
        std::erase(cur->active_batches, active);
        if (cb) cb(std::move(outcomes));
      });
  const pike::OpId op = started.op;
  Impl* cur = weak.Get();
  if (cur == nullptr) {
    started.Cancel();
    return op;
  }
  if (started.cancel) {
    active->op = op;
    active->task_op = std::move(started);
  } else {
    std::erase(cur->active_batches, active);
  }
  return op;
}

std::string_view BuiltinToolPromptSnippet(std::string_view name) noexcept {
  const detail::ToolSpec* spec = detail::FindTool(name, true);
  return spec != nullptr ? spec->prompt_snippet : std::string_view{};
}

}  // namespace pike::tools
