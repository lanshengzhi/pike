#pragma once

#include "BuiltinSearchTools.hpp"
#include "ToolSearchRanker.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace pike::tools::detail {

enum class ToolKind : std::uint8_t {
  kRead = 0,
  kWrite,
  kEdit,
  kBash,
  kGrep,
  kFind,
  kLs,
  kSessionSearch,
  kToolSearch,
  kExecCommand,
  kWriteStdin,
  kManageProcess,
  kApplyPatch,
  kRepoOutline,
  kReadSymbol,
  kDelegateAgent,
  kWaitAgents,
};

struct ToolSpec {
  std::string_view name;
  ToolKind kind;
  bool read_only;
  ToolExposure exposure;
  std::string_view prompt_snippet;
  std::string_view description;
  std::string_view parameters_schema;
};

struct ReadArgs {
  std::string path{};
  std::optional<std::uint64_t> offset{};
  std::optional<std::uint64_t> limit{};
};

struct WriteArgs {
  std::string path{};
  std::string content{};
};

struct EditPair {
  std::string old_text{};
  std::string new_text{};
};

struct EditArgs {
  std::string path{};
  std::vector<EditPair> edits{};
};

struct BashArgs {
  std::string command{};
  std::optional<double> timeout_seconds{};
};

struct SessionSearchArgs {
  std::string query{};
  bool all_workspaces{false};
  std::uint64_t limit{10};
};

struct ToolSearchArgs {
  std::string query{};
  std::uint64_t limit{kDefaultToolSearchLimit};
};

struct ExecCommandArgs {
  std::string cmd{};
  std::optional<std::string> workdir{};
  std::uint64_t yield_time_ms{10000};
  bool tty{true};
  std::optional<bool> sandbox_allow_network{};
};

struct WriteStdinArgs {
  std::string session_id{};
  std::string chars{};
  std::uint64_t yield_time_ms{5000};
};

enum class ManageProcessAction : std::uint8_t {
  kList = 0,
  kKill,
  kResize,
};

struct ManageProcessArgs {
  ManageProcessAction action{ManageProcessAction::kList};
  std::optional<std::string> session_id{};
  std::optional<std::uint16_t> cols{};
  std::optional<std::uint16_t> rows{};
};

struct ApplyPatchArgs {
  std::string patch{};
};

struct RepoOutlineArgs {
  std::optional<std::string> path{};
  std::uint64_t max_files{100};
};

struct ReadSymbolArgs {
  std::string path{};
  std::string symbol{};
};

struct WaitAgentsArgs {
  std::vector<std::string> agent_ids{};
};

using ValidatedArgs =
    std::variant<ReadArgs, WriteArgs, EditArgs, BashArgs, GrepParams,
                 FindParams, LsParams, SessionSearchArgs, ToolSearchArgs,
                 ExecCommandArgs, WriteStdinArgs, ManageProcessArgs,
                 ApplyPatchArgs, RepoOutlineArgs, ReadSymbolArgs,
                 SubagentDelegateRequest, WaitAgentsArgs>;

[[nodiscard]] std::span<const ToolSpec> BuiltinToolSpecs() noexcept;
[[nodiscard]] std::span<const std::string_view>
DefaultActiveToolNames() noexcept;
[[nodiscard]] const ToolSpec* FindTool(std::string_view name) noexcept;
[[nodiscard]] bool IsCoreBuiltinToolName(std::string_view name) noexcept;
[[nodiscard]] bool IsMcpToolName(std::string_view name) noexcept;

void AppendJsonEscaped(std::string& out, std::string_view text);

[[nodiscard]] ToolOutcome OkOutcome(const ToolCallRequest& request,
                                    std::string content);
[[nodiscard]] ToolOutcome FailOutcome(const ToolCallRequest& request,
                                      pike::Error error,
                                      std::string detail = {});

[[nodiscard]] ToolOutcome FormatSubagentDelegateOutcome(
    const ToolCallRequest& request, const SubagentRunResult& result);
[[nodiscard]] ToolOutcome FormatSubagentWaitOutcome(
    const ToolCallRequest& request, std::span<const SubagentRunResult> results);

[[nodiscard]] pike::Result<ValidatedArgs> ValidateBuiltinArguments(
    ToolKind kind, const ToolCallRequest& call);

[[nodiscard]] pike::Status ValidateDynamicArgumentsJson(
    std::string_view tool_name, std::string_view arguments);

[[nodiscard]] pike::Status ValidateDynamicParametersSchema(
    std::string_view tool_name, std::string_view schema_json);

[[nodiscard]] inline pike::LinuxSandboxSpec EffectiveToolSandbox(
    const ToolPipeline::Config& config,
    std::optional<bool> allow_network_override = std::nullopt) {
  return pike::BuildEffectiveLinuxSandboxSpec(
      config.sandbox, pike::EffectiveSandboxOptions{
                          .fallback_workspace_root = config.workspace_root,
                          .extra_writable_dir = config.artifacts_dir,
                          .allow_network_override = allow_network_override,
                      });
}

}  // namespace pike::tools::detail
