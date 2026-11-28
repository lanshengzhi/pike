#pragma once

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/ReadModel.hpp"

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::cli::detail {

// Translates internal `ReadModelEvent` patches into the JSONL agent event
// stream shared by `--mode json` and `--mode rpc` (`agent_start`, `turn_start`,
// `message_start`, `message_update`, `message_end`, `tool_execution_*`,
// `turn_end`, `agent_end`, `agent_settled`, `entry_appended`, `queue_update`,
// `compaction_*`, `auto_retry_*`, `bash_execution_update`,
// `session_info_changed`, `thinking_level_changed`).
class JsonEventEmitter {
 public:
  JsonEventEmitter();
  ~JsonEventEmitter();

  JsonEventEmitter(const JsonEventEmitter&) = delete;
  JsonEventEmitter& operator=(const JsonEventEmitter&) = delete;
  JsonEventEmitter(JsonEventEmitter&&) = delete;
  JsonEventEmitter& operator=(JsonEventEmitter&&) = delete;

  void Reset();

  // Appends serialized JSONL event lines (without trailing newlines) into
  // `out_lines`. Collecting lines instead of invoking callbacks inline lets
  // callers guard lifetimes cleanly between emitted lines.
  void OnEvent(const pike::session::ReadModelEvent& event,
               const pike::session::ReadModelBase& snap,
               std::vector<std::string>& out_lines,
               std::span<const pike::ai::ProviderStatus> providers = {});

 private:
  struct State;
  std::unique_ptr<State> state_;
};

// Wire object encoders returning raw JSON strings for RPC data payloads.
[[nodiscard]] std::string EncodeWireModelJson(
    const pike::ai::ModelInfo& model,
    std::span<const pike::ai::ProviderStatus> providers = {});
[[nodiscard]] std::string EncodeWireUsageJson(
    const pike::ai::TokenUsage& usage);
[[nodiscard]] std::string EncodeWireSessionStatsJson(
    const pike::session::SessionStats& stats,
    const pike::session::ReadModelBase& snap);
[[nodiscard]] std::string EncodeWireSessionTreeJson(
    const pike::session::ReadModelBase& snap);
[[nodiscard]] std::string EncodeWireCompactionResultJson(
    const pike::session::CompactionFinished& finished);
[[nodiscard]] std::string FormatWireQueueMode(std::string_view internal_mode);

}  // namespace pike::cli::detail
