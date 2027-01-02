#pragma once

#include "HostInput.hpp"
#include "pike/cli/GenerateCommand.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/MediaBlobStore.hpp"

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace pike::cli::daemon_detail {

struct DaemonRequestWire {
  std::optional<std::string> id{};
  std::string type{};
  // Canonical unified SessionSpec Wire Struct (raw JSON decoded in-place onto
  // daemon defaults so omitted fields inherit `pike daemon start` defaults):
  std::optional<pike::json::RawJson> session_spec{};
  // Control-level & attach parameters:
  std::string key{};
  std::optional<std::uint32_t> protocol_version{};
  std::optional<pike::frontend::HistoryProjection> history_projection{};
  bool defer_snapshot_until_initialize{false};
  std::string prompt{};
  std::vector<std::string> prompts{};
  bool force{false};
  bool refresh{false};
  bool stream_events{false};
  bool literal_first_prompt{false};
  // Non-session RPC parameters (`daemon_probe`, `daemon_workspace_snapshot`,
  // `daemon_fork_session`):
  std::optional<std::string> cwd{};
  std::optional<bool> offline{};
  std::optional<bool> project_trust_override{};
  std::optional<std::string> session_dir{};
  std::optional<std::string> source_locator{};
  std::optional<std::string> source_key{};
  std::optional<std::string> up_to_turn_id{};
  std::optional<std::string> up_to_entry_id{};
  std::optional<std::string> target_cwd{};
  // Direct text generation RPC parameters (`daemon_generate_text`):
  std::optional<std::string> model{};
  std::optional<std::string> thinking{};
  std::optional<std::string> system_prompt{};
  std::vector<pike::AttachmentInput> attachments{};
  std::optional<GenerateOutputSchemaWire> output_schema{};
  std::optional<std::int32_t> max_tokens{};
  std::optional<double> temperature{};
  std::optional<std::uint64_t> timeout_ms{};
  std::optional<GenerateInvestigateOptions> investigate{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = DaemonRequestWire;
    return std::tuple{
        Field("id", &T::id),
        Field("type", &T::type),
        Field("session_spec", &T::session_spec),
        Field("key", &T::key),
        Field("protocol_version", &T::protocol_version),
        Field("history_projection", &T::history_projection),
        Field("defer_snapshot_until_initialize",
              &T::defer_snapshot_until_initialize),
        Field("prompt", &T::prompt),
        Field("prompts", &T::prompts),
        Field("force", &T::force),
        Field("refresh", &T::refresh),
        Field("stream_events", &T::stream_events),
        Field("literal_first_prompt", &T::literal_first_prompt),
        Field("cwd", &T::cwd),
        Field("offline", &T::offline),
        Field("project_trust_override", &T::project_trust_override),
        Field("session_dir", &T::session_dir),
        Field("source_locator", &T::source_locator),
        Field("source_key", &T::source_key),
        Field("up_to_turn_id", &T::up_to_turn_id),
        Field("up_to_entry_id", &T::up_to_entry_id),
        Field("target_cwd", &T::target_cwd),
        Field("model", &T::model),
        Field("thinking", &T::thinking),
        Field("system_prompt", &T::system_prompt),
        Field("attachments", &T::attachments),
        Field("output_schema", &T::output_schema),
        Field("max_tokens", &T::max_tokens),
        Field("temperature", &T::temperature),
        Field("timeout_ms", &T::timeout_ms),
        Field("investigate", &T::investigate),
    };
  }
};

inline constexpr pike::json::DecodePolicy kDaemonDecodePolicy{
    .unknown_keys = pike::json::UnknownKeyPolicy::kReject,
    .invalid_fields = pike::json::InvalidFieldPolicy::kFail,
};

// Both forms share the same command fields. Only flat requests carry id and
// type alongside those fields.
inline pike::Status DecodeDaemonRequest(pike::json::View root,
                                        DaemonRequestWire& req) {
  PIKE_TRY(host_wire::CheckUniqueKeys(root));
  const bool wrapped = root.GetString("type") == "request";
  const auto command =
      root.GetString(wrapped ? "command" : "type").value_or("");
  if (wrapped) {
    host_wire::EnvelopeWire envelope{};
    PIKE_TRY(pike::json::FromJson(root, envelope));
    root = root.Find("params");
  }
  std::vector<std::string_view> allowed;
  if (!wrapped) allowed = {"type", "id"};
  const auto allow = [&](std::initializer_list<std::string_view> fields) {
    allowed.insert(allowed.end(), fields.begin(), fields.end());
  };
  if (command == "daemon_attach" || command == "daemon_open_session" ||
      command == "daemon_run") {
    allow({"key", "session_spec", "history_projection"});
    if (command == "daemon_attach")
      allow({"protocol_version", "defer_snapshot_until_initialize"});
    if (command == "daemon_run")
      allow({"prompt", "prompts", "attachments", "stream_events",
             "literal_first_prompt"});
  } else if (command == "daemon_close_session") {
    allow({"key", "force"});
  } else if (command == "daemon_fork_session") {
    allow({"source_locator", "source_key", "up_to_turn_id", "up_to_entry_id",
           "target_cwd", "session_dir"});
  } else if (command == "daemon_probe" ||
             command == "daemon_workspace_snapshot") {
    allow({"cwd", "refresh", "offline", "project_trust_override"});
  } else if (command == "daemon_generate_text") {
    allow({"offline", "model", "thinking", "system_prompt", "prompt",
           "attachments", "output_schema", "max_tokens", "temperature",
           "timeout_ms", "investigate"});
  }
  if (root.IsObject()) {
    PIKE_TRY(root.RejectUnknownKeys(allowed));
    if (root.Contains("prompt") && root.Contains("prompts")) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "provide either prompt or prompts");
    }
    PIKE_TRY(pike::json::FromJson(root, req, kDaemonDecodePolicy));
  } else if (!wrapped || root) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "params must be an object");
  }
  req.type = command;
  return pike::Ok();
}

}  // namespace pike::cli::daemon_detail
