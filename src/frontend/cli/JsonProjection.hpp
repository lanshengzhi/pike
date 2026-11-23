#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/session/ReadModel.hpp"

#include <glaze/glaze.hpp>

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::cli {

// Serializes the pi JSONL v3 `session` header object (single-line JSON without
// trailing newline) directly from a ReadModelBase snapshot (ADR-0004).
[[nodiscard]] std::string SerializeSessionHeaderJson(
    const pike::session::ReadModelBase& base);

// Builds a ModelInfo entry in pi's RPC/JSON Model object shape.
[[nodiscard]] glz::generic BuildModelInfoJson(
    const pike::ai::ModelInfo& info,
    std::string_view fallback_provider = "gateway");

// Builds the active branch's messages from ReadModelBase as a JSON array of
// pi AgentMessage objects (for RPC `get_messages`).
[[nodiscard]] glz::generic BuildBranchMessagesJson(
    const pike::session::ReadModelBase& base);

// Counts how many records on the active branch project to pi AgentMessage
// objects (for RPC `get_state` `messageCount`) without allocating JSON.
[[nodiscard]] std::size_t CountBranchMessages(
    const pike::session::ReadModelBase& base);

// Builds pi's SessionStats object from ReadModelBase + optional model info.
[[nodiscard]] glz::generic BuildSessionStatsJson(
    const pike::session::ReadModelBase& base,
    const std::optional<pike::ai::ModelInfo>& model_info);

// Builds pi's `get_fork_messages` array (`[{entryId, text}, ...]`) from
// ReadModelBase.
[[nodiscard]] glz::generic BuildForkMessagesJson(
    const pike::session::ReadModelBase& base);

// Builds pi's `get_commands` array (prompt templates + skill commands) from
// ReadModelBase::resources.
[[nodiscard]] glz::generic BuildCommandsJson(
    const pike::session::ReadModelBase& base);

// Builds a UserBashRecord in pi's BashResult object shape.
[[nodiscard]] glz::generic BuildBashResultJson(
    const pike::session::UserBashRecord& record);

// Builds a CompactionFinished patch in pi's CompactionResult object shape.
[[nodiscard]] glz::generic BuildCompactionResultJson(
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
