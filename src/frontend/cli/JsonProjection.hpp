#pragma once

#include "JsonRpcWire.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/support/Result.hpp"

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

// Builds a ModelInfo entry in pi's RPC/JSON Model wire shape.
[[nodiscard]] wire::ModelWire BuildModelInfoWire(
    const pike::ai::ModelInfo& info,
    std::string_view fallback_provider = "gateway");

// Builds the active branch's messages from ReadModelBase as pi AgentMessage
// wire objects (for RPC `get_messages`).
[[nodiscard]] std::vector<wire::AgentMessageWire> BuildBranchMessagesWire(
    const pike::session::ReadModelBase& base);

// Counts how many records on the active branch project to pi AgentMessage
// objects (for RPC `get_state` `messageCount`) without allocating wire objects.
[[nodiscard]] std::size_t CountBranchMessages(
    const pike::session::ReadModelBase& base);

// Builds pi's SessionStats wire object from ReadModelBase + optional model
// info.
[[nodiscard]] wire::SessionStatsWire BuildSessionStatsWire(
    const pike::session::ReadModelBase& base,
    const std::optional<pike::ai::ModelInfo>& model_info);

// Builds pi's `get_fork_messages` wire array (`[{entryId, text}, ...]`) from
// ReadModelBase.
[[nodiscard]] std::vector<wire::ForkMessageWire> BuildForkMessagesWire(
    const pike::session::ReadModelBase& base);

// Builds pi's `get_commands` wire array (prompt templates + skill commands)
// from ReadModelBase::resources.
[[nodiscard]] std::vector<wire::RpcSlashCommandWire> BuildCommandsWire(
    const pike::session::ReadModelBase& base);

// Builds a UserBashRecord in pi's BashResult wire shape.
[[nodiscard]] wire::BashResultWire BuildBashResultWire(
    const pike::session::UserBashRecord& record);

// Builds a CompactionFinished patch in pi's CompactionResult wire shape.
[[nodiscard]] wire::CompactionResultWire BuildCompactionResultWire(
    const pike::session::CompactionFinished& finished);

// Builds pi's `get_entries` response payload (`{entries, leafId}`) from
// ReadModelBase, optionally starting strictly after `since`. Returns
// `kInvalidArgument` when `since` does not match any entry id.
[[nodiscard]] pike::Result<wire::RpcEntriesDataWire> BuildEntriesWire(
    const pike::session::ReadModelBase& base,
    const std::optional<std::string>& since = std::nullopt);

// Builds pi's `get_tree` response payload (`{tree, leafId}`) from
// ReadModelBase, supporting multiple roots, orphaned entries, and labels.
[[nodiscard]] wire::RpcTreeDataWire BuildTreeWire(
    const pike::session::ReadModelBase& base);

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
