#pragma once

#include "BashExecutor.hpp"
#include "BuiltinFileTools.hpp"
#include "CodemodeDeclarations.hpp"
#include "CodemodeExecutor.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/AsyncOpAwaiter.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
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
  if (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  return std::string{line};
}

}  // namespace detail

struct ToolPipeline::Impl {
  struct ActiveBatch {
    pike::OpId op{0};
    pike::CancelSource cancel{};
    pike::AsyncOp task_op{};
    bool cancelled{false};
  };

  enum class ScheduleStepKind : std::uint8_t { kReadGroup, kSerial };

  struct ScheduleStep {
    ScheduleStepKind kind;
    std::size_t begin;
    std::size_t end;
  };

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  Impl(pike::EventLoop& loop_ref, Config cfg);
  ~Impl();

  // ---- Catalog & selection (src/tools/ToolPipeline.cpp) ----
  [[nodiscard]] const detail::ToolSpec* FindBuiltin(
      std::string_view name) const noexcept;
  [[nodiscard]] std::string_view ParametersSchemaFor(
      const detail::ToolSpec& spec) const noexcept;
  [[nodiscard]] const DynamicTool* FindDynamic(std::string_view name) const;
  [[nodiscard]] DynamicTool* FindDynamicMutable(std::string_view name);
  [[nodiscard]] bool IsExcludedBySelection(std::string_view name) const;
  [[nodiscard]] bool IsExcludedByCliTools(
      std::string_view name, bool enforce_positive_allowlist) const;
  [[nodiscard]] bool HasRegisteredTool(std::string_view name) const;
  [[nodiscard]] pike::ai::ToolSchema BuildBuiltinToolSchema(
      const detail::ToolSpec& spec) const;

  // ---- Codemode bridging & discovery (src/tools/ToolPipelineCodemode.cpp)
  // ----
  [[nodiscard]] std::optional<codemode::ToolMetadataView>
  ResolveCodemodeToolView(std::string_view raw_name) const;
  [[nodiscard]] pike::Status CheckNestedVisibility(std::string_view name) const;
  [[nodiscard]] bool IsNestedToolReadOnly(std::string_view name) const;
  [[nodiscard]] std::vector<codemode::ToolMetadataView>
  CollectCallableToolViews() const;
  [[nodiscard]] std::vector<codemode::CallableToolEntryWire>
  CollectCallableToolsForCodemode() const;
  [[nodiscard]] std::string BuildCodemodeToolDescription() const;
  [[nodiscard]] codemode::DiscoverResult HandleCodemodeSearchTools(
      const codemode::DiscoverRequest& req) const;
  [[nodiscard]] codemode::DiscoverResult HandleCodemodeDescribeTool(
      const codemode::DiscoverRequest& req) const;
  [[nodiscard]] codemode::DiscoverResult HandleCodemodeDescribeNamespace(
      const codemode::DiscoverRequest& req) const;
  [[nodiscard]] codemode::DiscoverResult HandleCodemodeDiscover(
      const codemode::DiscoverRequest& req) const;
  [[nodiscard]] static pike::Task<codemode::NestedCallResult>
  ExecuteNestedCallCoroutine(pike::WeakHandle<Impl> owner, ToolCallRequest req,
                             BashSessionEnv bash_env, pike::CancelToken token);
  [[nodiscard]] codemode::NestedCallHost BuildCodemodeHost(
      std::string parent_call_id, BashSessionEnv bash_env);
  void SetActiveTools(std::vector<std::string> names);
  void SyncPromotedTools(std::span<const std::string> names);
  [[nodiscard]] std::vector<pike::ai::ToolSchema> ActivateTools(
      std::span<const std::string> names);
  [[nodiscard]] std::vector<std::string> ResolveCliToolsAllowlist(
      const std::vector<std::string>& cli) const;
  void RecomputeActiveTools();
  void ApplyMcpAutoActivation(bool has_deferred_mcp);
  [[nodiscard]] bool IsActiveTool(std::string_view name) const;
  [[nodiscard]] std::vector<pike::ai::ToolSchema> ToolSchemas() const;

  // ---- Validation, target resolution & unified coroutine execution ----
  [[nodiscard]] pike::Result<detail::ValidatedCall> Validate(
      const ToolCallRequest& call) const;
  [[nodiscard]] pike::Status ResolveCallTargets(
      detail::ValidatedCall& call) const;
  [[nodiscard]] ToolOutcome ExecuteToolSearch(
      const ToolCallRequest& request, const detail::ToolSearchArgs& args);
  [[nodiscard]] const BashSessionEnv& ResolveBashSessionEnv(
      const ToolBatchContext& context) const noexcept;
  void Notify(const ToolCallRequest& request,
              ToolPipeline::ExecutionPhase phase);
  [[nodiscard]] static pike::Task<ToolOutcome> RunDynamicTool(
      Impl* impl, const detail::ValidatedCall& call, pike::CancelToken token);
  [[nodiscard]] static pike::Task<ToolOutcome> RunSearchTool(
      pike::WeakHandle<Impl> owner, const detail::ValidatedCall& call,
      const BashSessionEnv& bash_env, pike::CancelToken token);
  [[nodiscard]] static pike::Task<ToolOutcome> RunToolBody(
      pike::WeakHandle<Impl> owner, const detail::ValidatedCall& call,
      const BashSessionEnv& bash_env, detail::ReadExecutionOptions read_options,
      pike::CancelToken token);
  [[nodiscard]] static pike::Task<ToolOutcome> ExecuteSingleCall(
      pike::WeakHandle<Impl> owner, const detail::ValidatedCall& call,
      const BashSessionEnv& bash_env, detail::ReadExecutionOptions read_options,
      pike::CancelToken token);
  [[nodiscard]] static std::vector<ScheduleStep> BuildBatchSchedule(
      std::span<const std::optional<detail::ValidatedCall>> validated);
  static void ResolveWaveTargets(
      Impl* impl, const ScheduleStep& step,
      std::vector<std::optional<detail::ValidatedCall>>& validated,
      std::vector<ToolOutcome>& outcomes);
  [[nodiscard]] static pike::Task<std::vector<ToolOutcome>> RunBatchCore(
      pike::WeakHandle<Impl> owner, std::vector<ToolCallRequest> calls,
      ToolBatchContext context, pike::CancelToken token);
  [[nodiscard]] static pike::Task<std::vector<ToolOutcome>>
  ExecuteBatchCoroutine(pike::WeakHandle<Impl> owner,
                        std::vector<ToolCallRequest> calls,
                        ToolBatchContext context,
                        pike::CancelToken external_token);
  // Canonicalizes `root` into config.workspace_root and records config_error
  // when it is empty or not an existing directory.
  void ApplyWorkspaceRoot(std::string root);

  pike::EventLoop& loop;
  Config config;
  pike::ProcDriver procs;
  detail::BashExecutor bash_executor;
  codemode::CodemodeExecutor codemode_executor;
  std::optional<pike::Error> config_error;
  ToolSelectionOptions selection{};
  std::vector<std::string> active_tools{};
  std::unordered_set<std::string> promoted_tools{};
  std::vector<std::unique_ptr<DynamicTool>> dynamic_tools{};
  std::vector<std::shared_ptr<ActiveBatch>> active_batches{};
  pike::LifetimeOwner<Impl> lifetime{this};
};

}  // namespace pike::tools
