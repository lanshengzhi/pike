#pragma once

#include "BashOutput.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <sys/types.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools::detail {

struct DeviceInode {
  dev_t device{};
  ino_t inode{};
  bool operator==(const DeviceInode&) const = default;
};

struct ValidatedCall {
  ToolCallRequest request;
  const ToolSpec* spec{nullptr};
  const DynamicTool* dynamic{nullptr};
  ValidatedArgs args{ReadArgs{}};
  std::string resolved_path{};
  std::optional<DeviceInode> authorized_identity{};
};

[[nodiscard]] pike::Result<std::optional<DeviceInode>> InspectFileTarget(
    const std::string& resolved, std::string_view display_path);

struct ReadExecutionOptions {
  bool supports_image_input{false};
  std::optional<std::string> confined_read_root{};
  std::shared_ptr<const ReadImageProcessor> image_processor{};
};

[[nodiscard]] ToolOutcome ExecuteRead(const ToolCallRequest& request,
                                      const ReadArgs& args,
                                      const std::string& resolved,
                                      const ReadExecutionOptions& options = {},
                                      pike::CancelToken cancel_token = {});

[[nodiscard]] ToolOutcome ExecuteWrite(
    const ToolCallRequest& request, const WriteArgs& args,
    const std::string& resolved,
    std::optional<DeviceInode> authorized_identity);

[[nodiscard]] ToolOutcome ExecuteEdit(
    const ToolCallRequest& request, const EditArgs& args,
    const std::string& resolved, std::size_t max_read_bytes,
    std::optional<DeviceInode> authorized_identity);

void ApplyBashSessionEnv(pike::ProcDriver::SpawnConfig& spawn,
                         const BashSessionEnv& env);

[[nodiscard]] ToolOutcome BashOutcome(
    const ToolCallRequest& request, const pike::ProcDriver::Outcome& final,
    const BashOutputResult& output,
    std::optional<pike::EventLoop::Milliseconds> timeout,
    double wall_time_seconds);

// Resolves the effective timeout for a bash call. Returns `std::nullopt` when
// neither the call nor the pipeline config asks for one, so the child process
// runs to completion (pi behaviour: "no default timeout").
[[nodiscard]] std::optional<pike::EventLoop::Milliseconds> BashTimeout(
    const BashArgs& args, const ToolPipeline::Config& config);

}  // namespace pike::tools::detail
