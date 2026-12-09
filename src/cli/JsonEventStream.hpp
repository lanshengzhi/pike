#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/support/Json.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pike::cli::detail {

// Translates internal `ReadModelEvent` patches into the JSONL agent event
// stream shared by `--mode json` and `--mode rpc`.
class JsonEventEmitter {
 public:
  void Reset();
  void OnEvent(const pike::session::ReadModelEvent& event,
               const pike::session::ReadModelBase& snap,
               std::vector<std::string>& out_lines,
               pike::ai::ModelRuntime::ConstCatalogView catalog);

 private:
  enum class BlockKind : std::uint8_t { kNone = 0, kThinking, kText };
  struct ActiveToolInfo {
    std::string tool_name{};
    pike::json::RawJson args{"{}"};
  };

  void EnsureTurnStarted(std::vector<std::string>& out);
  void EnsureAssistantStarted(const pike::session::ReadModelBase& snap,
                              pike::ai::ModelRuntime::ConstCatalogView catalog,
                              std::vector<std::string>& out);
  void CloseActiveBlock(std::vector<std::string>& out);
  void EmitTurnEnd(std::vector<std::string>& out);
  void HandleDelta(BlockKind kind, std::string_view text,
                   const pike::session::ReadModelBase& snap,
                   pike::ai::ModelRuntime::ConstCatalogView catalog,
                   std::vector<std::string>& out);
  void HandleRecordAppended(const pike::session::RecordAppended& p,
                            const pike::session::ReadModelBase& snap,
                            pike::ai::ModelRuntime::ConstCatalogView catalog,
                            std::vector<std::string>& out);
  void HandleToolCompleted(const pike::session::ToolCompleted& p,
                           std::vector<std::string>& out);
  void HandleRunFinished(const pike::session::RunFinished& p,
                         const pike::session::ReadModelBase& snap,
                         std::vector<std::string>& out);

  bool in_run_{false}, in_turn_{false}, in_assistant_msg_{false},
      in_retry_{false};
  BlockKind active_block_{BlockKind::kNone};
  std::size_t content_index_{0}, active_tools_in_flight_{0};
  std::uint32_t retry_attempt_{0};
  std::string block_buffer_{};
  pike::ai::TokenUsage current_usage_{};
  std::unordered_map<std::string, ActiveToolInfo> active_tools_{};
  std::optional<pike::json::RawJson> last_turn_assistant_{};
  std::vector<pike::json::RawJson> turn_tool_results_{}, run_messages_{};
};

void WriteOptNonEmpty(pike::json::Writer& w, std::string_view key,
                      std::string_view s);
void WriteNullableString(pike::json::Writer& w, std::string_view key,
                         std::string_view s);
void WriteActiveBackgroundJobJson(pike::json::Writer& w,
                                  const pike::session::ActiveBackgroundJob& j);
void WriteWireModelJson(pike::json::Writer& w, const pike::ai::ModelInfo& m,
                        pike::ai::ModelRuntime::ConstCatalogView catalog);
void WriteWireSessionStatsJson(pike::json::Writer& w,
                               const pike::session::SessionStats& stats,
                               const pike::session::ReadModelBase& snap);
void WriteWireSessionTreeJson(pike::json::Writer& w,
                              const pike::session::ReadModelBase& snap);
void WriteWireCompactionResultJson(
    pike::json::Writer& w, const pike::session::CompactionFinished& fin);
void WriteWireTokenUsageJson(pike::json::Writer& writer,
                             const pike::ai::TokenUsage& usage,
                             bool always_include_cost = false);
void WriteWireContentBlocksJson(pike::json::Writer& writer,
                                std::span<const pike::ai::ContentBlock> blocks,
                                bool include_text_signature = true);
void WriteWireToolCallBlockJson(pike::json::Writer& writer, std::string_view id,
                                std::string_view name,
                                std::string_view arguments_json,
                                std::string_view thought_signature = {},
                                std::string_view tool_namespace = {});
[[nodiscard]] bool WriteWireSessionMessageJson(
    pike::json::Writer& writer, const pike::session::ConversationRecord& record,
    std::int64_t fallback_ts_ms = 0);
[[nodiscard]] std::optional<std::string> EncodeWireSessionMessageJson(
    const pike::session::ConversationRecord& record,
    std::int64_t fallback_ts_ms = 0);
[[nodiscard]] std::string_view FormatWireQueueMode(
    std::string_view internal_mode) noexcept;

}  // namespace pike::cli::detail
