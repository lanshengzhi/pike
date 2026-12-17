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
    const std::vector<std::string>& entries) {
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
    const auto defaults = detail::DefaultActiveToolNames();
    std::vector<std::string> base(defaults.begin(), defaults.end());
    return pike::config::ApplyToolModifiers(base, entries);
  }
  return pike::config::ApplyToolModifiers(explicit_base, entries);
}

using detail::CancelledOutcome;

std::vector<ToolOutcome> CancelledOutcomes(
    std::span<const ToolCallRequest> calls) {
  std::vector<ToolOutcome> out;
  out.reserve(calls.size());
  for (const ToolCallRequest& req : calls) out.push_back(CancelledOutcome(req));
  return out;
}

template <typename ImplT>
bool ShouldDeclareTopLevel(const ImplT& impl, ToolExposure exposure) noexcept {
  if (exposure == ToolExposure::kHidden ||
      exposure == ToolExposure::kCodemode) {
    return false;
  }
  if (!impl.IsCodemodeOnlyActive()) return true;
  return exposure == ToolExposure::kModelOnly;
}

template <typename ImplT>
pike::ai::ToolSchema BuildBuiltinSchema(const ImplT& impl,
                                        const detail::ToolSpec& spec) {
  std::string description =
      spec.kind == detail::ToolKind::kCodemode
          ? std::string{detail::CodemodeBaseDescription()}
          : impl.DecorateDescriptionForCodemode(spec.name, spec.description);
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
                                             request);
}

const detail::ToolSpec* ToolPipeline::Impl::FindBuiltin(
    std::string_view name) const noexcept {
  return detail::FindTool(name);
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
        (dyn == nullptr || dyn->exposure == ToolExposure::kHidden ||
         dyn->exposure == ToolExposure::kCodemode)) {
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
               dyn != nullptr && dyn->exposure != ToolExposure::kHidden &&
               dyn->exposure != ToolExposure::kCodemode) {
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
      base = ResolveDefaultTools(*selection.settings_default_tools);
    } else {
      const auto defs = detail::DefaultActiveToolNames();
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
        if (selection.no_builtin_tools &&
            detail::IsCoreBuiltinToolName(spec.name)) {
          continue;
        }
        if (CliMatchesPositive(cli, spec.name)) result.emplace_back(spec.name);
      }
      for (const auto& entry : dynamic_tools) {
        if (entry->exposure == ToolExposure::kHidden ||
            entry->exposure == ToolExposure::kCodemode) {
          continue;
        }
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

namespace {

struct BatchCall {
  // Empty once the call has an outcome, or while `awaits_server` is set.
  std::optional<detail::ValidatedCall> prepared{};
  // Names a tool on an MCP server that was still connecting when the batch
  // began. Prepared in turn, and runs alone.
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
    if (impl->FindConnectingNamespace(calls[i], detail::ResultFor::kModel)
            .has_value()) {
      batch[i].awaits_server = true;
      continue;
    }
    auto checked = impl->PrepareCall(calls[i], detail::ResultFor::kModel);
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
      .skip_unstarted = declined->Token(),
  };

  for (std::size_t cursor = 0; cursor < batch.size();) {
    if (!batch[cursor].prepared.has_value() && !batch[cursor].awaits_server) {
      ++cursor;
      continue;
    }
    Impl* cur = owner.Get();
    if (cur == nullptr || token.IsCancelled()) {
      SettleRemaining(calls, batch, outcomes, cursor, &CancelledOutcome);
      break;
    }
    if (declined->Token().IsCancelled()) {
      SettleRemaining(calls, batch, outcomes, cursor,
                      &detail::SkippedAfterDeclineOutcome);
      break;
    }
    if (batch[cursor].awaits_server) {
      auto checked = co_await PrepareCallWhenReady(
          owner, calls[cursor], detail::ResultFor::kModel, token);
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
  return impl_->active_tools;
}

std::vector<std::string> ToolPipeline::AllToolNames() const {
  const auto builtins = detail::BuiltinToolSpecs();
  std::vector<std::string> names;
  names.reserve(builtins.size() + impl_->dynamic_tools.size());
  for (const detail::ToolSpec& spec : builtins) {
    names.emplace_back(spec.name);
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
                                          bool respect_allowlist,
                                          bool auto_enable_codemode) {
  if (impl_->selection.no_tools ||
      (respect_allowlist && impl_->selection.no_builtin_tools)) {
    return;
  }
  std::vector<std::string> to_activate;
  if (has_deferred_mcp) {
    if (!impl_->IsExcludedBySelection("tool_search") &&
        !impl_->IsExcludedByCliTools("tool_search", respect_allowlist)) {
      to_activate.emplace_back("tool_search");
    }
    if (!impl_->IsExcludedBySelection("tool_call") &&
        !impl_->IsExcludedByCliTools("tool_call", respect_allowlist)) {
      to_activate.emplace_back("tool_call");
    }
  }
  if (auto_enable_codemode && !impl_->IsExcludedBySelection("codemode") &&
      !impl_->IsExcludedByCliTools("codemode", respect_allowlist)) {
    to_activate.emplace_back("codemode");
  }
  if (!to_activate.empty()) {
    (void)impl_->ActivateTools(to_activate);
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

  const std::string name = tool.schema.name;
  const ToolExposure exposure = tool.exposure;
  impl_->dynamic_tools.push_back(
      std::make_unique<DynamicTool>(std::move(tool)));

  if (exposure != ToolExposure::kHidden &&
      exposure != ToolExposure::kCodemode && !impl_->selection.no_tools &&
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
