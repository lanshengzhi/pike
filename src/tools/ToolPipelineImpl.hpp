#pragma once

#include "BuiltinFileTools.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/tools/CodemodeSandbox.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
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
  struct HostJob;
  struct BatchState;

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
  [[nodiscard]] const detail::DynamicEntry* FindDynamic(
      std::string_view name) const;
  [[nodiscard]] detail::DynamicEntry* FindDynamicMutable(std::string_view name);
  [[nodiscard]] bool IsExcludedBySelection(std::string_view name) const;
  [[nodiscard]] bool HasRegisteredTool(std::string_view name) const;
  void SetActiveTools(std::vector<std::string> names);
  void SyncPromotedTools(std::span<const std::string> names);
  [[nodiscard]] std::vector<pike::ai::ToolSchema> ActivateTools(
      std::span<const std::string> names);
  [[nodiscard]] std::vector<std::string> ResolveCliToolsAllowlist(
      const std::vector<std::string>& cli) const;
  void RecomputeActiveTools();
  void ApplyMcpAutoActivation(bool has_codemode_mcp, bool has_deferred_mcp,
                              bool auto_enable_codemode);
  [[nodiscard]] bool IsActiveTool(std::string_view name) const;
  [[nodiscard]] std::vector<pike::ai::ToolSchema> ToolSchemas() const;

  // ---- Validation, authorization & local execution
  // (src/tools/ToolPipeline.cpp) ----
  [[nodiscard]] pike::Result<detail::ValidatedCall> Validate(
      const ToolCallRequest& call, bool from_codemode = false) const;
  [[nodiscard]] pike::Status AuthorizeCall(detail::ValidatedCall& call) const;
  [[nodiscard]] ToolOutcome ExecuteToolSearch(
      const ToolCallRequest& request, const detail::ToolSearchArgs& args);
  [[nodiscard]] ToolOutcome ExecuteLocalSync(const detail::ValidatedCall& call);
  void Notify(const ToolCallRequest& request,
              ToolPipeline::ExecutionPhase phase);

  // ---- Codemode catalog, execution & host-call queue
  // (src/tools/ToolPipelineCodemode.cpp) ----
  [[nodiscard]] std::vector<CodemodeToolDescriptor> BuildCodemodeCallableTools()
      const;
  [[nodiscard]] std::string BuildCodemodeDescription(
      const std::vector<CodemodeToolDescriptor>& callable,
      bool mode_only) const;
  [[nodiscard]] ToolOutcome ExecuteCodemode(const ToolCallRequest& request,
                                            const detail::CodemodeArgs& args);
  void DrainHostJobs();
  void StartHostJob(const std::shared_ptr<HostJob>& job);
  void StartLocalJob(const std::shared_ptr<HostJob>& job);
  void StartGrepHostJob(const std::shared_ptr<HostJob>& job);
  void StartFindHostJob(const std::shared_ptr<HostJob>& job);
  void StartDynamicHostJob(const std::shared_ptr<HostJob>& job);
  void StartShellJob(const std::shared_ptr<HostJob>& job);
  void FinishHostJob(const std::shared_ptr<HostJob>& job,
                     CodemodeHostOutcome outcome);
  void CancelHostJob(const std::shared_ptr<HostJob>& job);
  std::size_t CancelAllHostJobs();
  [[nodiscard]] CodemodeHostOperation StartHostCall(
      const CodemodeHostCall& call, CodemodeHostCallback complete);

  pike::EventLoop& loop;
  Config config;
  pike::ProcDriver procs;
  std::unique_ptr<CodemodeSandbox> sandbox;
  std::optional<pike::Error> config_error;
  ToolSelectionOptions selection{};
  BashSessionEnv bash_session_env{};
  std::string codemode_store_json{"{}"};
  std::optional<CodemodeModelBridge> codemode_model_bridge{};
  std::vector<std::string> active_tools{};
  std::unordered_set<std::string> promoted_tools{};
  std::deque<std::shared_ptr<HostJob>> host_jobs{};
  bool host_draining{false};
  std::vector<std::unique_ptr<detail::DynamicEntry>> dynamic_tools{};
  std::unordered_map<pike::OpId, std::shared_ptr<BatchState>> active_batches{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
};

}  // namespace pike::tools
