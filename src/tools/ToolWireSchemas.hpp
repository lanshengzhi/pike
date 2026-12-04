#pragma once

#include "BashKernelTypes.hpp"
#include "BuiltinSearchTools.hpp"
#include "ReadKernel.hpp"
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
  kBashStop,
  kGrep,
  kFind,
  kLs,
  kToolSearch,
  kCodemode,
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

struct ToolSearchArgs {
  std::string query{};
  std::uint64_t limit{kDefaultToolSearchLimit};
};

struct CodemodeArgs {
  std::string code{};
  std::optional<std::uint64_t> timeout_ms{};
  std::optional<std::uint64_t> max_output_tokens{};
};

using ValidatedArgs = std::variant<ReadArgs, WriteArgs, EditArgs, BashArgs,
                                   BashStopArgs, GrepParams, FindParams,
                                   LsParams, ToolSearchArgs, CodemodeArgs>;

[[nodiscard]] std::span<const ToolSpec> BuiltinToolSpecs() noexcept;
[[nodiscard]] std::span<const std::string_view> DefaultActiveToolNames(
    bool background_tasks_enabled = false) noexcept;
[[nodiscard]] const ToolSpec* FindTool(
    std::string_view name, bool background_tasks_enabled = false) noexcept;
[[nodiscard]] std::string_view BashParametersSchema(
    bool background_tasks_enabled) noexcept;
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
};

[[nodiscard]] pike::Result<ValidatedArgs> ValidateBuiltinArguments(
    ToolKind kind, const ToolCallRequest& call,
    const BuiltinValidationOptions& options = {});

[[nodiscard]] pike::Status ValidateDynamicArgumentsJson(
    std::string_view tool_name, std::string_view arguments);

[[nodiscard]] pike::Status ValidateDynamicParametersSchema(
    std::string_view tool_name, std::string_view schema_json);

}  // namespace pike::tools::detail
