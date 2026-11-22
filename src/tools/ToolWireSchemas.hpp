#pragma once

#include "BuiltinSearchTools.hpp"
#include "ToolSearchRanker.hpp"
#include "pike/tools/CodemodeSandbox.hpp"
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

inline constexpr std::size_t kDefaultCodemodeMaxOutputTokens = 10'000;
inline constexpr std::size_t kCharsPerToken = 4;

enum class ToolKind : std::uint8_t {
  kRead = 0,
  kWrite,
  kEdit,
  kBash,
  kGrep,
  kFind,
  kLs,
  kCodemode,
  kToolSearch,
};

struct ToolSpec {
  std::string_view name;
  ToolKind kind;
  bool read_only;
  ToolExposure exposure;
  std::string_view description;
  std::string_view parameters_schema;
  std::string_view output_summary;
  bool has_output_schema;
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

struct ToolSearchArgs {
  std::string query{};
  std::uint64_t limit{kDefaultToolSearchLimit};
};

struct CodemodeArgs {
  std::string code{};
  CodemodeSourceOptions options{};
};

using ValidatedArgs =
    std::variant<ReadArgs, WriteArgs, EditArgs, BashArgs, GrepParams,
                 FindParams, LsParams, ToolSearchArgs, CodemodeArgs>;

struct DynamicEntry {
  pike::ai::ToolSchema schema{};
  ToolExposure exposure{ToolExposure::kDirect};
  std::optional<ToolNamespace> tool_namespace{};
  bool read_only{false};
  std::optional<std::string> output_schema_json{};
  std::function<AsyncToolOp(const ToolCallRequest&,
                            DynamicTool::CompletionCallback)>
      start{};
  std::function<AsyncToolOp(const ToolCallRequest&,
                            DynamicTool::RichCompletionCallback)>
      start_rich{};
};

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

[[nodiscard]] pike::Result<ValidatedArgs> ValidateBuiltinArguments(
    ToolKind kind, const ToolCallRequest& call);

[[nodiscard]] pike::Status ValidateDynamicArgumentsJson(
    std::string_view tool_name, std::string_view arguments);

[[nodiscard]] pike::Status ValidateDynamicParametersSchema(
    std::string_view tool_name, std::string_view schema_json);

}  // namespace pike::tools::detail
