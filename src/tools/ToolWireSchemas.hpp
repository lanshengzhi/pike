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
#include <time.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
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
  kToolSearch,
  kToolCall,
  kCodemode,
  kReadMany,
  kEditMany,
};

struct ToolSpec {
  std::string_view name;
  ToolKind kind;
  bool read_only;
  ToolExposure exposure;
  bool default_active{false};
  std::string_view prompt_snippet;
  std::span<const std::string_view> prompt_guidelines{};
  std::string_view description;
  std::string_view parameters_schema;
  // Set for tools only scripts can call: the tool whose visibility they follow.
  std::string_view script_only_parent{};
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

struct LineEdit {
  std::uint64_t start_line{};
  std::optional<std::uint64_t> end_line{};
  std::string new_text{};
};

struct EditArgs {
  std::string path{};
  std::vector<EditPair> edits{};
  std::optional<std::string> snapshot{};
  std::vector<LineEdit> line_edits{};
};

using bash_kernel::BashArgs;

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

struct ReadManyArgs {
  std::vector<std::string> paths{};
  std::optional<std::int64_t> offset{};
  std::optional<std::uint64_t> limit{};
  std::optional<std::string> pattern{};
};

struct EditManyFileEntry {
  std::string path{};
  std::vector<EditPair> edits{};
  std::optional<std::string> content{};
  [[nodiscard]] std::string_view Operation() const {
    return content ? "write" : "edit";
  }
};

struct EditManyArgs {
  std::vector<EditManyFileEntry> files{};
};

using ValidatedArgs =
    std::variant<ReadArgs, WriteArgs, EditArgs, BashArgs, GrepParams,
                 FindParams, LsParams, ToolSearchArgs, ToolCallArgs,
                 CodemodeArgs, ReadManyArgs, EditManyArgs>;

// Built-ins the model can be offered. Excludes script-only tools.
[[nodiscard]] std::span<const ToolSpec> BuiltinToolSpecs() noexcept;
[[nodiscard]] std::span<const ToolSpec> ScriptOnlyToolSpecs() noexcept;
[[nodiscard]] std::span<const std::string_view>
DefaultActiveToolNames() noexcept;
[[nodiscard]] const ToolSpec* FindTool(std::string_view name) noexcept;
// Like `FindTool`, plus script-only tools.
[[nodiscard]] const ToolSpec* FindScriptTool(std::string_view name) noexcept;
[[nodiscard]] std::string_view BashParametersSchema() noexcept;
[[nodiscard]] std::string_view NestedReadParametersSchema() noexcept;
[[nodiscard]] std::string_view NestedGrepParametersSchema() noexcept;
[[nodiscard]] std::string_view NestedFindParametersSchema() noexcept;
[[nodiscard]] std::string_view CodemodeBaseDescription() noexcept;
[[nodiscard]] std::string_view CodemodeFreeformLarkGrammar() noexcept;
[[nodiscard]] bool IsCoreBuiltinToolName(std::string_view name) noexcept;
[[nodiscard]] bool IsMcpToolName(std::string_view name) noexcept;

[[nodiscard]] ToolOutcome OkOutcome(
    const ToolCallRequest& request, std::string content,
    pike::ai::ToolEffect effect = pike::ai::ToolEffect::kUnknown);
[[nodiscard]] ToolOutcome FailOutcome(
    const ToolCallRequest& request, pike::Error error, std::string detail = {},
    pike::ai::ToolEffect effect = pike::ai::ToolEffect::kUnknown);

struct BuiltinValidationOptions {
  bool allow_structured_read{false};
  bool allow_structured_search{false};
};

[[nodiscard]] pike::Result<ValidatedArgs> ValidateBuiltinArguments(
    ToolKind kind, const ToolCallRequest& call,
    const BuiltinValidationOptions& options = {});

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

struct FileTimestamp {
  time_t seconds{};
  long nanoseconds{};
  bool operator==(const FileTimestamp&) const = default;
};

struct FileVersion {
  DeviceInode identity{};
  off_t size{};
  FileTimestamp mtime{};
  FileTimestamp ctime{};
  bool operator==(const FileVersion&) const = default;
};

// The file a `write`, `edit`, or `edit_many` entry was approved to change.
struct ApprovedTarget {
  // Caller-supplied path, used in diagnostics.
  std::string display_path{};
  std::string resolved_path{};
  // Where the write lands once every symlink in `resolved_path`, including in
  // its parent directories, is followed. Fixed before approval; the write is
  // refused when `resolved_path` leads elsewhere by then.
  std::string write_target{};
  // Empty only when the file was absent at authorization.
  std::optional<FileVersion> authorized_version{};
  // Mode from authorization for an existing file, or default creation mode.
  mode_t file_mode{0644};
};

struct ValidatedCall {
  ToolCallRequest request;
  const ToolSpec* spec{nullptr};
  // Pin the definition whose arguments and approval were checked.
  std::shared_ptr<const DynamicTool> dynamic{};
  ValidatedArgs args{ReadArgs{}};
  bool read_only{false};
  std::string resolved_path{};
  // Set for `write` and `edit`.
  ApprovedTarget approved_target{};
  // Index-aligned with `ReadManyArgs::paths`.
  std::vector<std::string> read_many_paths{};
  // Index-aligned with `EditManyArgs::files`.
  std::vector<ApprovedTarget> edit_many_targets{};
  bool is_unwrapped_tool_call{false};
};

struct ReadExecutionOptions {
  bool supports_image_input{false};
  bool auto_resize_images{true};
  std::optional<std::uint32_t> max_image_dimension{};
  std::optional<std::size_t> max_image_base64_bytes{};
  bool structured_content{false};
  bool raw_script_text{false};
  std::optional<std::uint64_t> max_chars{};
};

[[nodiscard]] pike::Result<ApprovedTarget> InspectWriteTarget(
    const std::string& resolved, std::string_view display_path);
[[nodiscard]] ToolOutcome ExecuteRead(const ToolCallRequest& request,
                                      const ReadArgs& args,
                                      const std::string& resolved,
                                      const ReadExecutionOptions& options = {},
                                      pike::CancelToken cancel_token = {});
[[nodiscard]] ToolOutcome ExecuteWrite(const ToolCallRequest& request,
                                       const WriteArgs& args,
                                       const ApprovedTarget& target,
                                       pike::CancelToken cancel_token = {});
[[nodiscard]] ToolOutcome ExecuteEdit(const ToolCallRequest& request,
                                      const EditArgs& args,
                                      const ApprovedTarget& target,
                                      std::size_t max_read_bytes,
                                      pike::CancelToken cancel_token = {});

struct MultiFileOutcome {
  ToolOutcome outcome{};
  // Files whose current on-disk content this call read or wrote, so their
  // identities may be recorded as observed.
  std::vector<std::string> observed_paths{};
};

// `resolved_paths` is index-aligned with `args.paths`.
[[nodiscard]] MultiFileOutcome ExecuteReadMany(
    const ToolCallRequest& request, const ReadManyArgs& args,
    std::span<const std::string> resolved_paths,
    pike::CancelToken cancel_token = {});
// `targets` is index-aligned with `args.files`.
[[nodiscard]] MultiFileOutcome ExecuteEditMany(
    const ToolCallRequest& request, const EditManyArgs& args,
    std::span<const ApprovedTarget> targets, std::size_t max_read_bytes,
    pike::CancelToken cancel_token = {});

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
