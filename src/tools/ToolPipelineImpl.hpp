#pragma once

#include "BuiltinFileTools.hpp"
#include "PtySessionManager.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/code_intel/SymbolIndex.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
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
#include <vector>

namespace pike::tools {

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
  [[nodiscard]] const DynamicTool* FindDynamic(std::string_view name) const;
  [[nodiscard]] DynamicTool* FindDynamicMutable(std::string_view name);
  [[nodiscard]] bool IsExcludedBySelection(std::string_view name) const;
  [[nodiscard]] bool HasRegisteredTool(std::string_view name) const;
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

  // ---- Validation, authorization & unified coroutine execution ----
  [[nodiscard]] pike::Result<detail::ValidatedCall> Validate(
      const ToolCallRequest& call) const;
  [[nodiscard]] pike::Status AuthorizeCall(detail::ValidatedCall& call) const;
  [[nodiscard]] ToolOutcome ExecuteToolSearch(
      const ToolCallRequest& request, const detail::ToolSearchArgs& args);
  [[nodiscard]] const BashSessionEnv& ResolveBashSessionEnv(
      const ToolBatchContext& context) const noexcept;
  void Notify(const ToolCallRequest& request,
              ToolPipeline::ExecutionPhase phase);
  [[nodiscard]] static pike::AsyncOp StartBashProcess(
      Impl* impl, const std::shared_ptr<bool>& alive,
      const detail::ValidatedCall& call, const BashSessionEnv& bash_env,
      std::move_only_function<void(ToolOutcome)> on_complete);
  [[nodiscard]] static pike::Task<ToolOutcome> RunDynamicTool(
      Impl* impl, const detail::ValidatedCall& call, pike::CancelToken token);
  [[nodiscard]] static pike::Task<ToolOutcome> RunSymbolTool(
      Impl* impl, std::shared_ptr<bool> alive,
      const detail::ValidatedCall& call, pike::CancelToken token);
  [[nodiscard]] static pike::Task<ToolOutcome> RunSearchTool(
      Impl* impl, std::shared_ptr<bool> alive,
      const detail::ValidatedCall& call, const BashSessionEnv& bash_env,
      pike::CancelToken token);
  [[nodiscard]] static pike::Task<ToolOutcome> RunSubagentTool(
      Impl* impl, const detail::ValidatedCall& call, pike::CancelToken token);
  [[nodiscard]] static pike::Task<ToolOutcome> RunToolBody(
      Impl* impl, std::shared_ptr<bool> alive,
      const detail::ValidatedCall& call, const BashSessionEnv& bash_env,
      pike::CancelToken token);
  [[nodiscard]] static pike::Task<ToolOutcome> ExecuteSingleCall(
      Impl* impl, std::shared_ptr<bool> alive,
      const detail::ValidatedCall& call, const BashSessionEnv& bash_env,
      pike::CancelToken token);
  [[nodiscard]] static std::vector<ScheduleStep> BuildBatchSchedule(
      std::span<const std::optional<detail::ValidatedCall>> validated);
  static void AuthorizeWave(
      Impl* impl, const ScheduleStep& step,
      std::vector<std::optional<detail::ValidatedCall>>& validated,
      std::vector<ToolOutcome>& outcomes);
  [[nodiscard]] static pike::Task<std::vector<ToolOutcome>> RunBatchCore(
      Impl* impl, std::shared_ptr<bool> alive,
      std::vector<ToolCallRequest> calls, ToolBatchContext context,
      pike::CancelToken token);
  [[nodiscard]] static pike::Task<std::vector<ToolOutcome>>
  ExecuteBatchCoroutine(Impl* impl, std::shared_ptr<bool> alive,
                        std::vector<ToolCallRequest> calls,
                        ToolBatchContext context,
                        pike::CancelToken external_token);
  // Canonicalizes `root` into config.workspace_root and records config_error
  // when it is empty or not an existing directory.
  void ApplyWorkspaceRoot(std::string root);

  pike::EventLoop& loop;
  Config config;
  pike::ProcDriver procs;
  PtySessionManager pty_sessions;
  pike::code_intel::SymbolCache symbol_cache{};
  std::optional<pike::Error> config_error;
  ToolSelectionOptions selection{};
  std::vector<std::string> active_tools{};
  std::unordered_set<std::string> promoted_tools{};
  std::vector<std::unique_ptr<DynamicTool>> dynamic_tools{};
  std::vector<std::shared_ptr<ActiveBatch>> active_batches{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
};

}  // namespace pike::tools
