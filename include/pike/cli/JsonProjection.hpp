#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/session/ReadModel.hpp"

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace pike::cli {

// Serializes the pi JSONL v3 `session` header object (single-line JSON without
// trailing newline) directly from a ReadModelBase snapshot (ADR-0004).
[[nodiscard]] std::string SerializeSessionHeaderJson(
    const pike::session::ReadModelBase& base);

// Serializes a ModelInfo entry into pi's RPC/JSON Model object shape.
[[nodiscard]] std::string SerializeModelInfoJson(
    const pike::ai::ModelInfo& info,
    std::string_view fallback_provider = "gateway");

// Serializes the active branch's messages from ReadModelBase into a JSON array
// of pi AgentMessage objects (for RPC `get_messages`).
[[nodiscard]] std::string SerializeBranchMessagesJson(
    const pike::session::ReadModelBase& base);

// Extracts the trimmed text of the last substantive assistant message on the
// active branch, matching pi's AgentSession.getLastAssistantText().
[[nodiscard]] std::optional<std::string> ExtractLastAssistantText(
    const pike::session::ReadModelBase& base);

// Serializes pi's SessionStats object from ReadModelBase + optional model info.
[[nodiscard]] std::string SerializeSessionStatsJson(
    const pike::session::ReadModelBase& base,
    const std::optional<pike::ai::ModelInfo>& model_info);

// Serializes pi's `get_fork_messages` array (`[{entryId, text}, ...]`) from
// ReadModelBase.
[[nodiscard]] std::string SerializeForkMessagesJson(
    const pike::session::ReadModelBase& base);

// Serializes pi's `get_commands` array (prompt templates + skill commands) from
// ReadModelBase::resources.
[[nodiscard]] std::string SerializeCommandsJson(
    const pike::session::ReadModelBase& base);

// Serializes a UserBashRecord into pi's BashResult object shape.
[[nodiscard]] std::string SerializeBashResultJson(
    const pike::session::UserBashRecord& record);

// Serializes a CompactionFinished patch into pi's CompactionResult object
// shape.
[[nodiscard]] std::string SerializeCompactionResultJson(
    const pike::session::CompactionFinished& finished);

// Pure, stateful ReadModel -> pi JSONL event projector shared by `--mode json`
// and `--mode rpc` (ADR-0004). Consumes ReadModelEvent values and produces
// zero or more single-line JSON strings (without trailing '\n').
class JsonEventProjector {
 public:
  JsonEventProjector();
  ~JsonEventProjector();
  JsonEventProjector(JsonEventProjector&&) noexcept;
  JsonEventProjector& operator=(JsonEventProjector&&) noexcept;
  JsonEventProjector(const JsonEventProjector&) = delete;
  JsonEventProjector& operator=(const JsonEventProjector&) = delete;

  [[nodiscard]] std::vector<std::string> OnEvent(
      const pike::session::ReadModelEvent& event);

  [[nodiscard]] const pike::session::ReadModelBase& State() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::cli
