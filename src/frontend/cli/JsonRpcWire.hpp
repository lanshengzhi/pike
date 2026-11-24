#pragma once

#include <glaze/glaze.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace pike::cli::wire {

// Explicit JSON null vs value. Unlike std::optional<T> (which Glaze omits when
// disengaged under default skip_null_members=true), Nullable<T> is always
// emitted as a key and writes `null` when holding nullptr.
template <typename T>
using Nullable = std::variant<std::nullptr_t, T>;

// Serializes any declarative Wire Struct to compact single-line JSON.
template <typename T>
[[nodiscard]] std::string WriteWireJson(const T& value) {
  auto encoded = glz::write_json(value);
  return encoded.has_value() ? std::move(*encoded) : std::string{"{}"};
}

// ============================================================================
// Shared pi v1.6.0 Protocol Types (JSON mode + RPC mode)
// ============================================================================

struct SessionHeaderWire {
  std::string type{"session"};
  int version{3};
  std::string id{};
  std::string timestamp{};
  std::string cwd{};
  std::optional<std::string> parentSession{};
};

struct UsageCostWire {
  double input{0.0};
  double output{0.0};
  double cacheRead{0.0};
  double cacheWrite{0.0};
  double total{0.0};
  std::optional<bool> totalFromProvider{};
};

struct UsageWire {
  std::int64_t input{0};
  std::int64_t output{0};
  std::int64_t cacheRead{0};
  std::int64_t cacheWrite{0};
  std::optional<std::int64_t> cacheWrite1h{};
  std::optional<std::int64_t> reasoning{};
  std::int64_t totalTokens{0};
  UsageCostWire cost{};
};

struct TextContentWire {
  std::string type{"text"};
  std::string text{};
  std::optional<std::string> textSignature{};
};

struct ImageContentWire {
  std::string type{"image"};
  std::string data{};
  std::string mimeType{};
};

struct ThinkingContentWire {
  std::string type{"thinking"};
  std::string thinking{};
  std::optional<std::string> thinkingSignature{};
};

struct ToolCallBlockWire {
  std::string type{"toolCall"};
  std::string id{};
  std::string name{};
  glz::raw_json arguments{"{}"};
  std::optional<std::string> thoughtSignature{};
};

using UserContentBlockWire = std::variant<TextContentWire, ImageContentWire>;
using AssistantContentBlockWire =
    std::variant<ThinkingContentWire, TextContentWire, ToolCallBlockWire>;
using TextOrBlocksContentWire =
    std::variant<std::string, std::vector<UserContentBlockWire>>;

struct UserMessageWire {
  std::string role{"user"};
  TextOrBlocksContentWire content{std::string{}};
  std::int64_t timestamp{0};
};

struct AssistantMessageWire {
  std::string role{"assistant"};
  std::vector<AssistantContentBlockWire> content{};
  std::string api{"openai-completions"};
  std::string provider{"gateway"};
  std::string model{};
  std::optional<std::string> thinkingLevel{};
  UsageWire usage{};
  std::string stopReason{"stop"};
  std::optional<std::string> errorMessage{};
  std::int64_t timestamp{0};
};

struct ToolResultMessageWire {
  std::string role{"toolResult"};
  std::string toolCallId{};
  std::string toolName{};
  std::vector<UserContentBlockWire> content{};
  glz::raw_json details{"{}"};
  bool isError{false};
  std::int64_t timestamp{0};
};

struct BashExecutionMessageWire {
  std::string role{"bashExecution"};
  std::string command{};
  std::string output{};
  Nullable<int> exitCode{nullptr};
  bool cancelled{false};
  bool truncated{false};
  std::optional<std::string> fullOutputPath{};
  std::optional<bool> excludeFromContext{};
  std::int64_t timestamp{0};
};

struct BranchSummaryMessageWire {
  std::string role{"branchSummary"};
  std::string summary{};
  Nullable<std::string> fromId{nullptr};
  std::int64_t timestamp{0};
};

struct CompactionSummaryMessageWire {
  std::string role{"compactionSummary"};
  std::string summary{};
  std::int64_t tokensBefore{0};
  std::int64_t timestamp{0};
};

struct CustomMessageWire {
  std::string role{"custom"};
  std::string customType{};
  TextOrBlocksContentWire content{std::string{}};
  bool display{false};
  std::optional<glz::raw_json> details{};
  std::int64_t timestamp{0};
};

using AgentMessageWire =
    std::variant<UserMessageWire, AssistantMessageWire, ToolResultMessageWire,
                 BashExecutionMessageWire, BranchSummaryMessageWire,
                 CompactionSummaryMessageWire, CustomMessageWire>;

struct ModelCostWire {
  double input{0.0};
  double output{0.0};
  double cacheRead{0.0};
  double cacheWrite{0.0};
};

struct ModelWire {
  std::string id{};
  std::string name{};
  std::string api{"openai-completions"};
  std::string provider{"gateway"};
  bool reasoning{false};
  std::vector<std::string> input{};
  ModelCostWire cost{};
  std::int64_t contextWindow{0};
  std::int64_t maxTokens{0};
};

struct TokenStatsWire {
  std::int64_t input{0};
  std::int64_t output{0};
  std::int64_t cacheRead{0};
  std::int64_t cacheWrite{0};
  std::int64_t total{0};
};

struct ContextUsageWire {
  Nullable<std::int64_t> tokens{nullptr};
  std::int64_t contextWindow{0};
  Nullable<double> percent{nullptr};
};

struct SessionStatsWire {
  std::optional<std::string> sessionFile{};
  std::string sessionId{};
  std::int64_t userMessages{0};
  std::int64_t assistantMessages{0};
  std::int64_t toolCalls{0};
  std::int64_t toolResults{0};
  std::int64_t totalMessages{0};
  TokenStatsWire tokens{};
  double cost{0.0};
  std::optional<ContextUsageWire> contextUsage{};
};

struct ForkMessageWire {
  std::string entryId{};
  std::string text{};
};

struct SourceInfoWire {
  std::string path{};
  std::string source{"local"};
  std::string scope{"user"};
  std::string origin{"top-level"};
};

struct RpcSlashCommandWire {
  std::string name{};
  std::optional<std::string> description{};
  std::string source{};
  SourceInfoWire sourceInfo{};
};

struct BashResultWire {
  std::string output{};
  Nullable<int> exitCode{nullptr};
  bool cancelled{false};
  bool truncated{false};
  std::optional<std::string> fullOutputPath{};
};

struct CompactionResultWire {
  std::string summary{};
  std::string firstKeptEntryId{};
  std::int64_t tokensBefore{0};
  std::optional<std::int64_t> estimatedTokensAfter{};
  std::optional<UsageWire> usage{};
  glz::raw_json details{"{}"};
};

// ============================================================================
// Streaming Session Event Wire Structs (`--mode json` and `--mode rpc` stdout)
// ============================================================================

struct AgentStartEventWire {
  std::string type{"agent_start"};
};

struct AgentEndEventWire {
  std::string type{"agent_end"};
  std::vector<AgentMessageWire> messages{};
  bool willRetry{false};
};

struct AgentSettledEventWire {
  std::string type{"agent_settled"};
  bool aborted{false};
};

struct TurnStartEventWire {
  std::string type{"turn_start"};
};

struct TurnEndEventWire {
  std::string type{"turn_end"};
  AgentMessageWire message{};
  std::vector<ToolResultMessageWire> toolResults{};
};

struct MessageStartEventWire {
  std::string type{"message_start"};
  AgentMessageWire message{};
};

struct MessageEndEventWire {
  std::string type{"message_end"};
  AgentMessageWire message{};
};

struct ThinkingStartEventWire {
  std::string type{"thinking_start"};
  int contentIndex{0};
};

struct ThinkingDeltaEventWire {
  std::string type{"thinking_delta"};
  int contentIndex{0};
  std::string delta{};
};

struct ThinkingEndEventWire {
  std::string type{"thinking_end"};
  int contentIndex{0};
  std::string content{};
};

struct TextStartEventWire {
  std::string type{"text_start"};
  int contentIndex{0};
};

struct TextDeltaEventWire {
  std::string type{"text_delta"};
  int contentIndex{0};
  std::string delta{};
};

struct TextEndEventWire {
  std::string type{"text_end"};
  int contentIndex{0};
  std::string content{};
};

struct ToolCallStartEventWire {
  std::string type{"toolcall_start"};
  int contentIndex{0};
  std::string id{};
  std::string toolName{};
};

struct ToolCallEndEventWire {
  std::string type{"toolcall_end"};
  int contentIndex{0};
  ToolCallBlockWire toolCall{};
};

using AssistantMessageEventWire =
    std::variant<ThinkingStartEventWire, ThinkingDeltaEventWire,
                 ThinkingEndEventWire, TextStartEventWire, TextDeltaEventWire,
                 TextEndEventWire, ToolCallStartEventWire,
                 ToolCallEndEventWire>;

struct MessageUpdateEventWire {
  std::string type{"message_update"};
  UsageWire usage{};
  AssistantMessageEventWire assistantMessageEvent{};
};

struct ToolExecutionPayloadWire {
  std::vector<UserContentBlockWire> content{};
  glz::raw_json details{"{}"};
};

struct ToolExecutionStartEventWire {
  std::string type{"tool_execution_start"};
  std::string toolCallId{};
  std::string toolName{};
  glz::raw_json args{"{}"};
};

struct ToolExecutionUpdateEventWire {
  std::string type{"tool_execution_update"};
  std::string toolCallId{};
  std::string toolName{};
  glz::raw_json args{"{}"};
  ToolExecutionPayloadWire partialResult{};
};

struct ToolExecutionEndEventWire {
  std::string type{"tool_execution_end"};
  std::string toolCallId{};
  std::string toolName{};
  ToolExecutionPayloadWire result{};
  bool isError{false};
};

struct QueueUpdateEventWire {
  std::string type{"queue_update"};
  std::vector<std::string> steering{};
  std::vector<std::string> followUp{};
};

struct SessionInfoChangedEventWire {
  std::string type{"session_info_changed"};
  Nullable<std::string> name{nullptr};
};

struct ThinkingLevelChangedEventWire {
  std::string type{"thinking_level_changed"};
  std::string level{};
};

struct BashExecutionUpdateEventWire {
  std::string type{"bash_execution_update"};
  std::optional<std::string> id{};
  std::string delta{};
};

struct AutoRetryStartEventWire {
  std::string type{"auto_retry_start"};
  std::uint32_t attempt{0};
  std::uint32_t maxAttempts{0};
  std::uint64_t delayMs{0};
  std::string errorMessage{};
};

struct AutoRetryEndEventWire {
  std::string type{"auto_retry_end"};
  bool success{false};
  std::uint32_t attempt{0};
  std::optional<std::string> finalError{};
};

struct CompactionStartEventWire {
  std::string type{"compaction_start"};
  std::string reason{"overflow"};
};

struct CompactionEndEventWire {
  std::string type{"compaction_end"};
  std::string reason{"manual"};
  Nullable<CompactionResultWire> result{nullptr};
  bool aborted{false};
  bool willRetry{false};
  std::optional<std::string> errorMessage{};
};

struct PendingApprovalWire {
  std::string approvalId{};
  std::string toolCallId{};
  std::string toolName{};
  std::string summary{};
  std::string riskCategory{};
  std::string reason{};
};

struct ApprovalRequestedEventWire {
  std::string type{"approval_requested"};
  PendingApprovalWire approval{};
};

struct ApprovalResolvedEventWire {
  std::string type{"approval_resolved"};
  std::string approvalId{};
  std::string decision{};
};

// ============================================================================
// RPC Command Wire Structs (`--mode rpc` stdin)
// ============================================================================

struct RpcCommandEnvelopeWire {
  std::optional<std::string> id{};
  std::optional<std::string> type{};
};

struct RpcImageInputWire {
  std::optional<std::string> type{};
  std::optional<std::string> data{};
  std::optional<std::string> mimeType{};
};

struct RpcPromptCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> message{};
  std::optional<std::vector<RpcImageInputWire>> images{};
  std::optional<std::string> streamingBehavior{};
};

struct RpcQueuedInputCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> message{};
  std::optional<std::vector<RpcImageInputWire>> images{};
};

struct RpcNewSessionCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> parentSession{};
};

struct RpcSetModelCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> provider{};
  std::optional<std::string> modelId{};
};

struct RpcCycleModelCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> direction{};
};

struct RpcGetAvailableModelsCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<bool> refresh{};
};

struct RpcSetThinkingLevelCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> level{};
};

struct RpcSetQueueModeCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> mode{};
};

struct RpcCompactCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> customInstructions{};
};

struct RpcSetBoolEnabledCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<bool> enabled{};
};

struct RpcBashCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> command{};
  std::optional<bool> excludeFromContext{};
};

struct RpcExportHtmlCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> outputPath{};
};

struct RpcSwitchSessionCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> sessionPath{};
};

struct RpcForkCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> entryId{};
};

struct RpcSetSessionNameCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> name{};
};

struct RpcGetEntriesCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> since{};
};

struct RpcResolveApprovalCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<std::string> approvalId{};
  std::optional<std::string> decision{};
  std::optional<bool> session{};
};

struct RpcUndoCommandWire {
  std::optional<std::string> id{};
  std::string type{};
  std::optional<bool> restoreWorkspace{};
};

// ============================================================================
// RPC Response Wire Structs (`--mode rpc` stdout)
// ============================================================================

struct RpcVoidSuccessResponseWire {
  std::optional<std::string> id{};
  std::string type{"response"};
  std::string command{};
  bool success{true};
};

template <typename DataT>
struct RpcSuccessResponseWire {
  std::optional<std::string> id{};
  std::string type{"response"};
  std::string command{};
  bool success{true};
  DataT data{};
};

struct RpcErrorResponseWire {
  std::optional<std::string> id{};
  std::string type{"response"};
  std::string command{};
  bool success{false};
  std::string error{};
};

struct RpcDispositionDataWire {
  std::string disposition{};
};

struct RpcClearQueueDataWire {
  std::vector<std::string> steering{};
  std::vector<std::string> followUp{};
};

struct RpcCancelledDataWire {
  bool cancelled{false};
};

struct RpcForkDataWire {
  std::string text{};
  bool cancelled{false};
};

struct RpcExportHtmlDataWire {
  std::string path{};
};

struct RpcSessionStateWire {
  std::optional<ModelWire> model{};
  std::string thinkingLevel{};
  bool isStreaming{false};
  bool isCompacting{false};
  std::string steeringMode{};
  std::string followUpMode{};
  std::optional<std::string> sessionFile{};
  std::string sessionId{};
  std::optional<std::string> sessionName{};
  bool autoCompactionEnabled{true};
  std::size_t messageCount{0};
  std::size_t pendingMessageCount{0};
  std::optional<PendingApprovalWire> pendingApproval{};
};

struct RpcMessagesDataWire {
  std::vector<AgentMessageWire> messages{};
};

struct RpcLastAssistantTextDataWire {
  Nullable<std::string> text{nullptr};
};

struct RpcCommandsDataWire {
  std::vector<RpcSlashCommandWire> commands{};
};

struct RpcForkMessagesDataWire {
  std::vector<ForkMessageWire> messages{};
};

struct RpcModelsDataWire {
  std::vector<ModelWire> models{};
};

struct RpcCycleModelDataWire {
  ModelWire model{};
  std::string thinkingLevel{};
  bool isScoped{false};
};

struct RpcCycleThinkingLevelDataWire {
  std::string level{};
};

struct RpcThinkingLevelsDataWire {
  std::vector<std::string> levels{};
};

struct RpcEntriesDataWire {
  std::vector<glz::raw_json> entries{};
  Nullable<std::string> leafId{nullptr};
};

struct RpcTreeNodeWire {
  glz::raw_json entry{"{}"};
  std::vector<glz::raw_json> children{};
  std::optional<std::string> label{};
  std::optional<std::string> labelTimestamp{};
};

struct RpcTreeDataWire {
  std::vector<glz::raw_json> tree{};
  Nullable<std::string> leafId{nullptr};
};

}  // namespace pike::cli::wire
