#include "pike/cli/RpcMode.hpp"

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/cli/JsonProjection.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <glaze/glaze.hpp>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace pike::cli {
namespace {

using JsonObj = glz::generic::object_t;
using JsonArr = glz::generic::array_t;

void WriteStderrLine(std::string_view text) {
  std::fwrite(text.data(), 1, text.size(), stderr);
  std::fputc('\n', stderr);
  std::fflush(stderr);
}

void WriteStdoutJsonLine(std::string_view json_line) {
  std::fwrite(json_line.data(), 1, json_line.size(), stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
}

std::string DumpJson(const glz::generic& value) {
  auto dumped = value.dump();
  return dumped.has_value() ? std::move(*dumped) : std::string{"{}"};
}

glz::generic ParseRawJson(std::string_view raw) {
  glz::generic parsed{};
  if (glz::read_json(parsed, raw)) {
    return JsonObj{};
  }
  return parsed;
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

std::size_t CountActiveBranchMessages(
    const pike::session::ReadModelBase& base) {
  const std::string raw = SerializeBranchMessagesJson(base);
  const glz::generic parsed = ParseRawJson(raw);
  return parsed.is_array() ? parsed.get_array().size() : 0;
}

class RpcSessionDriver {
 public:
  explicit RpcSessionDriver(pike::frontend::FrontendRuntime& runtime)
      : runtime_(runtime),
        subscription_(runtime_.Session().Subscribe(
            0, [this](const pike::session::ReadModelEvent& event) {
              OnReadModelEvent(event);
            })) {}

  void HandleLine(std::string_view line) {
    glz::generic parsed{};
    if (const auto ec = glz::read_json(parsed, line);
        ec || !parsed.is_object()) {
      const std::string detail = ec ? glz::format_error(ec, line)
                                    : std::string{"expected JSON object"};
      WriteStdoutJsonLine(MakeErrorResponse(
          std::nullopt, "parse", "Failed to parse command: " + detail));
      return;
    }

    const JsonObj& obj = parsed.get_object();
    const std::optional<std::string> id = GetOptionalString(obj, "id");
    const std::optional<std::string> type = GetOptionalString(obj, "type");
    if (!type.has_value() || type->empty()) {
      WriteStdoutJsonLine(MakeErrorResponse(
          id, "parse", "Failed to parse command: missing `type` field"));
      return;
    }

    // Ignore extension_ui_response cleanly (no in-process TS extensions).
    if (*type == "extension_ui_response") {
      return;
    }

    DispatchCommand(id, *type, obj);
  }

 private:
  struct PendingRpc {
    std::optional<std::string> id{};
    std::string command{};
  };

  std::optional<pike::ai::ModelInfo> ResolveCurrentModelInfo(
      const pike::session::ReadModelBase& base) const {
    if (auto info = runtime_.Session().CurrentModelInfo(); info.has_value()) {
      return info;
    }
    if (!base.model.empty()) {
      for (const pike::ai::ModelInfo& m : runtime_.AvailableModels()) {
        if (m.id == base.model) {
          return m;
        }
      }
      return pike::ai::ModelInfo{
          .id = base.model,
          .name = base.model,
          .provider = base.provider.empty()
                          ? std::string{runtime_.ProviderName()}
                          : base.provider,
          .input_modalities = {pike::ai::InputModality::kText,
                               pike::ai::InputModality::kImage},
          .reasoning_levels = {pike::ai::ThinkingLevel::kMinimal,
                               pike::ai::ThinkingLevel::kLow,
                               pike::ai::ThinkingLevel::kMedium,
                               pike::ai::ThinkingLevel::kHigh,
                               pike::ai::ThinkingLevel::kXHigh,
                               pike::ai::ThinkingLevel::kMax},
          .thinking = {.max_level = pike::ai::ThinkingLevel::kMax},
      };
    }
    if (runtime_.ProviderName() == "mock") {
      return pike::ai::ModelInfo{
          .id = "mock",
          .name = "Mock Model",
          .provider = "mock",
          .input_modalities = {pike::ai::InputModality::kText,
                               pike::ai::InputModality::kImage},
          .reasoning_levels = {pike::ai::ThinkingLevel::kMinimal,
                               pike::ai::ThinkingLevel::kLow,
                               pike::ai::ThinkingLevel::kMedium,
                               pike::ai::ThinkingLevel::kHigh,
                               pike::ai::ThinkingLevel::kXHigh,
                               pike::ai::ThinkingLevel::kMax},
          .context_window = 200000,
          .max_output_tokens = 16384,
          .thinking = {.max_level = pike::ai::ThinkingLevel::kMax},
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
          pending_prompt_ack_.has_value()) {
        PendingRpc ack = std::move(*pending_prompt_ack_);
        pending_prompt_ack_.reset();
        JsonObj data;
        data["disposition"] = std::string{"started"};
        WriteStdoutJsonLine(
            MakeObjectResponse(ack.id, ack.command, std::move(data)));
      }
    }

    for (const std::string& json_line : projector_.OnEvent(event)) {
      WriteStdoutJsonLine(json_line);
    }

    const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
    if (patch == nullptr) {
      return;
    }

    if (const auto* appended =
            std::get_if<pike::session::RecordAppended>(&patch->payload)) {
      if (const auto* bash =
              std::get_if<pike::session::UserBashRecord>(&appended->record);
          bash != nullptr && pending_bash_.has_value()) {
        PendingRpc req = std::move(*pending_bash_);
        pending_bash_.reset();
        WriteStdoutJsonLine(MakeSuccessResponse(
            req.id, req.command, ParseRawJson(SerializeBashResultJson(*bash))));
      }
    } else if (const auto* compact =
                   std::get_if<pike::session::CompactionFinished>(
                       &patch->payload)) {
      if (pending_compact_.has_value()) {
        PendingRpc req = std::move(*pending_compact_);
        pending_compact_.reset();
        if (compact->success) {
          WriteStdoutJsonLine(MakeSuccessResponse(
              req.id, req.command,
              ParseRawJson(SerializeCompactionResultJson(*compact))));
        } else {
          const std::string err =
              compact->error_message.empty()
                  ? (compact->aborted ? std::string{"Compaction aborted"}
                                      : std::string{"Compaction failed"})
                  : compact->error_message;
          WriteStdoutJsonLine(MakeErrorResponse(req.id, req.command, err));
        }
      }
    }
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
      auto st = runtime_.Session().Submit(
          pike::session::SessionCommand{pike::session::InterruptRun{}});
      if (!st.has_value()) {
        WriteStdoutJsonLine(MakeErrorResponse(id, "abort", st.error().message));
        return;
      }
      WriteStdoutJsonLine(MakeSuccessResponse(id, "abort"));
      return;
    }
    if (type == "clear_queue") {
      const pike::session::ReadModelBase snap = runtime_.Session().Snapshot();
      JsonArr steering;
      JsonArr follow_up;
      for (const pike::session::QueuedPrompt& qp : snap.queued_prompts) {
        if (qp.delivery == pike::session::PromptDelivery::kSteer) {
          steering.push_back(qp.text);
        } else {
          follow_up.push_back(qp.text);
        }
      }
      auto st = runtime_.Session().Submit(
          pike::session::SessionCommand{pike::session::ClearQueuedPrompts{}});
      if (!st.has_value()) {
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "clear_queue", st.error().message));
        return;
      }
      JsonObj data;
      data["steering"] = std::move(steering);
      data["followUp"] = std::move(follow_up);
      WriteStdoutJsonLine(
          MakeObjectResponse(id, "clear_queue", std::move(data)));
      return;
    }
    if (type == "bash") {
      HandleBash(id, obj);
      return;
    }
    if (type == "abort_bash") {
      auto st = runtime_.Session().Submit(
          pike::session::SessionCommand{pike::session::AbortUserBash{}});
      if (!st.has_value()) {
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "abort_bash", st.error().message));
        return;
      }
      WriteStdoutJsonLine(MakeSuccessResponse(id, "abort_bash"));
      return;
    }
    if (type == "get_state") {
      HandleGetState(id);
      return;
    }
    if (type == "get_messages") {
      const pike::session::ReadModelBase snap = runtime_.Session().Snapshot();
      JsonObj data;
      data["messages"] = ParseRawJson(SerializeBranchMessagesJson(snap));
      WriteStdoutJsonLine(
          MakeObjectResponse(id, "get_messages", std::move(data)));
      return;
    }
    if (type == "get_last_assistant_text") {
      const pike::session::ReadModelBase snap = runtime_.Session().Snapshot();
      const auto text = ExtractLastAssistantText(snap);
      JsonObj data;
      if (text.has_value()) {
        data["text"] = *text;
      } else {
        data["text"] = nullptr;
      }
      WriteStdoutJsonLine(
          MakeObjectResponse(id, "get_last_assistant_text", std::move(data)));
      return;
    }
    if (type == "get_session_stats") {
      const pike::session::ReadModelBase snap = runtime_.Session().Snapshot();
      const auto model_info = ResolveCurrentModelInfo(snap);
      WriteStdoutJsonLine(MakeSuccessResponse(
          id, "get_session_stats",
          ParseRawJson(SerializeSessionStatsJson(snap, model_info))));
      return;
    }
    if (type == "get_commands") {
      const pike::session::ReadModelBase snap = runtime_.Session().Snapshot();
      JsonObj data;
      data["commands"] = ParseRawJson(SerializeCommandsJson(snap));
      WriteStdoutJsonLine(
          MakeObjectResponse(id, "get_commands", std::move(data)));
      return;
    }
    if (type == "get_fork_messages") {
      const pike::session::ReadModelBase snap = runtime_.Session().Snapshot();
      JsonObj data;
      data["messages"] = ParseRawJson(SerializeForkMessagesJson(snap));
      WriteStdoutJsonLine(
          MakeObjectResponse(id, "get_fork_messages", std::move(data)));
      return;
    }
    if (type == "set_model") {
      HandleSetModel(id, obj);
      return;
    }
    if (type == "cycle_model") {
      HandleCycleModel(id, obj);
      return;
    }
    if (type == "get_available_models") {
      HandleGetAvailableModels(id);
      return;
    }
    if (type == "set_thinking_level") {
      HandleSetThinkingLevel(id, obj);
      return;
    }
    if (type == "cycle_thinking_level") {
      HandleCycleThinkingLevel(id);
      return;
    }
    if (type == "get_available_thinking_levels") {
      HandleGetAvailableThinkingLevels(id);
      return;
    }
    if (type == "compact") {
      HandleCompact(id, obj);
      return;
    }
    if (type == "set_auto_compaction") {
      const auto enabled = GetOptionalBool(obj, "enabled");
      if (!enabled.has_value()) {
        WriteStdoutJsonLine(MakeErrorResponse(
            id, "set_auto_compaction", "Missing boolean `enabled` field"));
        return;
      }
      auto st = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SetAutoCompaction{.enabled = *enabled}});
      if (!st.has_value()) {
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "set_auto_compaction", st.error().message));
        return;
      }
      WriteStdoutJsonLine(MakeSuccessResponse(id, "set_auto_compaction"));
      return;
    }
    if (type == "set_steering_mode") {
      const auto mode_str = GetOptionalString(obj, "mode");
      const auto parsed =
          mode_str.has_value() ? ParseQueueMode(*mode_str) : std::nullopt;
      if (!parsed.has_value()) {
        WriteStdoutJsonLine(MakeErrorResponse(
            id, "set_steering_mode",
            "Invalid steering mode; expected \"all\" or \"one-at-a-time\""));
        return;
      }
      auto st = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SetQueueMode{.steering_mode = *parsed}});
      if (!st.has_value()) {
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "set_steering_mode", st.error().message));
        return;
      }
      WriteStdoutJsonLine(MakeSuccessResponse(id, "set_steering_mode"));
      return;
    }
    if (type == "set_follow_up_mode") {
      const auto mode_str = GetOptionalString(obj, "mode");
      const auto parsed =
          mode_str.has_value() ? ParseQueueMode(*mode_str) : std::nullopt;
      if (!parsed.has_value()) {
        WriteStdoutJsonLine(MakeErrorResponse(
            id, "set_follow_up_mode",
            "Invalid follow-up mode; expected \"all\" or \"one-at-a-time\""));
        return;
      }
      auto st = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SetQueueMode{.follow_up_mode = *parsed}});
      if (!st.has_value()) {
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "set_follow_up_mode", st.error().message));
        return;
      }
      WriteStdoutJsonLine(MakeSuccessResponse(id, "set_follow_up_mode"));
      return;
    }
    if (type == "set_auto_retry") {
      const auto enabled = GetOptionalBool(obj, "enabled");
      if (!enabled.has_value()) {
        WriteStdoutJsonLine(MakeErrorResponse(
            id, "set_auto_retry", "Missing boolean `enabled` field"));
        return;
      }
      auto st = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SetAutoRetry{.enabled = *enabled}});
      if (!st.has_value()) {
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "set_auto_retry", st.error().message));
        return;
      }
      WriteStdoutJsonLine(MakeSuccessResponse(id, "set_auto_retry"));
      return;
    }
    if (type == "abort_retry") {
      auto st = runtime_.Session().Submit(
          pike::session::SessionCommand{pike::session::AbortRetry{}});
      if (!st.has_value()) {
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "abort_retry", st.error().message));
        return;
      }
      WriteStdoutJsonLine(MakeSuccessResponse(id, "abort_retry"));
      return;
    }
    if (type == "new_session") {
      const auto parent = GetOptionalString(obj, "parentSession");
      auto st = runtime_.Session().Submit(
          pike::session::SessionCommand{pike::session::NewSession{
              .parent_session = parent.value_or(std::string{}),
          }});
      if (!st.has_value()) {
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "new_session", st.error().message));
        return;
      }
      JsonObj data;
      data["cancelled"] = false;
      WriteStdoutJsonLine(
          MakeObjectResponse(id, "new_session", std::move(data)));
      return;
    }
    if (type == "switch_session") {
      const auto path = GetOptionalString(obj, "sessionPath");
      if (!path.has_value() || path->empty()) {
        WriteStdoutJsonLine(MakeErrorResponse(id, "switch_session",
                                              "Missing `sessionPath` field"));
        return;
      }
      auto st = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::ResumeSession{.session_path_or_id = *path}});
      if (!st.has_value()) {
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "switch_session", st.error().message));
        return;
      }
      JsonObj data;
      data["cancelled"] = false;
      WriteStdoutJsonLine(
          MakeObjectResponse(id, "switch_session", std::move(data)));
      return;
    }
    if (type == "fork") {
      const auto entry_id = GetOptionalString(obj, "entryId");
      if (!entry_id.has_value() || entry_id->empty()) {
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "fork", "Missing `entryId` field"));
        return;
      }
      auto st = runtime_.Session().Submit(
          pike::session::SessionCommand{pike::session::ForkSession{
              .entry_id = *entry_id, .at_entry = false}});
      if (!st.has_value()) {
        WriteStdoutJsonLine(MakeErrorResponse(id, "fork", st.error().message));
        return;
      }
      const pike::session::ReadModelBase snap = runtime_.Session().Snapshot();
      JsonObj data;
      data["text"] = snap.forked_editor_text;
      data["cancelled"] = false;
      WriteStdoutJsonLine(MakeObjectResponse(id, "fork", std::move(data)));
      return;
    }
    if (type == "clone") {
      auto st = runtime_.Session().Submit(
          pike::session::SessionCommand{pike::session::CloneSession{}});
      if (!st.has_value()) {
        WriteStdoutJsonLine(MakeErrorResponse(id, "clone", st.error().message));
        return;
      }
      JsonObj data;
      data["cancelled"] = false;
      WriteStdoutJsonLine(MakeObjectResponse(id, "clone", std::move(data)));
      return;
    }
    if (type == "set_session_name") {
      const auto raw_name = GetOptionalString(obj, "name");
      const std::string name =
          raw_name.has_value() ? TrimWhitespace(*raw_name) : std::string{};
      if (name.empty()) {
        WriteStdoutJsonLine(MakeErrorResponse(id, "set_session_name",
                                              "Session name cannot be empty"));
        return;
      }
      auto st = runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SetSessionName{.name = name}});
      if (!st.has_value()) {
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "set_session_name", st.error().message));
        return;
      }
      WriteStdoutJsonLine(MakeSuccessResponse(id, "set_session_name"));
      return;
    }
    if (type == "export_html") {
      const auto output_path = GetOptionalString(obj, "outputPath");
      auto st = runtime_.Session().Submit(
          pike::session::SessionCommand{pike::session::ExportSession{
              .output_path = output_path.value_or(std::string{}),
              .format = pike::session::SessionExportFormat::kHtml,
          }});
      if (!st.has_value()) {
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "export_html", st.error().message));
        return;
      }
      const pike::session::ReadModelBase snap = runtime_.Session().Snapshot();
      JsonObj data;
      data["path"] = snap.last_export_path;
      WriteStdoutJsonLine(
          MakeObjectResponse(id, "export_html", std::move(data)));
      return;
    }

    WriteStdoutJsonLine(
        MakeErrorResponse(id, type, "Unknown command: " + type));
  }

  void HandlePrompt(const std::optional<std::string>& id, const JsonObj& obj) {
    const auto message = GetOptionalString(obj, "message");
    if (!message.has_value()) {
      WriteStdoutJsonLine(
          MakeErrorResponse(id, "prompt", "Missing string `message` field"));
      return;
    }
    auto images = ParseOptionalImages(obj);
    if (!images.has_value()) {
      WriteStdoutJsonLine(
          MakeErrorResponse(id, "prompt", images.error().message));
      return;
    }

    const pike::session::ReadModelBase snap = runtime_.Session().Snapshot();
    const bool is_streaming =
        snap.status == pike::session::SessionStatus::kRunning;
    const auto behavior = GetOptionalString(obj, "streamingBehavior");

    if (is_streaming) {
      if (!behavior.has_value()) {
        WriteStdoutJsonLine(MakeErrorResponse(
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
        WriteStdoutJsonLine(MakeErrorResponse(
            id, "prompt",
            "Invalid streamingBehavior; expected \"steer\" or \"followUp\""));
        return;
      }
      auto st = runtime_.Session().Submit(
          pike::session::SessionCommand{pike::session::SubmitPrompt{
              .prompt = *message,
              .images = std::move(*images),
              .delivery = delivery,
              .queue_only = true,
          }});
      if (!st.has_value()) {
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "prompt", st.error().message));
        return;
      }
      JsonObj data;
      data["disposition"] = std::string{"queued"};
      WriteStdoutJsonLine(MakeObjectResponse(id, "prompt", std::move(data)));
      return;
    }

    pending_prompt_ack_ = PendingRpc{.id = id, .command = "prompt"};
    auto st = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::SubmitPrompt{
            .prompt = *message,
            .images = std::move(*images),
            .delivery = pike::session::PromptDelivery::kSteer,
            .queue_only = false,
        }});
    if (!st.has_value()) {
      pending_prompt_ack_.reset();
      WriteStdoutJsonLine(MakeErrorResponse(id, "prompt", st.error().message));
      return;
    }
    // If PromptAdmitted was not emitted synchronously (defensive fallback),
    // still acknowledge immediately.
    if (pending_prompt_ack_.has_value()) {
      PendingRpc ack = std::move(*pending_prompt_ack_);
      pending_prompt_ack_.reset();
      JsonObj data;
      data["disposition"] = std::string{"started"};
      WriteStdoutJsonLine(
          MakeObjectResponse(ack.id, ack.command, std::move(data)));
    }
  }

  void HandleQueuedInput(const std::optional<std::string>& id,
                         std::string_view command_name,
                         pike::session::PromptDelivery delivery,
                         const JsonObj& obj) {
    const auto message = GetOptionalString(obj, "message");
    if (!message.has_value()) {
      WriteStdoutJsonLine(MakeErrorResponse(id, command_name,
                                            "Missing string `message` field"));
      return;
    }
    auto images = ParseOptionalImages(obj);
    if (!images.has_value()) {
      WriteStdoutJsonLine(
          MakeErrorResponse(id, command_name, images.error().message));
      return;
    }
    auto st = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::SubmitPrompt{
            .prompt = *message,
            .images = std::move(*images),
            .delivery = delivery,
            .queue_only = true,
        }});
    if (!st.has_value()) {
      WriteStdoutJsonLine(
          MakeErrorResponse(id, command_name, st.error().message));
      return;
    }
    JsonObj data;
    data["disposition"] = std::string{"queued"};
    WriteStdoutJsonLine(MakeObjectResponse(id, command_name, std::move(data)));
  }

  void HandleBash(const std::optional<std::string>& id, const JsonObj& obj) {
    const auto command = GetOptionalString(obj, "command");
    if (!command.has_value() || command->empty()) {
      WriteStdoutJsonLine(
          MakeErrorResponse(id, "bash", "Missing non-empty `command` field"));
      return;
    }
    if (pending_bash_.has_value()) {
      WriteStdoutJsonLine(MakeErrorResponse(
          id, "bash", "a user bash command is already running"));
      return;
    }
    const bool exclude_from_context =
        GetOptionalBool(obj, "excludeFromContext").value_or(false);
    pending_bash_ = PendingRpc{.id = id, .command = "bash"};
    auto st = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::RunUserBash{
            .command = *command,
            .exclude_from_context = exclude_from_context,
        }});
    if (!st.has_value()) {
      pending_bash_.reset();
      WriteStdoutJsonLine(MakeErrorResponse(id, "bash", st.error().message));
    }
  }

  void HandleGetState(const std::optional<std::string>& id) {
    const pike::session::ReadModelBase snap = runtime_.Session().Snapshot();
    const auto model_info = ResolveCurrentModelInfo(snap);

    JsonObj state;
    if (model_info.has_value()) {
      state["model"] = ParseRawJson(
          SerializeModelInfoJson(*model_info, runtime_.ProviderName()));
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
    state["messageCount"] =
        static_cast<double>(CountActiveBranchMessages(snap));
    state["pendingMessageCount"] =
        static_cast<double>(snap.queued_prompts.size());

    WriteStdoutJsonLine(MakeObjectResponse(id, "get_state", std::move(state)));
  }

  void HandleSetModel(const std::optional<std::string>& id,
                      const JsonObj& obj) {
    const auto model_id = GetOptionalString(obj, "modelId");
    const auto provider = GetOptionalString(obj, "provider");
    if (!model_id.has_value() || model_id->empty()) {
      WriteStdoutJsonLine(
          MakeErrorResponse(id, "set_model", "Missing `modelId` field"));
      return;
    }
    const auto& available = runtime_.AvailableModels();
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
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "set_model", "Model not found: " + ref));
        return;
      }
      auto st = runtime_.SwitchModel(found->id);
      if (!st.has_value()) {
        WriteStdoutJsonLine(
            MakeErrorResponse(id, "set_model", st.error().message));
        return;
      }
      WriteStdoutJsonLine(
          MakeSuccessResponse(id, "set_model",
                              ParseRawJson(SerializeModelInfoJson(
                                  *found, runtime_.ProviderName()))));
      return;
    }

    // Unmanaged mock adapter fallback.
    auto st = runtime_.SwitchModel(*model_id);
    if (!st.has_value()) {
      WriteStdoutJsonLine(
          MakeErrorResponse(id, "set_model", st.error().message));
      return;
    }
    const pike::session::ReadModelBase snap = runtime_.Session().Snapshot();
    const auto info = ResolveCurrentModelInfo(snap);
    pike::ai::ModelInfo fallback =
        info.value_or(pike::ai::ModelInfo{.id = *model_id, .name = *model_id});
    WriteStdoutJsonLine(
        MakeSuccessResponse(id, "set_model",
                            ParseRawJson(SerializeModelInfoJson(
                                fallback, runtime_.ProviderName()))));
  }

  void HandleCycleModel(const std::optional<std::string>& id,
                        const JsonObj& obj) {
    const auto direction = GetOptionalString(obj, "direction");
    const bool backward = direction.has_value() && *direction == "backward";

    const bool is_scoped = !runtime_.ScopedModels().empty();
    struct Candidate {
      pike::ai::ModelInfo model;
      std::optional<pike::ai::ThinkingLevel> thinking;
    };
    std::vector<Candidate> list;
    if (is_scoped) {
      for (const pike::ai::ScopedModel& sm : runtime_.ScopedModels()) {
        list.push_back(
            Candidate{.model = sm.model, .thinking = sm.thinking_level});
      }
    } else {
      for (const pike::ai::ModelInfo& m : runtime_.AvailableModels()) {
        list.push_back(Candidate{.model = m, .thinking = std::nullopt});
      }
    }

    if (list.empty()) {
      WriteStdoutJsonLine(MakeNullResponse(id, "cycle_model"));
      return;
    }

    const pike::session::ReadModelBase snap = runtime_.Session().Snapshot();
    int current_index = -1;
    for (std::size_t i = 0; i < list.size(); ++i) {
      if (list[i].model.id == snap.model) {
        current_index = static_cast<int>(i);
        break;
      }
    }

    std::size_t next_index = 0;
    if (current_index == -1) {
      next_index = backward ? (list.size() - 1) : 0;
    } else if (list.size() == 1) {
      WriteStdoutJsonLine(MakeNullResponse(id, "cycle_model"));
      return;
    } else if (backward) {
      next_index = (static_cast<std::size_t>(current_index) + list.size() - 1) %
                   list.size();
    } else {
      next_index = (static_cast<std::size_t>(current_index) + 1) % list.size();
    }

    const Candidate& chosen = list[next_index];
    auto st = runtime_.SwitchModel(chosen.model.id);
    if (!st.has_value()) {
      WriteStdoutJsonLine(
          MakeErrorResponse(id, "cycle_model", st.error().message));
      return;
    }
    if (chosen.thinking.has_value()) {
      (void)runtime_.Session().Submit(pike::session::SessionCommand{
          pike::session::SetThinkingLevel{.level = *chosen.thinking}});
    } else {
      // Clamp current thinking level against the newly selected model.
      if (const auto current_lvl =
              pike::ai::ParseThinkingLevel(snap.thinking_level);
          current_lvl.has_value()) {
        const pike::ai::ThinkingLevel clamped =
            chosen.model.ClampThinking(*current_lvl);
        if (clamped != *current_lvl) {
          (void)runtime_.Session().Submit(pike::session::SessionCommand{
              pike::session::SetThinkingLevel{.level = clamped}});
        }
      }
    }

    const pike::session::ReadModelBase after = runtime_.Session().Snapshot();
    JsonObj data;
    data["model"] = ParseRawJson(
        SerializeModelInfoJson(chosen.model, runtime_.ProviderName()));
    data["thinkingLevel"] = after.thinking_level;
    data["isScoped"] = is_scoped;
    WriteStdoutJsonLine(MakeObjectResponse(id, "cycle_model", std::move(data)));
  }

  void HandleGetAvailableModels(const std::optional<std::string>& id) {
    JsonArr models;
    if (!runtime_.AvailableModels().empty()) {
      for (const pike::ai::ModelInfo& m : runtime_.AvailableModels()) {
        models.push_back(
            ParseRawJson(SerializeModelInfoJson(m, runtime_.ProviderName())));
      }
    } else if (const auto cur =
                   ResolveCurrentModelInfo(runtime_.Session().Snapshot());
               cur.has_value()) {
      models.push_back(
          ParseRawJson(SerializeModelInfoJson(*cur, runtime_.ProviderName())));
    }
    JsonObj data;
    data["models"] = std::move(models);
    WriteStdoutJsonLine(
        MakeObjectResponse(id, "get_available_models", std::move(data)));
  }

  void HandleSetThinkingLevel(const std::optional<std::string>& id,
                              const JsonObj& obj) {
    const auto level_str = GetOptionalString(obj, "level");
    const auto parsed = level_str.has_value()
                            ? pike::ai::ParseThinkingLevel(*level_str)
                            : std::nullopt;
    if (!parsed.has_value()) {
      WriteStdoutJsonLine(MakeErrorResponse(
          id, "set_thinking_level",
          "Invalid thinking level; expected off, minimal, low, medium, high, "
          "xhigh, or max"));
      return;
    }
    auto st = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SetThinkingLevel{.level = *parsed}});
    if (!st.has_value()) {
      WriteStdoutJsonLine(
          MakeErrorResponse(id, "set_thinking_level", st.error().message));
      return;
    }
    WriteStdoutJsonLine(MakeSuccessResponse(id, "set_thinking_level"));
  }

  void HandleCycleThinkingLevel(const std::optional<std::string>& id) {
    const pike::session::ReadModelBase snap = runtime_.Session().Snapshot();
    const auto model_info = ResolveCurrentModelInfo(snap);
    if (model_info.has_value() && !model_info->SupportsReasoning()) {
      WriteStdoutJsonLine(MakeNullResponse(id, "cycle_thinking_level"));
      return;
    }
    const std::vector<pike::ai::ThinkingLevel> levels =
        pike::ai::AvailableThinkingLevels(model_info);
    if (levels.size() <= 1) {
      WriteStdoutJsonLine(MakeNullResponse(id, "cycle_thinking_level"));
      return;
    }
    const pike::ai::ThinkingLevel current =
        pike::ai::ParseThinkingLevel(snap.thinking_level)
            .value_or(pike::ai::ThinkingLevel::kOff);
    std::size_t idx = 0;
    for (std::size_t i = 0; i < levels.size(); ++i) {
      if (levels[i] == current) {
        idx = (i + 1) % levels.size();
        break;
      }
    }
    const pike::ai::ThinkingLevel next = levels[idx];
    auto st = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SetThinkingLevel{.level = next}});
    if (!st.has_value()) {
      WriteStdoutJsonLine(
          MakeErrorResponse(id, "cycle_thinking_level", st.error().message));
      return;
    }
    JsonObj data;
    data["level"] = std::string{pike::ai::ThinkingLevelName(next)};
    WriteStdoutJsonLine(
        MakeObjectResponse(id, "cycle_thinking_level", std::move(data)));
  }

  void HandleGetAvailableThinkingLevels(const std::optional<std::string>& id) {
    const pike::session::ReadModelBase snap = runtime_.Session().Snapshot();
    const auto model_info = ResolveCurrentModelInfo(snap);
    JsonArr levels;
    for (const pike::ai::ThinkingLevel lvl :
         pike::ai::AvailableThinkingLevels(model_info)) {
      levels.push_back(std::string{pike::ai::ThinkingLevelName(lvl)});
    }
    JsonObj data;
    data["levels"] = std::move(levels);
    WriteStdoutJsonLine(MakeObjectResponse(id, "get_available_thinking_levels",
                                           std::move(data)));
  }

  void HandleCompact(const std::optional<std::string>& id, const JsonObj& obj) {
    if (pending_compact_.has_value()) {
      WriteStdoutJsonLine(
          MakeErrorResponse(id, "compact", "compaction is already running"));
      return;
    }
    const auto instructions = GetOptionalString(obj, "customInstructions");
    pending_compact_ = PendingRpc{.id = id, .command = "compact"};
    auto st = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::CompactSession{
            .instructions = instructions.value_or(std::string{}),
        }});
    if (!st.has_value() && pending_compact_.has_value()) {
      pending_compact_.reset();
      WriteStdoutJsonLine(MakeErrorResponse(id, "compact", st.error().message));
    }
  }

  pike::frontend::FrontendRuntime& runtime_;
  JsonEventProjector projector_{};
  std::optional<PendingRpc> pending_prompt_ack_{};
  std::optional<PendingRpc> pending_bash_{};
  std::optional<PendingRpc> pending_compact_{};
  pike::session::ReadModelSubscription subscription_;
};

}  // namespace

int RunRpcMode(const RpcOptions& options) {
  ::setenv("AI_AGENT", "pike", 1);
  ::setenv("PIKE_CODING_AGENT", "true", 1);

  auto runtime = pike::frontend::FrontendRuntime::Open(
      pike::frontend::FrontendRuntime::Options{
          .session = options.session,
          .resources = options.resources,
          .tools = options.tools,
          .model_pattern = options.model_pattern,
          .model_scope_patterns = options.model_scope_patterns,
          .thinking_level = options.thinking_level,
          .offline = options.offline,
          .verbose = options.verbose,
      },
      [](std::string_view server_name, std::string_view url) {
        WriteStderrLine("MCP server '" + std::string{server_name} +
                        "' requires OAuth authorization; open:\n" +
                        std::string{url});
      });
  if (!runtime.has_value()) {
    WriteStderrLine(pike::FormatError(runtime.error()));
    return 2;
  }

  for (const std::string& diag : (*runtime)->StartupDiagnostics()) {
    WriteStderrLine("Warning: " + diag);
  }

  RpcSessionDriver driver{**runtime};
  pike::EventLoop& loop = (*runtime)->Loop();
  const pike::OpId shutdown_op = loop.CreateOp();

  // Configure stdin non-blocking so the single-threaded EventLoop drives
  // incoming JSONL commands concurrently with active streams and tool calls.
  const int orig_flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
  if (orig_flags >= 0) {
    (void)::fcntl(STDIN_FILENO, F_SETFL, orig_flags | O_NONBLOCK);
  }

  std::string read_buffer;
  bool fd_registered = false;
  bool closed = false;

  auto flush_lines = [&]() {
    while (true) {
      const std::size_t nl = read_buffer.find('\n');
      if (nl == std::string::npos) {
        break;
      }
      std::string line = read_buffer.substr(0, nl);
      read_buffer.erase(0, nl + 1);
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      driver.HandleLine(line);
    }
  };

  auto handle_eof = [&]() {
    if (closed) {
      return;
    }
    closed = true;
    if (!read_buffer.empty()) {
      if (read_buffer.back() == '\r') {
        read_buffer.pop_back();
      }
      std::string trailing = std::move(read_buffer);
      read_buffer.clear();
      if (!trailing.empty()) {
        driver.HandleLine(trailing);
      }
    }
    if (fd_registered) {
      (void)loop.RemoveFd(STDIN_FILENO);
      fd_registered = false;
    }
    if ((*runtime)->Session().HasActiveWork()) {
      (void)(*runtime)->Session().Submit(
          pike::session::SessionCommand{pike::session::InterruptRun{}});
    }
    loop.Complete(shutdown_op);
  };

  auto drain_stdin = [&]() {
    char chunk[8192];
    while (!closed) {
      const ssize_t n = ::read(STDIN_FILENO, chunk, sizeof(chunk));
      if (n > 0) {
        read_buffer.append(chunk, static_cast<std::size_t>(n));
        flush_lines();
        continue;
      }
      if (n == 0) {
        handle_eof();
        return;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return;
      }
      handle_eof();
      return;
    }
  };

  const pike::Status reg = loop.RegisterFd(
      STDIN_FILENO, EPOLLIN | EPOLLRDHUP | EPOLLHUP,
      [&drain_stdin, &handle_eof](std::uint32_t events) {
        if ((events & (EPOLLIN | EPOLLHUP | EPOLLRDHUP | EPOLLERR)) != 0U) {
          drain_stdin();
          if ((events & (EPOLLHUP | EPOLLRDHUP | EPOLLERR)) != 0U) {
            handle_eof();
          }
        }
      });

  if (reg.has_value()) {
    fd_registered = true;
  } else {
    // Regular files and /dev/null return EPERM from epoll_ctl; drain them on
    // the reactor's first tick instead.
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{0},
                                  [&drain_stdin, &handle_eof]() {
                                    drain_stdin();
                                    handle_eof();
                                  });
  }

  // Top-level CLI driver pump (permitted outer boundary per ADR-0012).
  while (!closed) {
    const pike::Status st = loop.RunUntil(
        shutdown_op, pike::EventLoop::Now() + std::chrono::hours{24});
    if (st.has_value()) {
      break;
    }
    if (st.error().code != pike::ErrorCode::kTimeout) {
      WriteStderrLine(pike::FormatError(st.error()));
      if (fd_registered) {
        (void)loop.RemoveFd(STDIN_FILENO);
      }
      if (orig_flags >= 0) {
        (void)::fcntl(STDIN_FILENO, F_SETFL, orig_flags);
      }
      return 1;
    }
  }

  if (fd_registered) {
    (void)loop.RemoveFd(STDIN_FILENO);
  }
  if (orig_flags >= 0) {
    (void)::fcntl(STDIN_FILENO, F_SETFL, orig_flags);
  }
  return 0;
}

}  // namespace pike::cli
