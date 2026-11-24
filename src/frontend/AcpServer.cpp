#include "pike/frontend/AcpServer.hpp"

#include "pike/ai/StreamEvent.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PolicyGate.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <fcntl.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::frontend {

namespace acp_wire {

struct AgentInfoWire {
  std::string name{"pike"};
  std::string version{"0.1.0"};
};

struct PromptCapabilitiesWire {
  bool image{true};
};

struct AgentCapabilitiesWire {
  bool loadSession{true};
  PromptCapabilitiesWire promptCapabilities{};
};

struct InitializeResultWire {
  int protocolVersion{1};
  AgentInfoWire agentInfo{};
  AgentCapabilitiesWire agentCapabilities{};
};

struct AcpModelEntryWire {
  std::string modelId{};
  std::string name{};
  std::string provider{};
};

struct AcpModelsStateWire {
  std::string currentModelId{};
  std::vector<AcpModelEntryWire> availableModels{};
};

struct SessionNewParamsWire {
  std::optional<std::string> cwd{};
  glz::raw_json mcpServers{};
};

struct SessionLoadParamsWire {
  std::optional<std::string> sessionId{};
  std::optional<std::string> cwd{};
  std::optional<bool> replayHistory{};
};

struct SessionOpenResultWire {
  std::string sessionId{};
  AcpModelsStateWire models{};
};

struct PromptBlockWire {
  std::string type{};
  std::optional<std::string> text{};
  std::optional<std::string> data{};
  std::optional<std::string> mimeType{};
  std::optional<std::string> mime_type{};
};

struct SessionPromptParamsWire {
  std::optional<std::string> sessionId{};
  glz::raw_json prompt{};
};

struct SessionPromptResultWire {
  std::string stopReason{};
  std::optional<std::string> errorMessage{};
};

struct SessionCancelParamsWire {
  std::optional<std::string> sessionId{};
};

struct SessionSetModelParamsWire {
  std::optional<std::string> sessionId{};
  std::optional<std::string> modelId{};
  std::optional<std::string> model{};
};

struct SessionSetThinkingParamsWire {
  std::optional<std::string> sessionId{};
  std::optional<std::string> thinkingLevel{};
  std::optional<std::string> level{};
};

struct SessionUndoParamsWire {
  std::optional<std::string> sessionId{};
  std::optional<bool> restoreWorkspace{};
};

struct ResolvePermissionParamsWire {
  std::optional<std::string> sessionId{};
  std::optional<std::string> approvalId{};
  std::optional<std::string> optionId{};
};

struct TextContentWire {
  std::string type{"text"};
  std::string text{};
};

struct ChunkUpdateWire {
  std::string sessionUpdate{};
  TextContentWire content{};
};

struct ToolCallUpdateWire {
  std::string sessionUpdate{};
  std::string toolCallId{};
  std::optional<std::string> title{};
  std::optional<std::string> rawInput{};
  std::string status{};
  std::optional<std::vector<TextContentWire>> content{};
};

struct SubagentUpdateWire {
  std::string sessionUpdate{"subagent_update"};
  std::string agentId{};
  std::string role{};
  std::string status{};
  std::optional<std::string> worktreePath{};
  std::optional<std::string> summary{};
};

struct SessionUpdateParamsWire {
  std::string sessionId{};
  glz::raw_json update{};
};

struct PermissionOptionWire {
  std::string optionId{};
  std::string name{};
  std::string kind{};
};

struct PermissionToolCallWire {
  std::string toolCallId{};
  std::string title{};
  std::string toolName{};
  std::string riskCategory{};
  std::string reason{};
};

struct RequestPermissionParamsWire {
  std::string sessionId{};
  std::string approvalId{};
  PermissionToolCallWire toolCall{};
  std::vector<PermissionOptionWire> options{};
};

struct JsonRpcErrorBodyWire {
  int code{-32603};
  std::string message{};
};

struct JsonRpcResponseWire {
  std::string jsonrpc{"2.0"};
  glz::raw_json id{};
  glz::raw_json result{};
};

struct JsonRpcErrorResponseWire {
  std::string jsonrpc{"2.0"};
  glz::raw_json id{"null"};
  JsonRpcErrorBodyWire error{};
};

struct JsonRpcNotificationWire {
  std::string jsonrpc{"2.0"};
  std::string method{};
  glz::raw_json params{};
};

struct JsonRpcServerRequestWire {
  std::string jsonrpc{"2.0"};
  std::string id{};
  std::string method{};
  glz::raw_json params{};
};

struct RpcEnvelopeWire {
  std::optional<std::string> jsonrpc{};
  glz::raw_json id{};
  std::optional<std::string> method{};
  glz::raw_json params{};
  glz::raw_json result{};
  glz::raw_json error{};
};

}  // namespace acp_wire

namespace {

using namespace acp_wire;
constexpr glz::opts kLenient{.error_on_unknown_keys = false};

constexpr int kJsonRpcParseError = -32700;
constexpr int kJsonRpcInvalidRequest = -32600;
constexpr int kJsonRpcMethodNotFound = -32601;
constexpr int kJsonRpcInvalidParams = -32602;
constexpr int kJsonRpcInternalError = -32603;

std::string MapAcpStopReason(pike::session::RunOutcome outcome,
                             pike::ai::FinishReason finish_reason) {
  switch (outcome) {
    case pike::session::RunOutcome::kAborted:
      return "cancelled";
    case pike::session::RunOutcome::kError:
      return "error";
    case pike::session::RunOutcome::kCompleted:
      return finish_reason == pike::ai::FinishReason::kLength ? "max_tokens"
                                                              : "end_turn";
  }
  return "end_turn";
}

std::string MapSubagentStatus(pike::session::SubagentLifecycle status) {
  switch (status) {
    case pike::session::SubagentLifecycle::kRunning:
      return "running";
    case pike::session::SubagentLifecycle::kCompleted:
      return "completed";
    case pike::session::SubagentLifecycle::kAborted:
      return "cancelled";
    case pike::session::SubagentLifecycle::kError:
      return "failed";
  }
  return "running";
}

pike::session::ApprovalDecision MapPermissionOption(std::string_view option) {
  if (option == "allow_once" || option == "approve_once" || option == "allow") {
    return pike::session::ApprovalDecision::kApproveOnce;
  }
  if (option == "allow_always" || option == "approve_session" ||
      option == "always") {
    return pike::session::ApprovalDecision::kApproveForSession;
  }
  return pike::session::ApprovalDecision::kReject;
}

}  // namespace

struct AcpServer::Impl {
  struct PendingPermissionReq {
    std::string session_id{};
    std::string approval_id{};
  };

  struct AttachedSession {
    std::string session_id{};
    pike::session::SessionCoordinator* coordinator{nullptr};
    pike::session::ReadModelSubscription sub{};
    std::optional<std::string> pending_prompt_rpc_id{};
  };

  pike::session::WorkspaceEngine& engine;
  std::vector<pike::ai::ModelInfo> available_models;
  OutputCallback output;
  std::unordered_map<std::string, std::unique_ptr<AttachedSession>> attached{};
  std::unordered_map<std::string, PendingPermissionReq> pending_permissions{};
  std::uint64_t next_server_req_seq{1};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};

  Impl(pike::session::WorkspaceEngine& eng,
       std::vector<pike::ai::ModelInfo> models, OutputCallback out_cb)
      : engine(eng),
        available_models(std::move(models)),
        output(std::move(out_cb)) {}

  ~Impl() {
    *alive = false;
    attached.clear();
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  void EmitLine(const std::string& json) {
    if (output) {
      output(json);
    }
  }

  void SendResult(std::string_view raw_id, std::string raw_result_json) {
    if (raw_id.empty()) {
      return;
    }
    JsonRpcResponseWire resp;
    resp.id.str = std::string{raw_id};
    resp.result.str = std::move(raw_result_json);
    EmitLine(glz::write_json(resp).value_or("{}"));
  }

  void SendError(std::string_view raw_id, int code, std::string message) {
    JsonRpcErrorResponseWire resp;
    resp.id.str = raw_id.empty() ? std::string{"null"} : std::string{raw_id};
    resp.error =
        JsonRpcErrorBodyWire{.code = code, .message = std::move(message)};
    EmitLine(glz::write_json(resp).value_or("{}"));
  }

  void SendSessionUpdate(std::string_view session_id, std::string update_json) {
    SessionUpdateParamsWire params;
    params.sessionId = std::string{session_id};
    params.update.str = std::move(update_json);
    JsonRpcNotificationWire notif;
    notif.method = "session/update";
    notif.params.str = glz::write_json(params).value_or("{}");
    EmitLine(glz::write_json(notif).value_or("{}"));
  }

  AcpModelsStateWire BuildModelsState(
      const pike::session::ReadModelBase& snap) const {
    AcpModelsStateWire state;
    state.currentModelId = snap.model;
    for (const pike::ai::ModelInfo& m : available_models) {
      const std::string full_id =
          m.provider.empty() ? m.id : (m.provider + "/" + m.id);
      state.availableModels.push_back(AcpModelEntryWire{
          .modelId = full_id,
          .name = m.name.empty() ? m.id : m.name,
          .provider = m.provider,
      });
    }
    return state;
  }

  void ReplayHistoryUpdates(std::string_view session_id,
                            const pike::session::ReadModelBase& snap) {
    using namespace pike::session;
    for (const pike::session::ReadRecord* entry :
         pike::session::ActiveLineageRecords(snap)) {
      if (entry == nullptr) {
        continue;
      }
      std::visit(
          [this, session_id](const auto& rec) {
            using T = std::decay_t<decltype(rec)>;
            if constexpr (std::is_same_v<T, UserPromptRecord>) {
              if (!rec.text.empty()) {
                SendSessionUpdate(
                    session_id,
                    glz::write_json(
                        ChunkUpdateWire{.sessionUpdate = "user_message_chunk",
                                        .content = {.text = rec.text}})
                        .value_or("{}"));
              }
            } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
              if (!rec.reasoning.empty()) {
                SendSessionUpdate(
                    session_id,
                    glz::write_json(
                        ChunkUpdateWire{.sessionUpdate = "agent_thought_chunk",
                                        .content = {.text = rec.reasoning}})
                        .value_or("{}"));
              }
              if (!rec.text.empty()) {
                SendSessionUpdate(
                    session_id,
                    glz::write_json(
                        ChunkUpdateWire{.sessionUpdate = "agent_message_chunk",
                                        .content = {.text = rec.text}})
                        .value_or("{}"));
              }
              for (const ToolCallRecord& tc : rec.tool_calls) {
                SendSessionUpdate(
                    session_id,
                    glz::write_json(
                        ToolCallUpdateWire{.sessionUpdate = "tool_call",
                                           .toolCallId = tc.id,
                                           .title = tc.name,
                                           .rawInput = tc.arguments,
                                           .status = "completed"})
                        .value_or("{}"));
              }
            } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
              SendSessionUpdate(
                  session_id,
                  glz::write_json(
                      ToolCallUpdateWire{
                          .sessionUpdate = "tool_call_update",
                          .toolCallId = rec.tool_call_id,
                          .status = rec.success ? "completed" : "failed",
                          .content =
                              std::vector<TextContentWire>{
                                  {.text = rec.content}}})
                      .value_or("{}"));
            } else if constexpr (std::is_same_v<T, SubagentExecutionRecord>) {
              SendSessionUpdate(
                  session_id,
                  glz::write_json(
                      SubagentUpdateWire{
                          .agentId = rec.child_session_id,
                          .role = rec.agent_role,
                          .status = rec.success ? "completed" : "failed",
                          .summary = rec.result_summary})
                      .value_or("{}"));
            } else if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                                 std::is_same_v<T, RuntimeContextDeltaRecord> ||
                                 std::is_same_v<T, UserBashRecord> ||
                                 std::is_same_v<T, ModelChangeRecord> ||
                                 std::is_same_v<T, ThinkingLevelChangeRecord> ||
                                 std::is_same_v<T, UsageRecord> ||
                                 std::is_same_v<T, BranchSummaryRecord> ||
                                 std::is_same_v<T, CompactionBoundaryRecord> ||
                                 std::is_same_v<T, LabelRecord> ||
                                 std::is_same_v<T, SessionInfoRecord> ||
                                 std::is_same_v<T, CheckpointRecord>) {
              // Non-replay bookkeeping records.
            } else {
              static_assert(kAlwaysFalse<T>, "unhandled record replay");
            }
          },
          entry->record);
    }
  }

  void HandleSessionPatch(AttachedSession& sess,
                          const pike::session::ReadModelPatch& patch) {
    using namespace pike::session;
    const std::string sid = sess.session_id;
    std::visit(
        [this, &sess, &sid](const auto& p) {
          using T = std::decay_t<decltype(p)>;
          if constexpr (std::is_same_v<T, AssistantTextDelta>) {
            SendSessionUpdate(
                sid, glz::write_json(
                         ChunkUpdateWire{.sessionUpdate = "agent_message_chunk",
                                         .content = {.text = p.text}})
                         .value_or("{}"));
          } else if constexpr (std::is_same_v<T, AssistantReasoningDelta>) {
            SendSessionUpdate(
                sid, glz::write_json(
                         ChunkUpdateWire{.sessionUpdate = "agent_thought_chunk",
                                         .content = {.text = p.text}})
                         .value_or("{}"));
          } else if constexpr (std::is_same_v<T, ToolStarted>) {
            SendSessionUpdate(
                sid, glz::write_json(
                         ToolCallUpdateWire{.sessionUpdate = "tool_call",
                                            .toolCallId = p.tool.tool_call_id,
                                            .title = p.tool.tool_name,
                                            .rawInput = p.tool.arguments_json,
                                            .status = "in_progress"})
                         .value_or("{}"));
          } else if constexpr (std::is_same_v<T, ToolOutputDelta>) {
            SendSessionUpdate(
                sid, glz::write_json(
                         ToolCallUpdateWire{.sessionUpdate = "tool_call_update",
                                            .toolCallId = p.tool_call_id,
                                            .status = "in_progress",
                                            .content =
                                                std::vector<TextContentWire>{
                                                    {.text = p.text}}})
                         .value_or("{}"));
          } else if constexpr (std::is_same_v<T, ToolCompleted>) {
            if (const auto* exec =
                    std::get_if<ToolExecutionRecord>(&p.record)) {
              SendSessionUpdate(
                  sid, glz::write_json(
                           ToolCallUpdateWire{
                               .sessionUpdate = "tool_call_update",
                               .toolCallId = p.tool_call_id,
                               .status = exec->success ? "completed" : "failed",
                               .content =
                                   std::vector<TextContentWire>{
                                       {.text = exec->content}}})
                           .value_or("{}"));
            }
          } else if constexpr (std::is_same_v<T, SubagentStateChanged>) {
            SendSessionUpdate(
                sid,
                glz::write_json(
                    SubagentUpdateWire{
                        .agentId = p.subagent.agent_id,
                        .role = p.subagent.role,
                        .status = MapSubagentStatus(p.subagent.status),
                        .worktreePath =
                            p.subagent.worktree_path.empty()
                                ? std::nullopt
                                : std::optional<
                                      std::string>{p.subagent.worktree_path},
                        .summary =
                            p.subagent.result_summary.empty()
                                ? std::nullopt
                                : std::optional<
                                      std::string>{p.subagent.result_summary}})
                    .value_or("{}"));
          } else if constexpr (std::is_same_v<T, ApprovalRequested>) {
            const std::string req_id =
                "\"perm-" + std::to_string(next_server_req_seq++) + "\"";
            const std::string bare_id = req_id.substr(1, req_id.size() - 2);
            pending_permissions.insert_or_assign(
                bare_id, PendingPermissionReq{
                             .session_id = sid,
                             .approval_id = p.approval.approval_id,
                         });
            RequestPermissionParamsWire perm_params{
                .sessionId = sid,
                .approvalId = p.approval.approval_id,
                .toolCall =
                    PermissionToolCallWire{
                        .toolCallId = p.approval.tool_call_id,
                        .title = p.approval.summary,
                        .toolName = p.approval.tool_name,
                        .riskCategory = p.approval.risk_category,
                        .reason = p.approval.reason,
                    },
                .options =
                    {
                        {.optionId = "allow_once",
                         .name = "Approve once",
                         .kind = "allow_once"},
                        {.optionId = "allow_always",
                         .name = "Always allow in session",
                         .kind = "allow_always"},
                        {.optionId = "reject_once",
                         .name = "Reject",
                         .kind = "reject_once"},
                    },
            };
            JsonRpcServerRequestWire srv_req{
                .id = bare_id,
                .method = "session/request_permission",
            };
            srv_req.params.str = glz::write_json(perm_params).value_or("{}");
            EmitLine(glz::write_json(srv_req).value_or("{}"));
          } else if constexpr (std::is_same_v<T, RunFinished>) {
            if (sess.pending_prompt_rpc_id.has_value()) {
              const std::string rpc_id = std::move(*sess.pending_prompt_rpc_id);
              sess.pending_prompt_rpc_id.reset();
              SessionPromptResultWire res{
                  .stopReason = MapAcpStopReason(p.outcome, p.finish_reason),
              };
              if (p.outcome == RunOutcome::kError && !p.error_message.empty()) {
                res.errorMessage = p.error_message;
              }
              SendResult(rpc_id, glz::write_json(res).value_or("{}"));
            }
          } else if constexpr (std::is_same_v<T, PromptAdmitted> ||
                               std::is_same_v<T, QueuedPromptsChanged> ||
                               std::is_same_v<T, RecordAppended> ||
                               std::is_same_v<T, ToolPhaseChanged> ||
                               std::is_same_v<T, UserBashOutputDelta> ||
                               std::is_same_v<T, BranchSwitched> ||
                               std::is_same_v<T, InterruptRequested> ||
                               std::is_same_v<T, RecoveryRetryScheduled> ||
                               std::is_same_v<T, RecoveryRetryCountdown> ||
                               std::is_same_v<T, RecoveryRetryStarted> ||
                               std::is_same_v<T, CompactionStarted> ||
                               std::is_same_v<T, CompactionFinished> ||
                               std::is_same_v<T, SessionSettingsChanged> ||
                               std::is_same_v<T, SessionReplaced> ||
                               std::is_same_v<T, SessionExported> ||
                               std::is_same_v<T, ResourcesReloaded> ||
                               std::is_same_v<T, McpStateUpdated> ||
                               std::is_same_v<T, ApprovalResolved> ||
                               std::is_same_v<T, BackgroundProcessesUpdated> ||
                               std::is_same_v<T, WorkspaceRestored> ||
                               std::is_same_v<T, SessionClosed>) {
            // Internal state transitions already projected into ReadModelBase.
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled ACP patch");
          }
        },
        patch.payload);
  }

  AttachedSession* EnsureAttached(
      const std::string& session_id,
      pike::session::SessionCoordinator* coordinator) {
    if (const auto it = attached.find(session_id); it != attached.end()) {
      return it->second.get();
    }
    auto entry = std::make_unique<AttachedSession>();
    entry->session_id = session_id;
    entry->coordinator = coordinator;
    AttachedSession* raw = entry.get();
    const std::shared_ptr<bool> alive_ref = alive;
    entry->sub = coordinator->Subscribe(
        256, [this, alive_ref, raw](const pike::session::ReadModelEvent& ev) {
          if (!*alive_ref) {
            return;
          }
          if (const auto* patch =
                  std::get_if<pike::session::ReadModelPatch>(&ev)) {
            HandleSessionPatch(*raw, *patch);
          }
        });
    attached.emplace(session_id, std::move(entry));
    return raw;
  }

  AttachedSession* ResolveSession(std::string_view session_id) {
    if (session_id.empty()) {
      return nullptr;
    }
    if (const auto it = attached.find(std::string{session_id});
        it != attached.end()) {
      return it->second.get();
    }
    if (auto* coord = engine.GetSession(session_id); coord != nullptr) {
      return EnsureAttached(std::string{session_id}, coord);
    }
    return nullptr;
  }

  void HandleClientResponse(const RpcEnvelopeWire& env) {
    if (env.id.str.empty()) {
      return;
    }
    std::string req_id = env.id.str;
    if (req_id.size() >= 2 && req_id.front() == '"' && req_id.back() == '"') {
      req_id = req_id.substr(1, req_id.size() - 2);
    }
    const auto it = pending_permissions.find(req_id);
    if (it == pending_permissions.end()) {
      return;
    }
    const PendingPermissionReq pending = it->second;
    pending_permissions.erase(it);

    std::string option_id = "reject_once";
    if (!env.result.str.empty()) {
      glz::generic doc{};
      if (!glz::read<kLenient>(doc, env.result.str) && doc.is_object()) {
        if (doc.contains("optionId") && doc["optionId"].is_string()) {
          option_id = doc["optionId"].get<std::string>();
        } else if (doc.contains("outcome") && doc["outcome"].is_object()) {
          const auto& out_obj = doc["outcome"];
          if (out_obj.contains("optionId") && out_obj["optionId"].is_string()) {
            option_id = out_obj["optionId"].get<std::string>();
          } else if (out_obj.contains("outcome") &&
                     out_obj["outcome"].is_string() &&
                     out_obj["outcome"].get<std::string>() == "cancelled") {
            option_id = "reject_once";
          }
        }
      }
    }
    if (AttachedSession* sess = ResolveSession(pending.session_id);
        sess != nullptr && sess->coordinator != nullptr) {
      (void)sess->coordinator->Submit(
          pike::session::SessionCommand{pike::session::ResolveApproval{
              .approval_id = pending.approval_id,
              .decision = MapPermissionOption(option_id),
          }});
    }
  }

  void HandleSessionNew(std::string_view id, std::string_view params_json) {
    SessionNewParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      SendError(id, kJsonRpcInvalidParams, "invalid session/new params");
      return;
    }
    pike::session::SessionOpenSpec spec = pike::session::SessionOpenSpec::New();
    const std::string cwd = params.cwd.value_or("");
    if (!cwd.empty()) {
      spec.cwd = cwd;
    }
    auto opened = engine.OpenSession(std::move(spec));
    if (!opened.has_value()) {
      SendError(id, kJsonRpcInternalError, opened.error().message);
      return;
    }
    const pike::session::ReadModelBase snap = (*opened)->Snapshot();
    (void)EnsureAttached(snap.session_id, *opened);
    SessionOpenResultWire res{
        .sessionId = snap.session_id,
        .models = BuildModelsState(snap),
    };
    SendResult(id, glz::write_json(res).value_or("{}"));
  }

  void HandleSessionLoad(std::string_view id, std::string_view params_json) {
    SessionLoadParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      SendError(id, kJsonRpcInvalidParams,
                "session/load requires non-empty sessionId");
      return;
    }
    const std::string sid = params.sessionId.value_or("");
    if (sid.empty()) {
      SendError(id, kJsonRpcInvalidParams,
                "session/load requires non-empty sessionId");
      return;
    }
    pike::session::SessionOpenSpec spec =
        pike::session::SessionOpenSpec::Open(sid);
    const std::string cwd = params.cwd.value_or("");
    if (!cwd.empty()) {
      spec.cwd = cwd;
    }
    auto opened = engine.OpenSession(std::move(spec));
    if (!opened.has_value()) {
      SendError(id, kJsonRpcInvalidParams, opened.error().message);
      return;
    }
    const pike::session::ReadModelBase snap = (*opened)->Snapshot();
    (void)EnsureAttached(snap.session_id, *opened);
    if (params.replayHistory.value_or(true)) {
      ReplayHistoryUpdates(snap.session_id, snap);
    }
    SessionOpenResultWire res{
        .sessionId = snap.session_id,
        .models = BuildModelsState(snap),
    };
    SendResult(id, glz::write_json(res).value_or("{}"));
  }

  static bool ParseAcpPromptPayload(std::string_view raw_prompt,
                                    std::string& prompt_text,
                                    std::vector<pike::ai::ImageBlock>& images) {
    if (raw_prompt.empty()) {
      return false;
    }
    if (raw_prompt.front() == '"') {
      std::string direct;
      if (glz::read_json(direct, raw_prompt)) {
        return false;
      }
      prompt_text = std::move(direct);
      return true;
    }
    std::vector<PromptBlockWire> blocks;
    if (glz::read<kLenient>(blocks, raw_prompt)) {
      return false;
    }
    for (const PromptBlockWire& blk : blocks) {
      if (blk.type == "text") {
        const std::string txt = blk.text.value_or("");
        if (!prompt_text.empty() && !txt.empty()) {
          prompt_text.push_back('\n');
        }
        prompt_text += txt;
      } else if (blk.type == "image") {
        const std::string data = blk.data.value_or("");
        if (!data.empty()) {
          const std::string mime =
              blk.mimeType.value_or(blk.mime_type.value_or("image/png"));
          images.push_back(
              pike::ai::ImageBlock{.data = data, .mime_type = mime});
        }
      }
    }
    return true;
  }

  void HandleSessionPrompt(std::string_view id, std::string_view params_json) {
    SessionPromptParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      SendError(id, kJsonRpcInvalidParams,
                "session/prompt requires sessionId and prompt");
      return;
    }
    const std::string sid = params.sessionId.value_or("");
    std::string prompt_text;
    std::vector<pike::ai::ImageBlock> images;
    if (sid.empty() ||
        !ParseAcpPromptPayload(params.prompt.str, prompt_text, images)) {
      SendError(id, kJsonRpcInvalidParams,
                "session/prompt requires sessionId and prompt array");
      return;
    }
    AttachedSession* sess = ResolveSession(sid);
    if (sess == nullptr || sess->coordinator == nullptr) {
      SendError(id, kJsonRpcInvalidParams, "unknown session '" + sid + "'");
      return;
    }
    if (!id.empty()) {
      sess->pending_prompt_rpc_id = std::string{id};
    }
    const auto st = sess->coordinator->Submit(
        pike::session::SessionCommand{pike::session::SubmitPrompt{
            .prompt = std::move(prompt_text),
            .images = std::move(images),
        }});
    if (!st.has_value()) {
      sess->pending_prompt_rpc_id.reset();
      SendError(id, kJsonRpcInvalidParams, st.error().message);
    }
  }

  void HandleSessionCancel(std::string_view id, std::string_view params_json) {
    SessionCancelParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      if (!id.empty()) {
        SendError(id, kJsonRpcInvalidParams,
                  "session/cancel requires sessionId");
      }
      return;
    }
    const std::string sid = params.sessionId.value_or("");
    if (sid.empty()) {
      if (!id.empty()) {
        SendError(id, kJsonRpcInvalidParams,
                  "session/cancel requires sessionId");
      }
      return;
    }
    AttachedSession* sess = ResolveSession(sid);
    if (sess == nullptr || sess->coordinator == nullptr) {
      if (!id.empty()) {
        SendError(id, kJsonRpcInvalidParams, "unknown session '" + sid + "'");
      }
      return;
    }
    (void)sess->coordinator->Submit(
        pike::session::SessionCommand{pike::session::InterruptRun{}});
    if (!id.empty()) {
      SendResult(id, "{}");
    }
  }

  void HandleSessionSetModel(std::string_view id,
                             std::string_view params_json) {
    SessionSetModelParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      SendError(id, kJsonRpcInvalidParams,
                "session/set_model requires sessionId and modelId");
      return;
    }
    const std::string sid = params.sessionId.value_or("");
    const std::string model =
        params.modelId.value_or(params.model.value_or(""));
    if (sid.empty() || model.empty()) {
      SendError(id, kJsonRpcInvalidParams,
                "session/set_model requires sessionId and modelId");
      return;
    }
    AttachedSession* sess = ResolveSession(sid);
    if (sess == nullptr || sess->coordinator == nullptr) {
      SendError(id, kJsonRpcInvalidParams, "unknown session '" + sid + "'");
      return;
    }
    const auto st = sess->coordinator->Submit(
        pike::session::SessionCommand{pike::session::SwitchModel{
            .model = model,
        }});
    if (!st.has_value()) {
      SendError(id, kJsonRpcInvalidParams, st.error().message);
      return;
    }
    SendResult(id,
               "{\"modelId\":\"" + sess->coordinator->Snapshot().model + "\"}");
  }

  void HandleSessionSetThinking(std::string_view id,
                                std::string_view params_json) {
    SessionSetThinkingParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      SendError(id, kJsonRpcInvalidParams,
                "session/set_thinking_level requires sessionId");
      return;
    }
    const std::string sid = params.sessionId.value_or("");
    if (sid.empty()) {
      SendError(id, kJsonRpcInvalidParams,
                "session/set_thinking_level requires sessionId");
      return;
    }
    const std::string raw_lvl =
        params.thinkingLevel.value_or(params.level.value_or(""));
    const auto parsed = pike::ai::ParseThinkingLevel(raw_lvl);
    if (!parsed.has_value()) {
      SendError(id, kJsonRpcInvalidParams,
                "invalid thinkingLevel '" + raw_lvl + "'");
      return;
    }
    AttachedSession* sess = ResolveSession(sid);
    if (sess == nullptr || sess->coordinator == nullptr) {
      SendError(id, kJsonRpcInvalidParams, "unknown session '" + sid + "'");
      return;
    }
    const auto st = sess->coordinator->Submit(pike::session::SessionCommand{
        pike::session::SetThinkingLevel{.level = *parsed}});
    if (!st.has_value()) {
      SendError(id, kJsonRpcInvalidParams, st.error().message);
      return;
    }
    SendResult(id, "{\"thinkingLevel\":\"" +
                       sess->coordinator->Snapshot().thinking_level + "\"}");
  }

  void HandleSessionUndo(std::string_view id, std::string_view params_json) {
    SessionUndoParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      SendError(id, kJsonRpcInvalidParams, "session/undo requires sessionId");
      return;
    }
    const std::string sid = params.sessionId.value_or("");
    if (sid.empty()) {
      SendError(id, kJsonRpcInvalidParams, "session/undo requires sessionId");
      return;
    }
    AttachedSession* sess = ResolveSession(sid);
    if (sess == nullptr || sess->coordinator == nullptr) {
      SendError(id, kJsonRpcInvalidParams, "unknown session '" + sid + "'");
      return;
    }
    const auto st = sess->coordinator->Submit(
        pike::session::SessionCommand{pike::session::UndoLastTurn{
            .restore_workspace = params.restoreWorkspace.value_or(true)}});
    if (!st.has_value()) {
      SendError(id, kJsonRpcInvalidParams, st.error().message);
      return;
    }
    SendResult(id, "{\"activeCursor\":\"" +
                       sess->coordinator->Snapshot().active_cursor + "\"}");
  }

  void HandleResolvePermission(std::string_view id,
                               std::string_view params_json) {
    ResolvePermissionParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      SendError(id, kJsonRpcInvalidParams,
                "session/resolve_permission requires sessionId");
      return;
    }
    const std::string sid = params.sessionId.value_or("");
    if (sid.empty()) {
      SendError(id, kJsonRpcInvalidParams,
                "session/resolve_permission requires sessionId");
      return;
    }
    AttachedSession* sess = ResolveSession(sid);
    if (sess == nullptr || sess->coordinator == nullptr) {
      SendError(id, kJsonRpcInvalidParams, "unknown session '" + sid + "'");
      return;
    }
    const auto st = sess->coordinator->Submit(
        pike::session::SessionCommand{pike::session::ResolveApproval{
            .approval_id = params.approvalId.value_or(""),
            .decision =
                MapPermissionOption(params.optionId.value_or("reject_once")),
        }});
    if (!st.has_value()) {
      SendError(id, kJsonRpcInvalidParams, st.error().message);
      return;
    }
    if (!id.empty()) {
      SendResult(id, "{}");
    }
  }

  void HandleMethod(std::string_view id, std::string_view method,
                    std::string_view params_raw) {
    const std::string_view params_json =
        params_raw.empty() ? std::string_view{"{}"} : params_raw;

    if (method == "initialize") {
      SendResult(id, glz::write_json(InitializeResultWire{}).value_or("{}"));
      return;
    }
    if (method == "initialized" || method == "notifications/initialized") {
      if (!id.empty()) {
        SendResult(id, "{}");
      }
      return;
    }
    if (method == "session/new") {
      HandleSessionNew(id, params_json);
      return;
    }
    if (method == "session/load") {
      HandleSessionLoad(id, params_json);
      return;
    }
    if (method == "session/prompt") {
      HandleSessionPrompt(id, params_json);
      return;
    }
    if (method == "session/cancel") {
      HandleSessionCancel(id, params_json);
      return;
    }
    if (method == "session/set_model") {
      HandleSessionSetModel(id, params_json);
      return;
    }
    if (method == "session/set_thinking_level") {
      HandleSessionSetThinking(id, params_json);
      return;
    }
    if (method == "session/undo") {
      HandleSessionUndo(id, params_json);
      return;
    }
    if (method == "session/resolve_permission") {
      HandleResolvePermission(id, params_json);
      return;
    }
    if (!id.empty()) {
      SendError(id, kJsonRpcMethodNotFound,
                "method not found: " + std::string{method});
    }
  }
};

AcpServer::AcpServer(pike::session::WorkspaceEngine& engine,
                     std::vector<pike::ai::ModelInfo> available_models,
                     OutputCallback output)
    : impl_(std::make_unique<Impl>(engine, std::move(available_models),
                                   std::move(output))) {}

AcpServer::~AcpServer() = default;

void AcpServer::HandleLine(std::string_view line) {
  const std::size_t first = line.find_first_not_of(" \t\r\n");
  if (first == std::string_view::npos) {
    return;
  }
  const std::string_view trimmed = line.substr(first);
  RpcEnvelopeWire env{};
  if (glz::read<kLenient>(env, trimmed)) {
    impl_->SendError("null", kJsonRpcParseError, "Parse error");
    return;
  }
  const std::string method = env.method.value_or("");
  if (method.empty()) {
    if (!env.result.str.empty() || !env.error.str.empty()) {
      impl_->HandleClientResponse(env);
      return;
    }
    impl_->SendError(env.id.str, kJsonRpcInvalidRequest, "Invalid Request");
    return;
  }
  impl_->HandleMethod(env.id.str, method, env.params.str);
}

namespace {

// Returns false when stdin reached EOF or fatal read error.
bool DrainAcpStdinFd(int fd, std::string& in_buf, AcpServer& server) {
  char buf[16384];
  while (true) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      in_buf.append(buf, static_cast<std::size_t>(n));
      std::size_t nl = 0;
      while ((nl = in_buf.find('\n')) != std::string::npos) {
        std::string line = in_buf.substr(0, nl);
        if (!line.empty() && line.back() == '\r') {
          line.pop_back();
        }
        in_buf.erase(0, nl + 1);
        server.HandleLine(line);
      }
      continue;
    }
    if (n == 0) {
      if (!in_buf.empty()) {
        server.HandleLine(in_buf);
        in_buf.clear();
      }
      return false;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return true;
    }
    return false;
  }
}

void FlushNonBlockingStdout(std::string& out_buf, pike::EventLoop& loop,
                            bool& out_registered) {
  while (!out_buf.empty()) {
    const ssize_t n = ::write(STDOUT_FILENO, out_buf.data(), out_buf.size());
    if (n > 0) {
      out_buf.erase(0, static_cast<std::size_t>(n));
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  if (out_buf.empty() && out_registered) {
    (void)loop.RemoveFd(STDOUT_FILENO);
    out_registered = false;
  }
}

}  // namespace

int RunAcpStdio(FrontendRuntime& runtime) {
  pike::EventLoop& loop = runtime.Loop();
  const int orig_in_flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
  if (orig_in_flags >= 0) {
    (void)::fcntl(STDIN_FILENO, F_SETFL, orig_in_flags | O_NONBLOCK);
  }

  std::string out_buf;
  bool out_registered = false;

  AcpServer server{runtime.Engine(), runtime.AvailableModels(),
                   [&](std::string_view json_line) {
                     out_buf.append(json_line);
                     out_buf.push_back('\n');
                     FlushNonBlockingStdout(out_buf, loop, out_registered);
                     if (!out_buf.empty() && !out_registered) {
                       const int out_fl = ::fcntl(STDOUT_FILENO, F_GETFL, 0);
                       if (out_fl >= 0) {
                         (void)::fcntl(STDOUT_FILENO, F_SETFL,
                                       out_fl | O_NONBLOCK);
                       }
                       if (loop.RegisterFd(STDOUT_FILENO, EPOLLOUT,
                                           [&](std::uint32_t) {
                                             FlushNonBlockingStdout(
                                                 out_buf, loop, out_registered);
                                           })
                               .has_value()) {
                         out_registered = true;
                       }
                     }
                   }};

  const pike::OpId done_op = loop.CreateOp();
  bool finished = false;
  auto finish = [&]() {
    if (!finished) {
      finished = true;
      loop.Complete(done_op);
    }
  };

  sigset_t mask{};
  sigset_t prev_mask{};
  sigemptyset(&mask);
  sigaddset(&mask, SIGINT);
  sigaddset(&mask, SIGTERM);
  int sig_fd = -1;
  const bool mask_set = (::sigprocmask(SIG_BLOCK, &mask, &prev_mask) == 0);
  if (mask_set) {
    sig_fd = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sig_fd >= 0) {
      (void)loop.RegisterFd(sig_fd, EPOLLIN, [sig_fd, &finish](std::uint32_t) {
        signalfd_siginfo info{};
        while (::read(sig_fd, &info, sizeof(info)) > 0) {
        }
        finish();
      });
    }
  }

  std::string in_buf;
  const pike::Status in_reg =
      loop.RegisterFd(STDIN_FILENO, EPOLLIN, [&](std::uint32_t) {
        if (!DrainAcpStdinFd(STDIN_FILENO, in_buf, server)) {
          finish();
        }
      });

  if (in_reg.has_value() && !finished) {
    (void)loop.RunUntil(done_op,
                        pike::EventLoop::Now() + std::chrono::hours{24 * 365});
  }

  FlushNonBlockingStdout(out_buf, loop, out_registered);
  (void)loop.RemoveFd(STDIN_FILENO);
  if (out_registered) {
    (void)loop.RemoveFd(STDOUT_FILENO);
  }
  if (sig_fd >= 0) {
    (void)loop.RemoveFd(sig_fd);
    (void)::close(sig_fd);
  }
  if (mask_set) {
    (void)::sigprocmask(SIG_SETMASK, &prev_mask, nullptr);
  }
  if (orig_in_flags >= 0) {
    (void)::fcntl(STDIN_FILENO, F_SETFL, orig_in_flags);
  }
  return 0;
}

}  // namespace pike::frontend
