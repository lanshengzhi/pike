#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike {

class EventLoop;

}  // namespace pike

namespace pike::tools {

enum class ToolExposure : std::uint8_t {
  kDirect = 0,
  kDeferred,
  kHidden,
  kModelOnly,
};

struct ToolNamespace {
  std::string name{};
  std::vector<std::string> aliases{};
  std::string description{};
  std::string instructions{};
  bool operator==(const ToolNamespace&) const = default;
};

struct BashSessionEnv {
  std::string session_id{};
  std::string session_file{};
  std::string model{};
  std::string reasoning_level{};
  std::string provider{};
  bool operator==(const BashSessionEnv&) const = default;
};

struct ToolBatchContext {
  std::optional<BashSessionEnv> bash_session_env{};
  bool operator==(const ToolBatchContext&) const = default;
};

struct ToolSelectionOptions {
  bool no_tools{false};
  bool no_builtin_tools{false};
  std::optional<std::vector<std::string>> cli_tools{};
  std::vector<std::string> exclude_tools{};
  std::optional<std::vector<std::string>> settings_default_tools{};
};

struct ToolCallRequest {
  std::string id{};
  std::string name{};
  std::string arguments{};  // Raw JSON object text.
  bool operator==(const ToolCallRequest&) const = default;
};

struct ToolOutcome {
  std::string tool_call_id{};
  std::string name{};
  bool success{false};
  std::string content{};  // Normalized result text (diagnostic detail on fail).
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::optional<std::string> structured_json{};
  pike::Error error{};  // Meaningful only when success == false.
};

struct DynamicToolResult {
  std::string content{};
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::optional<std::string> structured_json{};
  bool is_error{false};
};

struct DynamicTool {
  using CompletionCallback =
      std::move_only_function<void(pike::Result<DynamicToolResult>)>;

  pike::ai::ToolSchema schema{};
  ToolExposure exposure{ToolExposure::kDirect};
  std::optional<ToolNamespace> tool_namespace{};
  bool read_only{false};
  std::optional<std::string> output_schema_json{};
  std::function<pike::AsyncOp(const ToolCallRequest&, CompletionCallback)>
      start{};
};

enum class ToolOutputStream : std::uint8_t { kStdout = 0, kStderr };

struct ToolOutputChunk {
  std::string tool_call_id{};
  std::string tool_name{};
  ToolOutputStream stream{ToolOutputStream::kStdout};
  std::string text{};
};

// Query parameters passed to the session-search hook registered by
// `pike_session` so `pike_tools` never depends upward on `pike_session`.
struct SessionSearchQuery {
  std::string query{};
  bool all_workspaces{false};
  std::size_t limit{10};
};

class ToolPipeline {
 public:
  enum class ExecutionPhase : std::uint8_t { kStarted = 0, kFinished };

  using ExecutionObserver =
      std::function<void(const ToolCallRequest&, ExecutionPhase)>;
  using OutputObserver = std::function<void(const ToolOutputChunk&)>;
  using ToolsActivatedObserver =
      std::function<void(std::vector<pike::ai::ToolSchema>)>;
  using SessionSearchHandler =
      std::function<pike::Result<std::string>(const SessionSearchQuery&)>;

  struct Config {
    std::string workspace_root{};
    std::chrono::milliseconds bash_default_timeout{30000};
    std::size_t max_output_bytes{1u << 20};
    std::size_t max_read_bytes{1u << 20};
    ToolSelectionOptions selection{};
    std::vector<std::string> initial_active_tools{};
    BashSessionEnv bash_session_env{};
    ExecutionObserver observer{};
    OutputObserver output_observer{};
    ToolsActivatedObserver tools_activated_observer{};
    SessionSearchHandler session_search_handler{};
  };

  ToolPipeline(pike::EventLoop& loop, Config config);
  ~ToolPipeline();
  ToolPipeline(const ToolPipeline&) = delete;
  ToolPipeline& operator=(const ToolPipeline&) = delete;
  ToolPipeline(ToolPipeline&&) = delete;
  ToolPipeline& operator=(ToolPipeline&&) = delete;

  using BatchCallback = std::move_only_function<void(std::vector<ToolOutcome>)>;

  [[nodiscard]] std::vector<pike::ai::ToolSchema> ToolSchemas() const;
  [[nodiscard]] std::vector<std::string> ActiveToolNames() const;
  [[nodiscard]] std::vector<std::string> AllToolNames() const;

  void SetActiveTools(std::vector<std::string> names);
  std::vector<pike::ai::ToolSchema> ActivateTools(
      std::span<const std::string> names);
  void SyncPromotedTools(std::span<const std::string> names);
  void ConfigureToolSelection(const ToolSelectionOptions& options);
  void ApplyMcpAutoActivation(bool has_deferred_mcp);

  [[nodiscard]] pike::OpId StartBatch(std::span<const ToolCallRequest> calls,
                                      ToolBatchContext context,
                                      BatchCallback on_complete);
  [[nodiscard]] pike::OpId StartBatch(std::span<const ToolCallRequest> calls,
                                      BatchCallback on_complete);

  // Coroutine batch execution wrapper bridging StartBatch() + Cancel(batch_op)
  // with CancelToken propagation and RAII destructor cancellation.
  [[nodiscard]] pike::Task<std::vector<ToolOutcome>> ExecuteBatch(
      std::span<const ToolCallRequest> calls, ToolBatchContext context = {},
      pike::CancelToken token = {});

  bool Cancel(pike::OpId batch_op);

  [[nodiscard]] Status RegisterTool(DynamicTool tool);
  bool UnregisterTool(std::string_view name);
  bool UpdateToolExposure(std::string_view name, ToolExposure exposure);
  [[nodiscard]] bool HasTool(std::string_view name) const;

  void SetExecutionObserver(ExecutionObserver observer);
  void SetOutputObserver(OutputObserver observer);
  void SetToolsActivatedObserver(ToolsActivatedObserver observer);
  void SetSessionSearchHandler(SessionSearchHandler handler);

  std::size_t CancelActive();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
