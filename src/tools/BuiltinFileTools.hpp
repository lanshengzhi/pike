#pragma once

#include "BashOutput.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/code_intel/SymbolIndex.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <sys/types.h>

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools::detail {

struct FileIdentity {
  dev_t device{};
  ino_t inode{};
  bool operator==(const FileIdentity&) const = default;
};

struct ValidatedCall {
  ToolCallRequest request;
  const ToolSpec* spec{nullptr};
  const DynamicTool* dynamic{nullptr};
  ValidatedArgs args{ReadArgs{}};
  std::string resolved_path{};
  std::optional<FileIdentity> authorized_identity{};
};

[[nodiscard]] pike::Result<std::optional<FileIdentity>> AuthorizeFileTarget(
    const std::string& resolved, std::string_view display_path);

[[nodiscard]] ToolOutcome ExecuteRead(
    const ToolCallRequest& request, const ReadArgs& args,
    const std::string& resolved, std::size_t max_read_bytes,
    std::optional<FileIdentity> authorized_identity);

[[nodiscard]] std::move_only_function<void()> StartReadGroup(
    pike::EventLoop& loop, pike::ProcDriver& procs,
    const ToolPipeline::Config& config,
    pike::code_intel::SymbolCache& symbol_cache, std::string_view session_id,
    const std::vector<std::optional<ValidatedCall>>& validated,
    std::span<const std::size_t> indices, std::vector<ToolOutcome>& outcomes,
    std::move_only_function<void()> on_done);

[[nodiscard]] ToolOutcome ExecuteRepoOutline(
    const ToolCallRequest& request, const RepoOutlineArgs& args,
    const std::string& resolved_path,
    pike::code_intel::SymbolCache* cache = nullptr);

[[nodiscard]] ToolOutcome ExecuteReadSymbol(
    const ToolCallRequest& request, const ReadSymbolArgs& args,
    const std::string& resolved_path,
    pike::code_intel::SymbolCache* cache = nullptr);

[[nodiscard]] ToolOutcome ExecuteWrite(
    const ToolCallRequest& request, const WriteArgs& args,
    const std::string& resolved,
    std::optional<FileIdentity> authorized_identity);

[[nodiscard]] ToolOutcome ExecuteEdit(
    const ToolCallRequest& request, const EditArgs& args,
    const std::string& resolved, std::size_t max_read_bytes,
    std::optional<FileIdentity> authorized_identity);

void ApplyBashSessionEnv(pike::ProcDriver::SpawnConfig& spawn,
                         const BashSessionEnv& env);

[[nodiscard]] ToolOutcome BashOutcome(const ToolCallRequest& request,
                                      const pike::ProcDriver::Outcome& final,
                                      const BashOutputResult& output,
                                      pike::EventLoop::Milliseconds timeout,
                                      double wall_time_seconds);

[[nodiscard]] pike::EventLoop::Milliseconds BashTimeout(
    const BashArgs& args, const ToolPipeline::Config& config);

}  // namespace pike::tools::detail
