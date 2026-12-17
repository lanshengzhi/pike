#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/CompactionConfig.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/ActiveTaskSlot.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/FileLock.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/MediaBlobStore.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::session {

inline constexpr int kCurrentSessionVersion = 4;

struct SessionHeader {
  int version{kCurrentSessionVersion};
  std::string id{};
  std::string timestamp{};
  std::string cwd{};
  std::string parent_session{};
  bool operator==(const SessionHeader&) const = default;
};

struct StoredRecord {
  std::string id{};
  std::string parent_id{};
  std::int64_t seq{0};
  std::string timestamp{};
  std::int64_t created_at_ms{0};
  std::optional<std::string> turn_id{};
  ConversationRecord record{};
};

struct DeferredLineRef {
  std::uint64_t offset{0};
  std::uint32_t length{0};
  std::string id{};
  std::string parent_id{};
};

struct DeferredPrefixIndex {
  std::vector<DeferredLineRef> entries{};
};

struct SessionContextSettings {
  std::string provider{};
  std::string model_id{};
  // Level in effect at the end of the branch; empty when none was recorded.
  std::string thinking_level{};
  // Level the user chose; empty when the branch has no change record. A change
  // record outranks assistant turns, which only report the level they ran at
  // (a turn can commit after the user already picked another level).
  std::string chosen_thinking_level{};

  void ApplyThinkingChange(const ThinkingLevelChangeRecord& change) {
    thinking_level = change.thinking_level;
    chosen_thinking_level = !change.requested_level.empty()
                                ? change.requested_level
                                : change.thinking_level;
  }
};

// Values set for this session only. They outrank `config.json`, survive
// `/reload`, and are never written to disk or history.
struct SettingOverrides {
  std::optional<bool> auto_compaction{};
  std::optional<bool> auto_retry{};
  std::optional<pike::config::QueueDeliveryMode> steering_mode{};
  std::optional<pike::config::QueueDeliveryMode> follow_up_mode{};
};

struct ThinkingState {
  // What the user chose. Kept across model switches, so a level that one model
  // cannot reach comes back with the next model that can.
  std::optional<pike::ai::ThinkingLevel> chosen{};
  // What the active model should run at, before clamping to what it supports.
  pike::ai::ThinkingLevel target{pike::ai::ThinkingLevel::kOff};
  // What requests use and the Read Model shows.
  pike::ai::ThinkingLevel effective{pike::ai::ThinkingLevel::kOff};
  // True until history records `chosen`; the next Prompt Run commits it.
  bool unrecorded{false};
};

struct SessionSnapshot {
  SessionHeader header{};
  SessionSummary summary{};
  std::vector<StoredRecord> records{};
  std::size_t unsupported_record_count{0};
  bool has_deferred_prefix{false};
  DeferredPrefixIndex deferred_index{};
  std::optional<SessionContextSettings> deferred_context_settings{};
  std::uint64_t deferred_compaction_count{0};
};

using Lineage = std::vector<RecordId>;

struct HistoryEntry {
  std::string id{};
  std::string parent_id{};
  std::string timestamp{};
  std::optional<std::string> turn_id{};
  std::shared_ptr<const ConversationRecord> record{};
};

class ConversationHistory;

namespace detail {

[[nodiscard]] std::uint64_t Mix64(std::uint64_t value) noexcept;
[[nodiscard]] std::int64_t NowMs() noexcept;
[[nodiscard]] std::string FormatIsoTimestampMs(std::int64_t epoch_ms);
[[nodiscard]] std::optional<std::int64_t> ParseIsoTimestampMs(
    std::string_view iso);
[[nodiscard]] std::string GenerateSessionId();
[[nodiscard]] std::string GenerateShortHexId();

[[nodiscard]] std::string NormalizePath(std::string_view raw,
                                        std::string_view base_cwd = {});
[[nodiscard]] bool PathsEqual(std::string_view a, std::string_view b);
[[nodiscard]] std::string CurrentWorkingDirectory();
[[nodiscard]] std::string SanitizeSessionName(std::string_view name);
[[nodiscard]] std::string FormatFileTimestamp(std::string_view iso_timestamp);
void SortSummaries(std::vector<SessionSummary>& summaries);

[[nodiscard]] std::string EncodeSessionHeaderLine(const SessionHeader& header);
[[nodiscard]] std::string EncodeSessionEntryLine(
    std::string_view id, std::string_view parent_id, std::string_view timestamp,
    const ConversationRecord& record, std::string_view turn_id = {});
[[nodiscard]] Result<SessionHeader> ReadSessionHeaderOnly(
    std::string_view file_path);
[[nodiscard]] Result<SessionSummary> ReadSessionSummaryFromJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd = {});
[[nodiscard]] Result<SessionSnapshot> ParseJsonlContent(
    std::string_view content, std::string_view file_path,
    std::string_view fallback_cwd);
[[nodiscard]] Result<SessionSnapshot> ParseSnapshotFromJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd,
    bool lazy_pre_compaction = false);
[[nodiscard]] Result<std::vector<HistoryEntry>>
HydrateDeferredEntriesFromJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd,
    const DeferredPrefixIndex& index, std::int64_t fallback_ts_ms,
    std::span<const HistoryEntry> existing_entries);
[[nodiscard]] Result<std::string> ExportSnapshotToJsonlFile(
    const SessionHeader& header, std::span<const StoredRecord> records,
    std::string_view default_cwd, std::string_view output_path,
    std::string_view source_session_path = {});
[[nodiscard]] bool IsCountedMessageRecord(
    const ConversationRecord& record) noexcept;
[[nodiscard]] std::vector<SessionSearchHit> SearchSessionSnapshots(
    std::span<const SessionSnapshot> snapshots, std::string_view query,
    std::size_t limit);

struct LineageEntry {
  std::string_view record_id{};
  const ConversationRecord* record{nullptr};
};

struct ActiveWindow {
  std::size_t last_boundary{0};
  std::size_t span_start{0};
  std::string_view previous_summary{};
};

[[nodiscard]] bool IsCompactionBoundary(
    const ConversationRecord& record) noexcept;
[[nodiscard]] bool IsAbortedOrErrorAssistant(
    const ConversationRecord& record) noexcept;
[[nodiscard]] bool IsToolResult(const ConversationRecord& record) noexcept;
[[nodiscard]] bool IsVisibleContent(const ConversationRecord& record) noexcept;
[[nodiscard]] ActiveWindow ResolveActiveWindow(
    std::span<const LineageEntry> entries) noexcept;
[[nodiscard]] std::vector<LineageEntry> CollectLineageEntries(
    const ConversationHistory& history);

[[nodiscard]] inline std::int64_t CalculateContextTokens(
    const pike::ai::TokenUsage& u) noexcept {
  return u.total_tokens > 0
             ? u.total_tokens
             : (u.input + u.output + u.cache_read + u.cache_write);
}

[[nodiscard]] RecoveryConfig NormalizeRecoveryConfig(
    RecoveryConfig cfg) noexcept;
[[nodiscard]] bool IsTransientError(pike::ErrorCode code) noexcept;
[[nodiscard]] std::chrono::milliseconds ComputeRetryDelay(
    const RecoveryConfig& cfg, const pike::Error& error,
    std::uint32_t attempt) noexcept;

}  // namespace detail

class JsonlSessionStore {
 public:
  ~JsonlSessionStore() = default;
  JsonlSessionStore(JsonlSessionStore&&) noexcept = default;
  JsonlSessionStore& operator=(JsonlSessionStore&&) noexcept = default;
  JsonlSessionStore(const JsonlSessionStore&) = delete;
  JsonlSessionStore& operator=(const JsonlSessionStore&) = delete;

  [[nodiscard]] static JsonlSessionStore InMemory(std::string_view cwd = {});
  [[nodiscard]] static Result<JsonlSessionStore> Open(
      std::string_view session_dir, std::string_view cwd = {});

  [[nodiscard]] bool is_persisted() const noexcept { return persisted_; }
  [[nodiscard]] std::string_view session_dir() const noexcept
      PIKE_LIFETIMEBOUND {
    return session_dir_;
  }
  [[nodiscard]] std::string_view cwd() const noexcept PIKE_LIFETIMEBOUND {
    return cwd_;
  }

  [[nodiscard]] std::string BuildSessionFilePath(
      std::string_view session_id, std::string_view iso_timestamp) const;
  [[nodiscard]] Result<std::string> EnsureSessionFile(
      std::string_view session_id, std::string_view explicit_name = {},
      std::string_view parent_session = {},
      std::string_view workspace_override = {},
      std::string_view timestamp_iso = {},
      std::string_view file_path_override = {});
  [[nodiscard]] Result<std::string> CreateSessionWithRecord(
      std::string_view session_id, std::string_view explicit_name,
      const ConversationRecord& record, std::string_view parent_session = {},
      std::string_view record_id_override = {},
      std::string_view timestamp_iso = {},
      std::string_view workspace_override = {},
      std::string_view file_path_override = {}, std::string_view turn_id = {});
  [[nodiscard]] Result<std::string> Append(
      std::string_view session_id, std::string_view parent_id,
      const ConversationRecord& record,
      std::string_view record_id_override = {},
      std::string_view timestamp_iso = {}, std::string_view turn_id = {});
  [[nodiscard]] Result<std::vector<std::string>> AppendBatch(
      std::string_view session_id, std::string_view initial_parent_id,
      std::span<const ConversationRecord> records,
      std::string_view turn_id = {});
  [[nodiscard]] std::optional<std::string> FindFileForSessionId(
      std::string_view session_id) const;
  [[nodiscard]] Result<std::string> ResolveExistingFilePath(
      std::string_view session_id_or_path) const;
  [[nodiscard]] Result<SessionSnapshot> LoadSession(
      std::string_view session_id_or_path, bool lazy_pre_compaction = false);
  [[nodiscard]] Result<std::vector<SessionSummary>> ListSessions(
      std::string_view workspace_filter = {}) const;
  [[nodiscard]] Result<std::string> ForkSession(
      std::string_view source_id_or_path, std::string_view new_cwd = {},
      std::string_view explicit_new_id = {});
  [[nodiscard]] Result<std::string> CreateBranchedSession(
      const SessionHeader& source_header, std::string_view parent_session_path,
      std::span<const StoredRecord> entries,
      const std::unordered_map<std::string,
                               std::pair<std::string, std::string>>& labels,
      std::string_view explicit_new_id = {});
  [[nodiscard]] Result<std::string> CloneSession(
      const SessionHeader& source_header, std::string_view parent_session_path,
      std::span<const StoredRecord> all_records,
      std::string_view active_cursor_id);
  [[nodiscard]] Status DeleteSession(std::string_view session_id_or_path);
  [[nodiscard]] Status RenameSession(std::string_view session_id_or_path,
                                     std::string_view new_name);
  [[nodiscard]] Result<std::vector<SessionSearchHit>> SearchSessions(
      std::string_view query, std::string_view workspace_filter = {},
      std::size_t limit = 10) const;
  [[nodiscard]] static Result<std::string> ExportToJsonlFile(
      const SessionHeader& header, std::span<const StoredRecord> records,
      std::string_view default_cwd, std::string_view output_path = {},
      std::string_view source_session_path = {});
  [[nodiscard]] static Result<SessionSnapshot> ParseJsonlFile(
      std::string_view input_path, std::string_view fallback_cwd = {});
  [[nodiscard]] Result<std::string> ImportJsonlFile(
      std::string_view input_path);

 private:
  JsonlSessionStore(bool persisted, std::string session_dir, std::string cwd);

  [[nodiscard]] std::string MakeNewFilePath(
      std::string_view session_id, std::string_view iso_timestamp) const;
  [[nodiscard]] std::optional<std::string> ResolvePersistedFilePath(
      std::string_view session_id_or_path, bool allow_prefix) const;
  [[nodiscard]] std::unordered_set<std::string>& UsedIdsFor(
      std::string_view session_id) const;
  void SeedUsedIds(const SessionSnapshot& snap) const;
  [[nodiscard]] Result<std::string> CommitNewSnapshot(
      SessionSnapshot snap, std::string_view file_path_override = {});
  [[nodiscard]] Status AppendStoredRecords(
      std::string_view session_id, std::span<const StoredRecord> records);

  bool persisted_{false};
  std::string session_dir_{};
  std::string cwd_{};
  mutable std::unordered_map<std::string, std::string> file_by_session_id_{};
  mutable std::unordered_map<std::string, std::unordered_set<std::string>>
      used_ids_by_session_{};
  std::unordered_map<std::string, SessionSnapshot> memory_sessions_{};
};

class ConversationHistory {
 public:
  ConversationHistory();
  explicit ConversationHistory(std::string session_id);
  ~ConversationHistory() = default;
  ConversationHistory(ConversationHistory&& other) noexcept;
  ConversationHistory& operator=(ConversationHistory&& other) noexcept;
  ConversationHistory(const ConversationHistory&) = delete;
  ConversationHistory& operator=(const ConversationHistory&) = delete;

  static Result<ConversationHistory> Create(
      JsonlSessionStore& store, std::string_view explicit_name = {},
      std::string_view session_id = {}, std::string_view parent_session = {},
      std::string_view cwd_override = {});
  static Result<ConversationHistory> Load(
      JsonlSessionStore& store, std::string_view session_id_or_path,
      pike::AdvisoryFileLock* existing_lock = nullptr);

  void ReleaseLock() noexcept { file_lock_.Release(); }
  [[nodiscard]] pike::AdvisoryFileLock& FileLock() noexcept {
    return file_lock_;
  }

  [[nodiscard]] Status HydrateFullHistory();
  [[nodiscard]] Result<ForkSnapshotResult> ForkSnapshot(
      const ForkSnapshotRequest& request = {}) const;
  [[nodiscard]] bool has_deferred_prefix() const noexcept {
    return has_deferred_prefix_;
  }

  [[nodiscard]] Status EnsurePersistedFile();
  [[nodiscard]] Result<std::string> Append(ConversationRecord record,
                                           std::string_view turn_id = {});
  [[nodiscard]] Result<std::vector<std::string>> AppendBatch(
      std::span<const ConversationRecord> records,
      std::string_view turn_id = {});
  [[nodiscard]] Status MoveCursor(std::string_view record_id);
  void ResetCursor() noexcept;
  [[nodiscard]] Status Fork(std::string_view record_id);

  [[nodiscard]] std::string_view session_id() const noexcept {
    return session_id_;
  }
  [[nodiscard]] std::string_view session_locator() const noexcept {
    return session_locator_;
  }
  [[nodiscard]] std::string_view cwd() const noexcept { return header_.cwd; }
  [[nodiscard]] std::string_view parent_session() const noexcept {
    return header_.parent_session;
  }
  [[nodiscard]] const SessionHeader& header() const noexcept { return header_; }
  [[nodiscard]] std::string_view active_cursor() const noexcept {
    return active_cursor_;
  }
  [[nodiscard]] bool is_persisted() const noexcept {
    return store_ != nullptr && store_->is_persisted();
  }
  [[nodiscard]] std::string SessionName() const;
  [[nodiscard]] const std::unordered_map<std::string,
                                         std::pair<std::string, std::string>>&
  ResolvedLabels() const noexcept {
    return labels_by_id_;
  }
  [[nodiscard]] Lineage LineageIds() const;
  [[nodiscard]] std::vector<const HistoryEntry*> ActiveLineage() const;
  [[nodiscard]] std::vector<const HistoryEntry*> BranchLineage(
      std::string_view from_id) const;
  [[nodiscard]] std::vector<ConversationRecord> ActiveRecords() const;
  [[nodiscard]] std::map<std::string, std::string> CollectCodemodeStore() const;
  [[nodiscard]] SessionContextSettings ContextSettings() const;
  [[nodiscard]] std::uint64_t CompactionCount() const;
  [[nodiscard]] const std::vector<HistoryEntry>& entries() const noexcept {
    return entries_;
  }
  [[nodiscard]] std::size_t unsupported_record_count() const noexcept {
    return unsupported_record_count_;
  }
  [[nodiscard]] const HistoryEntry* Find(std::string_view record_id) const;

 private:
  struct TransparentStringHash {
    using is_transparent = void;  // NOLINT(readability-identifier-naming)
    std::size_t operator()(std::string_view value) const noexcept {
      return std::hash<std::string_view>{}(value);
    }
  };

  void PopulateFromSnapshot(SessionSnapshot snapshot);
  void UpdateMetadataForEntry(const HistoryEntry& entry);

  std::string session_id_{};
  std::string session_locator_{};
  SessionHeader header_{};
  std::string active_cursor_{};
  std::vector<HistoryEntry> entries_{};
  std::size_t unsupported_record_count_{0};
  bool has_deferred_prefix_{false};
  DeferredPrefixIndex deferred_index_{};
  std::optional<SessionContextSettings> deferred_context_settings_{};
  std::uint64_t deferred_compaction_count_{0};
  std::unordered_map<std::string, std::size_t, TransparentStringHash,
                     std::equal_to<>>
      index_by_id_{};
  std::unordered_map<std::string, std::pair<std::string, std::string>>
      labels_by_id_{};
  JsonlSessionStore* store_{nullptr};
  std::string pending_name_{};
  bool session_committed_{false};
  pike::AdvisoryFileLock file_lock_{};
};

class ContextCompiler {
 public:
  struct Options {
    std::vector<pike::ai::ToolSchema> fallback_tools{};
    std::string session_id{};
    std::string system_suffix{};
    pike::ai::CacheRetention cache_retention{pike::ai::CacheRetention::kShort};
    pike::ai::PromptCacheScope cache_scope{pike::ai::PromptCacheScope::kPrefix};
    std::optional<pike::ai::PromptCacheScope> cache_scope_override{};
    std::function<pike::Result<std::string>(std::string_view sha256)>
        read_media_blob{};
    std::function<pike::Result<std::string>(std::string_view sha256)>
        read_media_blob_base64{};
    std::optional<pike::ai::ModelInfo> active_model{};
    std::optional<pike::ai::ProviderProtocol> active_protocol{};
    std::vector<std::string>* media_notices{nullptr};
  };

  [[nodiscard]] pike::ai::InferenceRequest Compile(
      std::string_view system_prompt,
      std::span<const ConversationRecord> records, std::string_view model,
      const Options& options) const;
  [[nodiscard]] pike::ai::InferenceRequest Compile(
      std::string_view system_prompt, const ConversationHistory& history,
      std::string_view model, const Options& options) const;
};

// Whether and how to retry a failed inference. Summaries take a callable and
// ask it after each failure, so a setting changed meanwhile counts.
struct RetryPolicy {
  bool enabled{true};
  RecoveryConfig recovery{};
};
using RetryPolicySource = std::function<RetryPolicy()>;

struct CompactionRequest {
  std::string provider{};
  std::string model{};
  std::string system_prompt{};
  std::vector<pike::ai::ToolSchema> fallback_tools{};
  std::string custom_instructions{};
  bool force{false};
  pike::EventLoop* loop{nullptr};
  RetryPolicySource retry_policy{};
};

struct BranchSummaryRequest {
  std::string model{};
  std::string old_leaf_id{};
  std::string target_id{};
  std::string custom_instructions{};
  std::size_t reserve_tokens{16384};
  pike::EventLoop* loop{nullptr};
  RetryPolicySource retry_policy{};
};

struct BranchSummaryResult {
  std::string summary{};
  std::optional<pike::ai::TokenUsage> usage{};
  std::string details_json{};
};

class ContextCompaction {
 public:
  ContextCompaction() = default;
  explicit ContextCompaction(CompactionConfig config);

  [[nodiscard]] pike::Task<Result<std::optional<CompactionBoundaryRecord>>>
  Compact(const ConversationHistory& history,
          pike::ai::ModelRuntime::InferenceView inference,
          CompactionRequest request = {}, pike::CancelToken token = {}) const;
  [[nodiscard]] pike::Task<Result<std::optional<BranchSummaryResult>>>
  SummarizeBranch(const ConversationHistory& history,
                  pike::ai::ModelRuntime::InferenceView inference,
                  BranchSummaryRequest request = {},
                  pike::CancelToken token = {}) const;
  [[nodiscard]] std::size_t EstimateRequestTokens(
      const pike::ai::InferenceRequest& request) const;
  [[nodiscard]] std::size_t EstimateContextTokens(
      const ConversationHistory& history,
      std::span<const ConversationRecord> trailing_records,
      const pike::ai::InferenceRequest& fallback_request) const;
  [[nodiscard]] bool ProactiveEnabled() const noexcept;
  [[nodiscard]] std::size_t ContextTokenLimit() const noexcept;
  [[nodiscard]] bool ShouldCompact(std::size_t estimated_tokens) const noexcept;
  [[nodiscard]] bool ShouldCompact(
      const ConversationHistory& history,
      std::span<const ConversationRecord> trailing_records,
      const pike::ai::InferenceRequest& fallback_request) const;
  [[nodiscard]] const CompactionConfig& config() const noexcept {
    return config_;
  }

 private:
  CompactionConfig config_{};
};

struct CompactionRunSpec {
  std::string reason{};
  std::string provider{};
  std::string model{};
  std::string system_prompt{};
  std::vector<pike::ai::ToolSchema> fallback_tools{};
  std::string custom_instructions{};
  bool force{false};
  bool will_retry_on_success{false};
  std::string nothing_to_compact_error{};
  pike::EventLoop* loop{nullptr};
  RetryPolicySource retry_policy{};
};

[[nodiscard]] pike::Task<pike::Result<bool>> RunCompactionCommit(
    CompactionConfig config, const ConversationHistory& history,
    pike::ai::ModelRuntime::InferenceView inference, CompactionRunSpec spec,
    std::function<bool()> is_active,
    std::move_only_function<pike::Status(ConversationRecord)> commit,
    std::function<void(ReadModelPatchPayload)> publish,
    pike::CancelToken token = {});

[[nodiscard]] RunOutcome ClassifyRunOutcome(const pike::Error& terminal_error,
                                            bool interrupt_requested) noexcept;
[[nodiscard]] std::string_view FormatStopReason(pike::ai::FinishReason reason,
                                                RunOutcome outcome) noexcept;

class ReadModelBroker {
 public:
  explicit ReadModelBroker(ReadModelBase initial_state);
  ~ReadModelBroker();

  ReadModelBroker(const ReadModelBroker&) = delete;
  ReadModelBroker& operator=(const ReadModelBroker&) = delete;
  ReadModelBroker(ReadModelBroker&&) = delete;
  ReadModelBroker& operator=(ReadModelBroker&&) = delete;

  [[nodiscard]] const ReadModelBase& State() const noexcept { return state_; }
  void Publish(ReadModelPatchPayload payload);
  [[nodiscard]] std::uint64_t Subscribe(
      std::function<void(const ReadModelEvent&)> live);
  void Unsubscribe(std::uint64_t id) noexcept;

 private:
  struct Subscriber {
    std::uint64_t id{0};
    std::uint64_t notified_revision{0};
    bool unsubscribed{false};
    std::function<void(const ReadModelEvent&)> live{};
  };

  void DrainOutbox();
  void Notify(const ReadModelPatch& patch);

  ReadModelBase state_{};
  std::deque<ReadModelPatch> outbox_{};
  bool notifying_{false};
  std::vector<std::unique_ptr<Subscriber>> subscribers_{};
  std::uint64_t next_subscription_id_{1};
  pike::LifetimeOwner<ReadModelBroker> lifetime_{this};
};

struct SessionCoordinator::Impl {
  struct Owned {
    std::optional<JsonlSessionStore> owned_store{};
    std::unique_ptr<JsonlSessionStore> external_store{};
    JsonlSessionStore* store{nullptr};
    ConversationHistory history{};

    Result<ConversationHistory> LoadHistory(
        std::string_view source,
        std::unique_ptr<JsonlSessionStore>* previous_external_out = nullptr,
        pike::AdvisoryFileLock* existing_lock = nullptr);
    Result<ConversationHistory> OpenHistory(const SessionOpenSpec& spec,
                                            std::string_view session_dir_arg);
    Result<ConversationHistory> OpenExistingHistory(
        const SessionOpenSpec& spec);
  };

  struct PromptRun;
  struct McpRuntime;

  struct PendingInteractionEntry {
    enum class Kind : std::uint8_t {
      kToolApproval = 0,
      kMcpElicitation,
    };

    Kind kind{Kind::kToolApproval};
    std::uint64_t seq{0};
    std::string interaction_id{};
    std::string turn_id{};
    std::string tool_call_id{};
    pike::tools::ToolApprovalRequest approval_request{};
    std::move_only_function<void(
        pike::Result<pike::tools::ToolApprovalDecision>)>
        approval_complete{};
    pike::tools::McpElicitationRequest elicitation_request{};
    pike::tools::McpElicitationCallback elicitation_complete{};
    bool opened{false};
    bool settled{false};
  };

  Impl(pike::EventLoop& loop_ref, pike::ai::ModelRuntime& models_ref,
       pike::tools::ToolPipeline& pipeline_ref, std::unique_ptr<Owned> owned_in,
       SessionCoordinator::Config cfg);
  ~Impl();

  [[nodiscard]] CompactionConfig EffectiveCompactionConfig() const;
  [[nodiscard]] pike::ai::CacheRetention EffectiveCacheRetention()
      const noexcept;
  [[nodiscard]] pike::ai::PromptCacheScope EffectivePromptCacheScope() const;
  [[nodiscard]] std::string EffectiveWorkspaceSystemSuffix();
  [[nodiscard]] bool IsInterruptRequested() const noexcept {
    return broker.State().interrupt_requested;
  }
  void Publish(ReadModelPatchPayload payload);
  void PublishMcpState(McpStateUpdated patch);
  [[nodiscard]] Result<std::string> CommitRecord(
      const ConversationRecord& record, std::string_view turn_id = {});
  [[nodiscard]] Result<std::vector<std::string>> CommitRecords(
      std::span<const ConversationRecord> records,
      std::string_view turn_id = {});
  [[nodiscard]] const std::vector<pike::config::SystemPromptSection>*
  FindPromptSections(std::string_view record_id) const noexcept;
  void RecordPromptSections(
      std::string record_id,
      std::vector<pike::config::SystemPromptSection> sections);
  [[nodiscard]] std::vector<QueuedPrompt> TakeQueuedPrompts(
      PromptDelivery delivery);
  [[nodiscard]] std::vector<
      std::pair<RuntimeContextDeltaRecord,
                std::vector<pike::config::SystemPromptSection>>>
  TakePendingMcpTopologyDeltas();
  [[nodiscard]] bool HasCommittedGenesis() const noexcept;
  [[nodiscard]] pike::tools::ToolBatchContext BeginToolBatch();
  void OnPromptRunFinished(const void* run_ptr,
                           std::optional<pike::Error> error);

  // Implemented in src/session/PromptRun.cpp.
  [[nodiscard]] std::optional<pike::ai::CacheRetention>
  ActiveRunCacheRetention() const noexcept;
  void StartPromptRun(std::string turn_id, UserPromptRecord prompt_record);
  void StartResumeRun(std::string turn_id);
  void CancelActiveRun();
  void ShutdownActiveRun();
  void AbortActiveRetry();

  // Implemented in src/session/SessionCoordinator.cpp.
  void FinishConstruction();
  [[nodiscard]] Status StartInitialMcp();
  void ShutdownMcp() noexcept;
  [[nodiscard]] bool IsMcpEnabled() const noexcept;
  [[nodiscard]] std::string RenderMcpServersSection() const;
  [[nodiscard]] std::vector<pike::tools::McpServerSnapshot> SnapshotMcpServers()
      const;
  [[nodiscard]] pike::AsyncOp WatchMcpStartup(
      std::move_only_function<void(pike::Status)> on_complete);
  void SyncMcpState(std::string status_message);
  void AttachPipelineObservers();
  [[nodiscard]] pike::tools::BashSessionEnv BuildBashSessionEnv() const;
  void SyncRuntimeWorkspace(std::string_view cwd);
  void EnsureResourceLoader();
  void RebuildSystemPromptSections();
  void ApplyResourceSnapshot(pike::config::ResourceSnapshot snapshot);
  // Re-derives provider, model, and thinking from the active branch. With
  // `launching`, a model or level named at launch outranks the branch.
  void RestoreSettingsFromHistory(bool launching = false);
  [[nodiscard]] RetryPolicySource LiveRetryPolicy() const;
  // The thinking choice still missing from history, if any.
  [[nodiscard]] std::optional<ThinkingLevelChangeRecord>
  UnrecordedThinkingChoice() const;
  // Settings whose effective value differs from the Read Model.
  [[nodiscard]] SessionSettingsChanged SettingsDelta() const;
  // Publishes `SettingsDelta()` plus what it affects: the unknown-window
  // diagnostic and turn telemetry.
  void PublishSettingsIfChanged();
  void PublishUnknownContextDiagnosticIfChanged();
  [[nodiscard]] TurnTelemetryOptions BuildTurnTelemetryOptions(
      std::optional<pike::ai::CacheRetention> retention_override =
          std::nullopt) const;
  void PublishTurnTelemetryIfChanged(
      std::optional<std::string_view> preferred_turn_id = std::nullopt);
  void FinishReloadWithSnapshot(pike::config::ResourceSnapshot next);
  struct PreparedPrompt {
    std::string raw_text{};
    std::string expanded_text{};
    std::vector<std::string> invoked_skills{};
    std::optional<std::string> template_name{};
    std::vector<pike::MediaRef> attachments{};
    std::vector<pike::config::ResourceDiagnostic> media_diagnostics{};
  };
  [[nodiscard]] Result<PreparedPrompt> PreparePromptSubmission(
      const SubmitPrompt& command);
  [[nodiscard]] Result<pike::MediaRef> StoreMediaBytes(
      std::span<const std::uint8_t> bytes, std::string filename);
  [[nodiscard]] Result<std::string> ReadMediaBlob(
      std::string_view sha256) const;
  [[nodiscard]] Result<std::string> ReadMediaBlobBase64(
      std::string_view sha256);
  void PublishMediaDiagnostics(
      const std::vector<pike::config::ResourceDiagnostic>& diagnostics);
  [[nodiscard]] std::optional<pike::ai::ProviderProtocol>
  ActiveProviderProtocol() const;
  void PublishSessionReplaced(std::string reason,
                              std::string forked_editor_text = {},
                              bool launching = false);
  void PublishQueue(std::vector<QueuedPrompt> prompts);
  void ClearAllQueuedPrompts();
  Result<void> EnqueuePrompt(PreparedPrompt prepared, PromptDelivery delivery);
  void MaybeStartNextQueuedPrompt();
  void CancelInFlightMcpWork();
  void OnCatalogUpdated();
  void RefreshModelMetadata();
  void ClearActiveModel();
  Result<std::optional<SessionCoordinator::ModelCycleResult>> CycleModel(
      bool backward);
  Result<std::optional<pike::ai::ThinkingLevel>> CycleThinkingLevel();
  Result<void> EnsureFullHistoryLoaded();
  Result<bool> HasTurnOnActiveBranch(std::string_view turn_id);
  Result<SessionCoordinator::InjectHistoryResult> SubmitInjectHistory(
      const pike::session::InjectHistory& command);
  Result<void> Submit(const SessionCommand& command);
  [[nodiscard]] bool HasActiveWork() const noexcept;
  ReadModelSubscription Subscribe(
      std::function<void(const ReadModelEvent&)> live);

  // Command handlers
  Result<void> AdmitOrEnqueuePrompt(const SubmitPrompt& command);
  Result<void> SubmitPromptRun(const SubmitPrompt& command);
  Result<void> SubmitInterruptRun(const InterruptRun& command);
  Result<void> SubmitResumeRun(const ResumeRun& command);
  Result<void> SubmitSwitchBranch(const SwitchBranch& command);
  Result<void> CompleteSwitchBranch(const std::string& target_id,
                                    const std::string& previous_leaf,
                                    std::string summary,
                                    std::optional<pike::ai::TokenUsage> usage,
                                    std::string details_json = {});
  // `scoped_thinking` is the level named beside the model in the scoped list.
  Result<void> SubmitSwitchModel(
      const SwitchModel& command,
      std::optional<pike::ai::ThinkingLevel> scoped_thinking = std::nullopt);
  Result<void> SubmitSetThinkingLevel(const SetThinkingLevel& command);
  // Publishes the new settings in one patch before their history records, so no
  // subscriber sees a new model beside the old thinking level.
  Result<void> PublishSettingsThenCommit(
      std::span<const ConversationRecord> records);
  Result<void> SubmitSetCachePolicy(const SetCachePolicy& command);
  Result<void> SubmitSetExecutionPolicy(const SetExecutionPolicy& command);
  Result<void> SubmitResolveInteraction(const ResolveInteraction& command);
  pike::AsyncOp StartToolApproval(
      pike::tools::ToolApprovalRequest request,
      std::move_only_function<
          void(pike::Result<pike::tools::ToolApprovalDecision>)>
          on_complete);
  pike::AsyncOp StartMcpElicitation(
      pike::tools::McpElicitationRequest request,
      pike::tools::McpElicitationCallback on_complete);
  void AdvanceInteractionQueue();
  void ReevaluateOpenApproval();
  void CancelAllPendingInteractions(InteractionCloseReason reason,
                                    bool publish);
  Result<void> SubmitCompact(const CompactSession& command);
  Result<void> SubmitUserBash(const RunUserBash& command);
  Result<void> SubmitNewSession(const NewSession& command);
  Result<void> SubmitResumeSession(const ResumeSession& command);
  Result<void> SubmitForkSession(const ForkSession& command);
  Result<void> SubmitCloneSession(const CloneSession& command);
  Result<void> SubmitImportSession(const ImportSession& command);
  Result<void> SubmitExportSession(const ExportSession& command);
  Result<void> SubmitSetProjectTrust(const SetProjectTrust& command);
  Result<void> SubmitReloadResources(const ReloadResources& command);
  Result<void> SubmitSetDisabledSkills(const SetDisabledSkills& command);
  Result<void> SubmitManageMcp(const ManageMcp& command);
  Result<void> SubmitReconcileMcpServers(const ReconcileMcpServers& command);
  void StartNextReconcile();
  Result<void> SubmitSettingOverrides(const SettingOverrides& changes);
  // Session commands apply to one session; the next one starts without them.
  void DropSessionOverrides();
  Result<void> SubmitUpdateUserSettings(const UpdateUserSettings& command);
  static void FinalizeUserBash(pike::WeakHandle<Impl> weak,
                               UserBashRecord record,
                               const std::optional<std::string>& request_id);

  pike::EventLoop& loop;
  pike::ai::ModelRuntime& models;
  pike::tools::ToolPipeline& pipeline;
  pike::ProcDriver user_bash_procs;
  std::unique_ptr<Owned> owned{};
  ConversationHistory& history;
  pike::LifetimeOwner<Impl> lifetime{this};
  pike::LifetimeOwner<SessionCoordinator> coordinator_lifetime{nullptr};
  pike::ai::CatalogSubscription catalog_subscription{};
  SessionCoordinator::Config config;
  std::string baseline_provider{};
  std::string baseline_model{};
  ThinkingState thinking{};
  SettingOverrides setting_overrides{};
  // What the session was launched with, for the next session in this process.
  SettingOverrides launch_settings{};
  std::optional<pike::ai::CacheRetention> launch_cache_retention{};
  std::optional<pike::ai::PromptCacheScope> launch_prompt_cache_scope{};
  std::unique_ptr<pike::config::ResourceLoader> resource_loader{};
  std::optional<pike::config::ResourceSnapshot> current_resources{};
  std::vector<std::string> active_disabled_skills{};
  std::optional<pike::MediaBlobStore> media_blob_store{};
  std::unordered_map<std::string, std::string> memory_blobs{};
  using MediaBase64LruList = std::list<std::pair<std::string, std::string>>;
  MediaBase64LruList media_base64_lru{};
  std::unordered_map<std::string, MediaBase64LruList::iterator>
      media_base64_index{};
  std::size_t media_base64_bytes{0};
  std::optional<bool> session_trust_override{};
  std::uint64_t reload_generation{0};
  std::unique_ptr<McpRuntime> mcp{};
  ReadModelBroker broker;
  std::shared_ptr<PromptRun> active_run{};
  std::optional<pike::Error> last_run_error{};
  std::optional<McpStateUpdated> last_mcp_state_published_{};
  pike::ActiveTaskSlot active_user_bash{};
  pike::ActiveTaskSlot active_compact{};
  pike::ActiveTaskSlot active_branch_summary{};
  pike::ActiveTaskSlot active_reload{};
  pike::ActiveTaskSlot active_mcp{};
  pike::ActiveTaskSlot active_reconcile{};
  std::deque<ReconcileMcpServers> pending_reconciles{};
  std::vector<std::pair<RuntimeContextDeltaRecord,
                        std::vector<pike::config::SystemPromptSection>>>
      pending_mcp_topology_deltas{};
  std::unordered_map<std::string,
                     std::vector<pike::config::SystemPromptSection>>
      prompt_sections_by_record_id{};
  std::uint64_t next_queued_prompt_id{1};
  std::uint64_t next_interaction_seq{1};
  std::uint64_t next_interaction_id{1};
  std::deque<std::shared_ptr<PendingInteractionEntry>> interaction_queue{};
  bool advancing_interaction_queue{false};
  bool cached_suffix_initialized{false};
  std::string cached_suffix_cwd{};
  std::string cached_system_suffix{};
  std::optional<pike::ai::CacheRetention> last_assistant_cache_retention{};
  bool observation_masking_latched{false};
};

}  // namespace pike::session
