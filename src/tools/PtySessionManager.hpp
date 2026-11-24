#pragma once

#include "ToolWireSchemas.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pike::tools {

class PtySessionManager {
 public:
  explicit PtySessionManager(pike::EventLoop& loop);
  ~PtySessionManager();

  PtySessionManager(const PtySessionManager&) = delete;
  PtySessionManager& operator=(const PtySessionManager&) = delete;
  PtySessionManager(PtySessionManager&&) = delete;
  PtySessionManager& operator=(PtySessionManager&&) = delete;

  [[nodiscard]] pike::AsyncOp StartExecCommand(
      const ToolCallRequest& request, const detail::ExecCommandArgs& args,
      const std::string& resolved_workdir, const ToolPipeline::Config& config,
      const BashSessionEnv& bash_env,
      std::move_only_function<void(ToolOutcome)> on_complete);

  [[nodiscard]] pike::AsyncOp StartWriteStdin(
      const ToolCallRequest& request, const detail::WriteStdinArgs& args,
      const ToolPipeline::Config& config, const BashSessionEnv& bash_env,
      std::move_only_function<void(ToolOutcome)> on_complete);

  [[nodiscard]] ToolOutcome ExecuteManageProcess(
      const ToolCallRequest& request, const detail::ManageProcessArgs& args,
      const ToolPipeline::Config& config);

  [[nodiscard]] std::vector<BackgroundProcessInfo> ListBackgroundProcesses()
      const;

  void CancelAllBackground() noexcept;

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace pike::tools
