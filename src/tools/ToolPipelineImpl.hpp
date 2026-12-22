#pragma once

#include "BashExecutor.hpp"
#include "CodemodeExecutor.hpp"
#include "ExecutionPolicyInternal.hpp"
#include "ToolInvocation.hpp"
#include "ToolSelection.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/AsyncOpAwaiter.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/HookRunner.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <unordered_set>
#include <vector>

namespace pike::tools {

namespace detail {

[[nodiscard]] inline std::string FirstLine(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' ||
                           text.front() == '\r' || text.front() == '\n')) {
    text.remove_prefix(1);
  }
  const std::size_t nl = text.find('\n');
  std::string_view line =
      nl == std::string_view::npos ? text : text.substr(0, nl);
  if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
  return std::string{line};
}

[[nodiscard]] inline ToolOutcome CancelledOutcome(const ToolCallRequest& req) {
  return FailOutcome(
      req, pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted"));
}

[[nodiscard]] inline ToolOutcome UnwrapOffloadedOutcome(
    const ToolCallRequest& req, pike::Result<ToolOutcome> res) {
  if (res.has_value()) return std::move(*res);
  return res.error().code == pike::ErrorCode::kCancelled
             ? CancelledOutcome(req)
             : FailOutcome(req, std::move(res.error()));
}

template <typename WorkFn>
[[nodiscard]] inline pike::Task<ToolOutcome> RunMaybeOffloaded(
    pike::OffloadPool* pool, ToolCallRequest req, pike::CancelToken token,
    WorkFn work) {
  if (pool == nullptr) co_return UnwrapOffloadedOutcome(req, work());
  co_return UnwrapOffloadedOutcome(
      req, co_await pool->Run(std::move(work), std::move(token)));
}

}  // namespace detail

struct ToolPipeline::Impl {
  struct ActiveBatch {
    pike::OpId op{0};
    pike::CancelSource cancel{};
    pike::AsyncOp task_op{};
    bool cancelled{false};
  };

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  Impl(pike::EventLoop& loop_ref, Config cfg);
  ~Impl();

  // Catalog & selection (ToolPipeline.cpp)
  [[nodiscard]] const detail::ToolSpec* FindBuiltin(
      std::string_view name) const noexcept;
  [[nodiscard]] const DynamicTool* FindDynamic(std::string_view name) const;
  [[nodiscard]] bool IsActiveTool(std::string_view name) const;
  [[nodiscard]] bool IsCodemodeActive() const;
  [[nodiscard]] std::vector<pike::ai::ToolSchema> ToolSchemas() const;
  void ApplyWorkspaceRoot(std::string root);

  // Codemode bridging (ToolPipelineCodemode.cpp)
  [[nodiscard]] std::string RenderCodemodeSection() const;
  [[nodiscard]] std::string DecorateDescriptionForCodemode(
      std::string_view raw_name, std::string_view base_description) const;
  [[nodiscard]] codemode::NestedCallHost BuildCodemodeHost(
      std::string parent_call_id, BashSessionEnv bash_env,
      std::map<std::string, std::string> initial_store = {});

  // The life of one call, identical on every route (ToolInvocation.cpp)

  // Checks that the tool may be called and its arguments are valid. Unwraps
  // `tool_call` into the call it names.
  [[nodiscard]] std::expected<detail::ValidatedCall, detail::PrepareFailure>
  PrepareCall(const ToolCallRequest& request, detail::ResultFor result_for,
              bool declared = true) const;
  // The MCP server `request` needs that is still connecting, if any. Looks
  // through `tool_call`.
  [[nodiscard]] std::optional<std::string> FindConnectingNamespace(
      const ToolCallRequest& request, detail::ResultFor result_for) const;
  // `PrepareCall`, after waiting for that server to connect or fail.
  [[nodiscard]] static pike::Task<
      std::expected<detail::ValidatedCall, detail::PrepareFailure>>
  PrepareCallWhenReady(pike::WeakHandle<Impl> owner, ToolCallRequest request,
                       detail::ResultFor result_for, pike::CancelToken token,
                       bool declared = true);
  // Resolves targets only now, so they reflect calls that ran before this one.
  [[nodiscard]] static pike::Task<detail::CallResult> ExecuteCall(
      pike::WeakHandle<Impl> owner, detail::ValidatedCall call,
      detail::CallContext ctx, pike::CancelToken token);

  // Fails unless selection, exposure, and activation let `route` call `name`.
  // `spec` or `dynamic` is its definition; both are null for an unknown tool.
  [[nodiscard]] pike::Status CheckToolCallable(std::string_view name,
                                               const detail::ToolSpec* spec,
                                               const DynamicTool* dynamic,
                                               detail::CallRoute route) const;
  [[nodiscard]] std::expected<detail::ValidatedCall, detail::PrepareFailure>
  PrepareTarget(ToolCallRequest request, detail::CallRoute route) const;

  enum class GateOutcomeKind : std::uint8_t {
    kAllow = 0,
    kDeniedByPolicy,
    kDeclinedByUser,
    kCancelled,
  };
  struct GateResult {
    GateOutcomeKind kind{GateOutcomeKind::kAllow};
    std::string message{};
    std::string feedback{};
    std::string reason_code{};
  };
  using ApprovalWaitObserver = std::function<void(bool waiting)>;

  void RecomputeAllowedRoots();
  [[nodiscard]] PolicyDisposition EvaluateApprovalRequest(
      const ToolApprovalRequest& request) const;
  [[nodiscard]] static pike::Task<GateResult> GateAndAuthorizeCall(
      pike::WeakHandle<Impl> owner, ToolApprovalRequest request,
      pike::CancelToken token, ApprovalWaitObserver on_wait_changed = {});

  // Outcome of `pre_tool_use` Lifecycle Hook gating prior to policy approval.
  struct PreToolHookGate {
    std::optional<ToolOutcome> early_outcome{};
    bool hook_allowed{false};
    bool arguments_rewritten{false};
    ToolApprovalRequest approval_request{};
    detail::ValidatedCall call{};
    std::string additional_context_block{};
  };
  [[nodiscard]] static pike::Task<PreToolHookGate> RunPreToolUseHooks(
      pike::WeakHandle<Impl> owner, detail::ValidatedCall call,
      detail::CallContext ctx, detail::CallRoute route,
      ToolApprovalRequest approval_request, pike::CancelToken token);
  // Attaches a budgeted `<hook_context>` block to `outcome.content` (direct
  // and `tool_call` routes) or accumulates it onto the enclosing outer
  // `codemode` result for nested Script Execution calls.
  void ApplyPreToolHookContext(const detail::CallContext& ctx,
                               std::string_view call_id,
                               const std::string& context_block,
                               ToolOutcome& outcome);
  // Moves and removes all nested context accumulated under `outer_call_id`
  // (sorted deterministically by inner call id) onto `out_content`.
  void DrainPreToolNestedContext(std::string_view outer_call_id,
                                 std::string& out_content);
  // Runs matching synchronous `post_tool_use` Lifecycle Hooks after a tool
  // body actually executed, folding `updated_output` and applying budgeted
  // `<hook_context>` context (or accumulating it for outer `codemode`).
  // Never runs for pre-execution denials, declines, or Aborted calls, and
  // never flips `outcome.success`.
  [[nodiscard]] static pike::Task<ToolOutcome> RunPostToolUseHooks(
      pike::WeakHandle<Impl> owner, detail::ValidatedCall call,
      detail::CallContext ctx, detail::CallRoute route, ToolOutcome outcome,
      pike::CancelToken token);
  // Attaches a budgeted `<hook_context>` block to `outcome.content` (direct
  // and `tool_call` routes) or accumulates it onto the enclosing outer
  // `codemode` result for nested Script Execution calls.
  void ApplyPostToolHookContext(const detail::CallContext& ctx,
                                std::string_view call_id,
                                const std::string& context_block,
                                ToolOutcome& outcome);
  // Moves and removes all nested `post_tool_use` context accumulated under
  // `outer_call_id` (sorted deterministically by inner call id) onto
  // `out_content`.
  void DrainPostToolNestedContext(std::string_view outer_call_id,
                                  std::string& out_content);
  [[nodiscard]] std::shared_ptr<HookRunner> EnsureHookRunner();

  void RecordObservedFile(const std::string& resolved_path);
  [[nodiscard]] pike::Status CheckExternalModification(
      const std::string& resolved_path, std::string_view display_path,
      std::string_view action) const;

  [[nodiscard]] pike::Status ResolveCallTargets(
      detail::ValidatedCall& call) const;
  // `deferred_observed`, when non-null, collects paths written by `write`,
  // `edit`, and `edit_many` instead of recording their File Identity inline
  // so callers can snapshot after `post_tool_use` formatters complete.
  [[nodiscard]] static pike::Task<ToolOutcome> RunToolBody(
      pike::WeakHandle<Impl> owner, const detail::ValidatedCall& call,
      const detail::CallContext& ctx, pike::CancelToken token,
      std::vector<std::string>* deferred_observed = nullptr);

  // Batch scheduling (ToolPipeline.cpp)
  [[nodiscard]] static pike::Task<std::vector<ToolOutcome>> RunBatchCore(
      pike::WeakHandle<Impl> owner, std::vector<ToolCallRequest> calls,
      ToolBatchContext context, pike::CancelToken token);
  [[nodiscard]] static pike::Task<std::vector<ToolOutcome>>
  ExecuteBatchCoroutine(pike::WeakHandle<Impl> owner,
                        std::vector<ToolCallRequest> calls,
                        ToolBatchContext context,
                        pike::CancelToken external_token);

  pike::EventLoop& loop;
  Config config;
  pike::ProcDriver procs;
  detail::BashExecutor bash_executor;
  codemode::CodemodeExecutor codemode_executor;
  std::optional<pike::Error> config_error;
  ExecutionPolicy execution_policy{};
  std::shared_ptr<const pike::config::HooksConfig> hooks_config{};
  std::shared_ptr<HookRunner> hook_runner{};
  // Outer `codemode` call id -> (inner call id, `<hook_context>` block)
  // entries awaiting aggregation onto the outer `codemode` result. Only
  // touched on the reactor `loop` (all `ExecuteCall` frames run on `loop`).
  std::map<std::string, std::vector<std::pair<std::string, std::string>>>
      pre_tool_nested_contexts{};
  std::map<std::string, std::vector<std::pair<std::string, std::string>>>
      post_tool_nested_contexts{};
  std::vector<std::string> canonical_roots{};
  std::vector<SessionGrant> session_grants{};
  ToolPipeline::ToolApprovalHandler approval_handler{};
  detail::ToolSelection selection;
  std::vector<std::shared_ptr<ActiveBatch>> active_batches{};
  std::unordered_map<std::string, read_kernel::FileIdentity>
      observed_file_identities{};
  ToolPipeline::PendingNamespacesProvider pending_namespaces_provider{};
  ToolPipeline::NamespaceReadyWaiter namespace_ready_waiter{};
  pike::LifetimeOwner<Impl> lifetime{this};
};

}  // namespace pike::tools
