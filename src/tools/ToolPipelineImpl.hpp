#pragma once

#include "BuiltinFileTools.hpp"
#include "PtySessionManager.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/code_intel/SymbolIndex.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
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
  struct BatchState;

  using SingleToolCallback = std::move_only_function<void(ToolOutcome)>;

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

  // ---- Validation, authorization & unified tool execution ----
  [[nodiscard]] pike::Result<detail::ValidatedCall> Validate(
      const ToolCallRequest& call) const;
  [[nodiscard]] pike::Status AuthorizeCall(detail::ValidatedCall& call) const;
  [[nodiscard]] ToolOutcome ExecuteToolSearch(
      const ToolCallRequest& request, const detail::ToolSearchArgs& args);
  [[nodiscard]] ToolOutcome ExecuteLocalSync(const detail::ValidatedCall& call);
  [[nodiscard]] pike::AsyncOp StartDynamicCall(
      const detail::ValidatedCall& call, SingleToolCallback on_complete);
  [[nodiscard]] const BashSessionEnv& ResolveBashSessionEnv(
      const ToolBatchContext& context) const noexcept;
  [[nodiscard]] pike::AsyncOp StartBashCall(const detail::ValidatedCall& call,
                                            const BashSessionEnv& bash_env,
                                            SingleToolCallback on_complete);
  [[nodiscard]] pike::AsyncOp StartExecCommandCall(
      const detail::ValidatedCall& call, const BashSessionEnv& bash_env,
      SingleToolCallback on_complete);
  [[nodiscard]] pike::AsyncOp StartWriteStdinCall(
      const detail::ValidatedCall& call, const BashSessionEnv& bash_env,
      SingleToolCallback on_complete);
  [[nodiscard]] pike::AsyncOp StartOffloadedFileMutationCall(
      const detail::ValidatedCall& call, SingleToolCallback on_complete);
  [[nodiscard]] pike::AsyncOp StartDelegateAgentCall(
      const detail::ValidatedCall& call, SingleToolCallback on_complete);
  [[nodiscard]] pike::AsyncOp StartWaitAgentsCall(
      const detail::ValidatedCall& call, SingleToolCallback on_complete);
  [[nodiscard]] pike::AsyncOp StartSearchCall(const detail::ValidatedCall& call,
                                              const BashSessionEnv& bash_env,
                                              SingleToolCallback on_complete);
  void Notify(const ToolCallRequest& request,
              ToolPipeline::ExecutionPhase phase);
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
  std::unordered_map<pike::OpId, std::shared_ptr<BatchState>> active_batches{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
};

}  // namespace pike::tools
