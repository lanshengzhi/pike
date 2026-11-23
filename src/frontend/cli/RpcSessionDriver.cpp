#include "RpcSessionDriver.hpp"

#include "JsonProjection.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Result.hpp"

#include <glaze/glaze.hpp>

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::cli {
namespace {

using JsonObj = glz::generic::object_t;
using JsonArr = glz::generic::array_t;

std::string DumpJson(const glz::generic& value) {
  auto dumped = value.dump();
  return dumped.has_value() ? std::move(*dumped) : std::string{"{}"};
}

std::optional<std::string> GetOptionalString(const JsonObj& obj,
                                             std::string_view key) {
  const auto it = obj.find(std::string{key});
  if (it == obj.end() || !it->second.is_string()) {
    return std::nullopt;
  }
  return it->second.get<std::string>();
}

std::optional<bool> GetOptionalBool(const JsonObj& obj, std::string_view key) {
  const auto it = obj.find(std::string{key});
  if (it == obj.end() || !it->second.is_boolean()) {
    return std::nullopt;
  }
  return it->second.get<bool>();
}

Result<std::vector<pike::ai::ImageBlock>> ParseOptionalImages(
    const JsonObj& obj) {
  std::vector<pike::ai::ImageBlock> images;
  const auto it = obj.find("images");
  if (it == obj.end() || it->second.is_null()) {
    return images;
  }
  if (!it->second.is_array()) {
    return Fail(ErrorCode::kInvalidArgument, "`images` must be an array");
  }
  for (const glz::generic& elem : it->second.get_array()) {
    if (!elem.is_object()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "each image attachment must be an object");
    }
    const auto& img_obj = elem.get_object();
    const auto data = GetOptionalString(img_obj, "data");
    const auto mime = GetOptionalString(img_obj, "mimeType");
    if (!data.has_value() || data->empty() || !mime.has_value() ||
        mime->empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "image attachment requires non-empty `data` and `mimeType`");
    }
    images.push_back(pike::ai::ImageBlock{
        .data = *data,
        .mime_type = *mime,
    });
  }
  return images;
}

std::string TrimWhitespace(std::string_view s) {
  const std::size_t begin = s.find_first_not_of(" \t\r\n\v\f");
  if (begin == std::string_view::npos) {
    return {};
  }
  const std::size_t end = s.find_last_not_of(" \t\r\n\v\f");
  return std::string{s.substr(begin, end - begin + 1)};
}

std::optional<pike::config::QueueDeliveryMode> ParseQueueMode(
    std::string_view mode) {
  if (mode == "all") {
    return pike::config::QueueDeliveryMode::kAll;
  }
  if (mode == "one-at-a-time") {
    return pike::config::QueueDeliveryMode::kOneAtATime;
  }
  return std::nullopt;
}

std::string MakeSuccessResponse(
    const std::optional<std::string>& id, std::string_view command,
    std::optional<glz::generic> data = std::nullopt) {
  JsonObj resp;
  if (id.has_value()) {
    resp["id"] = *id;
  }
  resp["type"] = std::string{"response"};
  resp["command"] = std::string{command};
  resp["success"] = true;
  if (data.has_value()) {
    resp["data"] = std::move(*data);
  }
  return DumpJson(resp);
}

std::string MakeObjectResponse(const std::optional<std::string>& id,
                               std::string_view command, JsonObj data) {
  return MakeSuccessResponse(id, command, glz::generic(std::move(data)));
}

std::string MakeNullResponse(const std::optional<std::string>& id,
                             std::string_view command) {
  return MakeSuccessResponse(id, command, glz::generic(nullptr));
}

std::string MakeErrorResponse(const std::optional<std::string>& id,
                              std::string_view command,
                              std::string_view message) {
  JsonObj resp;
  if (id.has_value()) {
    resp["id"] = *id;
  }
  resp["type"] = std::string{"response"};
  resp["command"] = std::string{command};
  resp["success"] = false;
  resp["error"] = std::string{message};
  return DumpJson(resp);
}

}  // namespace

struct RpcSessionDriver::Impl {
  struct PendingRpc {
    std::optional<std::string> id{};
    std::string command{};
  };

  Impl(pike::frontend::FrontendRuntime& runtime_ref, OutputSink sink)
      : runtime(runtime_ref),
        emit_line(std::move(sink)),
        subscription(runtime.Session().Subscribe(
            0, [this](const pike::session::ReadModelEvent& event) {
              OnReadModelEvent(event);
            })) {}

  ~Impl() {
    *alive = false;
    active_model_refresh_op.Cancel();
  }

  void Emit(std::string_view line) const {
    if (emit_line) {
      emit_line(line);
    }
  }

  void HandleLine(std::string_view line) {
    glz::generic parsed{};
    if (const auto ec = glz::read_json(parsed, line);
        ec || !parsed.is_object()) {
      const std::string detail = ec ? glz::format_error(ec, line)
                                    : std::string{"expected JSON object"};
      Emit(MakeErrorResponse(std::nullopt, "parse",
                             "Failed to parse command: " + detail));
      return;
    }

    const JsonObj& obj = parsed.get_object();
    const std::optional<std::string> id = GetOptionalString(obj, "id");
    const std::optional<std::string> type = GetOptionalString(obj, "type");
    if (!type.has_value() || type->empty()) {
      Emit(MakeErrorResponse(id, "parse",
                             "Failed to parse command: missing `type` field"));
      return;
    }

    // Ignore extension_ui_response cleanly (no in-process TS extensions).
    if (*type == "extension_ui_response") {
      return;
    }

    DispatchCommand(id, *type, obj);
  }

  std::optional<pike::ai::ModelInfo> ResolveCurrentModelInfo(
      const pike::session::ReadModelBase& base) const {
    if (auto info = runtime.CurrentModelInfo(); info.has_value()) {
      return info;
    }
    if (!base.model.empty()) {
      return pike::ai::ModelInfo{
          .id = base.model,
          .name = base.model,
          .provider = base.provider.empty()
                          ? std::string{runtime.ProviderName()}
                          : base.provider,
          .input_modalities = {pike::ai::InputModality::kText,
                               pike::ai::InputModality::kImage},
          .reasoning_levels =
              pike::ai::ThinkingLevelsUpTo(pike::ai::ThinkingLevel::kMax),
      };
    }
    if (runtime.ProviderName() == "mock") {
      return pike::ai::ModelInfo{
          .id = "mock",
          .name = "Mock Model",
          .provider = "mock",
          .input_modalities = {pike::ai::InputModality::kText,
                               pike::ai::InputModality::kImage},
          .reasoning_levels =
              pike::ai::ThinkingLevelsUpTo(pike::ai::ThinkingLevel::kMax),
          .context_window = 200000,
          .max_output_tokens = 16384,
      };
    }
    return std::nullopt;
  }

  void OnReadModelEvent(const pike::session::ReadModelEvent& event) {
    // Emit prompt acknowledgement BEFORE `agent_start` so RPC clients always
    // observe the `prompt` response before run events (even with synchronous
    // MockAdapter turns).
    if (const auto* patch =
            std::get_if<pike::session::ReadModelPatch>(&event)) {
      if (std::holds_alternative<pike::session::PromptAdmitted>(
              patch->payload) &&
          pending_prompt_ack.has_value()) {
        PendingRpc ack = std::move(*pending_prompt_ack);
        pending_prompt_ack.reset();
        JsonObj data;
        data["disposition"] = std::string{"started"};
        Emit(MakeObjectResponse(ack.id, ack.command, std::move(data)));
      }
    }

    for (const std::string& json_line : projector.OnEvent(event)) {
      Emit(json_line);
    }

    const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
    if (patch == nullptr) {
      return;
    }

    if (const auto* appended =
            std::get_if<pike::session::RecordAppended>(&patch->payload)) {
      if (const auto* bash =
              std::get_if<pike::session::UserBashRecord>(&appended->record);
          bash != nullptr && pending_bash.has_value()) {
        PendingRpc req = std::move(*pending_bash);
        pending_bash.reset();
        Emit(MakeSuccessResponse(req.id, req.command,
                                 BuildBashResultJson(*bash)));
      }
    } else if (const auto* compact =
                   std::get_if<pike::session::CompactionFinished>(
                       &patch->payload)) {
      if (pending_compact.has_value()) {
        PendingRpc req = std::move(*pending_compact);
        pending_compact.reset();
        if (compact->success) {
          Emit(MakeSuccessResponse(req.id, req.command,
                                   BuildCompactionResultJson(*compact)));
        } else {
          const std::string err =
              compact->error_message.empty()
                  ? (compact->aborted ? std::string{"Compaction aborted"}
                                      : std::string{"Compaction failed"})
                  : compact->error_message;
          Emit(MakeErrorResponse(req.id, req.command, err));
        }
      }
    }
  }

  void SubmitSimpleCommand(const std::optional<std::string>& id,
                           std::string_view cmd_name,
                           const pike::session::SessionCommand& cmd) {
    auto st = runtime.Session().Submit(cmd);
    if (!st.has_value()) {
      Emit(MakeErrorResponse(id, cmd_name, st.error().message));
      return;
    }
    Emit(MakeSuccessResponse(id, cmd_name));
  }

  void HandleClearQueue(const std::optional<std::string>& id) {
    const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
    JsonArr steering;
    JsonArr follow_up;
    for (const pike::session::QueuedPrompt& qp : snap.queued_prompts) {
      if (qp.delivery == pike::session::PromptDelivery::kSteer) {
        steering.push_back(qp.text);
      } else {
        follow_up.push_back(qp.text);
      }
    }
    auto st = runtime.Session().Submit(
        pike::session::SessionCommand{pike::session::ClearQueuedPrompts{}});
    if (!st.has_value()) {
      Emit(MakeErrorResponse(id, "clear_queue", st.error().message));
      return;
    }
    JsonObj data;
    data["steering"] = steering;
    data["followUp"] = follow_up;
    Emit(MakeObjectResponse(id, "clear_queue", std::move(data)));
  }

  bool TryDispatchQueryCommand(const std::optional<std::string>& id,
                               const std::string& type, const JsonObj& obj) {
    if (type == "get_state") {
      HandleGetState(id);
      return true;
    }
    if (type == "get_messages") {
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      JsonObj data;
      data["messages"] = BuildBranchMessagesJson(snap);
      Emit(MakeObjectResponse(id, "get_messages", std::move(data)));
      return true;
    }
    if (type == "get_last_assistant_text") {
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      const auto text = pike::session::ExtractLastAssistantText(snap);
      JsonObj data;
      if (text.has_value()) {
        data["text"] = *text;
      } else {
        data["text"] = nullptr;
      }
      Emit(MakeObjectResponse(id, "get_last_assistant_text", std::move(data)));
      return true;
    }
    if (type == "get_session_stats") {
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      const auto model_info = ResolveCurrentModelInfo(snap);
      Emit(MakeSuccessResponse(id, "get_session_stats",
                               BuildSessionStatsJson(snap, model_info)));
      return true;
    }
    if (type == "get_commands") {
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      JsonObj data;
      data["commands"] = BuildCommandsJson(snap);
      Emit(MakeObjectResponse(id, "get_commands", std::move(data)));
      return true;
    }
    if (type == "get_fork_messages") {
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      JsonObj data;
      data["messages"] = BuildForkMessagesJson(snap);
      Emit(MakeObjectResponse(id, "get_fork_messages", std::move(data)));
      return true;
    }
    if (type == "get_available_models") {
      if (GetOptionalBool(obj, "refresh").value_or(false)) {
        HandleRefreshModels(id, "get_available_models");
      } else {
        HandleGetAvailableModels(id);
      }
      return true;
    }
    if (type == "refresh_models") {
      HandleRefreshModels(id, "refresh_models");
      return true;
    }
    if (type == "get_available_thinking_levels") {
      HandleGetAvailableThinkingLevels(id);
      return true;
    }
    return false;
  }

  bool TryDispatchSettingsCommand(const std::optional<std::string>& id,
                                  const std::string& type, const JsonObj& obj) {
    if (type == "set_model") {
      HandleSetModel(id, obj);
      return true;
    }
    if (type == "cycle_model") {
      HandleCycleModel(id, obj);
      return true;
    }
    if (type == "set_thinking_level") {
      HandleSetThinkingLevel(id, obj);
      return true;
    }
    if (type == "cycle_thinking_level") {
      HandleCycleThinkingLevel(id);
      return true;
    }
    if (type == "set_auto_compaction") {
      const auto enabled = GetOptionalBool(obj, "enabled");
      if (!enabled.has_value()) {
        Emit(MakeErrorResponse(id, "set_auto_compaction",
                               "Missing boolean `enabled` field"));
        return true;
      }
      SubmitSimpleCommand(id, "set_auto_compaction",
                          pike::session::SessionCommand{
                              pike::session::SetAutoCompaction{*enabled}});
      return true;
    }
    if (type == "set_steering_mode") {
      const auto mode_str = GetOptionalString(obj, "mode");
      const auto parsed =
          mode_str.has_value() ? ParseQueueMode(*mode_str) : std::nullopt;
      if (!parsed.has_value()) {
        Emit(MakeErrorResponse(
            id, "set_steering_mode",
            "Invalid steering mode; expected \"all\" or \"one-at-a-time\""));
        return true;
      }
      SubmitSimpleCommand(
          id, "set_steering_mode",
          pike::session::SessionCommand{
              pike::session::SetQueueMode{.steering_mode = parsed}});
      return true;
    }
    if (type == "set_follow_up_mode") {
      const auto mode_str = GetOptionalString(obj, "mode");
      const auto parsed =
          mode_str.has_value() ? ParseQueueMode(*mode_str) : std::nullopt;
      if (!parsed.has_value()) {
        Emit(MakeErrorResponse(
            id, "set_follow_up_mode",
            "Invalid follow-up mode; expected \"all\" or \"one-at-a-time\""));
        return true;
      }
      SubmitSimpleCommand(
          id, "set_follow_up_mode",
          pike::session::SessionCommand{
              pike::session::SetQueueMode{.follow_up_mode = parsed}});
      return true;
    }
    if (type == "set_auto_retry") {
      const auto enabled = GetOptionalBool(obj, "enabled");
      if (!enabled.has_value()) {
        Emit(MakeErrorResponse(id, "set_auto_retry",
                               "Missing boolean `enabled` field"));
        return true;
      }
      SubmitSimpleCommand(
          id, "set_auto_retry",
          pike::session::SessionCommand{pike::session::SetAutoRetry{*enabled}});
      return true;
    }
    return false;
  }

  bool TryDispatchSessionCommand(const std::optional<std::string>& id,
                                 const std::string& type, const JsonObj& obj) {
    if (type == "new_session") {
      const auto parent = GetOptionalString(obj, "parentSession");
      auto st = runtime.Session().Submit(
          pike::session::SessionCommand{pike::session::NewSession{
              .parent_session = parent.value_or(std::string{}),
          }});
      if (!st.has_value()) {
        Emit(MakeErrorResponse(id, "new_session", st.error().message));
        return true;
      }
      JsonObj data;
      data["cancelled"] = false;
      Emit(MakeObjectResponse(id, "new_session", std::move(data)));
      return true;
    }
    if (type == "switch_session") {
      const auto path = GetOptionalString(obj, "sessionPath");
      if (!path.has_value() || path->empty()) {
        Emit(MakeErrorResponse(id, "switch_session",
                               "Missing `sessionPath` field"));
        return true;
      }
      auto st = runtime.Session().Submit(pike::session::SessionCommand{
          pike::session::ResumeSession{.session_path_or_id = *path}});
      if (!st.has_value()) {
        Emit(MakeErrorResponse(id, "switch_session", st.error().message));
        return true;
      }
      JsonObj data;
      data["cancelled"] = false;
      Emit(MakeObjectResponse(id, "switch_session", std::move(data)));
      return true;
    }
    if (type == "fork") {
      const auto entry_id = GetOptionalString(obj, "entryId");
      if (!entry_id.has_value() || entry_id->empty()) {
        Emit(MakeErrorResponse(id, "fork", "Missing `entryId` field"));
        return true;
      }
      auto st = runtime.Session().Submit(
          pike::session::SessionCommand{pike::session::ForkSession{
              .entry_id = *entry_id, .at_entry = false}});
      if (!st.has_value()) {
        Emit(MakeErrorResponse(id, "fork", st.error().message));
        return true;
      }
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      JsonObj data;
      data["text"] = snap.forked_editor_text;
      data["cancelled"] = false;
      Emit(MakeObjectResponse(id, "fork", std::move(data)));
      return true;
    }
    if (type == "clone") {
      auto st = runtime.Session().Submit(
          pike::session::SessionCommand{pike::session::CloneSession{}});
      if (!st.has_value()) {
        Emit(MakeErrorResponse(id, "clone", st.error().message));
        return true;
      }
      JsonObj data;
      data["cancelled"] = false;
      Emit(MakeObjectResponse(id, "clone", std::move(data)));
      return true;
    }
    if (type == "set_session_name") {
      const auto raw_name = GetOptionalString(obj, "name");
      const std::string name =
          raw_name.has_value() ? TrimWhitespace(*raw_name) : std::string{};
      if (name.empty()) {
        Emit(MakeErrorResponse(id, "set_session_name",
                               "Session name cannot be empty"));
        return true;
      }
      SubmitSimpleCommand(
          id, "set_session_name",
          pike::session::SessionCommand{pike::session::SetSessionName{name}});
      return true;
    }
    if (type == "export_html") {
      const auto output_path = GetOptionalString(obj, "outputPath");
      auto st = runtime.Session().Submit(
          pike::session::SessionCommand{pike::session::ExportSession{
              .output_path = output_path.value_or(std::string{}),
              .format = pike::session::SessionExportFormat::kHtml,
          }});
      if (!st.has_value()) {
        Emit(MakeErrorResponse(id, "export_html", st.error().message));
        return true;
      }
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      JsonObj data;
      data["path"] = snap.last_export_path;
      Emit(MakeObjectResponse(id, "export_html", std::move(data)));
      return true;
    }
    return false;
  }

  void DispatchCommand(const std::optional<std::string>& id,
                       const std::string& type, const JsonObj& obj) {
    if (type == "prompt") {
      HandlePrompt(id, obj);
      return;
    }
    if (type == "steer") {
      HandleQueuedInput(id, "steer", pike::session::PromptDelivery::kSteer,
                        obj);
      return;
    }
    if (type == "follow_up") {
      HandleQueuedInput(id, "follow_up",
                        pike::session::PromptDelivery::kFollowUp, obj);
      return;
    }
    if (type == "abort") {
      SubmitSimpleCommand(
          id, "abort",
          pike::session::SessionCommand{pike::session::InterruptRun{}});
      return;
    }
    if (type == "clear_queue") {
      HandleClearQueue(id);
      return;
    }
    if (type == "bash") {
      HandleBash(id, obj);
      return;
    }
    if (type == "abort_bash") {
      SubmitSimpleCommand(
          id, "abort_bash",
          pike::session::SessionCommand{pike::session::AbortUserBash{}});
      return;
    }
    if (type == "compact") {
      HandleCompact(id, obj);
      return;
    }
    if (type == "abort_retry") {
      SubmitSimpleCommand(
          id, "abort_retry",
          pike::session::SessionCommand{pike::session::AbortRetry{}});
      return;
    }
    if (TryDispatchQueryCommand(id, type, obj) ||
        TryDispatchSettingsCommand(id, type, obj) ||
        TryDispatchSessionCommand(id, type, obj)) {
      return;
    }

    Emit(MakeErrorResponse(id, type, "Unknown command: " + type));
  }

  void HandlePrompt(const std::optional<std::string>& id, const JsonObj& obj) {
    const auto message = GetOptionalString(obj, "message");
    if (!message.has_value()) {
      Emit(MakeErrorResponse(id, "prompt", "Missing string `message` field"));
      return;
    }
    auto images = ParseOptionalImages(obj);
    if (!images.has_value()) {
      Emit(MakeErrorResponse(id, "prompt", images.error().message));
      return;
    }

    const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
    const bool is_streaming =
        snap.status == pike::session::SessionStatus::kRunning;
    const auto behavior = GetOptionalString(obj, "streamingBehavior");

    if (is_streaming) {
      if (!behavior.has_value()) {
        Emit(MakeErrorResponse(
            id, "prompt",
            "Agent is already processing. Specify streamingBehavior ('steer' "
            "or 'followUp') to queue the message."));
        return;
      }
      pike::session::PromptDelivery delivery =
          pike::session::PromptDelivery::kSteer;
      if (*behavior == "steer") {
        delivery = pike::session::PromptDelivery::kSteer;
      } else if (*behavior == "followUp") {
        delivery = pike::session::PromptDelivery::kFollowUp;
      } else {
        Emit(MakeErrorResponse(
            id, "prompt",
            "Invalid streamingBehavior; expected \"steer\" or \"followUp\""));
        return;
      }
      SubmitQueuedPrompt(id, "prompt", *message, std::move(*images), delivery);
      return;
    }

    pending_prompt_ack = PendingRpc{.id = id, .command = "prompt"};
    auto st = runtime.Session().Submit(
        pike::session::SessionCommand{pike::session::SubmitPrompt{
            .prompt = *message,
            .images = std::move(*images),
            .delivery = pike::session::PromptDelivery::kSteer,
            .queue_only = false,
        }});
    if (!st.has_value()) {
      pending_prompt_ack.reset();
      Emit(MakeErrorResponse(id, "prompt", st.error().message));
      return;
    }
    // If PromptAdmitted was not emitted synchronously (defensive fallback),
    // still acknowledge immediately.
    if (pending_prompt_ack.has_value()) {
      PendingRpc ack = std::move(*pending_prompt_ack);
      pending_prompt_ack.reset();
      JsonObj data;
      data["disposition"] = std::string{"started"};
      Emit(MakeObjectResponse(ack.id, ack.command, std::move(data)));
    }
  }

  void SubmitQueuedPrompt(const std::optional<std::string>& id,
                          std::string_view command_name, std::string message,
                          std::vector<pike::ai::ImageBlock> images,
                          pike::session::PromptDelivery delivery) {
    auto st = runtime.Session().Submit(
        pike::session::SessionCommand{pike::session::SubmitPrompt{
            .prompt = std::move(message),
            .images = std::move(images),
            .delivery = delivery,
            .queue_only = true,
        }});
    if (!st.has_value()) {
      Emit(MakeErrorResponse(id, command_name, st.error().message));
      return;
    }
    JsonObj data;
    data["disposition"] = std::string{"queued"};
    Emit(MakeObjectResponse(id, command_name, std::move(data)));
  }

  void HandleQueuedInput(const std::optional<std::string>& id,
                         std::string_view command_name,
                         pike::session::PromptDelivery delivery,
                         const JsonObj& obj) {
    const auto message = GetOptionalString(obj, "message");
    if (!message.has_value()) {
      Emit(MakeErrorResponse(id, command_name,
                             "Missing string `message` field"));
      return;
    }
    auto images = ParseOptionalImages(obj);
    if (!images.has_value()) {
      Emit(MakeErrorResponse(id, command_name, images.error().message));
      return;
    }
    SubmitQueuedPrompt(id, command_name, *message, std::move(*images),
                       delivery);
  }

  void HandleBash(const std::optional<std::string>& id, const JsonObj& obj) {
    const auto command = GetOptionalString(obj, "command");
    if (!command.has_value() || command->empty()) {
      Emit(MakeErrorResponse(id, "bash", "Missing non-empty `command` field"));
      return;
    }
    if (pending_bash.has_value()) {
      Emit(MakeErrorResponse(id, "bash",
                             "a user bash command is already running"));
      return;
    }
    const bool exclude_from_context =
        GetOptionalBool(obj, "excludeFromContext").value_or(false);
    pending_bash = PendingRpc{.id = id, .command = "bash"};
    auto st = runtime.Session().Submit(
        pike::session::SessionCommand{pike::session::RunUserBash{
            .command = *command,
            .exclude_from_context = exclude_from_context,
        }});
    if (!st.has_value()) {
      pending_bash.reset();
      Emit(MakeErrorResponse(id, "bash", st.error().message));
    }
  }

  void HandleGetState(const std::optional<std::string>& id) {
    const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
    const auto model_info = ResolveCurrentModelInfo(snap);

    JsonObj state;
    if (model_info.has_value()) {
      state["model"] = BuildModelInfoJson(*model_info, runtime.ProviderName());
    }
    state["thinkingLevel"] = snap.thinking_level;
    state["isStreaming"] =
        snap.status == pike::session::SessionStatus::kRunning;
    state["isCompacting"] =
        snap.recovery.phase == pike::session::RecoveryPhase::kCompacting;
    state["steeringMode"] = snap.steering_mode;
    state["followUpMode"] = snap.follow_up_mode;
    if (!snap.session_file.empty()) {
      state["sessionFile"] = snap.session_file;
    }
    state["sessionId"] = snap.session_id;
    if (!snap.session_name.empty()) {
      state["sessionName"] = snap.session_name;
    }
    state["autoCompactionEnabled"] = snap.auto_compaction_enabled;
    state["messageCount"] = static_cast<double>(CountBranchMessages(snap));
    state["pendingMessageCount"] =
        static_cast<double>(snap.queued_prompts.size());

    Emit(MakeObjectResponse(id, "get_state", std::move(state)));
  }

  void HandleSetModel(const std::optional<std::string>& id,
                      const JsonObj& obj) {
    const auto model_id = GetOptionalString(obj, "modelId");
    const auto provider = GetOptionalString(obj, "provider");
    if (!model_id.has_value() || model_id->empty()) {
      Emit(MakeErrorResponse(id, "set_model", "Missing `modelId` field"));
      return;
    }
    const auto& available = runtime.AvailableModels();
    if (!available.empty()) {
      const pike::ai::ModelInfo* found = nullptr;
      for (const pike::ai::ModelInfo& m : available) {
        if (m.id == *model_id && (!provider.has_value() || provider->empty() ||
                                  m.provider == *provider)) {
          found = &m;
          break;
        }
      }
      if (found == nullptr) {
        const std::string ref = (provider.has_value() && !provider->empty())
                                    ? (*provider + "/" + *model_id)
                                    : *model_id;
        Emit(MakeErrorResponse(id, "set_model", "Model not found: " + ref));
        return;
      }
      auto st = runtime.SwitchModel(found->id);
      if (!st.has_value()) {
        Emit(MakeErrorResponse(id, "set_model", st.error().message));
        return;
      }
      Emit(MakeSuccessResponse(
          id, "set_model", BuildModelInfoJson(*found, runtime.ProviderName())));
      return;
    }

    // Unmanaged mock adapter fallback.
    auto st = runtime.SwitchModel(*model_id);
    if (!st.has_value()) {
      Emit(MakeErrorResponse(id, "set_model", st.error().message));
      return;
    }
    const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
    const auto info = ResolveCurrentModelInfo(snap);
    pike::ai::ModelInfo fallback =
        info.value_or(pike::ai::ModelInfo{.id = *model_id, .name = *model_id});
    Emit(MakeSuccessResponse(
        id, "set_model", BuildModelInfoJson(fallback, runtime.ProviderName())));
  }

  void HandleCycleModel(const std::optional<std::string>& id,
                        const JsonObj& obj) {
    const auto direction = GetOptionalString(obj, "direction");
    const bool backward = direction.has_value() && *direction == "backward";

    auto cycled = runtime.CycleModel(backward);
    if (!cycled.has_value()) {
      Emit(MakeErrorResponse(id, "cycle_model", cycled.error().message));
      return;
    }
    if (!cycled->has_value()) {
      Emit(MakeNullResponse(id, "cycle_model"));
      return;
    }
    const pike::frontend::FrontendRuntime::ModelCycleResult& res = **cycled;
    JsonObj data;
    data["model"] = BuildModelInfoJson(res.model, runtime.ProviderName());
    data["thinkingLevel"] =
        std::string{pike::ai::ThinkingLevelName(res.thinking_level)};
    data["isScoped"] = res.is_scoped;
    Emit(MakeObjectResponse(id, "cycle_model", std::move(data)));
  }

  JsonObj BuildAvailableModelsData() const {
    JsonArr models;
    if (!runtime.AvailableModels().empty()) {
      for (const pike::ai::ModelInfo& m : runtime.AvailableModels()) {
        models.push_back(BuildModelInfoJson(m, runtime.ProviderName()));
      }
    } else if (const auto cur =
                   ResolveCurrentModelInfo(runtime.Session().Snapshot());
               cur.has_value()) {
      models.push_back(BuildModelInfoJson(*cur, runtime.ProviderName()));
    }
    JsonObj data;
    data["models"] = std::move(models);
    return data;
  }

  void HandleGetAvailableModels(const std::optional<std::string>& id) {
    Emit(MakeObjectResponse(id, "get_available_models",
                            BuildAvailableModelsData()));
  }

  void HandleRefreshModels(const std::optional<std::string>& id,
                           std::string_view command_name) {
    if (pending_model_refresh.has_value()) {
      Emit(MakeErrorResponse(id, command_name,
                             "model catalog refresh is already running"));
      return;
    }
    pending_model_refresh =
        PendingRpc{.id = id, .command = std::string{command_name}};
    active_model_refresh_op = runtime.RefreshModels(
        [this, alive_ref = alive](pike::Result<std::size_t> res) {
          if (!*alive_ref || !pending_model_refresh.has_value()) {
            return;
          }
          PendingRpc req = std::move(*pending_model_refresh);
          pending_model_refresh.reset();
          active_model_refresh_op = {};
          if (!res.has_value()) {
            Emit(MakeErrorResponse(req.id, req.command, res.error().message));
            return;
          }
          Emit(MakeObjectResponse(req.id, req.command,
                                  BuildAvailableModelsData()));
        });
  }

  void HandleSetThinkingLevel(const std::optional<std::string>& id,
                              const JsonObj& obj) {
    const auto level_str = GetOptionalString(obj, "level");
    const auto parsed = level_str.has_value()
                            ? pike::ai::ParseThinkingLevel(*level_str)
                            : std::nullopt;
    if (!parsed.has_value()) {
      Emit(MakeErrorResponse(
          id, "set_thinking_level",
          "Invalid thinking level; expected off, minimal, low, medium, high, "
          "xhigh, or max"));
      return;
    }
    SubmitSimpleCommand(id, "set_thinking_level",
                        pike::session::SessionCommand{
                            pike::session::SetThinkingLevel{.level = *parsed}});
  }

  void HandleCycleThinkingLevel(const std::optional<std::string>& id) {
    auto cycled = runtime.CycleThinkingLevel();
    if (!cycled.has_value()) {
      Emit(MakeErrorResponse(id, "cycle_thinking_level",
                             cycled.error().message));
      return;
    }
    if (!cycled->has_value()) {
      Emit(MakeNullResponse(id, "cycle_thinking_level"));
      return;
    }
    JsonObj data;
    data["level"] = std::string{pike::ai::ThinkingLevelName(**cycled)};
    Emit(MakeObjectResponse(id, "cycle_thinking_level", std::move(data)));
  }

  void HandleGetAvailableThinkingLevels(const std::optional<std::string>& id) {
    JsonArr levels;
    for (const pike::ai::ThinkingLevel lvl :
         runtime.AvailableThinkingLevels()) {
      levels.push_back(std::string{pike::ai::ThinkingLevelName(lvl)});
    }
    JsonObj data;
    data["levels"] = levels;
    Emit(MakeObjectResponse(id, "get_available_thinking_levels",
                            std::move(data)));
  }

  void HandleCompact(const std::optional<std::string>& id, const JsonObj& obj) {
    if (pending_compact.has_value()) {
      Emit(MakeErrorResponse(id, "compact", "compaction is already running"));
      return;
    }
    const auto instructions = GetOptionalString(obj, "customInstructions");
    pending_compact = PendingRpc{.id = id, .command = "compact"};
    auto st = runtime.Session().Submit(
        pike::session::SessionCommand{pike::session::CompactSession{
            .instructions = instructions.value_or(std::string{}),
        }});
    if (!st.has_value() && pending_compact.has_value()) {
      pending_compact.reset();
      Emit(MakeErrorResponse(id, "compact", st.error().message));
    }
  }

  pike::frontend::FrontendRuntime& runtime;
  OutputSink emit_line{};
  JsonEventProjector projector{};
  std::optional<PendingRpc> pending_prompt_ack{};
  std::optional<PendingRpc> pending_bash{};
  std::optional<PendingRpc> pending_compact{};
  std::optional<PendingRpc> pending_model_refresh{};
  pike::AsyncOp active_model_refresh_op{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
  pike::session::ReadModelSubscription subscription;
};

RpcSessionDriver::RpcSessionDriver(pike::frontend::FrontendRuntime& runtime,
                                   OutputSink emit_line)
    : impl_(std::make_unique<Impl>(runtime, std::move(emit_line))) {}

RpcSessionDriver::~RpcSessionDriver() = default;

void RpcSessionDriver::HandleLine(std::string_view line) {
  impl_->HandleLine(line);
}

}  // namespace pike::cli
