#include "pike/tools/ToolPipeline.hpp"

#include "BashSpill.hpp"
#include "ToolPipelineImpl.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/PathUtils.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/internal/WorkerCommand.hpp"

#include <limits.h>
#include <sys/stat.h>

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

using detail::NotStartedCancelledOutcome;

std::vector<ToolOutcome> CancelledOutcomes(
    std::span<const ToolCallRequest> calls) {
  std::vector<ToolOutcome> out;
  out.reserve(calls.size());
  for (const ToolCallRequest& req : calls) {
    out.push_back(NotStartedCancelledOutcome(req));
  }
  return out;
}

template <typename ImplT>
pike::ai::ToolSchema BuildBuiltinSchema(const ImplT& impl,
                                        const detail::ToolSpec& spec) {
  std::string description =
      spec.kind == detail::ToolKind::kCodemode
          ? std::string{detail::CodemodeBaseDescription()}
          : impl.DecorateDescriptionForCodemode(spec.name, spec.description);
  if (spec.kind == detail::ToolKind::kToolSearch &&
      impl.selection.ScriptOnlyMode())
    description =
        "Search deferred tools by purpose. Call matches from codemode scripts.";
  pike::ai::ToolSchema schema{
      .name = std::string{spec.name},
      .description = std::move(description),
      .parameters_json = std::string{spec.parameters_schema},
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

}  // namespace

WorkerTimeZone::WorkerTimeZone(std::string_view value) {
  if (value.size() <= 256U && std::ranges::none_of(value, [](unsigned char c) {
        return c < 0x20U || c == 0x7fU;
      })) {
    value_.emplace(value);
  }
}

// ---- ToolPipeline::Impl -----------------------------------------------------

ToolPipeline::Impl::Impl(pike::EventLoop& loop_ref, Config cfg)
    : loop(loop_ref),
      config(std::move(cfg)),
      procs(loop_ref),
      bash_executor(loop_ref, config.bash, config.workspace_root,
                    config.artifacts_dir, std::move(config.output_observer)),
      codemode_executor(loop_ref, procs, config.codemode, config.workspace_root,
                        config.artifacts_dir,
                        std::move(config.progress_observer)),
      execution_policy(config.execution_policy),
      approval_handler(std::move(config.approval_handler)),
      selection(config.selection, config.codemode.mode) {
  ApplyWorkspaceRoot(std::move(config.workspace_root));
}

ToolPipeline::Impl::~Impl() {
  lifetime.Invalidate();
  if (hook_runner) hook_runner->CancelAll();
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
  if (request.hook_forced) {
    const PolicyDisposition policy_only = detail::EvaluateToolApprovalRequest(
        execution_policy, std::span<const SessionGrant>{}, request);
    return policy_only == PolicyDisposition::kDeny ? PolicyDisposition::kDeny
                                                   : PolicyDisposition::kAsk;
  }
  return detail::EvaluateToolApprovalRequest(execution_policy, session_grants,
                                             request);
}

std::shared_ptr<HookRunner> ToolPipeline::Impl::EnsureHookRunner() {
  if (!hook_runner) hook_runner = std::make_shared<HookRunner>(loop);
  return hook_runner;
}

const detail::ToolSpec* ToolPipeline::Impl::FindBuiltin(
    std::string_view name) const noexcept {
  return detail::FindTool(name);
}

const DynamicTool* ToolPipeline::Impl::FindDynamic(
    std::string_view name) const {
  return selection.Find(name);
}

bool ToolPipeline::Impl::IsActiveTool(std::string_view name) const {
  return selection.Active(name);
}

bool ToolPipeline::Impl::IsCodemodeActive() const {
  return IsActiveTool("codemode");
}

std::vector<pike::ai::ToolSchema> ToolPipeline::Impl::ToolSchemas() const {
  std::vector<pike::ai::ToolSchema> schemas;
  schemas.reserve(selection.ActiveNames().size());
  for (const std::string& name : selection.ActiveNames()) {
    if (const detail::ToolSpec* spec = FindBuiltin(name)) {
      if (selection.CanDeclareDirectly(name, spec->exposure)) {
        schemas.push_back(BuildBuiltinSchema(*this, *spec));
      }
    } else if (const DynamicTool* dyn = FindDynamic(name);
               dyn != nullptr &&
               selection.CanDeclareDirectly(name, dyn->exposure)) {
      schemas.push_back(BuildDynamicSchema(*this, *dyn));
    }
  }
  return schemas;
}

namespace {

struct BatchCall {
  // Empty once the call has an outcome, or while `awaits_server` is set.
  std::optional<detail::ValidatedCall> prepared{};
  bool declared{true};
  // A call waiting for its server is prepared in turn and runs alone.
  bool awaits_server{false};
};

struct BatchStep {
  bool concurrent_group{false};
  std::size_t begin{0};
  std::size_t end{0};
};

bool IsFileWriteOrEditCall(const detail::ValidatedCall& call) noexcept {
  return call.spec != nullptr && (call.spec->kind == detail::ToolKind::kWrite ||
                                  call.spec->kind == detail::ToolKind::kEdit);
}

std::optional<detail::WriteTarget> WriteTargetOf(
    const detail::ValidatedCall& call, std::string_view workspace_root) {
  if (const auto* write = std::get_if<detail::WriteArgs>(&call.args)) {
    return detail::ResolveWriteTarget(write->path, workspace_root);
  }
  if (const auto* edit = std::get_if<detail::EditArgs>(&call.args)) {
    return detail::ResolveWriteTarget(edit->path, workspace_root);
  }
  return std::nullopt;
}

BatchStep NextBatchStep(std::span<const BatchCall> batch, std::size_t begin,
                        std::string_view workspace_root) {
  const auto& first_opt = batch[begin].prepared;
  if (!first_opt.has_value()) {
    return BatchStep{
        .concurrent_group = false, .begin = begin, .end = begin + 1};
  }
  const detail::ValidatedCall& first = *first_opt;
  if (first.read_only) {
    std::size_t end = begin + 1;
    while (end < batch.size()) {
      const auto& next_opt = batch[end].prepared;
      if (!next_opt.has_value() || !next_opt->read_only) break;
      ++end;
    }
    return BatchStep{.concurrent_group = true, .begin = begin, .end = end};
  }
  if (IsFileWriteOrEditCall(first)) {
    auto first_target = WriteTargetOf(first, workspace_root);
    if (!first_target.has_value()) {
      return BatchStep{
          .concurrent_group = false, .begin = begin, .end = begin + 1};
    }
    std::vector<detail::WriteTarget> wave_targets;
    wave_targets.push_back(std::move(*first_target));
    std::size_t end = begin + 1;
    while (end < batch.size()) {
      const auto& next_opt = batch[end].prepared;
      if (!next_opt.has_value() || !IsFileWriteOrEditCall(*next_opt)) break;
      auto target = WriteTargetOf(*next_opt, workspace_root);
      if (!target.has_value()) break;
      const bool conflict =
          std::any_of(wave_targets.begin(), wave_targets.end(),
                      [&](const detail::WriteTarget& prev) {
                        return detail::WriteTargetsConflict(prev, *target);
                      });
      if (conflict) break;
      wave_targets.push_back(std::move(*target));
      ++end;
    }
    return BatchStep{
        .concurrent_group = (end - begin > 1), .begin = begin, .end = end};
  }
  // bash, codemode, and mutating dynamic/MCP calls remain strict barriers.
  return BatchStep{.concurrent_group = false, .begin = begin, .end = begin + 1};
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

// Gives every call from `begin` on that has no outcome yet the same one.
void SettleRemaining(std::span<const ToolCallRequest> calls,
                     std::span<const BatchCall> batch,
                     std::vector<ToolOutcome>& outcomes, std::size_t begin,
                     ToolOutcome (*make_outcome)(const ToolCallRequest&)) {
  for (std::size_t i = begin; i < batch.size(); ++i) {
    if (batch[i].awaits_server) {
      outcomes[i] = make_outcome(calls[i]);
    } else if (const auto& prepared = batch[i].prepared; prepared.has_value()) {
      outcomes[i] = make_outcome(prepared->request);
      if (prepared->is_unwrapped_tool_call) {
        outcomes[i].resolved_arguments_json = prepared->request.arguments;
      }
    }
  }
}

template <typename ImplT>
pike::Task<ToolOutcome> ExecuteBatchCall(
    pike::WeakHandle<ImplT> owner, detail::ValidatedCall call,
    detail::CallContext ctx, pike::CancelToken token,
    std::shared_ptr<pike::CancelSource> declined) {
  detail::CallResult result = co_await ImplT::ExecuteCall(
      std::move(owner), std::move(call), std::move(ctx), std::move(token));
  if (result.decline_feedback.has_value()) declined->Cancel();
  co_return std::move(result.outcome);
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
  std::vector<BatchCall> batch(calls.size());
  for (std::size_t i = 0; i < calls.size(); ++i) {
    const auto connecting =
        impl->FindConnectingNamespace(calls[i], detail::ResultFor::kModel);
    impl = owner.Get();
    if (!impl || token.IsCancelled()) co_return CancelledOutcomes(calls);
    batch[i].declared =
        !context.declared_tools ||
        std::ranges::contains(*context.declared_tools, calls[i].name);
    if (connecting) {
      batch[i].awaits_server = true;
      continue;
    }
    auto checked = impl->PrepareCall(calls[i], detail::ResultFor::kModel,
                                     batch[i].declared);
    if (!checked.has_value()) {
      outcomes[i] = std::move(checked.error().outcome);
    } else {
      batch[i].prepared = std::move(*checked);
    }
  }

  std::map<std::string, std::string> codemode_store =
      std::move(context.codemode_store);
  // Cancelled when the operator declines a call, which skips the rest.
  const auto declined = std::make_shared<pike::CancelSource>();
  const detail::CallContext call_context{
      .result_for = detail::ResultFor::kModel,
      .bash_env = context.bash_session_env.has_value()
                      ? *context.bash_session_env
                      : impl->config.bash_session_env,
      .read_options = {.supports_image_input = context.supports_image_input,
                       .auto_resize_images =
                           context.auto_resize_images.value_or(
                               impl->config.auto_resize_images),
                       .max_image_dimension = context.max_image_dimension,
                       .max_image_base64_bytes =
                           context.max_image_base64_bytes},
      .codemode_store = &codemode_store,
      .worker_time_zone = std::move(context.worker_time_zone),
      .skip_unstarted = declined->Token(),
  };

  for (std::size_t cursor = 0; cursor < batch.size();) {
    if (!batch[cursor].prepared.has_value() && !batch[cursor].awaits_server) {
      ++cursor;
      continue;
    }
    Impl* cur = owner.Get();
    if (cur == nullptr || token.IsCancelled()) {
      SettleRemaining(calls, batch, outcomes, cursor,
                      &NotStartedCancelledOutcome);
      break;
    }
    if (declined->Token().IsCancelled()) {
      SettleRemaining(calls, batch, outcomes, cursor,
                      &detail::SkippedAfterDeclineOutcome);
      break;
    }
    if (batch[cursor].awaits_server) {
      auto checked = co_await PrepareCallWhenReady(
          owner, calls[cursor], detail::ResultFor::kModel, token,
          batch[cursor].declared);
      batch[cursor].awaits_server = false;
      if (!checked.has_value()) {
        outcomes[cursor] = std::move(checked.error().outcome);
      } else {
        outcomes[cursor] = co_await ExecuteBatchCall(
            owner, std::move(*checked), call_context, token, declined);
      }
      ++cursor;
      continue;
    }
    const BatchStep step =
        NextBatchStep(batch, cursor, cur->config.workspace_root);
    cursor = step.end;
    if (!step.concurrent_group) {
      if (auto& call = batch[step.begin].prepared; call.has_value()) {
        outcomes[step.begin] = co_await ExecuteBatchCall(
            owner, std::move(*call), call_context, token, declined);
        ApplyCodemodeStoreWrites(codemode_store, outcomes[step.begin]);
      }
      continue;
    }
    std::vector<pike::Task<ToolOutcome>> tasks;
    std::vector<std::size_t> launched;
    tasks.reserve(step.end - step.begin);
    launched.reserve(step.end - step.begin);
    for (std::size_t i = step.begin; i < step.end; ++i) {
      if (auto& call = batch[i].prepared; call.has_value()) {
        launched.push_back(i);
        tasks.push_back(ExecuteBatchCall(owner, std::move(*call), call_context,
                                         token, declined));
      }
    }
    auto wave_out = co_await pike::WhenAll(std::move(tasks));
    for (std::size_t k = 0; k < launched.size(); ++k) {
      outcomes[launched[k]] = std::move(wave_out[k]);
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
void ToolPipeline::SetApprovalHandler(ToolApprovalHandler handler) {
  impl_->approval_handler = std::move(handler);
}
void ToolPipeline::SetPendingNamespaceHooks(
    PendingNamespacesProvider list_pending, NamespaceReadyWaiter wait_ready) {
  impl_->pending_namespaces_provider = std::move(list_pending);
  impl_->namespace_ready_waiter = std::move(wait_ready);
}
void ToolPipeline::SetExecutionPolicy(ExecutionPolicy policy) {
  impl_->execution_policy = std::move(policy);
  impl_->session_grants.clear();
  impl_->RecomputeAllowedRoots();
}
void SetWorkerCommandForTests(ToolPipeline& pipeline,
                              std::vector<std::string> argv) {
  pipeline.impl_->codemode_executor.SetWorkerCommandForTests(std::move(argv));
}

void ToolPipeline::SetHooksConfig(
    std::shared_ptr<const pike::config::HooksConfig> hooks) {
  impl_->hooks_config = std::move(hooks);
}
void ToolPipeline::SetHookRunner(std::shared_ptr<HookRunner> runner) {
  impl_->hook_runner = std::move(runner);
}
void ToolPipeline::AddSessionGrants(std::span<const SessionGrant> grants) {
  detail::AppendUniqueSessionGrants(impl_->session_grants, grants);
}
void ToolPipeline::ClearSessionGrants() { impl_->session_grants.clear(); }
PolicyDisposition ToolPipeline::EvaluateApprovalRequest(
    const ToolApprovalRequest& request) const {
  return impl_->EvaluateApprovalRequest(request);
}
void ToolPipeline::UpdateWorkspaceRoot(std::string workspace_root) {
  impl_->ApplyWorkspaceRoot(std::move(workspace_root));
}
const std::string& ToolPipeline::WorkspaceRoot() const noexcept {
  return impl_->config.workspace_root;
}

const std::string& ToolPipeline::ArtifactsDir() const noexcept {
  return impl_->config.artifacts_dir;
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
std::string ToolPipeline::RenderCodemodeSection() const {
  return impl_->RenderCodemodeSection();
}
std::vector<std::string> ToolPipeline::ActiveToolNames() const {
  return impl_->selection.ActiveNames();
}

std::vector<std::string> ToolPipeline::AllToolNames() const {
  const auto builtins = detail::BuiltinToolSpecs();
  std::vector<std::string> names;
  names.reserve(builtins.size() + impl_->selection.Catalog().size());
  for (const detail::ToolSpec& spec : builtins) {
    if (impl_->selection.Registered(spec.name)) names.emplace_back(spec.name);
  }
  for (const auto& entry : impl_->selection.Catalog()) {
    if (impl_->selection.Registered(entry->schema.name))
      names.push_back(entry->schema.name);
  }
  return names;
}

void ToolPipeline::ApplyMcpAutoActivation(bool search, bool codemode) {
  impl_->selection.Helpers(search, codemode);
}
void ToolPipeline::ReloadDefaultTools(
    std::optional<std::vector<std::string>> defaults) {
  impl_->selection.Reload(std::move(defaults));
}
std::vector<std::string> ToolPipeline::PromotedToolNames() const {
  return impl_->selection.Promoted();
}
void ToolPipeline::ResetToolSelection() { impl_->selection.Reset(); }
void ToolPipeline::RestoreToolSelection(const ToolSelectionState& state) {
  impl_->selection.Restore(state);
}
bool ToolPipeline::ScriptOnlyMode() const {
  return impl_->selection.ScriptOnlyMode();
}
bool ToolPipeline::CanReachTool(std::string_view name) const {
  const auto* tool = impl_->FindDynamic(name);
  if (!tool) return false;
  const auto& selection = impl_->selection;
  return selection.CanDeclareDirectly(name, tool->exposure) ||
         (selection.Active("codemode") &&
          selection.Check(name, tool->exposure, detail::CallRoute::kScript)) ||
         (selection.Active("tool_search") && selection.Searchable(*tool));
}
void ToolPipeline::SuspendTool(std::string_view name) {
  impl_->selection.Remove(name, true);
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
  if (detail::FindTool(tool.schema.name) != nullptr) {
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

  impl_->selection.Register(std::move(tool));
  return Ok();
}

bool ToolPipeline::UnregisterTool(std::string_view name) {
  return impl_->selection.Remove(name);
}
bool ToolPipeline::UpdateToolExposure(std::string_view name,
                                      ToolExposure exposure) {
  return impl_->selection.Update(name, exposure);
}
bool ToolPipeline::MayDeclareMcpTools(const McpServerDefinition& server) const {
  return impl_->selection.MayDeclareMcpTools(server);
}
bool ToolPipeline::HasTool(std::string_view name) const {
  return impl_->selection.Registered(name) &&
         (impl_->FindBuiltin(name) || impl_->FindDynamic(name));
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
  const detail::ToolSpec* spec = detail::FindTool(name);
  return spec != nullptr ? spec->prompt_snippet : std::string_view{};
}

std::span<const std::string_view> BuiltinToolPromptGuidelines(
    std::string_view name) noexcept {
  const detail::ToolSpec* spec = detail::FindTool(name);
  return spec != nullptr ? spec->prompt_guidelines
                         : std::span<const std::string_view>{};
}

}  // namespace pike::tools
