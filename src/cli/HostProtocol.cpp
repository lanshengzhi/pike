#include "pike/cli/HostProtocol.hpp"

#include "CliUtils.hpp"
#include "StdoutLineWriter.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/Settings.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/Interaction.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/PipeFramer.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Version.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <tuple>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::cli {
namespace host_wire {

struct ImageBlockWire {
  std::string data{};
  std::string mime_type{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ImageBlockWire;
    return std::tuple{
        Field("data", &T::data, {.required = true}),
        Field("mime_type", &T::mime_type, {.required = true}),
    };
  }
};

struct EnvelopeWire {
  std::string type{};
  std::optional<std::string> id{};
  std::string command{};
  std::optional<pike::json::RawJson> params{};
  // `host_response` fields:
  bool ok{true};
  std::optional<pike::json::RawJson> result{};
  std::string error{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = EnvelopeWire;
    return std::tuple{
        Field("type", &T::type, {.required = true, .non_empty = true}),
        Field("id", &T::id),
        Field("command", &T::command),
        Field("params", &T::params),
        Field("ok", &T::ok),
        Field("result", &T::result),
        Field("error", &T::error),
    };
  }
};

struct InitializeParamsWire {
  std::string client_name{};
  std::string client_version{};
  std::optional<std::uint32_t> protocol_version{};
  std::optional<std::string> history_projection{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = InitializeParamsWire;
    return std::tuple{
        Field("client_name", &T::client_name),
        Field("client_version", &T::client_version),
        Field("protocol_version", &T::protocol_version),
        Field("history_projection", &T::history_projection),
    };
  }
};

struct GetSnapshotParamsWire {
  std::optional<std::string> history_projection{};
  bool ensure_full_history{false};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = GetSnapshotParamsWire;
    return std::tuple{
        Field("history_projection", &T::history_projection),
        Field("ensure_full_history", &T::ensure_full_history),
    };
  }
};

struct SubmitPromptParamsWire {
  std::string prompt{};
  std::vector<ImageBlockWire> images{};
  std::optional<std::string> delivery{};
  bool reject_if_busy{false};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = SubmitPromptParamsWire;
    return std::tuple{
        Field("prompt", &T::prompt),
        Field("images", &T::images),
        Field("delivery", &T::delivery),
        Field("reject_if_busy", &T::reject_if_busy),
    };
  }
};

struct InterruptRunParamsWire {
  bool clear_user_queue{false};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::tuple{
        Field("clear_user_queue", &InterruptRunParamsWire::clear_user_queue)};
  }
};

struct SetCachePolicyParamsWire {
  std::optional<std::string> cache_retention{};
  std::optional<std::string> prompt_cache_scope{};
  bool clear_prompt_cache_scope{false};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = SetCachePolicyParamsWire;
    return std::tuple{
        Field("cache_retention", &T::cache_retention),
        Field("prompt_cache_scope", &T::prompt_cache_scope),
        Field("clear_prompt_cache_scope", &T::clear_prompt_cache_scope),
    };
  }
};

struct SetExecutionPolicyParamsWire {
  pike::frontend::ExecutionPolicySpec policy{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::tuple{
        Field("policy", &SetExecutionPolicyParamsWire::policy,
              {.required = true}),
    };
  }
};

struct InjectHistoryMessageWire {
  std::string role{};
  std::string text{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = InjectHistoryMessageWire;
    return std::tuple{
        Field("role", &T::role, {.required = true, .non_empty = true}),
        Field("text", &T::text),
    };
  }
};

struct InjectHistoryParamsWire {
  std::optional<std::string> handoff_id{};
  std::string context{};
  std::vector<InjectHistoryMessageWire> messages{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = InjectHistoryParamsWire;
    return std::tuple{
        Field("handoff_id", &T::handoff_id),
        Field("context", &T::context),
        Field("messages", &T::messages),
    };
  }
};

struct SetPlanModeParamsWire {
  std::optional<bool> plan_mode{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::tuple{
        Field("plan_mode", &SetPlanModeParamsWire::plan_mode,
              {.required = true}),
    };
  }
};
struct ToolApprovalResultWire {
  std::string decision{};
  std::string feedback{};
  std::vector<pike::frontend::SessionGrantSpec> session_grants{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ToolApprovalResultWire;
    return std::tuple{
        Field("decision", &T::decision, {.required = true, .non_empty = true}),
        Field("feedback", &T::feedback),
        Field("session_grants", &T::session_grants),
    };
  }
};

struct McpElicitationResultWire {
  std::string action{};
  std::optional<std::string> content_json{};
  std::optional<pike::json::RawJson> content{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = McpElicitationResultWire;
    return std::tuple{
        Field("action", &T::action, {.required = true, .non_empty = true}),
        Field("content_json", &T::content_json),
        Field("content", &T::content),
    };
  }
};

struct McpAuthRefreshResultWire {
  bool refreshed{false};
  std::map<std::string, std::string> headers{};
  std::string error_message{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = McpAuthRefreshResultWire;
    return std::tuple{
        Field("refreshed", &T::refreshed),
        Field("headers", &T::headers),
        Field("error_message", &T::error_message),
    };
  }
};

struct StructuredQuestionAnswerWire {
  std::string question_id{};
  std::vector<std::string> selected_values{};
  std::optional<std::string> custom_text{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = StructuredQuestionAnswerWire;
    return std::tuple{
        Field("question_id", &T::question_id,
              {.required = true, .non_empty = true}),
        Field("selected_values", &T::selected_values),
        Field("custom_text", &T::custom_text),
    };
  }
};

struct StructuredQuestionResultWire {
  std::string outcome{};
  std::vector<StructuredQuestionAnswerWire> answers{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = StructuredQuestionResultWire;
    return std::tuple{
        Field("outcome", &T::outcome, {.required = true, .non_empty = true}),
        Field("answers", &T::answers),
    };
  }
};

struct ResolveInteractionParamsWire {
  std::string interaction_id{};
  std::string kind{};
  // tool_approval fields:
  std::string decision{};
  std::string feedback{};
  std::vector<pike::frontend::SessionGrantSpec> session_grants{};
  // mcp_elicitation fields:
  std::string action{};
  std::optional<std::string> content_json{};
  std::optional<pike::json::RawJson> content{};
  // structured_question fields:
  std::string outcome{};
  std::vector<StructuredQuestionAnswerWire> answers{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ResolveInteractionParamsWire;
    return std::tuple{
        Field("interaction_id", &T::interaction_id,
              {.required = true, .non_empty = true}),
        Field("kind", &T::kind, {.required = true, .non_empty = true}),
        Field("decision", &T::decision),
        Field("feedback", &T::feedback),
        Field("session_grants", &T::session_grants),
        Field("action", &T::action),
        Field("content_json", &T::content_json),
        Field("content", &T::content),
        Field("outcome", &T::outcome),
        Field("answers", &T::answers),
    };
  }
};

struct McpReconcileOpWire {
  std::string op{};
  std::string server_name{};
  std::optional<pike::frontend::McpServerSpec> server{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = McpReconcileOpWire;
    return std::tuple{
        Field("op", &T::op, {.required = true, .non_empty = true}),
        Field("server_name", &T::server_name),
        Field("server", &T::server),
    };
  }
};

struct ReconcileMcpParamsWire {
  std::vector<McpReconcileOpWire> operations{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::tuple{Field("operations", &ReconcileMcpParamsWire::operations)};
  }
};

struct ManageMcpParamsWire {
  std::string action{"status"};
  std::string server{};
  std::string exposure{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ManageMcpParamsWire;
    return std::tuple{
        Field("action", &T::action),
        Field("server", &T::server),
        Field("exposure", &T::exposure),
    };
  }
};

struct SwitchBranchParamsWire {
  std::optional<std::string> record_id{};
  std::optional<std::string> turn_id{};
  std::string summary{};
  bool generate_summary{false};
  std::string summary_instructions{};
  bool stop_background_jobs{false};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = SwitchBranchParamsWire;
    return std::tuple{
        Field("record_id", &T::record_id),
        Field("turn_id", &T::turn_id),
        Field("summary", &T::summary),
        Field("generate_summary", &T::generate_summary),
        Field("summary_instructions", &T::summary_instructions),
        Field("stop_background_jobs", &T::stop_background_jobs),
    };
  }
};

struct RunUserBashParamsWire {
  std::string command{};
  std::optional<std::int32_t> timeout_ms{};
  bool exclude_from_context{false};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = RunUserBashParamsWire;
    return std::tuple{
        Field("command", &T::command, {.required = true, .non_empty = true}),
        Field("timeout_ms", &T::timeout_ms),
        Field("exclude_from_context", &T::exclude_from_context),
    };
  }
};

struct ForkSessionParamsWire {
  std::optional<std::string> source_locator{};
  std::optional<std::string> source_key{};
  std::optional<std::string> up_to_turn_id{};
  std::optional<std::string> up_to_entry_id{};
  std::optional<std::string> target_cwd{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = ForkSessionParamsWire;
    return std::tuple{
        Field("source_locator", &T::source_locator),
        Field("source_key", &T::source_key),
        Field("up_to_turn_id", &T::up_to_turn_id),
        Field("up_to_entry_id", &T::up_to_entry_id),
        Field("target_cwd", &T::target_cwd),
    };
  }
};

struct NewSessionParamsWire {
  std::string session_id{};
  std::string parent_session{};
  std::string name{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = NewSessionParamsWire;
    return std::tuple{
        Field("session_id", &T::session_id),
        Field("parent_session", &T::parent_session),
        Field("name", &T::name),
    };
  }
};

struct SetEntryLabelParamsWire {
  std::string target_id{};
  std::optional<std::string> label{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = SetEntryLabelParamsWire;
    return std::tuple{
        Field("target_id", &T::target_id,
              {.required = true, .non_empty = true}),
        Field("label", &T::label, {.nullable = true}),
    };
  }
};

struct SetQueueModeParamsWire {
  std::optional<std::string> steering_mode{};
  std::optional<std::string> follow_up_mode{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = SetQueueModeParamsWire;
    return std::tuple{
        Field("steering_mode", &T::steering_mode),
        Field("follow_up_mode", &T::follow_up_mode),
    };
  }
};

constexpr pike::json::DecodePolicy kStrictDecodePolicy{
    .unknown_keys = pike::json::UnknownKeyPolicy::kReject,
    .invalid_fields = pike::json::InvalidFieldPolicy::kFail,
};

constexpr pike::json::DecodePolicy kLenientDecodePolicy{
    .unknown_keys = pike::json::UnknownKeyPolicy::kIgnore,
    .invalid_fields = pike::json::InvalidFieldPolicy::kFail,
};

}  // namespace host_wire

namespace host_detail {

constexpr std::string_view SessionStatusName(
    pike::session::SessionStatus status) noexcept {
  switch (status) {
    case pike::session::SessionStatus::kIdle:
      return "idle";
    case pike::session::SessionStatus::kRunning:
      return "running";
    case pike::session::SessionStatus::kClosed:
      return "closed";
  }
  return "idle";
}

constexpr std::string_view RecoveryPhaseName(
    pike::session::RecoveryPhase phase) noexcept {
  switch (phase) {
    case pike::session::RecoveryPhase::kIdle:
      return "idle";
    case pike::session::RecoveryPhase::kRetryScheduled:
      return "retry_scheduled";
    case pike::session::RecoveryPhase::kCompacting:
      return "compacting";
  }
  return "idle";
}

constexpr std::string_view ReadToolStreamName(
    pike::session::ReadToolStream stream) noexcept {
  return stream == pike::session::ReadToolStream::kStderr ? "stderr" : "stdout";
}

constexpr std::string_view FinishReasonName(
    pike::ai::FinishReason reason) noexcept {
  switch (reason) {
    case pike::ai::FinishReason::kStop:
      return "stop";
    case pike::ai::FinishReason::kLength:
      return "length";
    case pike::ai::FinishReason::kToolCalls:
      return "tool_calls";
    case pike::ai::FinishReason::kContentFilter:
      return "content_filter";
  }
  return "stop";
}

constexpr std::string_view McpScopeName(
    pike::tools::McpConfigScope scope) noexcept {
  switch (scope) {
    case pike::tools::McpConfigScope::kUser:
      return "user";
    case pike::tools::McpConfigScope::kProject:
      return "project";
    case pike::tools::McpConfigScope::kExplicit:
      return "explicit";
  }
  return "user";
}

constexpr std::string_view McpTransportName(
    pike::tools::McpTransport transport) noexcept {
  return transport == pike::tools::McpTransport::kHttp ? "http" : "stdio";
}

constexpr std::string_view DiagnosticSeverityName(
    pike::config::DiagnosticSeverity sev) noexcept {
  switch (sev) {
    case pike::config::DiagnosticSeverity::kWarning:
      return "warning";
    case pike::config::DiagnosticSeverity::kError:
      return "error";
    case pike::config::DiagnosticSeverity::kCollision:
      return "collision";
  }
  return "warning";
}

constexpr std::string_view ResourceScopeName(
    pike::config::ResourceScope scope) noexcept {
  switch (scope) {
    case pike::config::ResourceScope::kUser:
      return "user";
    case pike::config::ResourceScope::kProject:
      return "project";
    case pike::config::ResourceScope::kExplicit:
      return "explicit";
  }
  return "user";
}

constexpr std::string_view PromptDeliveryName(
    pike::session::PromptDelivery delivery) noexcept {
  return delivery == pike::session::PromptDelivery::kSteer ? "steer"
                                                           : "follow_up";
}

constexpr std::string_view RunOutcomeName(
    pike::session::RunOutcome outcome) noexcept {
  switch (outcome) {
    case pike::session::RunOutcome::kCompleted:
      return "completed";
    case pike::session::RunOutcome::kAborted:
      return "aborted";
    case pike::session::RunOutcome::kError:
      return "error";
  }
  return "error";
}

void WriteCapabilitiesArray(pike::json::Writer& w) {
  w.BeginArray("capabilities");
  ForEachHostCapability([&](std::string_view cap) { w.Elem(cap); });
  w.EndArray();
}

void WriteContextOccupancy(pike::json::Writer& w,
                           const pike::session::ContextOccupancy& occ) {
  w.BeginObject();
  w.Field("used_tokens", occ.used_tokens);
  w.OptField("max_tokens", occ.max_tokens);
  w.OptField("auto_compact_threshold", occ.auto_compact_threshold);
  w.Field("input_tokens", occ.input_tokens);
  w.Field("output_tokens", occ.output_tokens);
  w.Field("cache_read_tokens", occ.cache_read_tokens);
  w.Field("cache_write_tokens", occ.cache_write_tokens);
  w.OptField("cache_write_1h_tokens", occ.cache_write_1h_tokens);
  w.OptField("reasoning_tokens", occ.reasoning_tokens);
  w.OptField("prompt_cache_ttl_ms", occ.prompt_cache_ttl_ms);
  w.OptField("prompt_cache_expires_at", occ.prompt_cache_expires_at);
  if (!occ.updated_at.empty()) {
    w.Field("updated_at", occ.updated_at);
  }
  w.EndObject();
}

void WriteTurnBilledUsage(pike::json::Writer& w,
                          const pike::session::TurnBilledUsage& billed) {
  w.BeginObject();
  w.Field("turn_id", billed.turn_id);
  w.Field("input_tokens", billed.input_tokens);
  w.Field("output_tokens", billed.output_tokens);
  w.Field("cache_read_tokens", billed.cache_read_tokens);
  w.Field("cache_write_tokens", billed.cache_write_tokens);
  w.OptField("cache_write_1h_tokens", billed.cache_write_1h_tokens);
  w.OptField("reasoning_tokens", billed.reasoning_tokens);
  w.Field("total_tokens", billed.total_tokens);
  w.Field("total_cost_usd", billed.total_cost_usd);
  w.Field("has_known_cost", billed.has_known_cost);
  w.Field("cost_source", pike::ai::CostSourceName(billed.cost_source));
  w.OptField("list_cost_usd", billed.list_cost_usd);
  w.EndObject();
}

void WriteTurnTelemetry(pike::json::Writer& w,
                        const pike::session::TurnTelemetry& tel) {
  w.BeginObject();
  w.Field("turn_id", tel.turn_id);
  if (tel.context_occupancy.has_value()) {
    w.Key("context_occupancy");
    WriteContextOccupancy(w, *tel.context_occupancy);
  }
  w.Key("billed_usage");
  WriteTurnBilledUsage(w, tel.billed_usage);
  w.EndObject();
}

void WriteStreamingToolCall(pike::json::Writer& w,
                            const pike::session::StreamingToolCall& tc) {
  w.BeginObject();
  w.Field("index", tc.index);
  w.Field("id", tc.id);
  w.Field("name", tc.name);
  w.Field("arguments_json", tc.arguments_json);
  w.EndObject();
}

void WriteActiveTool(pike::json::Writer& w,
                     const pike::session::ActiveToolExecution& t) {
  w.BeginObject();
  w.Field("tool_call_id", t.tool_call_id);
  w.Field("tool_name", t.tool_name);
  w.Field("arguments_json", t.arguments_json);
  w.Field("running", t.running);
  if (!t.stdout_tail.empty()) w.Field("stdout_tail", t.stdout_tail);
  if (!t.stderr_tail.empty()) w.Field("stderr_tail", t.stderr_tail);
  if (!t.progress_json.empty()) w.Field("progress_json", t.progress_json);
  w.OptField("awaiting_interaction_id", t.awaiting_interaction_id);
  w.EndObject();
}

void WriteBackgroundJobSnapshot(pike::json::Writer& w,
                                const pike::session::ActiveBackgroundJob& j) {
  w.BeginObject();
  w.Field("job_id", j.job_id);
  w.Field("tool_call_id", j.tool_call_id);
  w.Field("display_command", j.display_command);
  w.Field("started_ms", j.started_ms);
  w.OptField("spill_path", j.spill_path);
  w.Field("running", j.running);
  w.Field("auto_backgrounded", j.auto_backgrounded);
  w.EndObject();
}

void WriteBackgroundJobSummary(pike::json::Writer& w,
                               const pike::tools::BackgroundJobSummary& j) {
  w.BeginObject();
  w.Field("job_id", j.job_id);
  w.Field("tool_call_id", j.tool_call_id);
  w.Field("display_command", j.display_command);
  w.Field("execution_stop", j.execution_stop);
  w.OptField("exit_code", j.exit_code);
  w.OptField("signal", j.signal);
  w.OptField("signal_name", j.signal_name);
  w.Field("wall_time_ms", j.wall_time_ms);
  w.Field("success", j.success);
  w.Field("truncated", j.truncated);
  w.Field("binary", j.binary);
  w.Field("orphaned_processes_killed", j.orphaned_processes_killed);
  w.Field("stopped_by_request", j.stopped_by_request);
  w.OptField("spill_path", j.spill_path);
  if (!j.details_json.empty()) w.Field("details_json", j.details_json);
  w.EndObject();
}

void WriteQueuedPrompt(pike::json::Writer& w,
                       const pike::session::QueuedPrompt& q) {
  w.BeginObject();
  w.Field("id", q.id);
  w.Field("delivery", PromptDeliveryName(q.delivery));
  w.Field("text", q.text);
  w.Field("synthetic", q.synthetic);
  if (!q.synthetic_kind.empty()) w.Field("synthetic_kind", q.synthetic_kind);
  w.Field("image_count", q.images.size());
  w.EndObject();
}

void WriteToolApprovalRequest(pike::json::Writer& w,
                              const pike::tools::ToolApprovalRequest& req) {
  w.BeginObject();
  w.Field("tool_call_id", req.tool_call_id);
  if (!req.parent_tool_call_id.empty()) {
    w.Field("parent_tool_call_id", req.parent_tool_call_id);
  }
  w.Field("tool_name", req.tool_name);
  w.Field("arguments_json", req.arguments_json);
  w.Field("category", pike::tools::ToolCategoryName(req.category));
  w.Field("nested_in_codemode", req.nested_in_codemode);
  w.Field("unwrapped_tool_call", req.unwrapped_tool_call);
  w.StrArrayField("target_paths", req.target_paths);
  w.StrArrayField("outside_root_paths", req.outside_root_paths);
  w.Field("touches_workspace", req.touches_workspace);
  if (!req.command.empty()) w.Field("command", req.command);
  w.OptField("mcp_server", req.mcp_server);
  w.OptField("mcp_tool_name", req.mcp_tool_name);
  w.Field("read_only", req.read_only);
  w.BeginArray("proposed_session_grants");
  for (const auto& g : req.proposed_session_grants) {
    const auto spec = pike::frontend::EncodeSessionGrantSpec(g);
    pike::json::ToJson(w, spec);
  }
  w.EndArray();
  if (!req.reason.empty()) w.Field("reason", req.reason);
  w.EndObject();
}

void WriteMcpElicitationRequest(pike::json::Writer& w,
                                const pike::tools::McpElicitationRequest& req) {
  w.BeginObject();
  w.Field("server_name", req.server_name);
  if (!req.tool_call_id.empty()) w.Field("tool_call_id", req.tool_call_id);
  w.Field("message", req.message);
  if (!req.requested_schema_json.empty()) {
    w.Field("requested_schema_json", req.requested_schema_json);
  }
  if (!req.params_json.empty()) {
    w.Field("params_json", req.params_json);
  }
  w.EndObject();
}

void WriteStructuredQuestionInitialAnswer(
    pike::json::Writer& w,
    const std::optional<pike::tools::StructuredQuestionInitialAnswer>& opt) {
  if (!opt.has_value()) {
    return;
  }
  const auto& init = *opt;
  if (const auto* s = std::get_if<std::string>(&init.value)) {
    w.Field("initial_answer", *s);
  } else if (const auto* arr =
                 std::get_if<std::vector<std::string>>(&init.value)) {
    w.StrArrayField("initial_answer", *arr);
  }
}

void WriteStructuredQuestionRequest(
    pike::json::Writer& w, const pike::tools::StructuredQuestionRequest& req) {
  w.BeginObject();
  w.Field("tool_call_id", req.tool_call_id);
  w.BeginArray("questions");
  for (const auto& q : req.questions) {
    w.BeginObject();
    w.Field("id", q.id);
    w.Field("header", q.header);
    w.Field("question", q.question);
    if (!q.options.empty()) {
      w.BeginArray("options");
      for (const auto& opt : q.options) {
        w.BeginObject();
        w.Field("label", opt.label);
        w.Field("description", opt.description);
        w.OptField("value", opt.value);
        w.OptField("preview", opt.preview);
        w.EndObject();
      }
      w.EndArray();
    }
    w.Field("multi_select", q.multi_select);
    w.OptField("min_selections", q.min_selections);
    w.Field("allow_custom_answer", q.allow_custom_answer);
    WriteStructuredQuestionInitialAnswer(w, q.initial_answer);
    w.Field("required", q.required);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
}

void WritePendingInteraction(pike::json::Writer& w,
                             const pike::session::PendingInteraction& p) {
  w.BeginObject();
  w.Field("interaction_id", p.interaction_id);
  w.Field("turn_id", p.turn_id);
  if (!p.tool_call_id.empty()) w.Field("tool_call_id", p.tool_call_id);
  w.Field("kind", p.kind());
  w.Key("payload");
  std::visit(pike::Overloaded{
                 [&](const pike::session::ToolApprovalInteraction& ta) {
                   WriteToolApprovalRequest(w, ta.request);
                 },
                 [&](const pike::session::McpElicitationInteraction& me) {
                   WriteMcpElicitationRequest(w, me.request);
                 },
                 [&](const pike::session::StructuredQuestionInteraction& sq) {
                   WriteStructuredQuestionRequest(w, sq.request);
                 },
             },
             p.payload);
  w.EndObject();
}

void WriteInteractionResolution(
    pike::json::Writer& w,
    const pike::session::InteractionResolutionPayload& res) {
  w.BeginObject();
  std::visit(
      pike::Overloaded{
          [&](const pike::session::ToolApprovalResolution& ta) {
            w.Field("kind", ta.kKind);
            w.Field("decision", pike::tools::ToolApprovalDecisionKindName(
                                    ta.decision.kind));
            if (!ta.decision.feedback.empty()) {
              w.Field("feedback", ta.decision.feedback);
            }
            if (!ta.decision.session_grants.empty()) {
              w.BeginArray("session_grants");
              for (const auto& g : ta.decision.session_grants) {
                const auto spec = pike::frontend::EncodeSessionGrantSpec(g);
                pike::json::ToJson(w, spec);
              }
              w.EndArray();
            }
          },
          [&](const pike::session::McpElicitationResolution& me) {
            w.Field("kind", me.kKind);
            w.Field("action",
                    pike::tools::McpElicitationActionName(me.response.action));
            w.OptField("content_json", me.response.content_json);
          },
          [&](const pike::session::StructuredQuestionResolution& sq) {
            w.Field("kind", sq.kKind);
            w.Field("outcome", pike::tools::StructuredQuestionOutcomeName(
                                   sq.response.outcome));
            w.BeginArray("answers");
            for (const auto& ans : sq.response.answers) {
              w.BeginObject();
              w.Field("question_id", ans.question_id);
              w.StrArrayField("selected_values", ans.selected_values);
              w.OptField("custom_text", ans.custom_text);
              w.EndObject();
            }
            w.EndArray();
          },
      },
      res);
  w.EndObject();
}

// Secret-free MCP server status snapshot (never exposes headers, env, or
// credentials).
void WriteMcpServerSnapshot(pike::json::Writer& w,
                            const pike::tools::McpServerSnapshot& s) {
  w.BeginObject();
  w.Field("name", s.name);
  w.Field("scope", McpScopeName(s.scope));
  if (!s.source_path.empty()) w.Field("source_path", s.source_path);
  if (!s.override_path.empty()) w.Field("override_path", s.override_path);
  w.Field("transport", McpTransportName(s.transport));
  w.Field("enabled", s.enabled);
  w.Field("exposure", pike::tools::ToolExposureToString(s.exposure));
  w.Field("status", pike::tools::McpServerStateToString(s.state));
  w.Field("tool_count", s.tool_count);
  w.StrArrayField("tool_names", s.tool_names);
  w.Field("has_resources", s.has_resources);
  if (!s.summary.empty()) w.Field("summary", s.summary);
  if (!s.error_message.empty()) w.Field("error_message", s.error_message);
  if (!s.authorization_url.empty()) {
    w.Field("authorization_url", s.authorization_url);
  }
  w.EndObject();
}

void WriteReadResources(pike::json::Writer& w,
                        const pike::session::ReadResources& r) {
  w.BeginObject();
  w.Field("config_dir", r.config_dir);
  w.Field("project_trusted", r.project_trusted);
  w.Field("project_trust_state", r.project_trust_state);
  w.Field("has_trust_requiring_resources", r.has_trust_requiring_resources);
  w.StrArrayField("detected_local_resources", r.detected_local_resources);
  w.Field("enable_skill_commands", r.enable_skill_commands);
  w.Field("reload_generation", r.reload_generation);
  w.BeginArray("skills");
  for (const auto& s : r.skills) {
    w.BeginObject();
    w.Field("name", s.name);
    w.Field("description", s.description);
    w.Field("file_path", s.file_path);
    w.Field("scope", ResourceScopeName(s.scope));
    w.EndObject();
  }
  w.EndArray();
  w.BeginArray("prompt_templates");
  for (const auto& pt : r.prompt_templates) {
    w.BeginObject();
    w.Field("name", pt.name);
    w.Field("description", pt.description);
    w.Field("file_path", pt.file_path);
    w.Field("scope", ResourceScopeName(pt.scope));
    w.EndObject();
  }
  w.EndArray();
  w.BeginArray("diagnostics");
  for (const auto& d : r.diagnostics) {
    w.BeginObject();
    w.Field("severity", DiagnosticSeverityName(d.severity));
    w.Field("scope", d.scope);
    if (!d.path.empty()) w.Field("path", d.path);
    w.Field("message", d.message);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
}

void WriteReadRecord(pike::json::Writer& w,
                     const pike::session::ReadRecord& r) {
  if (!r.record) {
    w.BeginObject();
    w.Field("id", r.id);
    w.Field("parent_id", r.parent_id);
    w.EndObject();
    return;
  }
  pike::session::WriteSessionEntryJson(
      w, r.id, r.parent_id, r.timestamp, *r.record,
      r.turn_id ? std::string_view{*r.turn_id} : std::string_view{});
}

void WriteReadLabel(pike::json::Writer& w, const pike::session::ReadLabel& l) {
  w.BeginObject();
  w.Field("target_id", l.target_id);
  w.Field("label", l.label);
  if (!l.timestamp.empty()) w.Field("timestamp", l.timestamp);
  w.EndObject();
}

void WriteTodoListItems(pike::json::Writer& w,
                        const std::vector<pike::session::TodoListItem>& items) {
  w.BeginArray("items");
  for (const auto& item : items) {
    w.BeginObject();
    w.OptField("id", item.id);
    w.Field("text", item.text);
    w.Field("status", item.status);
    w.EndObject();
  }
  w.EndArray();
}

void WriteTodoListState(pike::json::Writer& w,
                        const pike::session::TodoListState& todo) {
  w.BeginObject();
  w.OptField("explanation", todo.explanation);
  WriteTodoListItems(w, todo.items);
  w.EndObject();
}

void WriteProposedPlanState(pike::json::Writer& w,
                            const pike::session::ProposedPlanState& plan) {
  w.BeginObject();
  w.Field("plan_id", plan.plan_id);
  w.OptField("title", plan.title);
  w.Field("plan_markdown", plan.plan_markdown);
  w.Field("streaming", plan.streaming);
  w.EndObject();
}

std::vector<std::string> CollectRetainedTurnIds(
    const pike::session::ReadModelBase& snap) {
  std::vector<std::string> out;
  std::unordered_set<std::string_view> seen;
  for (const pike::session::ReadRecord* rec :
       pike::session::ActiveLineageRecords(snap)) {
    if (rec != nullptr && rec->turn_id.has_value() && !rec->turn_id->empty()) {
      if (seen.insert(*rec->turn_id).second) {
        out.push_back(*rec->turn_id);
      }
    }
  }
  return out;
}

void WriteReadModelSnapshot(pike::json::Writer& w,
                            const pike::session::ReadModelBase& snap,
                            pike::frontend::HistoryProjection projection) {
  w.BeginObject();
  w.Field("revision", snap.revision);
  w.Field("session_id", snap.session_id);
  w.Field("session_timestamp", snap.session_timestamp);
  w.Field("session_locator", snap.session_locator);
  w.Field("session_dir", snap.session_dir);
  w.Field("cwd", snap.cwd);
  if (!snap.parent_session.empty()) {
    w.Field("parent_session", snap.parent_session);
  }
  w.Field("session_name", snap.session_name);
  w.Field("provider", snap.provider);
  w.Field("model", snap.model);
  w.Field("thinking_level", snap.thinking_level);
  w.Field("cache_retention", snap.cache_retention);
  w.Field("prompt_cache_scope", snap.prompt_cache_scope);
  w.Field("steering_mode", snap.steering_mode);
  w.Field("follow_up_mode", snap.follow_up_mode);
  w.Field("auto_compaction_enabled", snap.auto_compaction_enabled);
  w.Field("auto_retry_enabled", snap.auto_retry_enabled);
  w.Field("plan_mode", snap.plan_mode);
  w.Field("persisted", snap.persisted);
  w.Field("status", SessionStatusName(snap.status));
  w.Field("active_cursor", snap.active_cursor);
  w.Field("record_count", snap.records.size());
  w.StrArrayField("retained_turn_ids", CollectRetainedTurnIds(snap));
  w.Field("unsupported_record_count", snap.unsupported_record_count);
  w.Field("has_deferred_prefix", snap.has_deferred_prefix);
  w.Field("has_committed_genesis", snap.has_committed_genesis);

  if (projection == pike::frontend::HistoryProjection::kMetadataOnly) {
    w.BeginArray("lineage");
    w.EndArray();
    w.BeginArray("records");
    w.EndArray();
    w.BeginArray("labels");
    w.EndArray();
  } else if (projection == pike::frontend::HistoryProjection::kActiveWindow) {
    const auto window = pike::session::ActiveContextRecords(snap);
    w.BeginArray("lineage");
    for (const pike::session::ReadRecord* r : window) {
      w.Elem(r->id);
    }
    w.EndArray();
    w.BeginArray("records");
    for (const pike::session::ReadRecord* r : window) {
      WriteReadRecord(w, *r);
    }
    w.EndArray();
    w.BeginArray("labels");
    for (const auto& l : snap.labels) WriteReadLabel(w, l);
    w.EndArray();
  } else {
    w.StrArrayField("lineage", snap.lineage);
    w.BeginArray("records");
    for (const auto& r : snap.records) WriteReadRecord(w, r);
    w.EndArray();
    w.BeginArray("labels");
    for (const auto& l : snap.labels) WriteReadLabel(w, l);
    w.EndArray();
  }

  w.Field("prompt", snap.prompt);
  w.Field("active_turn_id", snap.active_turn_id);
  w.Field("last_turn_id", snap.last_turn_id);
  w.Field("last_prompt_dropped", snap.last_prompt_dropped);
  w.Field("streaming_text", snap.streaming_text);
  w.Field("streaming_reasoning", snap.streaming_reasoning);
  w.BeginArray("streaming_tool_calls");
  for (const auto& tc : snap.streaming_tool_calls) {
    WriteStreamingToolCall(w, tc);
  }
  w.EndArray();
  w.BeginArray("active_tools");
  for (const auto& t : snap.active_tools) WriteActiveTool(w, t);
  w.EndArray();
  w.BeginArray("active_background_jobs");
  for (const auto& j : snap.active_background_jobs) {
    WriteBackgroundJobSnapshot(w, j);
  }
  w.EndArray();
  w.Key("execution_policy");
  pike::json::ToJson(
      w, pike::frontend::EncodeExecutionPolicySpec(snap.execution_policy));
  w.BeginArray("pending_interactions");
  for (const auto& p : snap.pending_interactions) {
    WritePendingInteraction(w, p);
  }
  w.EndArray();
  w.BeginObject("recovery");
  w.Field("phase", RecoveryPhaseName(snap.recovery.phase));
  w.Field("retry_attempt", snap.recovery.retry_attempt);
  w.Field("retry_budget", snap.recovery.retry_budget);
  w.Field("retry_delay_ms", snap.recovery.retry_delay_ms);
  w.Field("retry_remaining_ms", snap.recovery.retry_remaining_ms);
  w.Field("compaction_count", snap.recovery.compaction_count);
  if (!snap.recovery.error_code.empty()) {
    w.Field("error_code", snap.recovery.error_code);
  }
  w.EndObject();
  w.BeginArray("queued_prompts");
  for (const auto& q : snap.queued_prompts) WriteQueuedPrompt(w, q);
  w.EndArray();
  w.Field("prompt_runs", snap.prompt_runs);
  w.Field("interrupt_requested", snap.interrupt_requested);
  w.Field("last_outcome", RunOutcomeName(snap.last_outcome));
  if (!snap.last_error_code.empty()) {
    w.Field("last_error_code", snap.last_error_code);
  }
  if (!snap.last_error_message.empty()) {
    w.Field("last_error_message", snap.last_error_message);
  }
  if (!snap.last_export_path.empty()) {
    w.Field("last_export_path", snap.last_export_path);
  }
  if (!snap.forked_editor_text.empty()) {
    w.Field("forked_editor_text", snap.forked_editor_text);
  }
  w.Key("resources");
  WriteReadResources(w, snap.resources);
  w.BeginArray("mcp_servers");
  for (const auto& s : snap.mcp_servers) WriteMcpServerSnapshot(w, s);
  w.EndArray();
  if (!snap.last_mcp_status.empty()) {
    w.Field("last_mcp_status", snap.last_mcp_status);
  }
  if (snap.context_occupancy.has_value()) {
    w.Key("context_occupancy");
    WriteContextOccupancy(w, *snap.context_occupancy);
  }
  if (snap.turn_telemetry.has_value()) {
    w.Key("turn_telemetry");
    WriteTurnTelemetry(w, *snap.turn_telemetry);
  }
  if (snap.todo_list.has_value()) {
    w.Key("todo_list");
    WriteTodoListState(w, *snap.todo_list);
  } else {
    w.Field("todo_list", nullptr);
  }
  if (snap.proposed_plan.has_value()) {
    w.Key("proposed_plan");
    WriteProposedPlanState(w, *snap.proposed_plan);
  } else {
    w.Field("proposed_plan", nullptr);
  }
  w.Field("turn_settled", snap.turn_settled());
  w.Field("quiescent", snap.quiescent());
  w.EndObject();
}

void WriteModelInfo(pike::json::Writer& w, const pike::ai::ModelInfo& m) {
  w.BeginObject();
  w.Field("key", m.provider.empty() ? m.id : (m.provider + "/" + m.id));
  w.Field("id", m.id);
  w.Field("provider", m.provider);
  w.Field("name", m.name.empty() ? m.id : m.name);
  w.Field("context_window", m.context_window);
  w.Field("max_output_tokens", m.max_output_tokens);
  w.Field("supports_reasoning", m.SupportsReasoning());
  w.BeginArray("reasoning_levels");
  for (const auto lvl : m.reasoning_levels) {
    w.Elem(pike::ai::ThinkingLevelName(lvl));
  }
  w.EndArray();
  w.EndObject();
}

pike::Result<pike::tools::ToolApprovalDecision> ParseToolApprovalDecision(
    std::string_view decision_str, const std::string& feedback,
    const std::vector<pike::frontend::SessionGrantSpec>& grant_specs) {
  using K = pike::tools::ToolApprovalDecisionKind;
  pike::tools::ToolApprovalDecision dec{};
  if (decision_str == "accept") {
    dec.kind = K::kAccept;
  } else if (decision_str == "accept_for_session") {
    dec.kind = K::kAcceptForSession;
  } else if (decision_str == "decline") {
    dec.kind = K::kDecline;
  } else if (decision_str == "cancel") {
    dec.kind = K::kCancel;
  } else {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "invalid tool_approval decision '" +
                          std::string{decision_str} +
                          "' (expected accept, accept_for_session, decline, "
                          "or cancel)");
  }
  dec.feedback = feedback;
  for (const auto& gs : grant_specs) {
    PIKE_ASSIGN_OR_RETURN(auto grant,
                          pike::frontend::DecodeSessionGrantSpec(gs));
    dec.session_grants.push_back(std::move(grant));
  }
  return dec;
}

pike::Result<pike::tools::McpElicitationResponse> ParseMcpElicitationResponse(
    std::string_view action_str, const std::optional<std::string>& content_json,
    const std::optional<pike::json::RawJson>& content) {
  using A = pike::tools::McpElicitationAction;
  pike::tools::McpElicitationResponse resp{};
  if (action_str == "accept") {
    resp.action = A::kAccept;
  } else if (action_str == "decline") {
    resp.action = A::kDecline;
  } else if (action_str == "cancel") {
    resp.action = A::kCancel;
  } else {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "invalid mcp_elicitation action '" +
                          std::string{action_str} +
                          "' (expected accept, decline, or cancel)");
  }
  if (content_json.has_value()) {
    resp.content_json = *content_json;
  } else if (content.has_value() && !content->str.empty()) {
    resp.content_json = content->str;
  }
  return resp;
}

pike::Result<pike::tools::StructuredQuestionResponse>
ParseStructuredQuestionResponse(
    std::string_view outcome_str,
    const std::vector<host_wire::StructuredQuestionAnswerWire>& answers) {
  const auto parsed_outcome =
      pike::tools::ParseStructuredQuestionOutcome(outcome_str);
  if (!parsed_outcome.has_value()) {
    return pike::Fail(pike::ErrorCode::kValidationError,
                      "invalid structured_question outcome '" +
                          std::string{outcome_str} +
                          "' (expected answered or cancelled)");
  }
  pike::tools::StructuredQuestionResponse resp{};
  resp.outcome = *parsed_outcome;
  resp.answers.reserve(answers.size());
  for (const auto& a : answers) {
    resp.answers.push_back(pike::tools::StructuredQuestionAnswer{
        .question_id = a.question_id,
        .selected_values = a.selected_values,
        .custom_text = a.custom_text,
    });
  }
  return resp;
}

pike::Result<pike::session::ProjectTrustAction> ParseProjectTrustAction(
    std::string_view raw) {
  using A = pike::session::ProjectTrustAction;
  if (raw == "trust") return A::kTrust;
  if (raw == "trust_parent") return A::kTrustParent;
  if (raw == "trust_session_only") return A::kTrustSessionOnly;
  if (raw == "untrust") return A::kUntrust;
  if (raw == "untrust_session_only") return A::kUntrustSessionOnly;
  if (raw == "clear") return A::kClear;
  return pike::Fail(pike::ErrorCode::kInvalidArgument,
                    "invalid project trust action '" + std::string{raw} + "'");
}

pike::Result<pike::session::McpAction> ParseMcpAction(std::string_view raw) {
  using A = pike::session::McpAction;
  if (raw.empty() || raw == "status") return A::kStatus;
  if (raw == "reconnect") return A::kReconnect;
  if (raw == "enable") return A::kEnable;
  if (raw == "disable") return A::kDisable;
  if (raw == "set_exposure") return A::kSetExposure;
  if (raw == "logout") return A::kLogout;
  if (raw == "sync") return A::kSync;
  return pike::Fail(pike::ErrorCode::kInvalidArgument,
                    "invalid mcp action '" + std::string{raw} + "'");
}

pike::Result<pike::config::QueueDeliveryMode> ParseQueueDeliveryMode(
    std::string_view raw) {
  using M = pike::config::QueueDeliveryMode;
  if (raw == "one_at_a_time") return M::kOneAtATime;
  if (raw == "all") return M::kAll;
  return pike::Fail(pike::ErrorCode::kInvalidArgument,
                    "invalid queue mode '" + std::string{raw} +
                        "' (expected one_at_a_time or all)");
}

std::string EncodeHostOkResponse(
    const std::optional<std::string>& id, std::string_view command,
    const std::function<void(pike::json::Writer&)>& write_data = {}) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", "response");
  if (id.has_value()) w.Field("id", *id);
  w.Field("command", command);
  w.Field("success", true);
  if (write_data) {
    w.BeginObject("data");
    write_data(w);
    w.EndObject();
  }
  w.EndObject();
  return w.Finish();
}

std::string EncodeHostErrorResponse(
    const std::optional<std::string>& id, std::string_view command,
    std::string_view error_code, std::string_view error,
    const std::function<void(pike::json::Writer&)>& write_data = {}) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", "response");
  if (id.has_value()) w.Field("id", *id);
  w.Field("command", command);
  w.Field("success", false);
  w.Field("error_code", error_code);
  w.Field("error", error);
  if (write_data) {
    w.BeginObject("data");
    write_data(w);
    w.EndObject();
  }
  w.EndObject();
  return w.Finish();
}

}  // namespace host_detail

std::string_view ErrorCodeSnakeName(pike::ErrorCode code) noexcept {
  switch (code) {
    case pike::ErrorCode::kUnknown:
      return "unknown";
    case pike::ErrorCode::kInvalidArgument:
      return "invalid_argument";
    case pike::ErrorCode::kNotFound:
      return "not_found";
    case pike::ErrorCode::kAlreadyExists:
      return "already_exists";
    case pike::ErrorCode::kPermissionDenied:
      return "permission_denied";
    case pike::ErrorCode::kIoError:
      return "io_error";
    case pike::ErrorCode::kTimeout:
      return "timeout";
    case pike::ErrorCode::kCancelled:
      return "cancelled";
    case pike::ErrorCode::kParseError:
      return "parse_error";
    case pike::ErrorCode::kInternal:
      return "internal";
    case pike::ErrorCode::kNetworkError:
      return "network_error";
    case pike::ErrorCode::kRateLimited:
      return "rate_limited";
    case pike::ErrorCode::kContextLengthExceeded:
      return "context_length_exceeded";
    case pike::ErrorCode::kAuthError:
      return "auth_error";
    case pike::ErrorCode::kUpstreamServerError:
      return "upstream_server_error";
    case pike::ErrorCode::kUpstreamBadRequest:
      return "upstream_bad_request";
    case pike::ErrorCode::kProtocolError:
      return "protocol_error";
    case pike::ErrorCode::kSubprocessFailed:
      return "subprocess_failed";
    case pike::ErrorCode::kToolExecutionFailed:
      return "tool_execution_failed";
    case pike::ErrorCode::kToolValidationFailed:
      return "tool_validation_failed";
    case pike::ErrorCode::kDatabaseError:
      return "database_error";
    case pike::ErrorCode::kRecursionLimitExceeded:
      return "recursion_limit_exceeded";
    case pike::ErrorCode::kBusy:
      return "busy";
    case pike::ErrorCode::kValidationError:
      return "validation_error";
  }
  return "unknown";
}

void WriteHostTokenUsageJson(pike::json::Writer& writer,
                             const pike::ai::TokenUsage& usage) {
  writer.BeginObject();
  writer.Field("input", usage.input);
  writer.Field("output", usage.output);
  writer.Field("cache_read", usage.cache_read);
  writer.Field("cache_write", usage.cache_write);
  writer.OptField("cache_write_1h", usage.cache_write_1h);
  writer.OptField("reasoning", usage.reasoning);
  writer.Field("total_tokens", usage.total_tokens);
  if (usage.cost.has_value()) {
    writer.BeginObject("cost");
    writer.Field("input", usage.cost->input);
    writer.Field("output", usage.cost->output);
    writer.Field("cache_read", usage.cost->cache_read);
    writer.Field("cache_write", usage.cost->cache_write);
    writer.Field("total", usage.cost->total);
    writer.Field("source", pike::ai::CostSourceName(usage.cost->Source()));
    writer.OptField("list_total", usage.cost->list_total);
    writer.EndObject();
  }
  writer.EndObject();
}

std::string EncodeHostSnapshotEvent(
    const pike::session::ReadModelBase& snapshot,
    pike::frontend::HistoryProjection projection) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", "event");
  w.Field("event", "snapshot");
  w.Field("revision", snapshot.revision);
  w.Field("history_projection",
          pike::frontend::HistoryProjectionName(projection));
  w.Key("snapshot");
  host_detail::WriteReadModelSnapshot(w, snapshot, projection);
  w.EndObject();
  return w.Finish();
}

namespace host_patch_detail {

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::PromptAdmitted& p) {
  w.Field("prompt", p.prompt);
  w.Field("synthetic", p.synthetic);
  w.Field("turn_id", p.turn_id);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::QueuedPromptsChanged& p) {
  w.BeginArray("prompts");
  for (const auto& q : p.prompts) {
    host_detail::WriteQueuedPrompt(w, q);
  }
  w.EndArray();
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::AssistantTextDelta& p) {
  w.Field("text", p.text);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::AssistantReasoningDelta& p) {
  w.Field("text", p.text);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::AssistantToolCallDelta& p) {
  w.Field("index", p.index);
  if (!p.id.empty()) w.Field("id", p.id);
  if (!p.name.empty()) w.Field("name", p.name);
  w.Field("arguments_delta", p.arguments_delta);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::RecordAppended& p) {
  w.Field("record_id", p.record_id);
  w.Field("parent_id", p.parent_id);
  w.Field("timestamp", p.timestamp);
  w.OptField("turn_id", p.turn_id);
  w.Key("record");
  pike::session::WriteSessionEntryJson(
      w, p.record_id, p.parent_id, p.timestamp, p.record,
      p.turn_id ? std::string_view{*p.turn_id} : std::string_view{});
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::ToolStarted& p) {
  w.Key("tool");
  host_detail::WriteActiveTool(w, p.tool);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::ToolOutputDelta& p) {
  w.Field("tool_call_id", p.tool_call_id);
  w.Field("stream", host_detail::ReadToolStreamName(p.stream));
  w.Field("text", p.text);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::ToolProgressUpdated& p) {
  w.Field("tool_call_id", p.tool_call_id);
  w.Field("progress_json", p.progress_json);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::ToolPhaseChanged& p) {
  w.Field("tool_call_id", p.tool_call_id);
  w.Field("running", p.running);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::ToolCompleted& p) {
  w.Field("tool_call_id", p.tool_call_id);
  w.Field("record_id", p.record_id);
  w.Field("parent_id", p.parent_id);
  w.Field("timestamp", p.timestamp);
  w.OptField("turn_id", p.turn_id);
  w.Key("record");
  pike::session::WriteSessionEntryJson(
      w, p.record_id, p.parent_id, p.timestamp, p.record,
      p.turn_id ? std::string_view{*p.turn_id} : std::string_view{});
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::BackgroundJobStarted& p) {
  w.Key("job");
  host_detail::WriteBackgroundJobSnapshot(w, p.job);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::BackgroundJobFinished& p) {
  w.Key("job");
  host_detail::WriteBackgroundJobSummary(w, p.job);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::UserBashOutputDelta& p) {
  w.OptField("request_id", p.request_id);
  w.Field("stream", host_detail::ReadToolStreamName(p.stream));
  w.Field("text", p.text);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::UserBashFinished& p) {
  w.OptField("request_id", p.request_id);
  w.Field("command", p.record.command);
  w.Field("output", p.record.output);
  w.Field("exit_code", p.record.exit_code);
  w.Field("success", p.record.success);
  w.Field("cancelled", p.record.cancelled);
  w.Field("truncated", p.record.truncated);
  w.Field("exclude_from_context", p.record.exclude_from_context);
  if (!p.persist_error.empty()) {
    w.Field("persist_error", p.persist_error);
  }
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::BranchSwitched& p) {
  w.Field("active_cursor", p.active_cursor);
  w.StrArrayField("lineage", p.lineage);
  w.OptField("session_name", p.session_name);
  w.OptField("provider", p.provider);
  w.OptField("model", p.model);
  w.OptField("thinking_level", p.thinking_level);
  w.OptField("plan_mode", p.plan_mode);
  if (p.has_planning_state) {
    if (p.todo_list.has_value()) {
      w.Key("todo_list");
      host_detail::WriteTodoListState(w, *p.todo_list);
    } else {
      w.Field("todo_list", nullptr);
    }
    if (p.proposed_plan.has_value()) {
      w.Key("proposed_plan");
      host_detail::WriteProposedPlanState(w, *p.proposed_plan);
    } else {
      w.Field("proposed_plan", nullptr);
    }
  }
  w.OptField("compaction_count", p.compaction_count);
}

void WritePatchFields(pike::json::Writer&,
                      const pike::session::InterruptRequested&) {}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::RecoveryRetryScheduled& p) {
  w.Field("attempt", p.attempt);
  w.Field("budget", p.budget);
  w.Field("delay_ms", p.delay_ms);
  w.Field("remaining_ms", p.remaining_ms);
  w.Field("error_code", p.error_code);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::RecoveryRetryCountdown& p) {
  w.Field("attempt", p.attempt);
  w.Field("remaining_ms", p.remaining_ms);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::RecoveryRetryStarted& p) {
  w.Field("attempt", p.attempt);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::CompactionStarted& p) {
  w.Field("reason", p.reason);
  w.Field("trigger",
          p.trigger.empty()
              ? std::string{pike::session::CompactionTriggerForReason(p.reason)}
              : p.trigger);
  if (!p.error_code.empty()) w.Field("error_code", p.error_code);
  w.Field("compaction_attempt", p.compaction_attempt);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::CompactionCompleted& p) {
  w.Field("status", p.status);
  w.Field("trigger", p.trigger);
  w.Field("before_tokens", p.before_tokens);
  w.Field("after_tokens", p.after_tokens);
  w.Field("summary", p.summary);
  w.Field("compacted_record_count", p.compacted_record_count);
  w.Field("kept_record_count", p.kept_record_count);
  if (!p.first_kept_record_id.empty()) {
    w.Field("first_kept_record_id", p.first_kept_record_id);
  }
  if (!p.error.empty()) {
    w.Field("error", p.error);
  }
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::CompactionFinished& p) {
  w.Field("reason", p.reason);
  w.Field("success", p.success);
  w.Field("aborted", p.aborted);
  w.Field("will_retry", p.will_retry);
  if (!p.error_message.empty()) {
    w.Field("error_message", p.error_message);
  }
  w.Field("summary", p.summary);
  w.Field("first_kept_record_id", p.first_kept_record_id);
  w.Field("tokens_before", p.tokens_before);
  w.OptField("estimated_tokens_after", p.estimated_tokens_after);
  if (p.usage.has_value()) {
    w.Key("usage");
    WriteHostTokenUsageJson(w, *p.usage);
  }
  if (!p.details_json.empty()) {
    w.Field("details_json", p.details_json);
  }
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::SessionSettingsChanged& p) {
  w.OptField("provider", p.provider);
  w.OptField("model", p.model);
  w.OptField("thinking_level", p.thinking_level);
  w.OptField("cache_retention", p.cache_retention);
  w.OptField("prompt_cache_scope", p.prompt_cache_scope);
  w.OptField("steering_mode", p.steering_mode);
  w.OptField("follow_up_mode", p.follow_up_mode);
  w.OptField("auto_compaction_enabled", p.auto_compaction_enabled);
  w.OptField("auto_retry_enabled", p.auto_retry_enabled);
  w.OptField("session_locator", p.session_locator);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::RunFinished& p) {
  w.Field("outcome", host_detail::RunOutcomeName(p.outcome));
  if (!p.error_code.empty()) w.Field("error_code", p.error_code);
  if (!p.error_message.empty()) {
    w.Field("error_message", p.error_message);
  }
  w.Field("finish_reason", host_detail::FinishReasonName(p.finish_reason));
  w.Field("turn_id", p.turn_id);
  w.Field("prompt_dropped", p.prompt_dropped);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::SessionReplaced& p) {
  w.Field("reason", p.reason);
  w.Field("session_id", p.session_id);
  w.Field("session_timestamp", p.session_timestamp);
  w.Field("session_locator", p.session_locator);
  w.Field("session_dir", p.session_dir);
  w.Field("cwd", p.cwd);
  if (!p.parent_session.empty()) {
    w.Field("parent_session", p.parent_session);
  }
  w.Field("session_name", p.session_name);
  w.Field("provider", p.provider);
  w.Field("model", p.model);
  w.Field("thinking_level", p.thinking_level);
  w.Field("plan_mode", p.plan_mode);
  w.Field("persisted", p.persisted);
  w.Field("active_cursor", p.active_cursor);
  w.StrArrayField("lineage", p.lineage);
  w.BeginArray("records");
  for (const auto& r : p.records) host_detail::WriteReadRecord(w, r);
  w.EndArray();
  w.Field("unsupported_record_count", p.unsupported_record_count);
  w.Field("has_deferred_prefix", p.has_deferred_prefix);
  w.BeginArray("labels");
  for (const auto& l : p.labels) host_detail::WriteReadLabel(w, l);
  w.EndArray();
  if (!p.forked_editor_text.empty()) {
    w.Field("forked_editor_text", p.forked_editor_text);
  }
  if (p.context_occupancy.has_value()) {
    w.Key("context_occupancy");
    host_detail::WriteContextOccupancy(w, *p.context_occupancy);
  }
  if (p.turn_telemetry.has_value()) {
    w.Key("turn_telemetry");
    host_detail::WriteTurnTelemetry(w, *p.turn_telemetry);
  }
  if (p.todo_list.has_value()) {
    w.Key("todo_list");
    host_detail::WriteTodoListState(w, *p.todo_list);
  }
  if (p.proposed_plan.has_value()) {
    w.Key("proposed_plan");
    host_detail::WriteProposedPlanState(w, *p.proposed_plan);
  }
  w.Field("compaction_count", p.compaction_count);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::SessionHistoryHydrated& p) {
  w.Field("session_name", p.session_name);
  w.Field("active_cursor", p.active_cursor);
  w.StrArrayField("lineage", p.lineage);
  w.BeginArray("records");
  for (const auto& r : p.records) host_detail::WriteReadRecord(w, r);
  w.EndArray();
  w.Field("unsupported_record_count", p.unsupported_record_count);
  w.BeginArray("labels");
  for (const auto& l : p.labels) host_detail::WriteReadLabel(w, l);
  w.EndArray();
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::SessionExported& p) {
  w.Field("format", p.format);
  w.Field("output_path", p.output_path);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::ResourcesReloaded& p) {
  w.Key("resources");
  host_detail::WriteReadResources(w, p.resources);
  w.OptField("thinking_level", p.thinking_level);
  w.OptField("cache_retention", p.cache_retention);
  w.OptField("prompt_cache_scope", p.prompt_cache_scope);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::McpStateUpdated& p) {
  w.BeginArray("servers");
  for (const auto& s : p.servers) {
    host_detail::WriteMcpServerSnapshot(w, s);
  }
  w.EndArray();
  if (!p.status_message.empty()) {
    w.Field("status_message", p.status_message);
  }
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::TurnTelemetryUpdated& p) {
  if (p.context_occupancy.has_value()) {
    w.Key("context_occupancy");
    host_detail::WriteContextOccupancy(w, *p.context_occupancy);
  }
  if (p.turn_telemetry.has_value()) {
    w.Key("turn_telemetry");
    host_detail::WriteTurnTelemetry(w, *p.turn_telemetry);
  }
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::ExecutionPolicyChanged& p) {
  w.Key("policy");
  pike::json::ToJson(w, pike::frontend::EncodeExecutionPolicySpec(p.policy));
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::PlanModeChanged& p) {
  w.Field("plan_mode", p.plan_mode);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::InteractionOpened& p) {
  w.Key("interaction");
  host_detail::WritePendingInteraction(w, p.interaction);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::InteractionResolved& p) {
  w.Field("interaction_id", p.interaction_id);
  w.Field("reason", pike::session::InteractionCloseReasonName(p.reason));
  if (p.resolution.has_value()) {
    w.Key("resolution");
    host_detail::WriteInteractionResolution(w, *p.resolution);
  }
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::TodoListUpdated& p) {
  w.OptField("explanation", p.explanation);
  host_detail::WriteTodoListItems(w, p.items);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::ProposedPlanDelta& p) {
  w.Field("plan_id", p.plan_id);
  w.OptField("title", p.title);
  w.Field("markdown_delta", p.markdown_delta);
  w.Field("plan_markdown", p.plan_markdown);
  w.Field("streaming", p.streaming);
}

void WritePatchFields(pike::json::Writer& w,
                      const pike::session::ProposedPlanCommitted& p) {
  w.Field("plan_id", p.plan_id);
  w.OptField("title", p.title);
  w.Field("plan_markdown", p.plan_markdown);
  w.Field("streaming", p.streaming);
}

void WritePatchFields(pike::json::Writer&,
                      const pike::session::SessionClosed&) {}

}  // namespace host_patch_detail

std::string EncodeHostPatchEvent(const pike::session::ReadModelPatch& patch) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", "event");
  w.Field("event", "patch");
  w.Field("revision", patch.revision);
  w.BeginObject("patch");
  std::visit(
      [&](const auto& p) {
        using T = std::decay_t<decltype(p)>;
        w.Field("kind", T::kKind);
        host_patch_detail::WritePatchFields(w, p);
      },
      patch.payload);
  w.EndObject();
  w.EndObject();
  return w.Finish();
}

// ---- HostSessionEndpoint ----

struct HostSessionEndpoint::Impl {
  struct PendingAsyncRequest {
    std::optional<std::string> id{};
    std::string command{};
    std::string correlation_id{};
  };

  struct PendingHostRequest {
    enum class Kind : std::uint8_t {
      kToolApproval = 0,
      kMcpElicitation,
      kStructuredQuestion,
      kMcpAuthRefresh,
    };

    std::string request_id{};
    Kind kind{Kind::kToolApproval};
    std::string interaction_id{};
    std::move_only_function<void(
        pike::Result<pike::tools::McpAuthRefreshResponse>)>
        auth_callback{};
    bool settled{false};
  };

  Impl(pike::frontend::SessionChannel& ch, OutputLineFn write_fn)
      : channel(ch), write_line(std::move(write_fn)), lifetime(this) {}

  ~Impl() {
    subscription.Reset();
    CancelAllPendingAuthRefreshes(/*emit_events=*/false, "session_closed");
  }
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  void EmitLineDirect(std::string_view line) {
    if (!write_line || line.empty()) return;
    auto fn = write_line;
    fn(line);
  }

  void EmitLine(std::string_view line) {
    if (!write_line || line.empty()) return;
    if (defer_async_emits) {
      deferred_emits.emplace_back(line);
      return;
    }
    EmitLineDirect(line);
  }

  void FlushDeferredEmits() {
    const auto weak = lifetime.Weak();
    const bool prev_emitting = emitting;
    emitting = true;
    while (!deferred_emits.empty()) {
      auto batch = std::move(deferred_emits);
      deferred_emits.clear();
      for (const std::string& out_line : batch) {
        EmitLineDirect(out_line);
        if (!weak.Alive()) return;
      }
    }
    emitting = prev_emitting;
  }

  void SendOk(const std::optional<std::string>& id, std::string_view cmd,
              const std::function<void(pike::json::Writer&)>& write_data = {}) {
    EmitLineDirect(host_detail::EncodeHostOkResponse(id, cmd, write_data));
  }

  void SendError(
      const std::optional<std::string>& id, std::string_view cmd,
      pike::ErrorCode code, std::string_view msg,
      const std::function<void(pike::json::Writer&)>& write_data = {}) {
    EmitLineDirect(host_detail::EncodeHostErrorResponse(
        id, cmd, ErrorCodeSnakeName(code), msg, write_data));
  }

  void SendError(const std::optional<std::string>& id, std::string_view cmd,
                 const pike::Error& err) {
    SendError(id, cmd, err.code, err.message);
  }

  [[nodiscard]] bool IsIdle() const noexcept {
    if (emitting || defer_async_emits || !deferred_emits.empty()) return false;
    if (channel.Snapshot().status == pike::session::SessionStatus::kRunning) {
      return false;
    }
    return pending_user_bash.empty() && pending_compacts.empty();
  }

  void NotifyIfIdle() {
    if (!IsIdle() || !on_idle) return;
    auto cb = on_idle;
    cb();
  }

  std::string NextHostRequestId() {
    return "hr_" + std::to_string(++next_host_request_seq);
  }

  static constexpr std::string_view HostRequestKindName(
      PendingHostRequest::Kind kind) noexcept {
    switch (kind) {
      case PendingHostRequest::Kind::kToolApproval:
        return "tool_approval";
      case PendingHostRequest::Kind::kMcpElicitation:
        return "mcp_elicitation";
      case PendingHostRequest::Kind::kStructuredQuestion:
        return "structured_question";
      case PendingHostRequest::Kind::kMcpAuthRefresh:
        return "mcp_auth_refresh";
    }
    return "tool_approval";
  }

  std::string MakeInteractionCancelledEvent(std::string_view request_id,
                                            std::string_view interaction_id,
                                            std::string_view kind,
                                            std::string_view reason) {
    pike::json::Writer w;
    w.BeginObject();
    w.Field("type", "event");
    w.Field("event", "interaction_cancelled");
    w.Field("request_id", request_id);
    if (!interaction_id.empty()) w.Field("interaction_id", interaction_id);
    w.Field("kind", kind);
    w.Field("reason", reason);
    w.EndObject();
    return w.Finish();
  }

  std::string EmitHostRequestForInteraction(
      const pike::session::PendingInteraction& interaction) {
    if (interaction_to_host_req.contains(interaction.interaction_id)) {
      return {};
    }
    const std::string req_id = NextHostRequestId();
    auto entry = std::make_shared<PendingHostRequest>();
    entry->request_id = req_id;
    entry->kind =
        std::visit(pike::Overloaded{
                       [](const pike::session::ToolApprovalInteraction&) {
                         return PendingHostRequest::Kind::kToolApproval;
                       },
                       [](const pike::session::McpElicitationInteraction&) {
                         return PendingHostRequest::Kind::kMcpElicitation;
                       },
                       [](const pike::session::StructuredQuestionInteraction&) {
                         return PendingHostRequest::Kind::kStructuredQuestion;
                       },
                   },
                   interaction.payload);
    entry->interaction_id = interaction.interaction_id;
    pending_host_requests.emplace(req_id, entry);
    interaction_to_host_req.emplace(interaction.interaction_id, req_id);

    pike::json::Writer w;
    w.BeginObject();
    w.Field("type", "host_request");
    w.Field("id", req_id);
    w.Field("kind", interaction.kind());
    w.Field("interaction_id", interaction.interaction_id);
    w.Field("turn_id", interaction.turn_id);
    if (!interaction.tool_call_id.empty()) {
      w.Field("tool_call_id", interaction.tool_call_id);
    }
    w.Key("payload");
    std::visit(pike::Overloaded{
                   [&](const pike::session::ToolApprovalInteraction& ta) {
                     host_detail::WriteToolApprovalRequest(w, ta.request);
                   },
                   [&](const pike::session::McpElicitationInteraction& me) {
                     host_detail::WriteMcpElicitationRequest(w, me.request);
                   },
                   [&](const pike::session::StructuredQuestionInteraction& sq) {
                     host_detail::WriteStructuredQuestionRequest(w, sq.request);
                   },
               },
               interaction.payload);
    w.EndObject();
    return w.Finish();
  }

  void CancelAllPendingAuthRefreshes(bool emit_events,
                                     std::string_view reason) {
    std::vector<std::shared_ptr<PendingHostRequest>> auth_entries;
    for (auto it = pending_host_requests.begin();
         it != pending_host_requests.end();) {
      if (it->second->kind == PendingHostRequest::Kind::kMcpAuthRefresh) {
        auth_entries.push_back(std::move(it->second));
        it = pending_host_requests.erase(it);
      } else {
        ++it;
      }
    }
    const auto weak = lifetime.Weak();
    for (const auto& entry : auth_entries) {
      if (entry->settled) continue;
      entry->settled = true;
      auto cb = std::move(entry->auth_callback);
      if (emit_events && weak.Alive()) {
        EmitLine(MakeInteractionCancelledEvent(entry->request_id, {},
                                               "mcp_auth_refresh", reason));
      }
      if (cb) {
        cb(pike::Fail(pike::ErrorCode::kCancelled,
                      "host disconnected while awaiting mcp_auth_refresh"));
      }
    }
  }

  pike::AsyncOp RequestMcpAuthRefresh(
      const pike::tools::McpAuthRefreshRequest& request,
      std::move_only_function<
          void(pike::Result<pike::tools::McpAuthRefreshResponse>)>
          on_complete) {
    if (shutdown_requested || !started) {
      if (on_complete) {
        on_complete(pike::Fail(pike::ErrorCode::kCancelled,
                               "host endpoint is not attached"));
      }
      return {};
    }
    const std::string req_id = NextHostRequestId();
    auto entry = std::make_shared<PendingHostRequest>();
    entry->request_id = req_id;
    entry->kind = PendingHostRequest::Kind::kMcpAuthRefresh;
    entry->auth_callback = std::move(on_complete);
    pending_host_requests.emplace(req_id, entry);

    pike::json::Writer w;
    w.BeginObject();
    w.Field("type", "host_request");
    w.Field("id", req_id);
    w.Field("kind", "mcp_auth_refresh");
    w.BeginObject("payload");
    w.Field("server_name", request.server_name);
    w.Field("http_status", static_cast<std::int64_t>(request.http_status));
    w.EndObject();
    w.EndObject();

    const auto weak = lifetime.Weak();
    EmitLine(w.Finish());
    if (!weak.Alive()) {
      if (!entry->settled) {
        entry->settled = true;
        auto cb = std::move(entry->auth_callback);
        if (cb) {
          cb(pike::Fail(pike::ErrorCode::kCancelled,
                        "host endpoint destroyed during mcp_auth_refresh"));
        }
      }
      return {};
    }

    return pike::AsyncOp{
        .op = next_host_request_seq,
        .cancel =
            [weak, entry]() {
              if (entry->settled) return;
              entry->settled = true;
              entry->auth_callback = {};
              if (Impl* self = weak.Get(); self != nullptr) {
                self->pending_host_requests.erase(entry->request_id);
                self->EmitLine(self->MakeInteractionCancelledEvent(
                    entry->request_id, {}, "mcp_auth_refresh", "cancelled"));
              }
            },
    };
  }

  void Start(pike::frontend::HistoryProjection projection) {
    if (started) return;
    started = true;
    initialized = true;
    initial_projection = projection;
    const auto weak = lifetime.Weak();
    subscription =
        channel.Subscribe([weak](const pike::session::ReadModelEvent& event) {
          if (Impl* self = weak.Get(); self != nullptr) {
            self->OnReadModelEvent(event);
          }
        });
  }

  void OnReadModelEvent(const pike::session::ReadModelEvent& event) {
    const auto weak = lifetime.Weak();
    std::vector<std::string> out_lines;

    if (const auto* base = std::get_if<pike::session::ReadModelBase>(&event)) {
      out_lines.push_back(EncodeHostSnapshotEvent(*base, initial_projection));
      for (const auto& pending : base->pending_interactions) {
        if (std::string hr = EmitHostRequestForInteraction(pending);
            !hr.empty()) {
          out_lines.push_back(std::move(hr));
        }
      }
    } else if (const auto* patch =
                   std::get_if<pike::session::ReadModelPatch>(&event)) {
      out_lines.push_back(EncodeHostPatchEvent(*patch));
      std::visit(
          pike::Overloaded{
              [&](const pike::session::InteractionOpened& opened) {
                if (std::string hr =
                        EmitHostRequestForInteraction(opened.interaction);
                    !hr.empty()) {
                  out_lines.push_back(std::move(hr));
                }
              },
              [&](const pike::session::InteractionResolved& resolved) {
                const auto it =
                    interaction_to_host_req.find(resolved.interaction_id);
                if (it != interaction_to_host_req.end()) {
                  const std::string req_id = it->second;
                  interaction_to_host_req.erase(it);
                  std::string_view kind = "tool_approval";
                  if (const auto pit = pending_host_requests.find(req_id);
                      pit != pending_host_requests.end()) {
                    kind = HostRequestKindName(pit->second->kind);
                    pit->second->settled = true;
                    pending_host_requests.erase(pit);
                  }
                  if (resolved.reason !=
                      pike::session::InteractionCloseReason::kResponded) {
                    out_lines.push_back(MakeInteractionCancelledEvent(
                        req_id, resolved.interaction_id, kind,
                        pike::session::InteractionCloseReasonName(
                            resolved.reason)));
                  }
                }
              },
              [&](const pike::session::UserBashFinished& fin) {
                const auto it = std::find_if(
                    pending_user_bash.begin(), pending_user_bash.end(),
                    [&](const PendingAsyncRequest& req) {
                      return fin.request_id.has_value() &&
                             req.correlation_id == *fin.request_id;
                    });
                if (it != pending_user_bash.end()) {
                  PendingAsyncRequest req = std::move(*it);
                  pending_user_bash.erase(it);
                  if (!fin.persist_error.empty()) {
                    out_lines.push_back(host_detail::EncodeHostErrorResponse(
                        req.id, req.command, "io_error", fin.persist_error));
                  } else {
                    out_lines.push_back(host_detail::EncodeHostOkResponse(
                        req.id, req.command, [&](pike::json::Writer& w) {
                          w.Field("command", fin.record.command);
                          w.Field("output", fin.record.output);
                          w.Field("exit_code", fin.record.exit_code);
                          w.Field("success", fin.record.success);
                          w.Field("cancelled", fin.record.cancelled);
                          w.Field("truncated", fin.record.truncated);
                        }));
                  }
                }
              },
              [&](const pike::session::CompactionCompleted& comp) {
                if (!pending_compacts.empty()) {
                  PendingAsyncRequest req = std::move(pending_compacts.front());
                  pending_compacts.erase(pending_compacts.begin());
                  if (comp.status == "failed") {
                    out_lines.push_back(host_detail::EncodeHostErrorResponse(
                        req.id, req.command,
                        comp.aborted ? "cancelled" : "internal",
                        comp.error.empty() ? "compaction failed" : comp.error));
                  } else {
                    out_lines.push_back(host_detail::EncodeHostOkResponse(
                        req.id, req.command, [&](pike::json::Writer& w) {
                          w.Field("status", comp.status);
                          w.Field("trigger", comp.trigger);
                          w.Field("before_tokens", comp.before_tokens);
                          w.Field("after_tokens", comp.after_tokens);
                          w.Field("summary", comp.summary);
                          w.Field("compacted_record_count",
                                  comp.compacted_record_count);
                          w.Field("kept_record_count", comp.kept_record_count);
                          w.Field("first_kept_record_id",
                                  comp.first_kept_record_id);
                          w.Field("tokens_before", comp.before_tokens);
                          w.Field("estimated_tokens_after", comp.after_tokens);
                        }));
                  }
                }
              },
              [](const auto&) {},
          },
          patch->payload);
    }

    const bool prev_emitting = emitting;
    emitting = true;
    for (const std::string& line : out_lines) {
      EmitLine(line);
      if (!weak.Alive()) return;
    }
    emitting = prev_emitting;
    NotifyIfIdle();
  }

  void HandleHostResponse(const host_wire::EnvelopeWire& env) {
    if (!env.id.has_value() || env.id->empty()) {
      SendError(std::nullopt, "host_response",
                pike::ErrorCode::kInvalidArgument,
                "host_response requires non-empty 'id'");
      return;
    }
    const auto it = pending_host_requests.find(*env.id);
    if (it == pending_host_requests.end()) {
      // Late response after cancellation or interruption — ignore cleanly.
      return;
    }
    auto entry = it->second;
    if (entry->settled) {
      pending_host_requests.erase(it);
      return;
    }

    const std::string_view raw_result =
        (env.result.has_value() && !env.result->str.empty())
            ? std::string_view{env.result->str}
            : std::string_view{"{}"};

    if (entry->kind == PendingHostRequest::Kind::kMcpAuthRefresh) {
      entry->settled = true;
      auto cb = std::move(entry->auth_callback);
      pending_host_requests.erase(it);
      pike::tools::McpAuthRefreshResponse resp{};
      if (!env.ok) {
        resp.refreshed = false;
        resp.error_message =
            env.error.empty() ? "auth refresh declined by host" : env.error;
      } else {
        host_wire::McpAuthRefreshResultWire parsed{};
        if (const auto st = pike::json::FromJsonString(
                raw_result, parsed, host_wire::kLenientDecodePolicy);
            !st.has_value()) {
          resp.refreshed = false;
          resp.error_message = st.error().message;
        } else {
          resp.refreshed = parsed.refreshed;
          resp.error_message = std::move(parsed.error_message);
          for (const auto& [k, v] : parsed.headers) {
            resp.headers.emplace_back(k, v);
          }
        }
      }
      if (cb) {
        cb(std::move(resp));
      }
      return;
    }

    if (entry->kind == PendingHostRequest::Kind::kToolApproval) {
      pike::tools::ToolApprovalDecision dec{};
      if (!env.ok) {
        dec.kind = pike::tools::ToolApprovalDecisionKind::kDecline;
        dec.feedback = env.error;
      } else {
        host_wire::ToolApprovalResultWire parsed{};
        if (const auto st = pike::json::FromJsonString(
                raw_result, parsed, host_wire::kLenientDecodePolicy);
            !st.has_value()) {
          SendError(env.id, "host_response", st.error());
          return;
        }
        auto dec_res = host_detail::ParseToolApprovalDecision(
            parsed.decision, parsed.feedback, parsed.session_grants);
        if (!dec_res.has_value()) {
          SendError(env.id, "host_response", dec_res.error());
          return;
        }
        dec = std::move(*dec_res);
      }
      const auto weak = lifetime.Weak();
      const auto req_id = env.id;
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::ResolveInteraction{
              .interaction_id = entry->interaction_id,
              .resolution =
                  pike::session::ToolApprovalResolution{.decision = dec},
          }});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(req_id, "host_response", st.error());
      }
      return;
    }

    if (entry->kind == PendingHostRequest::Kind::kMcpElicitation) {
      pike::tools::McpElicitationResponse resp{};
      if (!env.ok) {
        resp.action = pike::tools::McpElicitationAction::kCancel;
      } else {
        host_wire::McpElicitationResultWire parsed{};
        if (const auto st = pike::json::FromJsonString(
                raw_result, parsed, host_wire::kLenientDecodePolicy);
            !st.has_value()) {
          SendError(env.id, "host_response", st.error());
          return;
        }
        auto resp_res = host_detail::ParseMcpElicitationResponse(
            parsed.action, parsed.content_json, parsed.content);
        if (!resp_res.has_value()) {
          SendError(env.id, "host_response", resp_res.error());
          return;
        }
        resp = std::move(*resp_res);
      }
      const auto weak = lifetime.Weak();
      const auto req_id = env.id;
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::ResolveInteraction{
              .interaction_id = entry->interaction_id,
              .resolution =
                  pike::session::McpElicitationResolution{.response = resp},
          }});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(req_id, "host_response", st.error());
      }
      return;
    }

    if (entry->kind == PendingHostRequest::Kind::kStructuredQuestion) {
      HandleStructuredQuestionHostResponse(env, raw_result, *entry);
    }
  }

  void HandleStructuredQuestionHostResponse(const host_wire::EnvelopeWire& env,
                                            std::string_view raw_result,
                                            const PendingHostRequest& entry) {
    pike::tools::StructuredQuestionResponse resp{};
    if (!env.ok) {
      resp.outcome = pike::tools::StructuredQuestionOutcome::kCancelled;
    } else {
      host_wire::StructuredQuestionResultWire parsed{};
      if (const auto st = pike::json::FromJsonString(
              raw_result, parsed, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, "host_response", pike::ErrorCode::kValidationError,
                  st.error().message);
        return;
      }
      auto resp_res = host_detail::ParseStructuredQuestionResponse(
          parsed.outcome, parsed.answers);
      if (!resp_res.has_value()) {
        SendError(env.id, "host_response", resp_res.error());
        return;
      }
      resp = std::move(*resp_res);
    }
    const auto weak = lifetime.Weak();
    const auto req_id = env.id;
    const auto st = channel.Submit(
        pike::session::SessionCommand{pike::session::ResolveInteraction{
            .interaction_id = entry.interaction_id,
            .resolution =
                pike::session::StructuredQuestionResolution{
                    .response = std::move(resp)},
        }});
    if (!weak.Alive()) return;
    if (!st.has_value()) {
      SendError(req_id, "host_response", st.error());
    }
  }

  void HandleInitialize(const std::optional<std::string>& id,
                        std::string_view params_json) {
    host_wire::InitializeParamsWire p{};
    if (const auto st = pike::json::FromJsonString(
            params_json, p, host_wire::kLenientDecodePolicy);
        !st.has_value()) {
      SendError(id, "initialize", st.error());
      return;
    }
    if (p.protocol_version.has_value() &&
        *p.protocol_version != kHostProtocolVersion) {
      SendError(id, "initialize", pike::ErrorCode::kProtocolError,
                "unsupported protocol_version " +
                    std::to_string(*p.protocol_version) + " (supported: " +
                    std::to_string(kHostProtocolVersion) + ")",
                [](pike::json::Writer& w) {
                  w.Field("pike_version", pike::kVersion);
                  w.Field("protocol_version", kHostProtocolVersion);
                  w.Field("min_protocol_version", kHostProtocolVersion);
                  w.Field("max_protocol_version", kHostProtocolVersion);
                });
      return;
    }
    auto proj = pike::frontend::HistoryProjection::kFull;
    if (p.history_projection.has_value()) {
      auto parsed_proj =
          pike::frontend::ParseHistoryProjection(*p.history_projection);
      if (!parsed_proj.has_value()) {
        SendError(id, "initialize", parsed_proj.error());
        return;
      }
      proj = *parsed_proj;
    }

    const auto weak = lifetime.Weak();
    initialized = true;
    SendOk(id, "initialize", [](pike::json::Writer& w) {
      w.Field("pike_version", pike::kVersion);
      w.Field("protocol_version", kHostProtocolVersion);
      host_detail::WriteCapabilitiesArray(w);
    });
    if (!weak.Alive()) return;
    if (!started) {
      Start(proj);
    }
  }

  void HandleQueryCommand(const host_wire::EnvelopeWire& env,
                          std::string_view cmd, std::string_view params_json,
                          bool& handled) {
    handled = true;
    const auto weak = lifetime.Weak();

    if (cmd == "get_snapshot") {
      host_wire::GetSnapshotParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      auto proj = initial_projection;
      if (p.history_projection.has_value()) {
        auto parsed_proj =
            pike::frontend::ParseHistoryProjection(*p.history_projection);
        if (!parsed_proj.has_value()) {
          SendError(env.id, cmd, parsed_proj.error());
          return;
        }
        proj = *parsed_proj;
      }
      const bool wants_full =
          p.ensure_full_history ||
          (p.history_projection.has_value() &&
           proj == pike::frontend::HistoryProjection::kFull);
      if (wants_full && channel.Snapshot().has_deferred_prefix) {
        if (const auto st = channel.EnsureFullHistoryLoaded();
            !st.has_value()) {
          SendError(env.id, cmd, st.error());
          return;
        }
        if (!weak.Alive()) return;
      }
      const auto snap = channel.Snapshot();
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("revision", snap.revision);
        w.Field("history_projection",
                pike::frontend::HistoryProjectionName(proj));
        w.Key("snapshot");
        host_detail::WriteReadModelSnapshot(w, snap, proj);
      });
      return;
    }

    if (cmd == "get_history") {
      if (channel.Snapshot().has_deferred_prefix) {
        if (const auto st = channel.EnsureFullHistoryLoaded();
            !st.has_value()) {
          SendError(env.id, cmd, st.error());
          return;
        }
        if (!weak.Alive()) return;
      }
      const auto snap = channel.Snapshot();
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("revision", snap.revision);
        w.Field("history_projection",
                pike::frontend::HistoryProjectionName(
                    pike::frontend::HistoryProjection::kFull));
        w.Key("snapshot");
        host_detail::WriteReadModelSnapshot(
            w, snap, pike::frontend::HistoryProjection::kFull);
      });
      return;
    }

    if (cmd == "has_turn_on_active_branch") {
      auto doc = pike::json::ParseDoc(params_json);
      if (!doc.has_value() || !doc->Root().IsObject()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "params must be a JSON object");
        return;
      }
      const auto tid = doc->Root().GetString("turn_id");
      if (!tid.has_value() || tid->empty()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "has_turn_on_active_branch requires non-empty 'turn_id'");
        return;
      }
      const auto present = channel.HasTurnOnActiveBranch(*tid);
      if (!weak.Alive()) return;
      if (!present.has_value()) {
        SendError(env.id, cmd, present.error());
        return;
      }
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("turn_id", *tid);
        w.Field("present", *present);
      });
      return;
    }
    handled = false;
  }

  void HandleStatsAndCatalogCommand(const host_wire::EnvelopeWire& env,
                                    std::string_view cmd, bool& handled) {
    handled = true;
    const auto weak = lifetime.Weak();

    if (cmd == "get_session_stats") {
      if (channel.Snapshot().has_deferred_prefix) {
        if (const auto st = channel.EnsureFullHistoryLoaded();
            !st.has_value()) {
          SendError(env.id, cmd, st.error());
          return;
        }
        if (!weak.Alive()) return;
      }
      const auto snap = channel.Snapshot();
      const auto active_model = channel.Models().Catalog().ResolveModel(
          snap.model.empty() ? std::string_view{}
                             : std::string_view{snap.model});
      const auto stats = pike::session::ComputeSessionStats(snap, active_model);
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.BeginObject("stats");
        w.Field("user_messages", stats.user_messages);
        w.Field("assistant_messages", stats.assistant_messages);
        w.Field("tool_calls", stats.tool_calls);
        w.Field("tool_results", stats.tool_results);
        w.Field("bash_commands", stats.bash_commands);
        w.Field("total_messages", stats.total_messages);
        w.Field("input_tokens", stats.input_tokens);
        w.Field("output_tokens", stats.output_tokens);
        w.Field("cache_read_tokens", stats.cache_read_tokens);
        w.Field("cache_write_tokens", stats.cache_write_tokens);
        w.Field("total_tokens", stats.total_tokens);
        w.Field("total_cost_usd", stats.total_cost_usd);
        w.Field("has_known_cost", stats.has_known_cost);
        w.Field("cost_source", pike::ai::CostSourceName(stats.cost_source));
        w.OptField("list_cost_usd", stats.list_cost_usd);
        w.OptField("context_tokens", stats.context_tokens);
        w.Field("context_window", stats.context_window);
        w.EndObject();
        if (snap.context_occupancy.has_value()) {
          w.Key("context_occupancy");
          host_detail::WriteContextOccupancy(w, *snap.context_occupancy);
        }
        if (snap.turn_telemetry.has_value()) {
          w.Key("turn_telemetry");
          host_detail::WriteTurnTelemetry(w, *snap.turn_telemetry);
        }
      });
      return;
    }

    if (cmd == "get_available_models") {
      const auto snap = channel.Snapshot();
      const auto models = channel.Models().Catalog().AvailableModels();
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("active_provider", snap.provider);
        w.Field("active_model", snap.model);
        w.BeginArray("models");
        for (const auto& m : models) host_detail::WriteModelInfo(w, m);
        w.EndArray();
      });
      return;
    }

    if (cmd == "get_available_thinking_levels") {
      const auto snap = channel.Snapshot();
      const auto levels =
          channel.Models().Catalog().AvailableThinkingLevels(snap.model);
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("active_thinking_level", snap.thinking_level);
        w.BeginArray("levels");
        for (const auto lvl : levels) {
          w.Elem(pike::ai::ThinkingLevelName(lvl));
        }
        w.EndArray();
      });
      return;
    }

    if (cmd == "get_commands") {
      const auto cmds = pike::session::ListResourceCommands(channel.Snapshot());
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.BeginArray("commands");
        for (const auto& c : cmds) {
          w.BeginObject();
          w.Field("name", c.name);
          w.Field("description", c.description);
          w.Field("file_path", c.file_path);
          w.Field(
              "source",
              c.source == pike::session::ResourceCommandSource::kSkill
                  ? "skill"
                  : (c.source == pike::session::ResourceCommandSource::kBuiltin
                         ? "builtin"
                         : "prompt"));
          w.EndObject();
        }
        w.EndArray();
      });
      return;
    }
    handled = false;
  }

  void HandlePromptCommand(const host_wire::EnvelopeWire& env,
                           std::string_view cmd, std::string_view params_json,
                           bool& handled) {
    handled = true;
    const auto weak = lifetime.Weak();

    if (cmd == "submit_prompt" || cmd == "steer_prompt" ||
        cmd == "follow_up_prompt") {
      host_wire::SubmitPromptParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      auto delivery = pike::session::PromptDelivery::kSteer;
      if (cmd == "follow_up_prompt") {
        delivery = pike::session::PromptDelivery::kFollowUp;
      } else if (p.delivery.has_value()) {
        if (*p.delivery == "steer") {
          delivery = pike::session::PromptDelivery::kSteer;
        } else if (*p.delivery == "follow_up") {
          delivery = pike::session::PromptDelivery::kFollowUp;
        } else {
          SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                    "invalid delivery '" + *p.delivery +
                        "' (expected steer or follow_up)");
          return;
        }
      }
      std::vector<pike::ai::ImageBlock> imgs;
      imgs.reserve(p.images.size());
      for (const auto& img : p.images) {
        imgs.push_back({.data = img.data, .mime_type = img.mime_type});
      }
      const bool was_running =
          channel.Snapshot().status == pike::session::SessionStatus::kRunning;
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::SubmitPrompt{
              .prompt = std::move(p.prompt),
              .images = std::move(imgs),
              .delivery = delivery,
              .reject_if_busy =
                  (cmd == "submit_prompt") ? p.reject_if_busy : false,
          }});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const auto snap = channel.Snapshot();
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("queued", was_running);
        if (!was_running && !snap.active_turn_id.empty()) {
          w.Field("turn_id", snap.active_turn_id);
        }
      });
      return;
    }

    if (cmd == "interrupt_run") {
      host_wire::InterruptRunParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const auto st = channel.Submit(pike::session::SessionCommand{
          pike::session::InterruptRun{.clear_user_queue = p.clear_user_queue}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd);
      return;
    }

    if (cmd == "resume_run") {
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::ResumeRun{}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const auto snap = channel.Snapshot();
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        if (!snap.active_turn_id.empty()) {
          w.Field("turn_id", snap.active_turn_id);
        }
      });
      return;
    }

    if (cmd == "clear_queued_prompts") {
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::ClearQueuedPrompts{}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd);
      return;
    }
    handled = false;
  }

  void HandleModelCommand(const host_wire::EnvelopeWire& env,
                          std::string_view cmd, std::string_view params_json,
                          bool& handled) {
    handled = true;
    const auto weak = lifetime.Weak();

    if (cmd == "switch_model") {
      auto doc = pike::json::ParseDoc(params_json);
      if (!doc.has_value() || !doc->Root().IsObject()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "params must be a JSON object");
        return;
      }
      const auto model = doc->Root().GetString("model");
      if (!model.has_value() || model->empty()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "switch_model requires non-empty 'model'");
        return;
      }
      const auto st = channel.SwitchModel(*model);
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const auto snap = channel.Snapshot();
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("provider", snap.provider);
        w.Field("model", snap.model);
        w.Field("thinking_level", snap.thinking_level);
      });
      return;
    }

    if (cmd == "cycle_model") {
      auto doc = pike::json::ParseDoc(params_json);
      const bool backward = doc.has_value() && doc->Root().IsObject() &&
                            doc->Root().GetBool("backward").value_or(false);
      const auto res = channel.CycleModel(backward);
      if (!weak.Alive()) return;
      if (!res.has_value()) {
        SendError(env.id, cmd, res.error());
        return;
      }
      const auto snap = channel.Snapshot();
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("switched", res->has_value());
        w.Field("provider", snap.provider);
        w.Field("model", snap.model);
        w.Field("thinking_level", snap.thinking_level);
      });
      return;
    }

    if (cmd == "set_thinking_level") {
      auto doc = pike::json::ParseDoc(params_json);
      if (!doc.has_value() || !doc->Root().IsObject()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "params must be a JSON object");
        return;
      }
      const auto raw = doc->Root().GetString("level");
      if (!raw.has_value() || raw->empty()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "set_thinking_level requires non-empty 'level'");
        return;
      }
      const auto lvl = pike::ai::ParseThinkingLevel(*raw);
      if (!lvl.has_value()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "invalid thinking level '" + std::string{*raw} + "'");
        return;
      }
      const auto st = channel.Submit(pike::session::SessionCommand{
          pike::session::SetThinkingLevel{.level = *lvl}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("thinking_level", channel.Snapshot().thinking_level);
      });
      return;
    }

    if (cmd == "cycle_thinking_level") {
      const auto res = channel.CycleThinkingLevel();
      if (!weak.Alive()) return;
      if (!res.has_value()) {
        SendError(env.id, cmd, res.error());
        return;
      }
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("switched", res->has_value());
        w.Field("thinking_level", channel.Snapshot().thinking_level);
      });
      return;
    }

    if (cmd == "set_cache_policy") {
      host_wire::SetCachePolicyParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      pike::session::SetCachePolicy sc{
          .clear_prompt_cache_scope = p.clear_prompt_cache_scope,
      };
      if (p.cache_retention.has_value()) {
        const auto parsed = pike::ai::ParseCacheRetention(*p.cache_retention);
        if (!parsed.has_value()) {
          SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                    "invalid cache_retention '" + *p.cache_retention + "'");
          return;
        }
        sc.cache_retention = parsed;
      }
      if (p.prompt_cache_scope.has_value()) {
        const auto parsed =
            pike::ai::ParsePromptCacheScope(*p.prompt_cache_scope);
        if (!parsed.has_value()) {
          SendError(
              env.id, cmd, pike::ErrorCode::kInvalidArgument,
              "invalid prompt_cache_scope '" + *p.prompt_cache_scope + "'");
          return;
        }
        sc.prompt_cache_scope = parsed;
      }
      const auto st = channel.Submit(pike::session::SessionCommand{sc});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const auto snap = channel.Snapshot();
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("cache_retention", snap.cache_retention);
        w.Field("prompt_cache_scope", snap.prompt_cache_scope);
      });
      return;
    }
    handled = false;
  }

  void HandlePolicyCommand(const host_wire::EnvelopeWire& env,
                           std::string_view cmd, std::string_view params_json,
                           bool& handled) {
    handled = true;
    const auto weak = lifetime.Weak();

    if (cmd == "set_execution_policy") {
      host_wire::SetExecutionPolicyParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      auto decoded = pike::frontend::DecodeExecutionPolicySpec(p.policy);
      if (!decoded.has_value()) {
        SendError(env.id, cmd, decoded.error());
        return;
      }
      const auto st = channel.Submit(pike::session::SessionCommand{
          pike::session::SetExecutionPolicy{.policy = std::move(*decoded)}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Key("policy");
        pike::json::ToJson(w, pike::frontend::EncodeExecutionPolicySpec(
                                  channel.Snapshot().execution_policy));
      });
      return;
    }

    if (cmd == "set_plan_mode") {
      host_wire::SetPlanModeParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kStrictDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      if (!p.plan_mode.has_value()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "set_plan_mode requires boolean 'plan_mode'");
        return;
      }
      const bool before = channel.Snapshot().plan_mode;
      const auto st = channel.Submit(pike::session::SessionCommand{
          pike::session::SetPlanMode{.plan_mode = *p.plan_mode}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const bool after = channel.Snapshot().plan_mode;
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("plan_mode", after);
        w.Field("changed", after != before);
      });
      return;
    }

    if (cmd == "resolve_interaction") {
      host_wire::ResolveInteractionParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      pike::session::ResolveInteraction ri{.interaction_id = p.interaction_id};
      if (p.kind == "tool_approval") {
        auto dec = host_detail::ParseToolApprovalDecision(
            p.decision, p.feedback, p.session_grants);
        if (!dec.has_value()) {
          SendError(env.id, cmd, dec.error());
          return;
        }
        ri.resolution =
            pike::session::ToolApprovalResolution{.decision = std::move(*dec)};
      } else if (p.kind == "mcp_elicitation") {
        auto resp = host_detail::ParseMcpElicitationResponse(
            p.action, p.content_json, p.content);
        if (!resp.has_value()) {
          SendError(env.id, cmd, resp.error());
          return;
        }
        ri.resolution = pike::session::McpElicitationResolution{
            .response = std::move(*resp)};
      } else if (p.kind == "structured_question") {
        auto resp =
            host_detail::ParseStructuredQuestionResponse(p.outcome, p.answers);
        if (!resp.has_value()) {
          SendError(env.id, cmd, resp.error());
          return;
        }
        ri.resolution = pike::session::StructuredQuestionResolution{
            .response = std::move(*resp)};
      } else {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "invalid interaction kind '" + p.kind + "'");
        return;
      }
      const auto st = channel.Submit(pike::session::SessionCommand{ri});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd);
      return;
    }
    handled = false;
  }

  void HandleMcpAndResourcesCommand(const host_wire::EnvelopeWire& env,
                                    std::string_view cmd,
                                    std::string_view params_json,
                                    bool& handled) {
    handled = true;
    const auto weak = lifetime.Weak();

    if (cmd == "reconcile_mcp_servers") {
      host_wire::ReconcileMcpParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      pike::session::ReconcileMcpServers rec{};
      rec.operations.reserve(p.operations.size());
      for (const auto& op_w : p.operations) {
        pike::tools::McpReconcileOp op{};
        op.server_name = op_w.server_name;
        if (op_w.op == "upsert") {
          op.kind = pike::tools::McpReconcileOpKind::kUpsert;
          if (!op_w.server.has_value()) {
            SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                      "upsert operation requires 'server'");
            return;
          }
          auto srv = pike::frontend::DecodeMcpServerSpec(*op_w.server);
          if (!srv.has_value()) {
            SendError(env.id, cmd, srv.error());
            return;
          }
          if (op.server_name.empty()) op.server_name = srv->Name();
          op.server = std::move(*srv);
        } else if (op_w.op == "remove") {
          op.kind = pike::tools::McpReconcileOpKind::kRemove;
          if (op.server_name.empty()) {
            SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                      "remove operation requires 'server_name'");
            return;
          }
        } else if (op_w.op == "reconnect") {
          op.kind = pike::tools::McpReconcileOpKind::kReconnect;
          if (op.server_name.empty()) {
            SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                      "reconnect operation requires 'server_name'");
            return;
          }
        } else {
          SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                    "invalid reconcile op '" + op_w.op +
                        "' (expected upsert, remove, or reconnect)");
          return;
        }
        rec.operations.push_back(std::move(op));
      }
      const auto st =
          channel.Submit(pike::session::SessionCommand{std::move(rec)});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd);
      return;
    }
    handled = false;
  }

  void HandleResourceTrustCommand(const host_wire::EnvelopeWire& env,
                                  std::string_view cmd,
                                  std::string_view params_json, bool& handled) {
    handled = true;
    const auto weak = lifetime.Weak();

    if (cmd == "manage_mcp") {
      host_wire::ManageMcpParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      auto act = host_detail::ParseMcpAction(p.action);
      if (!act.has_value()) {
        SendError(env.id, cmd, act.error());
        return;
      }
      const auto st =
          channel.Submit(pike::session::SessionCommand{pike::session::ManageMcp{
              .action = *act,
              .server = std::move(p.server),
              .exposure = std::move(p.exposure),
          }});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd);
      return;
    }

    if (cmd == "set_project_trust") {
      auto doc = pike::json::ParseDoc(params_json);
      if (!doc.has_value() || !doc->Root().IsObject()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "params must be a JSON object");
        return;
      }
      const auto raw = doc->Root().GetString("action");
      if (!raw.has_value() || raw->empty()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "set_project_trust requires non-empty 'action'");
        return;
      }
      auto act = host_detail::ParseProjectTrustAction(*raw);
      if (!act.has_value()) {
        SendError(env.id, cmd, act.error());
        return;
      }
      const auto st = channel.Submit(pike::session::SessionCommand{
          pike::session::SetProjectTrust{.action = *act}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd);
      return;
    }

    if (cmd == "reload_resources") {
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::ReloadResources{}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd);
      return;
    }
    handled = false;
  }

  void HandleRuntimeControlCommand(const host_wire::EnvelopeWire& env,
                                   std::string_view cmd,
                                   std::string_view params_json,
                                   bool& handled) {
    handled = true;
    const auto weak = lifetime.Weak();

    if (cmd == "set_queue_mode") {
      host_wire::SetQueueModeParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      pike::session::SetQueueMode qm{};
      if (p.steering_mode.has_value()) {
        auto parsed = host_detail::ParseQueueDeliveryMode(*p.steering_mode);
        if (!parsed.has_value()) {
          SendError(env.id, cmd, parsed.error());
          return;
        }
        qm.steering_mode = *parsed;
      }
      if (p.follow_up_mode.has_value()) {
        auto parsed = host_detail::ParseQueueDeliveryMode(*p.follow_up_mode);
        if (!parsed.has_value()) {
          SendError(env.id, cmd, parsed.error());
          return;
        }
        qm.follow_up_mode = *parsed;
      }
      const auto st = channel.Submit(pike::session::SessionCommand{qm});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const auto snap = channel.Snapshot();
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("steering_mode", snap.steering_mode);
        w.Field("follow_up_mode", snap.follow_up_mode);
      });
      return;
    }

    if (cmd == "set_auto_compaction" || cmd == "set_auto_retry") {
      auto doc = pike::json::ParseDoc(params_json);
      if (!doc.has_value() || !doc->Root().IsObject()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "params must be a JSON object");
        return;
      }
      const auto enabled = doc->Root().GetBool("enabled");
      if (!enabled.has_value()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  std::string{cmd} + " requires boolean 'enabled'");
        return;
      }
      const auto st = channel.Submit(
          cmd == "set_auto_compaction"
              ? pike::session::SessionCommand{pike::session::SetAutoCompaction{
                    .enabled = *enabled}}
              : pike::session::SessionCommand{
                    pike::session::SetAutoRetry{.enabled = *enabled}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        if (cmd == "set_auto_compaction") {
          w.Field("auto_compaction_enabled",
                  channel.Snapshot().auto_compaction_enabled);
        } else {
          w.Field("auto_retry_enabled", channel.Snapshot().auto_retry_enabled);
        }
      });
      return;
    }

    if (cmd == "abort_retry") {
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::AbortRetry{}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd);
      return;
    }

    if (cmd == "stop_background_job") {
      auto doc = pike::json::ParseDoc(params_json);
      std::string job_id;
      if (doc.has_value() && doc->Root().IsObject()) {
        job_id = std::string{doc->Root().GetString("job_id").value_or("")};
      }
      const auto st = channel.Submit(pike::session::SessionCommand{
          pike::session::StopBackgroundJob{.job_id = std::move(job_id)}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd);
      return;
    }
    handled = false;
  }

  void HandleAsyncOpsCommand(const host_wire::EnvelopeWire& env,
                             std::string_view cmd, std::string_view params_json,
                             bool& handled) {
    handled = true;
    const auto weak = lifetime.Weak();

    if (cmd == "run_user_bash") {
      host_wire::RunUserBashParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const std::string corr = "bash_" + std::to_string(++next_async_seq);
      pending_user_bash.push_back(
          {.id = env.id, .command = std::string{cmd}, .correlation_id = corr});
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::RunUserBash{
              .command = std::move(p.command),
              .timeout_ms = p.timeout_ms,
              .exclude_from_context = p.exclude_from_context,
              .request_id = corr,
          }});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        std::erase_if(pending_user_bash, [&](const PendingAsyncRequest& r) {
          return r.correlation_id == corr;
        });
        SendError(env.id, cmd, st.error());
        NotifyIfIdle();
      }
      return;
    }

    if (cmd == "abort_user_bash") {
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::AbortUserBash{}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd);
      return;
    }

    if (cmd == "compact_session") {
      auto doc = pike::json::ParseDoc(params_json);
      std::string instructions;
      if (doc.has_value() && doc->Root().IsObject()) {
        instructions =
            std::string{doc->Root().GetString("instructions").value_or("")};
      }
      const std::size_t pending_before = pending_compacts.size();
      pending_compacts.push_back(
          {.id = env.id, .command = std::string{cmd}, .correlation_id = {}});
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::CompactSession{
              .instructions = std::move(instructions)}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        if (pending_compacts.size() > pending_before) {
          pending_compacts.pop_back();
          SendError(env.id, cmd, st.error());
        }
        NotifyIfIdle();
      }
      return;
    }
    handled = false;
  }

  void HandleSessionNavCommand(const host_wire::EnvelopeWire& env,
                               std::string_view cmd,
                               std::string_view params_json, bool& handled) {
    handled = true;
    const auto weak = lifetime.Weak();

    if (cmd == "set_session_name") {
      auto doc = pike::json::ParseDoc(params_json);
      if (!doc.has_value() || !doc->Root().IsObject()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "params must be a JSON object");
        return;
      }
      const auto name = doc->Root().GetString("name");
      if (!name.has_value()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "set_session_name requires 'name'");
        return;
      }
      const auto st = channel.Submit(pike::session::SessionCommand{
          pike::session::SetSessionName{.name = std::string{*name}}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd);
      return;
    }

    if (cmd == "set_entry_label") {
      host_wire::SetEntryLabelParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const auto st = channel.Submit(pike::session::SessionCommand{
          pike::session::SetEntryLabel{.target_id = std::move(p.target_id),
                                       .label = std::move(p.label)}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd);
      return;
    }

    if (cmd == "new_session") {
      host_wire::NewSessionParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::NewSession{
              .session_id = std::move(p.session_id),
              .parent_session = std::move(p.parent_session),
              .name = std::move(p.name),
          }});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const auto snap = channel.Snapshot();
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("session_id", snap.session_id);
        w.Field("session_locator", snap.session_locator);
      });
      return;
    }

    if (cmd == "resume_session") {
      auto doc = pike::json::ParseDoc(params_json);
      if (!doc.has_value() || !doc->Root().IsObject()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "params must be a JSON object");
        return;
      }
      const auto target = doc->Root().GetString("session_path_or_id");
      if (!target.has_value() || target->empty()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "resume_session requires non-empty 'session_path_or_id'");
        return;
      }
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::ResumeSession{
              .session_path_or_id = std::string{*target}}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const auto snap = channel.Snapshot();
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("session_id", snap.session_id);
        w.Field("session_locator", snap.session_locator);
      });
      return;
    }
    handled = false;
  }

  pike::Result<pike::session::ForkSnapshotResult> ExecuteForkSession(
      const HostForkSessionRequest& req) {
    const bool has_source_loc =
        req.source_locator.has_value() && !req.source_locator->empty();
    const bool has_source_key =
        req.source_key.has_value() && !req.source_key->empty();
    if (!has_source_loc && !has_source_key) {
      return channel.ForkSnapshot(req.snapshot);
    }
    if (auto handler = fork_session_handler) {
      return handler(req);
    }
    if (has_source_key) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "'source_key' is only supported when connected to a Resident Daemon");
    }
    const auto snap = channel.Snapshot();
    bool matches_attached = false;
    if (!snap.session_locator.empty()) {
      std::error_code ec1;
      std::error_code ec2;
      const auto p1 =
          std::filesystem::weakly_canonical(*req.source_locator, ec1);
      const auto p2 =
          std::filesystem::weakly_canonical(snap.session_locator, ec2);
      matches_attached = (!ec1 && !ec2 && p1 == p2) ||
                         (*req.source_locator == snap.session_locator);
    }
    if (matches_attached) {
      return channel.ForkSnapshot(req.snapshot);
    }
    return pike::session::ForkPersistedSessionSnapshot(
        *req.source_locator, req.snapshot, channel.WorkspaceRoot(),
        channel.SessionDir());
  }

  void HandleForkSessionCommand(const host_wire::EnvelopeWire& env,
                                std::string_view cmd,
                                std::string_view params_json) {
    host_wire::ForkSessionParamsWire p{};
    if (const auto st = pike::json::FromJsonString(
            params_json, p, host_wire::kLenientDecodePolicy);
        !st.has_value()) {
      SendError(env.id, cmd, st.error());
      return;
    }
    HostForkSessionRequest req{
        .source_locator = std::move(p.source_locator),
        .source_key = std::move(p.source_key),
        .snapshot =
            {
                .up_to_turn_id = std::move(p.up_to_turn_id),
                .up_to_entry_id = std::move(p.up_to_entry_id),
                .target_cwd = std::move(p.target_cwd),
            },
    };
    const auto weak = lifetime.Weak();
    const auto res = ExecuteForkSession(req);
    if (!weak.Alive()) return;
    if (!res.has_value()) {
      SendError(env.id, cmd, res.error());
      return;
    }
    SendOk(env.id, cmd, [&](pike::json::Writer& w) {
      w.Field("session_id", res->session_id);
      w.Field("session_locator", res->session_locator);
      if (res->active_cursor.has_value() && !res->active_cursor->empty()) {
        w.Field("active_cursor", *res->active_cursor);
      } else {
        w.NullField("active_cursor");
      }
    });
  }

  void HandleSessionIoCommand(const host_wire::EnvelopeWire& env,
                              std::string_view cmd,
                              std::string_view params_json, bool& handled) {
    handled = true;
    const auto weak = lifetime.Weak();

    if (cmd == "switch_branch") {
      host_wire::SwitchBranchParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::SwitchBranch{
              .record_id = p.record_id.value_or(""),
              .turn_id = p.turn_id.value_or(""),
              .summary = std::move(p.summary),
              .generate_summary = p.generate_summary,
              .summary_instructions = std::move(p.summary_instructions),
              .stop_background_jobs = p.stop_background_jobs,
          }});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("active_cursor", channel.Snapshot().active_cursor);
      });
      return;
    }

    if (cmd == "fork_session") {
      HandleForkSessionCommand(env, cmd, params_json);
      return;
    }

    if (cmd == "clone_session") {
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::CloneSession{}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const auto snap = channel.Snapshot();
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("session_id", snap.session_id);
        w.Field("session_locator", snap.session_locator);
      });
      return;
    }

    if (cmd == "export_session") {
      auto doc = pike::json::ParseDoc(params_json);
      std::string out_path;
      if (doc.has_value() && doc->Root().IsObject()) {
        out_path =
            std::string{doc->Root().GetString("output_path").value_or("")};
      }
      const auto st = channel.Submit(pike::session::SessionCommand{
          pike::session::ExportSession{.output_path = std::move(out_path)}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("output_path", channel.Snapshot().last_export_path);
      });
      return;
    }

    if (cmd == "import_session") {
      auto doc = pike::json::ParseDoc(params_json);
      if (!doc.has_value() || !doc->Root().IsObject()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "params must be a JSON object");
        return;
      }
      const auto in_path = doc->Root().GetString("input_path");
      if (!in_path.has_value() || in_path->empty()) {
        SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
                  "import_session requires non-empty 'input_path'");
        return;
      }
      const auto st = channel.Submit(pike::session::SessionCommand{
          pike::session::ImportSession{.input_path = std::string{*in_path}}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      const auto snap = channel.Snapshot();
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("session_id", snap.session_id);
        w.Field("session_locator", snap.session_locator);
      });
      return;
    }

    if (cmd == "inject_history") {
      host_wire::InjectHistoryParamsWire p{};
      if (const auto st = pike::json::FromJsonString(
              params_json, p, host_wire::kLenientDecodePolicy);
          !st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      pike::session::InjectHistory ih{
          .handoff_id = std::move(p.handoff_id),
          .context = std::move(p.context),
      };
      ih.messages.reserve(p.messages.size());
      for (auto& m : p.messages) {
        ih.messages.push_back(pike::session::ContextHandoffMessage{
            .role = std::move(m.role),
            .text = std::move(m.text),
        });
      }
      const auto res = channel.InjectHistory(ih);
      if (!weak.Alive()) return;
      if (!res.has_value()) {
        SendError(env.id, cmd, res.error());
        return;
      }
      SendOk(env.id, cmd, [&](pike::json::Writer& w) {
        w.Field("record_id", res->record_id);
        w.Field("deduplicated", res->deduplicated);
        w.Field("active_cursor", res->active_cursor);
      });
      return;
    }

    if (cmd == "close_session") {
      const auto st = channel.Submit(
          pike::session::SessionCommand{pike::session::CloseSession{}});
      if (!weak.Alive()) return;
      if (!st.has_value()) {
        SendError(env.id, cmd, st.error());
        return;
      }
      SendOk(env.id, cmd);
      return;
    }
    handled = false;
  }

  void HandleRequest(const host_wire::EnvelopeWire& env) {
    const std::string_view cmd = env.command;
    if (cmd.empty()) {
      SendError(env.id, "request", pike::ErrorCode::kInvalidArgument,
                "request requires non-empty 'command'");
      return;
    }
    const std::string_view params_json =
        (env.params.has_value() && !env.params->str.empty())
            ? std::string_view{env.params->str}
            : std::string_view{"{}"};

    if (cmd == "initialize") {
      HandleInitialize(env.id, params_json);
      return;
    }
    if (!initialized) {
      SendError(env.id, cmd, pike::ErrorCode::kProtocolError,
                "Host Protocol requires 'initialize' before '" +
                    std::string{cmd} + "'");
      return;
    }

    bool handled = false;
    HandleQueryCommand(env, cmd, params_json, handled);
    if (handled) return;
    HandleStatsAndCatalogCommand(env, cmd, handled);
    if (handled) return;
    HandlePromptCommand(env, cmd, params_json, handled);
    if (handled) return;
    HandleModelCommand(env, cmd, params_json, handled);
    if (handled) return;
    HandlePolicyCommand(env, cmd, params_json, handled);
    if (handled) return;
    HandleMcpAndResourcesCommand(env, cmd, params_json, handled);
    if (handled) return;
    HandleResourceTrustCommand(env, cmd, params_json, handled);
    if (handled) return;
    HandleRuntimeControlCommand(env, cmd, params_json, handled);
    if (handled) return;
    HandleAsyncOpsCommand(env, cmd, params_json, handled);
    if (handled) return;
    HandleSessionNavCommand(env, cmd, params_json, handled);
    if (handled) return;
    HandleSessionIoCommand(env, cmd, params_json, handled);
    if (handled) return;

    SendError(env.id, cmd, pike::ErrorCode::kInvalidArgument,
              "unsupported Host Protocol command '" + std::string{cmd} + "'");
  }

  void HandleLine(std::string_view line) {
    if (shutdown_requested) return;
    host_wire::EnvelopeWire env{};
    if (const auto st = pike::json::FromJsonString(
            line, env, host_wire::kStrictDecodePolicy);
        !st.has_value()) {
      SendError(std::nullopt, "parse", st.error());
      return;
    }
    if (env.type == "request") {
      const auto weak = lifetime.Weak();
      const bool prev_defer = defer_async_emits;
      defer_async_emits = true;
      HandleRequest(env);
      if (!weak.Alive()) return;
      defer_async_emits = prev_defer;
      if (!defer_async_emits) {
        FlushDeferredEmits();
        if (!weak.Alive()) return;
        NotifyIfIdle();
      }
    } else if (env.type == "host_response") {
      HandleHostResponse(env);
    } else {
      SendError(env.id, env.type, pike::ErrorCode::kInvalidArgument,
                "unsupported inbound frame type '" + env.type +
                    "' (expected 'request' or 'host_response')");
    }
  }

  void RequestShutdown() {
    if (shutdown_requested) return;
    shutdown_requested = true;
    const auto weak = lifetime.Weak();
    CancelAllPendingAuthRefreshes(/*emit_events=*/true, "interrupted");
    if (!weak.Alive()) return;
    (void)channel.Submit(pike::session::SessionCommand{
        pike::session::InterruptRun{.clear_user_queue = true}});
    if (!weak.Alive()) return;
    (void)channel.Submit(
        pike::session::SessionCommand{pike::session::AbortUserBash{}});
    if (!weak.Alive()) return;
    NotifyIfIdle();
  }

  pike::frontend::SessionChannel& channel;
  OutputLineFn write_line{};
  ForkSessionFn fork_session_handler{};
  pike::LifetimeOwner<Impl> lifetime;
  bool initialized{false};
  bool started{false};
  bool shutdown_requested{false};
  bool emitting{false};
  bool defer_async_emits{false};
  std::vector<std::string> deferred_emits{};
  pike::frontend::HistoryProjection initial_projection{
      pike::frontend::HistoryProjection::kFull};
  std::uint64_t next_host_request_seq{0};
  std::uint64_t next_async_seq{0};
  std::vector<PendingAsyncRequest> pending_user_bash{};
  std::vector<PendingAsyncRequest> pending_compacts{};
  std::unordered_map<std::string, std::shared_ptr<PendingHostRequest>>
      pending_host_requests{};
  std::unordered_map<std::string, std::string> interaction_to_host_req{};
  std::function<void()> on_idle{};
  // Declared LAST so reverse destruction unsubscribes before clearing state.
  pike::session::ReadModelSubscription subscription{};
};

HostSessionEndpoint::HostSessionEndpoint(
    pike::frontend::SessionChannel& channel, OutputLineFn write_line)
    : impl_(std::make_unique<Impl>(channel, std::move(write_line))) {}

HostSessionEndpoint::~HostSessionEndpoint() = default;

void HostSessionEndpoint::Start(pike::frontend::HistoryProjection projection) {
  impl_->Start(projection);
}

void HostSessionEndpoint::HandleLine(std::string_view line) {
  impl_->HandleLine(line);
}

pike::AsyncOp HostSessionEndpoint::RequestMcpAuthRefresh(
    const pike::tools::McpAuthRefreshRequest& request,
    std::move_only_function<
        void(pike::Result<pike::tools::McpAuthRefreshResponse>)>
        on_complete) {
  return impl_->RequestMcpAuthRefresh(request, std::move(on_complete));
}

void HostSessionEndpoint::RequestShutdown() { impl_->RequestShutdown(); }

bool HostSessionEndpoint::IsIdle() const noexcept { return impl_->IsIdle(); }

void HostSessionEndpoint::SetOnIdle(std::function<void()> cb) {
  impl_->on_idle = std::move(cb);
}

void HostSessionEndpoint::SetForkSessionHandler(ForkSessionFn handler) {
  impl_->fork_session_handler = std::move(handler);
}

// ---- `pike --mode host` stdio runner ----

namespace host_detail {

class StdioHostRunner {
 public:
  explicit StdioHostRunner(pike::frontend::SessionChannel& ch)
      : channel_(ch),
        loop_(ch.Loop()),
        done_op_(loop_.CreateOp()),
        writer_(
            loop_, STDOUT_FILENO,
            [this]() {
              if (stdin_eof_ && endpoint_ && endpoint_->IsIdle()) {
                loop_.Complete(done_op_);
              }
            },
            [this](std::string_view msg) {
              write_failed_ = true;
              detail::EmitErr("Error: failed to write stdout: " +
                              std::string{msg});
              if (endpoint_) endpoint_->RequestShutdown();
              loop_.Complete(done_op_);
            }),
        endpoint_(std::make_unique<HostSessionEndpoint>(
            channel_, [this](std::string_view line) {
              if (!write_failed_) writer_.WriteLine(line);
            })) {
    endpoint_->SetOnIdle([this]() {
      if (stdin_eof_ && !writer_.HasPending()) {
        loop_.Complete(done_op_);
      }
    });
  }

  ~StdioHostRunner() {
    if (stdin_registered_) {
      (void)loop_.RemoveFd(STDIN_FILENO);
      stdin_registered_ = false;
    }
    endpoint_.reset();
  }
  StdioHostRunner(const StdioHostRunner&) = delete;
  StdioHostRunner& operator=(const StdioHostRunner&) = delete;
  StdioHostRunner(StdioHostRunner&&) = delete;
  StdioHostRunner& operator=(StdioHostRunner&&) = delete;

  [[nodiscard]] HostSessionEndpoint* Endpoint() noexcept {
    return endpoint_.get();
  }

  int Run() {
    if (writer_.Failed()) {
      detail::EmitErr("Error: failed to initialize stdout: " +
                      writer_.InitError());
      return 1;
    }
    if (!SetupStdin()) {
      return 1;
    }
    if (!stdin_registered_) {
      ScheduleBufferedStdin();
    }
    if (!loop_.IsComplete(done_op_)) {
      (void)loop_.RunUntil(done_op_,
                           pike::EventLoop::Now() + std::chrono::hours{24});
    }
    return write_failed_ ? 1 : 0;
  }

 private:
  void FlushTrailing() {
    std::string_view pending = stdin_framer_.PendingInboundView();
    if (!pending.empty() && pending.back() == '\r') pending.remove_suffix(1);
    if (!pending.empty()) {
      const std::string line{pending};
      stdin_framer_.ClearInbound();
      if (!write_failed_) endpoint_->HandleLine(line);
    }
  }

  void OnStdinEof() {
    if (stdin_eof_) return;
    stdin_eof_ = true;
    if (stdin_registered_) {
      (void)loop_.RemoveFd(STDIN_FILENO);
      stdin_registered_ = false;
    }
    endpoint_->RequestShutdown();
    if (endpoint_->IsIdle() && !writer_.HasPending()) {
      loop_.Complete(done_op_);
    }
  }

  void PumpStdin() {
    std::array<char, 16384> buf{};
    for (;;) {
      const ssize_t n = ::read(STDIN_FILENO, buf.data(), buf.size());
      if (n > 0) {
        const auto st = stdin_framer_.Feed(
            std::string_view{buf.data(), static_cast<std::size_t>(n)},
            [this](std::string_view line) {
              if (!write_failed_) endpoint_->HandleLine(line);
            });
        if (!st.has_value()) {
          write_failed_ = true;
          detail::EmitErr("Error: stdin framing failed: " + st.error().message);
          endpoint_->RequestShutdown();
          loop_.Complete(done_op_);
          return;
        }
        if (write_failed_) return;
        continue;
      }
      if (n == 0) {
        FlushTrailing();
        OnStdinEof();
        return;
      }
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return;
      OnStdinEof();
      return;
    }
  }

  bool SetupStdin() {
    struct stat stdin_st{};
    if (::fstat(STDIN_FILENO, &stdin_st) != 0) {
      detail::EmitErr(std::string{"Error: fstat(stdin) failed: "} +
                      std::strerror(errno));
      return false;
    }
    if (S_ISREG(stdin_st.st_mode)) return true;
    if (const auto nb = detail::EnableNonBlockingFd(STDIN_FILENO, "stdin");
        !nb.has_value()) {
      detail::EmitErr("Error: failed to initialize stdin: " +
                      nb.error().message);
      return false;
    }
    const auto reg = loop_.RegisterFd(
        STDIN_FILENO, EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR,
        [this](std::uint32_t ev) {
          if ((ev & EPOLLIN) != 0U) {
            PumpStdin();
            if (stdin_eof_ || write_failed_) return;
          }
          if ((ev & (EPOLLHUP | EPOLLRDHUP | EPOLLERR)) != 0U) {
            OnStdinEof();
          }
        });
    if (reg.has_value()) {
      stdin_registered_ = true;
      return true;
    }
    if (reg.error().sys_or_http_code == EPERM) return true;
    detail::EmitErr("Error: failed to monitor stdin: " + reg.error().message);
    return false;
  }

  void ScheduleBufferedStdin() {
    if (auto all = detail::ReadAllFromFd(STDIN_FILENO, "stdin");
        all.has_value()) {
      buffered_stdin_ = std::move(*all);
    } else {
      detail::EmitErr("Error: " + all.error().message);
      write_failed_ = true;
    }
    (void)loop_.ScheduleTimer(pike::EventLoop::Now(), [this]() {
      if (!write_failed_) {
        (void)stdin_framer_.Feed(buffered_stdin_,
                                 [this](std::string_view line) {
                                   if (!write_failed_) {
                                     endpoint_->HandleLine(line);
                                   }
                                 });
        FlushTrailing();
        OnStdinEof();
      } else {
        loop_.Complete(done_op_);
      }
    });
  }

  pike::frontend::SessionChannel& channel_;
  pike::EventLoop& loop_;
  pike::OpId done_op_{0};
  bool stdin_eof_{false};
  bool write_failed_{false};
  bool stdin_registered_{false};
  std::string buffered_stdin_{};
  pike::PipeFramer stdin_framer_{pike::PipeFramerLimits{
      .max_inbound_line_bytes = std::numeric_limits<std::size_t>::max(),
      .max_outbound_bytes = std::numeric_limits<std::size_t>::max(),
      .skip_empty_lines = true,
  }};
  detail::StdoutLineWriter writer_;
  std::unique_ptr<HostSessionEndpoint> endpoint_;
};

}  // namespace host_detail

int RunHostMode(const HostOptions& options) {
  detail::IgnoreSigpipe();

  struct AuthRouter {
    HostSessionEndpoint* endpoint{nullptr};
  };
  auto router = std::make_shared<AuthRouter>();
  pike::tools::McpAuthRefreshCallback auth_cb =
      [router](const pike::tools::McpAuthRefreshRequest& req,
               std::move_only_function<void(
                   pike::Result<pike::tools::McpAuthRefreshResponse>)>
                   cb) -> pike::AsyncOp {
    if (router->endpoint == nullptr) {
      if (cb) {
        cb(pike::Fail(pike::ErrorCode::kCancelled,
                      "host endpoint not initialized"));
      }
      return {};
    }
    return router->endpoint->RequestMcpAuthRefresh(req, std::move(cb));
  };

  pike::frontend::SessionChannel::Options base{};
  base.async_mcp_startup = true;
  base.prepare_exec_catalog = false;
  auto ch_res = pike::frontend::OpenSessionChannelFromSpec(
      options.spec, base, {}, std::move(auth_cb));
  if (!ch_res.has_value()) {
    detail::EmitErr(pike::FormatError(ch_res.error()));
    return 2;
  }
  host_detail::StdioHostRunner runner{**ch_res};
  router->endpoint = runner.Endpoint();
  const int rc = runner.Run();
  router->endpoint = nullptr;
  return rc;
}

}  // namespace pike::cli
