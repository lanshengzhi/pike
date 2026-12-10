#pragma once

#include "BashKernelTypes.hpp"
#include "ReadKernel.hpp"
#include "ToolSearchRanker.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <sys/types.h>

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
  kBashStop,
  kGrep,
  kFind,
  kLs,
  kToolSearch,
  kToolCall,
  kCodemode,
  kAskUser,
  kUpdateTodo,
  kProposePlan,
};

struct ToolSpec {
  std::string_view name;
  ToolKind kind;
  bool read_only;
  ToolExposure exposure;
  bool default_active{false};
  bool requires_background_tasks{false};
  std::string_view prompt_snippet;
  std::string_view description;
  std::string_view parameters_schema;
};

using read_kernel::ReadArgs;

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

using bash_kernel::BashArgs;
using bash_kernel::BashStopArgs;

inline constexpr std::size_t kDefaultGrepLimit = 100;
inline constexpr std::size_t kDefaultFindLimit = 1000;
inline constexpr std::size_t kDefaultLsLimit = 500;

struct GrepParams {
  std::string pattern{};
  std::optional<std::string> path{};
  std::optional<std::string> glob{};
  bool ignore_case{false};
  bool literal{false};
  std::uint64_t context{0};
  std::uint64_t limit{kDefaultGrepLimit};
  bool structured{false};
};

struct FindParams {
  std::string pattern{};
  std::optional<std::string> path{};
  std::uint64_t limit{kDefaultFindLimit};
  bool structured{false};
};

struct LsParams {
  std::optional<std::string> path{};
  std::uint64_t limit{kDefaultLsLimit};
};

struct ToolSearchArgs {
  std::string query{};
  std::uint64_t limit{kDefaultToolSearchLimit};
};

struct JsonObjectArg {
  std::string raw_json{"{}"};
  bool operator==(const JsonObjectArg&) const = default;
};

struct ToolCallArgs {
  std::string name{};
  std::optional<JsonObjectArg> arguments{};
};

struct CodemodeArgs {
  std::string code{};
  std::optional<std::uint64_t> timeout_ms{};
  std::optional<std::uint64_t> max_output_tokens{};
};

struct AskUserArgs {
  std::vector<StructuredQuestionItem> questions{};
};

struct TodoItemArg {
  std::optional<std::string> id{};
  std::string text{};
  std::string status{};
  bool operator==(const TodoItemArg&) const = default;
};

struct UpdateTodoArgs {
  std::optional<std::string> explanation{};
  std::vector<TodoItemArg> items{};
  bool operator==(const UpdateTodoArgs&) const = default;
};

struct ProposePlanArgs {
  std::optional<std::string> title{};
  std::string plan_markdown{};
  bool operator==(const ProposePlanArgs&) const = default;
};
using ValidatedArgs =
    std::variant<ReadArgs, WriteArgs, EditArgs, BashArgs, BashStopArgs,
                 GrepParams, FindParams, LsParams, ToolSearchArgs, ToolCallArgs,
                 CodemodeArgs, AskUserArgs, UpdateTodoArgs, ProposePlanArgs>;

[[nodiscard]] std::span<const ToolSpec> BuiltinToolSpecs() noexcept;
[[nodiscard]] std::span<const std::string_view> DefaultActiveToolNames(
    bool background_tasks_enabled = false) noexcept;
[[nodiscard]] const ToolSpec* FindTool(
    std::string_view name, bool background_tasks_enabled = false) noexcept;
[[nodiscard]] std::string_view BashParametersSchema(
    bool background_tasks_enabled) noexcept;
[[nodiscard]] std::string_view NestedReadParametersSchema() noexcept;
[[nodiscard]] std::string_view NestedGrepParametersSchema() noexcept;
[[nodiscard]] std::string_view NestedFindParametersSchema() noexcept;
[[nodiscard]] std::string_view NestedReadManyParametersSchema() noexcept;
[[nodiscard]] std::string_view NestedEditManyParametersSchema() noexcept;
[[nodiscard]] std::string_view CodemodeFreeformLarkGrammar() noexcept;
[[nodiscard]] bool IsCoreBuiltinToolName(
    std::string_view name, bool background_tasks_enabled = false) noexcept;
[[nodiscard]] bool IsMcpToolName(std::string_view name) noexcept;

[[nodiscard]] ToolOutcome OkOutcome(const ToolCallRequest& request,
                                    std::string content);
[[nodiscard]] ToolOutcome FailOutcome(const ToolCallRequest& request,
                                      pike::Error error,
                                      std::string detail = {});

struct BuiltinValidationOptions {
  bool background_tasks_enabled{false};
  bool allow_structured_read{false};
  bool allow_structured_search{false};
};

[[nodiscard]] pike::Result<ValidatedArgs> ValidateBuiltinArguments(
    ToolKind kind, const ToolCallRequest& call,
    const BuiltinValidationOptions& options = {});

[[nodiscard]] pike::Status ValidateDynamicArgumentsJson(
    std::string_view tool_name, std::string_view arguments);

[[nodiscard]] pike::Status ValidateDynamicArgumentsAgainstSchema(
    std::string_view tool_name, std::string_view arguments,
    std::string_view schema_json);

[[nodiscard]] pike::Status ValidateDynamicParametersSchema(
    std::string_view tool_name, std::string_view schema_json);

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
  bool is_unwrapped_tool_call{false};
};

struct ReadExecutionOptions {
  bool supports_image_input{false};
  bool structured_content{false};
};

[[nodiscard]] pike::Result<std::optional<DeviceInode>> InspectFileTarget(
    const std::string& resolved, std::string_view display_path);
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

struct ReadManyArgs {
  std::vector<std::string> paths{};
  std::optional<std::uint64_t> limit{};
};

struct EditManyFileEntry {
  std::string path{};
  std::vector<EditPair> edits{};
};

struct EditManyArgs {
  std::vector<EditManyFileEntry> files{};
  bool atomic{true};
};

[[nodiscard]] pike::Result<ReadManyArgs> ValidateReadManyArguments(
    std::string_view arguments);
[[nodiscard]] pike::Result<EditManyArgs> ValidateEditManyArguments(
    std::string_view arguments);

[[nodiscard]] ToolOutcome ExecuteReadMany(const ToolCallRequest& request,
                                          const ReadManyArgs& args,
                                          const std::string& workspace_root,
                                          pike::CancelToken cancel_token = {});
[[nodiscard]] ToolOutcome ExecuteEditMany(const ToolCallRequest& request,
                                          const EditManyArgs& args,
                                          const std::string& workspace_root,
                                          std::size_t max_read_bytes);

[[nodiscard]] pike::Result<std::string> ExecuteLs(
    const std::string& resolved_dir, std::uint64_t limit);
[[nodiscard]] pike::AsyncOp StartGrep(
    pike::EventLoop& loop, pike::ProcDriver& procs, const GrepParams& params,
    const std::string& search_path,
    std::move_only_function<void(pike::Result<std::string>)> on_complete,
    pike::OffloadPool* offload_pool = nullptr, std::string workspace_root = {});
[[nodiscard]] pike::AsyncOp StartFind(
    pike::EventLoop& loop, const FindParams& params,
    const std::string& search_path,
    std::move_only_function<void(pike::Result<std::string>)> on_complete,
    pike::OffloadPool* offload_pool = nullptr, std::string workspace_root = {});

}  // namespace pike::tools::detail
