#include "SessionInternal.hpp"
#include "HookStopGate.hpp"
#include "PromptSubmitHooks.hpp"

#include "pike/ai/Thinking.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/session/ObservationMasking.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Overloaded.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {

Status SessionCoordinator::Impl::ValidateHookSelections(
    const pike::config::HooksConfig& hooks) const {
  const auto names = pipeline.AllToolNames();
  const auto servers = SnapshotMcpServers();
  for (const auto& slot : pike::config::HookEventSlots()) {
    for (const auto& def : hooks.*slot.member) {
      for (const auto& name : def.match) {
        if (!name.starts_with("mcp__") || name == "mcp__*") continue;
        if (name.ends_with("__*")) {
          if (std::ranges::any_of(servers, [&](const auto& server) {
                return pike::tools::McpNamespace(server.name) + "__*" == name;
              }))
            continue;
        } else if (std::ranges::contains(names, name))
          continue;
        return Fail(ErrorCode::kInvalidArgument,
                    "unknown Hook tool or service: " + name);
      }
    }
  }
  return Ok();
}

namespace prun_detail {

enum class RecoveryAction : std::uint8_t { kFail = 0, kRetry, kCompact };

struct RecoveryDecision {
  RecoveryAction action{RecoveryAction::kFail};
  std::chrono::milliseconds delay{};
  std::uint32_t attempt{0};
  std::uint32_t retry_budget{0};
};

std::string NormalizeOutcome(const pike::tools::ToolOutcome& outcome) {
  if (outcome.success ||
      outcome.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody) {
    return outcome.content;
  }
  std::string text = "Error[" +
                     std::string{pike::ErrorCodeName(outcome.error.code)} +
                     "]: " + outcome.error.message;
  if (!outcome.content.empty()) {
    text += '\n' + outcome.content;
  }
  return text;
}

std::uint64_t CeilMs(std::chrono::steady_clock::duration duration) noexcept {
  if (duration <= std::chrono::steady_clock::duration::zero()) {
    return 0;
  }
  const auto ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
  return static_cast<std::uint64_t>((ns + 999'999) / 1'000'000);
}

struct StreamedTurn {
  struct PendingToolSlot {
    std::size_t call_index{0};
    std::size_t block_pos{0};
    std::string id{};
    std::string name{};
    std::string arguments{};
    std::string thought_signature{};
    bool finalized{false};
  };

  std::string text{};
  std::string text_signature{};
  std::string reasoning{};
  std::string signature{};
  std::vector<pike::ai::AssistantBlock> blocks{};
  std::vector<PendingToolSlot> tool_slots{};
  std::vector<pike::ai::ToolCall> tool_calls{};
  std::vector<std::string> tool_thought_signatures{};
  std::optional<pike::ai::TokenUsage> usage{};
  pike::ai::FinishReason finish_reason{pike::ai::FinishReason::kStop};

  void Reset() { *this = StreamedTurn{}; }

  std::string CapturePrecedingThoughtSignature() const {
    for (std::size_t i = blocks.size(); i > 0; --i) {
      if (const auto* tb =
              std::get_if<pike::ai::ThinkingBlock>(&blocks[i - 1])) {
        return tb->signature;
      }
      if (std::holds_alternative<pike::ai::ToolUseBlock>(blocks[i - 1])) {
        break;
      }
    }
    return {};
  }

  pike::ai::ThinkingBlock& EnsureWritableThinkingBlock() {
    const auto* back =
        blocks.empty() ? nullptr
                       : std::get_if<pike::ai::ThinkingBlock>(&blocks.back());
    if (!back || (back->thinking.empty() && !back->signature.empty())) {
      blocks.emplace_back(pike::ai::ThinkingBlock{});
    }
    return std::get<pike::ai::ThinkingBlock>(blocks.back());
  }

  pike::ai::TextBlock& EnsureTextBlock() {
    if (blocks.empty() ||
        !std::holds_alternative<pike::ai::TextBlock>(blocks.back())) {
      blocks.emplace_back(pike::ai::TextBlock{});
    }
    return std::get<pike::ai::TextBlock>(blocks.back());
  }

  std::vector<pike::ai::AssistantBlock> BuildFinalizedBlocks() const {
    std::unordered_set<std::size_t> unfinalized;
    for (const auto& s : tool_slots) {
      if (!s.finalized) {
        unfinalized.insert(s.block_pos);
      }
    }
    if (unfinalized.empty()) {
      return blocks;
    }
    std::vector<pike::ai::AssistantBlock> filtered;
    filtered.reserve(blocks.size());
    for (std::size_t i = 0; i < blocks.size(); ++i) {
      if (!unfinalized.contains(i)) {
        filtered.push_back(blocks[i]);
      }
    }
    return filtered;
  }

  void ApplyEvent(const pike::ai::StreamEvent& event) {
    std::visit(
        pike::Overloaded{
            [&](const pike::ai::TextDelta& item) {
              text += item.text;
              EnsureTextBlock().text += item.text;
            },
            [&](const pike::ai::TextSignature& item) {
              text_signature += item.signature;
              EnsureTextBlock().signature += item.signature;
            },
            [&](const pike::ai::ReasoningDelta& item) {
              reasoning += item.text;
              EnsureWritableThinkingBlock().thinking += item.text;
            },
            [&](const pike::ai::ThinkingSignature& item) {
              signature += item.signature;
              if (item.signature.starts_with("redacted_thinking:")) {
                blocks.emplace_back(
                    pike::ai::ThinkingBlock{.signature = item.signature});
              } else {
                EnsureWritableThinkingBlock().signature += item.signature;
              }
            },
            [&](const pike::ai::ToolCallDelta& item) {
              for (PendingToolSlot& s : tool_slots) {
                if (!s.finalized && s.call_index == item.index) {
                  if (s.id.empty() && !item.id.empty()) {
                    s.id = item.id;
                  }
                  if (s.name.empty() && !item.name.empty()) {
                    s.name = item.name;
                  }
                  s.arguments += item.arguments_fragment;
                  blocks[s.block_pos] = pike::ai::ToolUseBlock{
                      .id = s.id, .name = s.name, .input_json = s.arguments};
                  return;
                }
              }
              std::string thought_sig = CapturePrecedingThoughtSignature();
              const std::size_t pos = blocks.size();
              blocks.emplace_back(pike::ai::ToolUseBlock{
                  .id = item.id,
                  .name = item.name,
                  .input_json = item.arguments_fragment});
              tool_slots.push_back(
                  {.call_index = item.index,
                   .block_pos = pos,
                   .id = item.id,
                   .name = item.name,
                   .arguments = item.arguments_fragment,
                   .thought_signature = std::move(thought_sig)});
            },
            [&](const pike::ai::ToolCall& item) {
              PendingToolSlot* slot = nullptr;
              if (!item.id.empty()) {
                for (auto& s : tool_slots) {
                  if (!s.finalized && s.id == item.id) {
                    slot = &s;
                    break;
                  }
                }
              }
              if (!slot) {
                for (auto& s : tool_slots) {
                  if (!s.finalized) {
                    slot = &s;
                    break;
                  }
                }
              }
              pike::ai::ToolUseBlock use_blk{.id = item.id,
                                             .name = item.name,
                                             .input_json = item.arguments,
                                             .item_id = item.item_id};
              if (slot) {
                slot->finalized = true;
                slot->id = item.id;
                slot->name = item.name;
                slot->arguments = item.arguments;
                blocks[slot->block_pos] = std::move(use_blk);
                tool_calls.push_back(item);
                tool_thought_signatures.push_back(slot->thought_signature);
              } else {
                std::string thought_sig = CapturePrecedingThoughtSignature();
                blocks.emplace_back(std::move(use_blk));
                tool_calls.push_back(item);
                tool_thought_signatures.push_back(std::move(thought_sig));
              }
            },
            [&](const pike::ai::TokenUsage& item) { usage = item; },
            [&](const pike::ai::StreamFinished& item) {
              finish_reason = item.reason;
            },
        },
        event);
  }
};

AssistantTurnRecord BuildAssistantTurnRecord(const EffectiveSettings& settings,
                                             const StreamedTurn& turn,
                                             pike::ai::ThinkingLevel thinking,
                                             std::string_view stop_reason,
                                             std::string error_message = {}) {
  AssistantTurnRecord rec{
      .text = turn.text,
      .text_signature = turn.text_signature,
      .reasoning = turn.reasoning,
      .reasoning_signature = turn.signature,
      .provider = settings.provider,
      .model = settings.model,
      .thinking_level = std::string{pike::ai::ThinkingLevelName(thinking)},
      .usage = turn.usage,
      .stop_reason = std::string{stop_reason},
      .error_message = std::move(error_message),
      .timestamp_ms = detail::NowMs(),
      .blocks = turn.BuildFinalizedBlocks(),
  };
  rec.tool_calls.reserve(turn.tool_calls.size());
  for (std::size_t i = 0; i < turn.tool_calls.size(); ++i) {
    const auto& c = turn.tool_calls[i];
    rec.tool_calls.push_back({
        .id = c.id,
        .name = c.name,
        .arguments = c.arguments,
        .thought_signature = i < turn.tool_thought_signatures.size()
                                 ? turn.tool_thought_signatures[i]
                                 : std::string{},
        .item_id = c.item_id,
    });
  }
  return rec;
}

bool IsSilentOverflow(const StreamedTurn& turn,
                      std::size_t context_window) noexcept {
  if (context_window == 0 || !turn.usage.has_value()) {
    return false;
  }
  const std::int64_t prompt_tokens =
      std::max<std::int64_t>(0, turn.usage->input) +
      std::max<std::int64_t>(0, turn.usage->cache_read) +
      std::max<std::int64_t>(0, turn.usage->cache_write);
  return static_cast<std::size_t>(prompt_tokens) > context_window;
}

bool IsRecoverableLengthStop(const StreamedTurn& turn,
                             std::size_t context_window,
                             std::size_t max_output_tokens) noexcept {
  if (turn.finish_reason != pike::ai::FinishReason::kLength ||
      !turn.usage.has_value()) {
    return false;
  }
  if (max_output_tokens > 0 && turn.usage->output >= 0 &&
      static_cast<std::size_t>(turn.usage->output) < max_output_tokens) {
    return true;
  }
  if (context_window > 0 && turn.usage->output == 0) {
    const std::int64_t prompt_tokens =
        std::max<std::int64_t>(0, turn.usage->input) +
        std::max<std::int64_t>(0, turn.usage->cache_read) +
        std::max<std::int64_t>(0, turn.usage->cache_write);
    const std::size_t threshold = (context_window * 99U) / 100U;
    if (static_cast<std::size_t>(prompt_tokens) >= threshold &&
        prompt_tokens > 0) {
      return true;
    }
  }
  return false;
}

}  // namespace prun_detail

struct SessionCoordinator::Impl::PromptRun
    : std::enable_shared_from_this<PromptRun> {
  using Host = SessionCoordinator::Impl;

  PromptRun(Host& host_ref, std::string turn_id_in,
            UserPromptRecord prompt_record_in,
            std::string prompt_delivery_in = "normal")
      : host_handle(host_ref.lifetime.Weak()),
        turn_id(std::move(turn_id_in)),
        prompt_record(std::move(prompt_record_in)),
        prompt_delivery(std::move(prompt_delivery_in)) {}

  PromptRun(Host& host_ref, std::string turn_id_in)
      : host_handle(host_ref.lifetime.Weak()), turn_id(std::move(turn_id_in)) {}

  pike::WeakHandle<Host> host_handle;
  std::string turn_id{};
  std::optional<ConversationRecord> prompt_record{};
  // `user_prompt_submit` hook output, committed right after the prompt.
  std::optional<RuntimeContextDeltaRecord> prompt_hook_context{};
  std::string prompt_delivery{"normal"};
  PromptPrefix::TurnStage prefix_stage{};
  bool prompt_pending{false};
  bool prompt_committed{false};
  bool inference_started{false};
  std::size_t committed_records{0};

  std::uint32_t retries_used{0};
  std::uint32_t compactions_used{0};
  std::uint32_t proactive_compactions_used{0};

  pike::ai::InferenceRequest current_request{};
  prun_detail::StreamedTurn streamed{};

  pike::CancelSource run_cancel{};
  pike::CancelSource retry_cancel{};
  pike::CancelSource drain_hook_cancel{};
  std::uint64_t draining_prompt_id{0};
  pike::AsyncOp task_op{};
  bool waiting_retry{false};
  bool retry_aborted{false};
  bool finished{false};

  // Lifecycle hook stop gate state
  bool stop_hook_active{false};
  std::uint64_t stop_continuations_used{0};

  // Read at every decision rather than captured at the start of the run, so a
  // setting changed mid-run applies to the next one.
  static RecoveryConfig Recovery(const Host& host) {
    return detail::NormalizeRecoveryConfig(host.settings.Effective().recovery);
  }
  static ContextCompaction Compaction(const Host& host) {
    return ContextCompaction{host.settings.Effective().compaction};
  }

  pike::Status CommitSingle(Host& host, const ConversationRecord& record) {
    PIKE_TRY(host.CommitRecord(record, turn_id));
    ++committed_records;
    return pike::Ok();
  }

  pike::Status FlushPendingAndAppend(
      Host& host, std::span<const ConversationRecord> extra_records) {
    std::vector<ConversationRecord> body;
    body.reserve(3 + extra_records.size());
    const bool records_thinking = host.settings.ThinkingUnrecorded();
    if (records_thinking) {
      body.push_back(host.settings.ThinkingRecord());
    }
    bool includes_prompt = false;
    if (prompt_pending && prompt_record) {
      includes_prompt = true;
      body.push_back(*prompt_record);
      if (prompt_hook_context) body.push_back(*prompt_hook_context);
    }
    body.insert(body.end(), extra_records.begin(), extra_records.end());

    // Everything derived from the history is updated before publishing: a
    // subscriber may destroy the session, and `Shutdown` stages against it.
    const Host::HistoryMark mark = host.MarkHistory();
    PIKE_TRY(CommitStagedPrefix(host, body));
    if (includes_prompt) {
      prompt_pending = false;
      prompt_committed = true;
    }
    if (records_thinking) {
      host.settings.MarkThinkingRecorded();
    }
    host.PublishRecordsSince(mark);
    return pike::Ok();
  }

  void StagePrefix(const Host& host) {
    prefix_stage.Stage(host.prefix, host.BuildPrefixInput(), detail::NowMs());
  }

  void StagePrefixForStop(const Host& host) {
    prefix_stage.StageForStop(host.prefix, host.BuildPrefixInput(),
                              detail::NowMs());
  }

  // Appends the staged prefix record and `body` without publishing them.
  pike::Status CommitStagedPrefix(Host& host,
                                  std::span<const ConversationRecord> body) {
    return prefix_stage.Commit(
        host.prefix, body,
        [&](std::span<const ConversationRecord> batch) -> pike::Status {
          PIKE_ASSIGN_OR_RETURN(const auto ids,
                                host.history.AppendBatch(batch, turn_id));
          committed_records += ids.size();
          return pike::Ok();
        });
  }

  pike::Status Commit(Host& host, ConversationRecord record) {
    return FlushPendingAndAppend(host, {&record, 1});
  }

  std::vector<ConversationRecord> CollectStagedRecords() const {
    std::vector<ConversationRecord> extra;
    const auto staged_prefix = prefix_stage.StagedRecord();
    extra.reserve(staged_prefix.size() + 2U);
    extra.insert(extra.end(), staged_prefix.begin(), staged_prefix.end());
    if (prompt_pending && prompt_record) {
      extra.push_back(*prompt_record);
      if (prompt_hook_context) extra.push_back(*prompt_hook_context);
    }
    return extra;
  }

  pike::Task<Result<pike::ai::InferenceRequest>> BuildTurnRequest(
      Host& host, std::span<const ConversationRecord> extra,
      std::vector<std::string>* media_notices = nullptr) const {
    // Session Genesis is committed or among `extra` by now, so it supplies the
    // system prompt and tools.
    const ContextCompiler compiler;
    ContextCompiler::Options opts{
        .session_id = std::string{host.history.session_id()},
        .system_suffix = host.EffectiveWorkspaceSystemSuffix(),
        .cache_retention = host.settings.Effective().cache_retention,
        .cache_scope = host.settings.Effective().prompt_cache_scope,
        .cache_scope_override = host.settings.Effective().prompt_cache_scope,
        .provider = host.settings.Effective().provider,
        .active_model =
            host.models.Catalog().ResolveModel(host.settings.Effective().model),
        .active_protocol = host.ActiveProviderProtocol(),
        .media_notices = media_notices,
    };
    ActiveWindow window = host.history.ResolveActiveWindow(extra);
    std::unordered_map<std::string, std::string> encoded;
    if (host.config.offload_pool) {
      std::vector<UserPromptRecord> prompts;
      for (const auto& entry : window.records) {
        const auto* user = std::get_if<UserPromptRecord>(entry.record);
        if (user && !user->attachments.empty()) {
          prompts.push_back({.attachments = user->attachments});
        }
      }
      if (!prompts.empty()) {
        // The Active Window borrows history. Only references and an owned
        // snapshot of the media store may cross the worker boundary.
        const auto token = run_cancel.Token();
        auto load = [prompts = std::move(prompts),
                     media = host.media.ForRequest(), model = opts.active_model,
                     protocol = opts.active_protocol, token]() mutable {
          ContextCompiler::Options media_options{
              .read_media_blob_base64 =
                  [&media](std::string_view hash) {
                    return media.ReadBase64(hash);
                  },
              .active_model = std::move(model),
              .active_protocol = protocol};
          return ContextCompiler::ReadAttachments(prompts, media_options,
                                                  token);
        };
        window = {};
        auto result =
            co_await host.config.offload_pool->RunOwned(std::move(load), token);
        if (!result) co_return std::unexpected(result.error());
        if (!host_handle.Alive() || finished || token.IsCancelled()) {
          co_return Fail(ErrorCode::kCancelled, "prompt run interrupted");
        }
        encoded = std::move(*result);
        window = host.history.ResolveActiveWindow(extra);
      }
      opts.read_media_blob_base64 =
          [&encoded](std::string_view hash) -> Result<std::string> {
        const auto it = encoded.find(std::string{hash});
        if (it == encoded.end())
          return Fail(ErrorCode::kNotFound, "media unavailable");
        return it->second;
      };
    } else {
      opts.read_media_blob_base64 = [&host](std::string_view hash) {
        return host.media.ReadBase64(hash);
      };
    }
    pike::ai::InferenceRequest req =
        compiler.Compile({}, window, host.settings.Effective().model, opts);
    req.thinking = host.settings.Effective().thinking;
    const ContextCompaction compaction = Compaction(host);
    const std::size_t est_tokens =
        std::max(compaction.EstimateContextTokens(window, req),
                 compaction.EstimateRequestTokens(req));
    req.input_tokens_estimate = est_tokens;
    const auto mask_res = MaskStaleToolOutputs(
        req, compaction.config().observation_masking,
        compaction.config().context_window_tokens, est_tokens,
        host.observation_masking_latched ? std::optional<bool>{true}
                                         : std::nullopt);
    if (mask_res.active) {
      host.observation_masking_latched = true;
    }
    co_return req;
  }

  pike::Task<Status> PrepareInferenceRequest(Host& host) {
    std::vector<std::string> media_notices;
    const auto staged = CollectStagedRecords();
    PIKE_CO_ASSIGN_OR_RETURN(
        current_request,
        co_await BuildTurnRequest(host, staged, &media_notices));
    if (media_notices.empty()) co_return Ok();

    std::vector<pike::config::ResourceDiagnostic> diags;
    diags.reserve(media_notices.size());
    for (std::string& notice : media_notices) {
      diags.push_back(pike::config::ResourceDiagnostic{
          .severity = pike::config::DiagnosticSeverity::kWarning,
          .scope = "media",
          .message = std::move(notice),
      });
    }
    host.PublishMediaDiagnostics(diags);
    co_return Ok();
  }

  prun_detail::RecoveryDecision DecideRecovery(
      const Host& host, const pike::Error& error) const noexcept {
    prun_detail::RecoveryDecision d;
    const RecoveryConfig recovery_config = Recovery(host);
    if (error.partial_output_emitted) {
      return d;
    }
    if (error.code == pike::ErrorCode::kContextLengthExceeded) {
      if (host.settings.Effective().compaction.enabled &&
          compactions_used < recovery_config.max_compactions) {
        d.action = prun_detail::RecoveryAction::kCompact;
      }
      return d;
    }
    if (host.settings.Effective().auto_retry &&
        detail::IsTransientError(error.code) &&
        retries_used < recovery_config.max_retries) {
      d.action = prun_detail::RecoveryAction::kRetry;
      d.attempt = retries_used + 1;
      d.retry_budget = recovery_config.max_retries;
      d.delay = detail::ComputeRetryDelay(recovery_config, error, d.attempt);
    }
    return d;
  }

  pike::Task<pike::Result<bool>> ExecuteCompaction(
      bool force, std::string reason,
      std::optional<bool> will_retry_override = std::nullopt) {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (force) {
      if (const auto st = FlushPendingAndAppend(*host, {}); !st) {
        co_return std::unexpected(st.error());
      }
      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
    }
    auto self = shared_from_this();
    const bool will_retry = will_retry_override.value_or(reason == "overflow");
    PromptPrefixFallback fallback =
        PromptPrefix::MakeFallback(host->BuildPrefixInput());
    CompactionRunSpec spec{
        .reason = std::move(reason),
        .provider = host->settings.Effective().provider,
        .model = host->settings.Effective().model,
        .system_prompt = std::move(fallback.system_prompt),
        .fallback_tools = std::move(fallback.tools),
        .force = force,
        .will_retry_on_success = will_retry,
        .loop = &host->loop,
        .retry_policy = host->LiveRetryPolicy(),
    };
    host->PopulateCompactionHooks(spec, turn_id);
    co_return co_await RunCompactionCommit(
        host->settings.Effective().compaction, host->history,
        host->models.Inference(), std::move(spec),
        [self]() { return self->host_handle.Alive() && !self->finished; },
        [self, force](ConversationRecord rec) -> pike::Status {
          Host* live = self->host_handle.Get();
          if (!live || self->finished) {
            return pike::Fail(pike::ErrorCode::kCancelled,
                              "session closed during compaction");
          }
          return force ? self->Commit(*live, std::move(rec))
                       : self->CommitSingle(*live, rec);
        },
        [self](ReadModelPatchPayload payload) {
          if (Host* live = self->host_handle.Get(); live && !self->finished) {
            live->Publish(std::move(payload));
          }
        },
        run_cancel.Token());
  }

  pike::Task<pike::Status> MaybeProactiveCompact() {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return pike::Ok();
    }
    const ContextCompaction compaction = Compaction(*host);
    if (!compaction.ProactiveEnabled() ||
        proactive_compactions_used >=
            compaction.config().max_proactive_compactions) {
      co_return pike::Ok();
    }
    const auto staged = CollectStagedRecords();
    auto request = co_await BuildTurnRequest(*host, staged);
    if (!request) co_return std::unexpected(request.error());
    host = host_handle.Get();
    if (!host || finished) co_return Ok();
    if (!compaction.ShouldCompact(host->history.ResolveActiveWindow(staged),
                                  *request)) {
      co_return pike::Ok();
    }
    host->Publish(
        CompactionStarted{.reason = "threshold",
                          .compaction_attempt = proactive_compactions_used + 1,
                          .trigger = "proactive"});
    auto compacted = co_await ExecuteCompaction(false, "threshold");
    if (!compacted) {
      co_return std::unexpected(std::move(compacted.error()));
    }
    if (*compacted) {
      ++proactive_compactions_used;
    }
    co_return pike::Ok();
  }

  pike::Task<bool> WaitRetryBackoff(const prun_detail::RecoveryDecision& dec,
                                    const pike::Error& in_flight) {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    const auto delay_ms = static_cast<std::uint64_t>(dec.delay.count());
    host->Publish(RecoveryRetryScheduled{
        .attempt = dec.attempt,
        .budget = dec.retry_budget,
        .delay_ms = delay_ms,
        .remaining_ms = delay_ms,
        .error_code = std::string{ErrorCodeName(in_flight.code)},
    });
    if (host->IsInterruptRequested() || run_cancel.IsCancelled()) {
      co_return false;
    }

    retry_cancel = pike::CancelSource{};
    retry_aborted = false;
    waiting_retry = true;
    const auto retry_at = pike::EventLoop::Now() + dec.delay;
    std::uint64_t last_remaining = delay_ms;

    while (true) {
      host = host_handle.Get();
      if (!host || finished || host->IsInterruptRequested() ||
          run_cancel.IsCancelled() || retry_aborted) {
        waiting_retry = false;
        co_return false;
      }
      const auto now = pike::EventLoop::Now();
      if (now >= retry_at) {
        break;
      }
      const auto rem_dur =
          std::chrono::duration_cast<std::chrono::milliseconds>(retry_at - now);
      const auto step =
          std::max(std::chrono::milliseconds{1},
                   std::min(Recovery(*host).countdown_tick, rem_dur));
      const auto slept =
          co_await pike::Sleep(host->loop, step, retry_cancel.Token());
      host = host_handle.Get();
      if (!host || finished || !slept || host->IsInterruptRequested() ||
          run_cancel.IsCancelled() || retry_aborted) {
        waiting_retry = false;
        co_return false;
      }
      const auto after = pike::EventLoop::Now();
      if (after < retry_at) {
        const std::uint64_t rem =
            std::min(prun_detail::CeilMs(retry_at - after), last_remaining);
        if (rem < last_remaining) {
          last_remaining = rem;
          host->Publish(RecoveryRetryCountdown{.attempt = dec.attempt,
                                               .remaining_ms = rem});
        }
      } else {
        if (last_remaining > 0) {
          host->Publish(RecoveryRetryCountdown{.attempt = dec.attempt,
                                               .remaining_ms = 0});
        }
        break;
      }
    }

    waiting_retry = false;
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    host->Publish(RecoveryRetryStarted{.attempt = dec.attempt});
    co_return true;
  }

  static void RequeuePromptsFront(Host& host,
                                  const std::vector<QueuedPrompt>& items,
                                  std::size_t from_index) {
    if (from_index >= items.size()) {
      return;
    }
    std::vector<QueuedPrompt> merged;
    const auto& current = host.broker.State().queued_prompts;
    merged.reserve(items.size() - from_index + current.size());
    for (std::size_t i = from_index; i < items.size(); ++i) {
      if (items[i].id > host.cleared_through_prompt_id) {
        merged.push_back(items[i]);
      }
    }
    if (merged.empty()) {
      return;
    }
    for (const auto& q : current) {
      merged.push_back(q);
    }
    host.PublishQueue(std::move(merged));
  }

  pike::Task<prompt_hook_detail::UserPromptHookFold> RunUserPromptHooks(
      prompt_hook_detail::UserPromptHookInput fields,
      pike::CancelToken cancel_token = {}) {
    prompt_hook_detail::UserPromptHookFold result{};
    Host* host = host_handle.Get();
    if (!host || finished ||
        !prompt_hook_detail::HasMatchingUserPromptHooks(
            host->hook_runner.get(), host->active_hooks.get())) {
      co_return result;
    }

    pike::tools::HookRunRequest req{};
    req.event_kind = pike::tools::HookEventKind::kUserPromptSubmit;
    req.hooks = host->active_hooks->user_prompt_submit;
    req.matcher_subject = "";
    req.context = host->BuildHookCommonContext(turn_id);
    req.cancel_token =
        cancel_token.CanBeCancelled() ? cancel_token : run_cancel.Token();
    req.write_event_fields = [fields](pike::json::Writer& w) {
      prompt_hook_detail::WriteUserPromptHookFields(w, fields);
    };
    req.stop_when = [](const pike::tools::HookRunOutcome& o) {
      return o.decision == pike::tools::HookDecision::kDeny;
    };

    const std::string cwd_copy = req.context.cwd;
    const std::string sid_copy = req.context.session_id;
    const std::string artifacts_dir_copy = host->pipeline.ArtifactsDir();
    auto runner = host->hook_runner;
    const pike::tools::HookRunSummary summary =
        co_await runner->RunSync(std::move(req));

    host = host_handle.Get();
    if (!host || finished) {
      result.cancelled = true;
      co_return result;
    }
    if (summary.cancelled || run_cancel.IsCancelled() ||
        host->IsInterruptRequested()) {
      result.cancelled = true;
      co_return result;
    }
    co_return prompt_hook_detail::FoldUserPromptSubmitOutcomes(
        summary.outcomes, cwd_copy, sid_copy, artifacts_dir_copy);
  }

  pike::Task<prompt_hook_detail::UserPromptHookFold>
  RunInitialPromptSubmitHook() {
    prompt_hook_detail::UserPromptHookFold empty{};
    const Host* host = host_handle.Get();
    if (!host || finished || !prompt_record.has_value() ||
        !std::holds_alternative<UserPromptRecord>(*prompt_record)) {
      co_return empty;
    }
    const auto& urec = std::get<UserPromptRecord>(*prompt_record);
    prompt_hook_detail::UserPromptHookInput fields{};
    fields.prompt = urec.text;
    fields.delivery = prompt_delivery;
    fields.template_name = urec.template_name;
    fields.invoked_skills = urec.invoked_skills;
    co_return co_await RunUserPromptHooks(std::move(fields));
  }

  struct PendingDrainItem {
    std::uint64_t id{0};
    std::vector<ConversationRecord> records{};
  };

  static std::vector<ConversationRecord> FlattenUncleared(
      std::vector<PendingDrainItem>& pending,
      std::uint64_t cleared_through_id) {
    std::vector<ConversationRecord> flat;
    for (auto& entry : pending) {
      if (entry.id <= cleared_through_id) {
        continue;
      }
      for (auto& rec : entry.records) {
        flat.push_back(std::move(rec));
      }
    }
    return flat;
  }

  static std::string RawPromptText(const QueuedPrompt& item) {
    return item.raw_text.empty() ? item.text : item.raw_text;
  }

  pike::Task<prompt_hook_detail::UserPromptHookFold> RunQueuedItemHook(
      const QueuedPrompt& item, std::string_view delivery_name) {
    prompt_hook_detail::UserPromptHookInput fields{};
    fields.prompt = RawPromptText(item);
    fields.delivery = std::string{delivery_name};
    fields.template_name = item.template_name;
    fields.invoked_skills = item.invoked_skills;

    drain_hook_cancel = pike::CancelSource{};
    draining_prompt_id = item.id;
    std::weak_ptr<PromptRun> weak_self = weak_from_this();
    auto link_reg = run_cancel.Token().OnCancel([weak_self] {
      if (auto self = weak_self.lock()) {
        self->drain_hook_cancel.Cancel();
      }
    });
    auto fold = co_await RunUserPromptHooks(std::move(fields),
                                            drain_hook_cancel.Token());
    link_reg.Reset();
    draining_prompt_id = 0;
    co_return fold;
  }

  void InterruptQueuedDrain(const std::vector<QueuedPrompt>& queued) {
    Host* host = host_handle.Get();
    if (!host || finished) {
      return;
    }
    RequeuePromptsFront(*host, queued, 0);
    host = host_handle.Get();
    if (!host || finished) {
      return;
    }
    Finish(*host,
           pike::Fail(pike::ErrorCode::kCancelled, "prompt run interrupted"));
  }

  bool HandleDeniedQueuedItem(const std::vector<QueuedPrompt>& queued,
                              std::size_t index,
                              std::vector<PendingDrainItem>& pending,
                              std::string reason) {
    Host* host = host_handle.Get();
    if (!host || finished) {
      return false;
    }
    // Drop the denied item permanently, restore unprocessed later items,
    // commit already-allowed earlier items, and fail with the hook reason.
    RequeuePromptsFront(*host, queued, index + 1U);
    host = host_handle.Get();
    if (!host || finished) {
      return false;
    }
    std::vector<ConversationRecord> extra =
        FlattenUncleared(pending, host->cleared_through_prompt_id);
    if (!extra.empty()) {
      if (const auto st = FlushPendingAndAppend(*host, extra); !st) {
        Finish(*host, std::unexpected(st.error()));
        return false;
      }
      host = host_handle.Get();
      if (!host || finished) {
        return false;
      }
    }
    Finish(*host,
           pike::Fail(pike::ErrorCode::kPermissionDenied, std::move(reason)));
    return false;
  }

  pike::Task<bool> TryDrainQueued(PromptDelivery delivery, bool& out_drained) {
    out_drained = false;
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (host->prompt_queue_held) {
      co_return true;
    }
    const auto queued = host->TakeQueuedPrompts(delivery);
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (queued.empty()) {
      co_return true;
    }

    std::vector<PendingDrainItem> pending;
    pending.reserve(queued.size());
    const std::string_view delivery_name =
        delivery == PromptDelivery::kSteer ? "steer" : "follow_up";

    for (std::size_t i = 0; i < queued.size(); ++i) {
      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
      if (run_cancel.IsCancelled() || host->IsInterruptRequested()) {
        InterruptQueuedDrain(queued);
        co_return false;
      }

      const auto& item = queued[i];
      if (item.id <= host->cleared_through_prompt_id) {
        continue;
      }
      auto fold = co_await RunQueuedItemHook(item, delivery_name);

      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
      if (run_cancel.IsCancelled() || host->IsInterruptRequested()) {
        InterruptQueuedDrain(queued);
        co_return false;
      }
      if (item.id <= host->cleared_through_prompt_id) {
        continue;
      }
      if (fold.cancelled) {
        InterruptQueuedDrain(queued);
        co_return false;
      }
      if (fold.denied) {
        co_return HandleDeniedQueuedItem(queued, i, pending,
                                         std::move(fold.reason));
      }

      const std::string raw = RawPromptText(item);
      PendingDrainItem drained{};
      drained.id = item.id;
      drained.records.emplace_back(UserPromptRecord{
          .text = raw,
          .expanded_text = (item.text != raw) ? item.text : std::string{},
          .invoked_skills = item.invoked_skills,
          .template_name = item.template_name,
          .attachments = item.attachments,
          .timestamp_ms = detail::NowMs()});
      if (!fold.context_block.empty()) {
        drained.records.emplace_back(
            RuntimeContextDeltaRecord{.kind = "hook_context",
                                      .content = std::move(fold.context_block),
                                      .timestamp_ms = detail::NowMs()});
      }
      pending.push_back(std::move(drained));
    }

    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    std::vector<ConversationRecord> extra =
        FlattenUncleared(pending, host->cleared_through_prompt_id);
    if (extra.empty()) {
      co_return true;
    }
    if (const auto st = FlushPendingAndAppend(*host, extra); !st) {
      Finish(*host, std::unexpected(st.error()));
      co_return false;
    }
    out_drained = true;
    co_return true;
  }

  void HandleStreamEvent(Host& live, const pike::ai::StreamEvent& event) {
    if (const auto* t = std::get_if<pike::ai::TextDelta>(&event)) {
      live.Publish(AssistantTextDelta{.text = t->text});
    } else if (const auto* r = std::get_if<pike::ai::ReasoningDelta>(&event)) {
      live.Publish(AssistantReasoningDelta{.text = r->text});
    } else if (const auto* tc = std::get_if<pike::ai::ToolCallDelta>(&event)) {
      live.Publish(AssistantToolCallDelta{
          .index = tc->index,
          .id = tc->id,
          .name = tc->name,
          .arguments_delta = tc->arguments_fragment,
      });
    }
    streamed.ApplyEvent(event);
  }

  pike::Task<bool> StreamTurnWithRecovery() {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    auto self = shared_from_this();
    retries_used = 0;
    while (!finished) {
      // Recompile for every attempt so retries see current settings and media.
      auto prepared = co_await PrepareInferenceRequest(*host);
      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
      if (!prepared) {
        Finish(*host, std::unexpected(prepared.error()));
        co_return false;
      }
      streamed.Reset();
      inference_started = true;
      auto stream_st = co_await host->models.Inference().Stream(
          current_request,
          [self](const pike::ai::StreamEvent& event) {
            Host* live = self->host_handle.Get();
            if (!live || self->finished) {
              return;
            }
            self->HandleStreamEvent(*live, event);
          },
          run_cancel.Token());
      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
      if (stream_st) {
        const CompactionConfig ccfg = host->settings.Effective().compaction;
        if (streamed.tool_calls.empty() &&
            host->settings.Effective().compaction.enabled &&
            compactions_used < Recovery(*host).max_compactions &&
            prun_detail::IsRecoverableLengthStop(
                streamed, ccfg.context_window_tokens, ccfg.max_output_tokens)) {
          ++compactions_used;
          host->Publish(
              CompactionStarted{.reason = "overflow",
                                .error_code = "length",
                                .compaction_attempt = compactions_used,
                                .trigger = "reactive"});
          auto compacted = co_await ExecuteCompaction(
              true, "overflow", /*will_retry_override=*/true);
          host = host_handle.Get();
          if (!host || finished) {
            co_return false;
          }
          if (!compacted) {
            Finish(*host, std::unexpected(std::move(compacted.error())));
            co_return false;
          }
          if (*compacted) {
            retries_used = 0;
            continue;
          }
        }
        co_return true;
      }

      const pike::Error err = std::move(stream_st.error());
      const auto decision = DecideRecovery(*host, err);
      if (decision.action == prun_detail::RecoveryAction::kRetry) {
        ++retries_used;
        const bool ready = co_await WaitRetryBackoff(decision, err);
        host = host_handle.Get();
        if (!host || finished) {
          co_return false;
        }
        if (!ready) {
          Finish(*host, std::unexpected(err));
          co_return false;
        }
        continue;
      }
      if (decision.action == prun_detail::RecoveryAction::kCompact) {
        ++compactions_used;
        host->Publish(CompactionStarted{
            .reason = "overflow",
            .error_code = std::string{ErrorCodeName(err.code)},
            .compaction_attempt = compactions_used,
            .trigger = "reactive"});
        auto compacted = co_await ExecuteCompaction(true, "overflow");
        host = host_handle.Get();
        if (!host || finished) {
          co_return false;
        }
        if (!compacted) {
          Finish(*host, std::unexpected(std::move(compacted.error())));
          co_return false;
        }
        if (!*compacted) {
          Finish(*host,
                 pike::Fail(pike::ErrorCode::kInternal,
                            "context overflow left no records to summarize"));
          co_return false;
        }
        retries_used = 0;
        continue;
      }
      Finish(*host, std::unexpected(err));
      co_return false;
    }
    co_return false;
  }

  pike::Task<bool> ExecuteAndCommitToolBatch() {
    std::vector<pike::tools::ToolCallRequest> batch;
    batch.reserve(streamed.tool_calls.size());
    for (const auto& c : streamed.tool_calls) {
      batch.push_back({.id = c.id, .name = c.name, .arguments = c.arguments});
    }
    streamed.Reset();

    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    auto context = host->BeginToolBatch();
    auto& declared = context.declared_tools.emplace();
    for (const auto& tool : current_request.tools)
      declared.push_back(tool.name);
    auto executed = co_await host->pipeline.ExecuteBatch(
        batch, std::move(context), run_cancel.Token());
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }

    std::vector<ConversationRecord> batch_records;
    batch_records.reserve(batch.size());
    for (std::size_t i = 0; i < batch.size(); ++i) {
      pike::tools::ToolOutcome outcome =
          i < executed.size()
              ? std::move(executed[i])
              : pike::tools::ToolOutcome{
                    .tool_call_id = batch[i].id,
                    .name = batch[i].name,
                    .success = false,
                    .error = pike::MakeError(pike::ErrorCode::kInternal,
                                             "missing tool outcome"),
                };
      const std::string normalized = prun_detail::NormalizeOutcome(outcome);
      ToolExecutionRecord rec{
          .tool_call_id = outcome.tool_call_id,
          .tool_name = outcome.name,
          .arguments_json =
              outcome.resolved_arguments_json.value_or(batch[i].arguments),
          .success = outcome.success,
          .effect = outcome.effect,
          .content = normalized,
          .content_blocks = outcome.content_blocks,
          .details_json = outcome.record_details_json
                              .or_else([&] { return outcome.structured_json; })
                              .value_or(""),
          .spilled_output_path = outcome.spilled_output_path.value_or(""),
          .raw_byte_size = outcome.raw_byte_size > 0 ? outcome.raw_byte_size
                                                     : normalized.size(),
          .timestamp_ms = detail::NowMs(),
      };
      if (!outcome.success) {
        rec.error_code = std::string{pike::ErrorCodeName(outcome.error.code)};
        rec.error_message = outcome.error.message;
      }
      batch_records.push_back(std::move(rec));
      if (outcome.success && !outcome.codemode_store_writes.empty()) {
        batch_records.push_back(CodemodeStoreRecord{
            .writes = std::move(outcome.codemode_store_writes),
        });
      }
    }
    if (const auto st = FlushPendingAndAppend(*host, batch_records); !st) {
      Finish(*host, std::unexpected(st.error()));
      co_return false;
    }
    co_return true;
  }

  bool FailTruncatedToolCalls(Host& host) {
    std::vector<ConversationRecord> batch_records;
    batch_records.reserve(streamed.tool_calls.size());
    const std::string code_name{
        pike::ErrorCodeName(pike::ErrorCode::kToolExecutionFailed)};
    for (const auto& c : streamed.tool_calls) {
      const std::string err_msg =
          "Tool call \"" + c.name +
          "\" was not executed: the assistant response hit the output token "
          "limit (length), so its arguments may be truncated. Re-issue the "
          "tool call concisely with complete arguments.";
      std::string content = "Error[" + code_name + "]: " + err_msg;
      const std::size_t raw_size = content.size();
      batch_records.push_back(ToolExecutionRecord{
          .tool_call_id = c.id,
          .tool_name = c.name,
          .arguments_json = c.arguments,
          .success = false,
          .effect = pike::ai::ToolEffect::kNotStarted,
          .content = std::move(content),
          .error_code = code_name,
          .error_message = err_msg,
          .raw_byte_size = raw_size,
          .timestamp_ms = detail::NowMs(),
      });
    }
    streamed.Reset();
    if (const auto st = FlushPendingAndAppend(host, batch_records); !st) {
      Finish(host, std::unexpected(st.error()));
      return false;
    }
    return true;
  }

  pike::Task<bool> MaybeSilentOverflowCompact(bool silent_overflow) {
    Host* host = host_handle.Get();
    if (!host || finished || !silent_overflow ||
        !host->settings.Effective().compaction.enabled ||
        compactions_used >= Recovery(*host).max_compactions) {
      co_return true;
    }
    ++compactions_used;
    host->Publish(CompactionStarted{.reason = "overflow",
                                    .error_code = "context_length_exceeded",
                                    .compaction_attempt = compactions_used,
                                    .trigger = "reactive"});
    auto compacted = co_await ExecuteCompaction(true, "overflow",
                                                /*will_retry_override=*/false);
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (!compacted) {
      Finish(*host, std::unexpected(std::move(compacted.error())));
      co_return false;
    }
    co_return true;
  }

  pike::Task<bool> AwaitInitialDeclarations() {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (!host->IsMcpEnabled()) {
      co_return true;
    }
    (void)co_await pike::AwaitAsyncOp<pike::Status>(
        [host](std::move_only_function<void(pike::Status)> cb) {
          return host->WatchMcpStartup(std::move(cb),
                                       /*declarations_only=*/true);
        },
        []() -> pike::Status {
          return pike::Fail(pike::ErrorCode::kCancelled,
                            "prompt run interrupted");
        },
        run_cancel.Token());
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (host->IsInterruptRequested() || run_cancel.IsCancelled()) {
      Finish(*host,
             pike::Fail(pike::ErrorCode::kCancelled, "prompt run interrupted"));
      co_return false;
    }
    if (auto status = host->ValidateHookSelections(*host->active_hooks);
        !status) {
      Finish(*host, std::unexpected(status.error()));
      co_return false;
    }
    co_return true;
  }

  pike::Task<bool> HandleTurnPrelude(bool& steering_boundary) {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (host->IsInterruptRequested() || run_cancel.IsCancelled()) {
      Finish(*host,
             pike::Fail(pike::ErrorCode::kCancelled, "prompt run interrupted"));
      co_return false;
    }
    if (steering_boundary) {
      steering_boundary = false;
      bool drained = false;
      if (!(co_await TryDrainQueued(PromptDelivery::kSteer, drained))) {
        co_return false;
      }
    }
    co_return true;
  }

  pike::Task<bool> HandleNoToolTurnAfterCompact(pike::ai::FinishReason fr) {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    bool steer_drained = false;
    if (!(co_await TryDrainQueued(PromptDelivery::kSteer, steer_drained))) {
      co_return false;
    }
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (steer_drained) {
      co_return true;
    }

    bool follow_drained = false;
    if (!(co_await TryDrainQueued(PromptDelivery::kFollowUp, follow_drained))) {
      co_return false;
    }
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (follow_drained) {
      co_return true;
    }

    if (co_await HandleStopGateBeforeSettle()) {
      co_return true;
    }
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }

    if (const auto st = FlushPendingAndAppend(*host, {}); !st) {
      Finish(*host, std::unexpected(st.error()));
      co_return false;
    }
    Finish(*host, fr);
    co_return false;
  }

  static std::optional<std::string> LastCommittedAssistantText(
      const Host& host) {
    const auto lineage = host.history.ActiveLineage();
    for (std::size_t i = lineage.size(); i > 0; --i) {
      const HistoryEntry* entry = lineage[i - 1];
      if (entry == nullptr || !entry->record) {
        continue;
      }
      if (const auto* asst =
              std::get_if<AssistantTurnRecord>(entry->record.get())) {
        return asst->text;
      }
    }
    return std::nullopt;
  }

  pike::Task<stop_hook_detail::StopHookGateResult> RunStopHooks() {
    stop_hook_detail::StopHookGateResult empty{};
    Host* host = host_handle.Get();
    if (!host || finished ||
        !stop_hook_detail::HasMatchingStopHooks(host->hook_runner.get(),
                                                host->active_hooks.get())) {
      co_return empty;
    }

    stop_hook_detail::StopHookGateInput input{};
    input.hook_runner = host->hook_runner;
    input.active_hooks = host->active_hooks;
    input.common = host->BuildHookCommonContext(turn_id);
    input.last_assistant_message = LastCommittedAssistantText(*host);
    input.stop_hook_active = stop_hook_active;
    input.stop_continuations_used = stop_continuations_used;
    input.artifacts_dir = host->pipeline.ArtifactsDir();
    input.cancel_token = run_cancel.Token();
    co_return co_await stop_hook_detail::RunStopHookGate(std::move(input));
  }

  // Runs `stop` Lifecycle Hooks at clean-settle point (Steering and Follow-Up
  // queues already drained). Returns true when a blocking `stop` committed a
  // trailing context delta and the caller must continue the Prompt Run loop in
  // the same turn_id. When false the caller re-checks `finished` (an abort may
  // already have called `Finish`) and otherwise proceeds to clean `Finish`.
  pike::Task<bool> HandleStopGateBeforeSettle() {
    stop_hook_detail::StopHookGateResult stop_res = co_await RunStopHooks();
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (stop_res.cancelled) {
      Finish(*host,
             pike::Fail(pike::ErrorCode::kCancelled, "prompt run interrupted"));
      co_return false;
    }
    if (!stop_res.check_failure.empty()) {
      Finish(*host, pike::Fail(pike::ErrorCode::kPermissionDenied,
                               std::move(stop_res.check_failure)));
      co_return false;
    }
    if (stop_res.blocked) {
      RuntimeContextDeltaRecord delta{
          .kind = "hook_context",
          .content = std::move(stop_res.context_text),
          .timestamp_ms = detail::NowMs()};
      if (const auto st = Commit(*host, std::move(delta)); !st) {
        Finish(*host, std::unexpected(st.error()));
        co_return false;
      }
      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
      ++stop_continuations_used;
      stop_hook_active = true;
      co_return true;
    }
    co_return false;
  }

  // Runs initial `user_prompt_submit` hooks before prefix staging, holds any
  // hook context to commit together with `UserPromptRecord`, and runs the
  // initial proactive compaction check.
  pike::Task<bool> RunInitialPromptHookStage() {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    const bool had_prior_lineage = !host->history.ActiveLineage().empty();
    prompt_hook_detail::UserPromptHookFold hook_fold =
        co_await RunInitialPromptSubmitHook();
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (hook_fold.cancelled || run_cancel.IsCancelled() ||
        host->IsInterruptRequested()) {
      prompt_pending = false;
      Finish(*host,
             pike::Fail(pike::ErrorCode::kCancelled, "prompt run interrupted"));
      co_return false;
    }
    if (hook_fold.denied) {
      prompt_pending = false;
      Finish(*host, pike::Fail(pike::ErrorCode::kPermissionDenied,
                               std::move(hook_fold.reason)));
      co_return false;
    }
    StagePrefix(*host);
    prompt_pending = prompt_record.has_value();
    if (!hook_fold.context_block.empty()) {
      prompt_hook_context = RuntimeContextDeltaRecord{
          .kind = "hook_context",
          .content = std::move(hook_fold.context_block),
          .timestamp_ms = detail::NowMs()};
    }
    if (had_prior_lineage) {
      const auto compact_st = co_await MaybeProactiveCompact();
      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
      if (!compact_st) {
        Finish(*host, std::unexpected(compact_st.error()));
        co_return false;
      }
    }
    co_return true;
  }

  pike::Task<void> RunCoroutine() {
    auto self = shared_from_this();
    (void)self;
    if (!(co_await AwaitInitialDeclarations())) {
      co_return;
    }
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return;
    }
    if (!(co_await RunInitialPromptHookStage())) {
      co_return;
    }
    host = host_handle.Get();
    if (!host || finished) {
      co_return;
    }

    std::size_t turn = 1;
    bool steering_boundary = false;
    while (!finished) {
      host = host_handle.Get();
      if (!host) {
        co_return;
      }
      if (!(co_await HandleTurnPrelude(steering_boundary))) {
        co_return;
      }
      host = host_handle.Get();
      if (!host || finished) {
        co_return;
      }
      // Staged first so that the size check sees the pending delta, and again
      // because compaction suspends.
      StagePrefix(*host);
      if (turn > 1) {
        const auto compact_st = co_await MaybeProactiveCompact();
        host = host_handle.Get();
        if (!host || finished) {
          co_return;
        }
        if (!compact_st) {
          Finish(*host, std::unexpected(compact_st.error()));
          co_return;
        }
        StagePrefix(*host);
      }
      if (!(co_await StreamTurnWithRecovery())) {
        co_return;
      }
      host = host_handle.Get();
      if (!host || finished) {
        co_return;
      }

      retries_used = 0;
      const bool silent_overflow = prun_detail::IsSilentOverflow(
          streamed,
          host->settings.Effective().compaction.context_window_tokens);
      const auto fr = streamed.finish_reason;
      const auto committed =
          Commit(*host, prun_detail::BuildAssistantTurnRecord(
                            host->settings.Effective(), streamed,
                            current_request.thinking,
                            FormatStopReason(fr, RunOutcome::kCompleted)));
      if (!committed) {
        Finish(*host, std::unexpected(committed.error()));
        co_return;
      }

      if (streamed.tool_calls.empty()) {
        streamed.Reset();
        if (!(co_await MaybeSilentOverflowCompact(silent_overflow))) {
          co_return;
        }
        host = host_handle.Get();
        if (!host || finished) {
          co_return;
        }
        if (!(co_await HandleNoToolTurnAfterCompact(fr))) {
          co_return;
        }
        host = host_handle.Get();
        if (!host || finished) {
          co_return;
        }
        ++turn;
        continue;
      }

      if (fr == pike::ai::FinishReason::kLength) {
        if (!FailTruncatedToolCalls(*host)) {
          co_return;
        }
      } else if (!(co_await ExecuteAndCommitToolBatch())) {
        co_return;
      }
      if (!(co_await MaybeSilentOverflowCompact(silent_overflow))) {
        co_return;
      }
      steering_boundary = true;
      ++turn;
    }
  }

  void Start() {
    Host* host = host_handle.Get();
    if (!host) {
      return;
    }
    const auto self = shared_from_this();
    pike::AsyncOp op = pike::StartTask(host->loop, RunCoroutine());
    if (!self->finished) {
      self->task_op = std::move(op);
    }
  }

  void Cancel() {
    if (!finished) {
      retry_cancel.Cancel();
      run_cancel.Cancel();
    }
  }

  void CancelClearedHookWait(std::uint64_t cleared_through_id) {
    if (draining_prompt_id != 0 && draining_prompt_id <= cleared_through_id) {
      drain_hook_cancel.Cancel();
    }
  }

  void AbortRetryOnly() {
    if (!finished && waiting_retry) {
      retry_aborted = true;
      retry_cancel.Cancel();
    }
  }

  // The session is going away mid-run. Tool results already on disk may rely on
  // a promotion that no committed record holds yet, so it is saved here.
  // Nothing is published.
  void Shutdown(Host& host) {
    if (!finished && committed_records > 0 && host.prefix.HasGenesis() &&
        host.broker.State().status != SessionStatus::kClosed) {
      StagePrefixForStop(host);
      (void)CommitStagedPrefix(host, {});
    }
    finished = true;
    waiting_retry = false;
    retry_cancel.Cancel();
    run_cancel.Cancel();
    task_op.Cancel();
  }

  void Finish(Host& host, pike::Result<pike::ai::FinishReason> result) {
    if (finished) {
      return;
    }
    finished = true;
    waiting_retry = false;

    RunFinished finish_patch{};
    std::optional<pike::Error> terminal_error;
    if (result) {
      finish_patch.outcome = RunOutcome::kCompleted;
      finish_patch.finish_reason = *result;
    } else {
      const pike::Error& err = result.error();
      finish_patch.outcome =
          ClassifyRunOutcome(err, host.IsInterruptRequested());
      finish_patch.error_code = std::string{ErrorCodeName(err.code)};
      finish_patch.error_message = err.message;
      terminal_error = err;
    }
    host.OnPromptRunFinished(this, std::move(terminal_error));

    if (!result) {
      const bool has_partial = !streamed.text.empty() ||
                               !streamed.reasoning.empty() ||
                               !streamed.tool_calls.empty();
      const bool should_commit_terminal =
          committed_records > 0 || has_partial ||
          (inference_started && !host.history.entries().empty());
      if (should_commit_terminal) {
        const auto eff_thinking = !current_request.messages.empty()
                                      ? current_request.thinking
                                      : host.settings.Effective().thinking;
        StagePrefixForStop(host);
        (void)Commit(host,
                     prun_detail::BuildAssistantTurnRecord(
                         host.settings.Effective(), streamed, eff_thinking,
                         FormatStopReason(finish_patch.finish_reason,
                                          finish_patch.outcome),
                         finish_patch.error_message));
      }
    }
    finish_patch.turn_id = turn_id;
    finish_patch.prompt_dropped =
        prompt_record.has_value() &&
        std::holds_alternative<UserPromptRecord>(*prompt_record) &&
        !prompt_committed;
    const auto weak = host.lifetime.Weak();
    host.Publish(finish_patch);
    // A prompt can arrive after the run's last look at the queue, for example
    // while a `stop` hook runs.
    if (Host* live = weak.Get()) {
      live->MaybeStartNextQueuedPrompt();
    }
  }
};

std::optional<pike::ai::CacheRetention>
SessionCoordinator::Impl::ActiveRunCacheRetention() const noexcept {
  if (active_run) {
    return active_run->current_request.cache.retention;
  }
  return std::nullopt;
}

void SessionCoordinator::Impl::StartPromptRun(std::string turn_id,
                                              UserPromptRecord prompt_record,
                                              std::string delivery) {
  auto run = std::make_shared<PromptRun>(
      *this, std::move(turn_id), std::move(prompt_record), std::move(delivery));
  active_run = run;
  run->Start();
}

void SessionCoordinator::Impl::StartResumeRun(std::string turn_id) {
  auto run = std::make_shared<PromptRun>(*this, std::move(turn_id));
  active_run = run;
  run->Start();
}

void SessionCoordinator::Impl::CancelActiveRun() {
  if (auto run = active_run) {
    run->Cancel();
  }
}

void SessionCoordinator::Impl::ShutdownActiveRun() {
  if (auto run = std::move(active_run)) {
    run->Shutdown(*this);
  }
}

void SessionCoordinator::Impl::AbortActiveRetry() {
  if (auto run = active_run) {
    run->AbortRetryOnly();
  }
}

void SessionCoordinator::Impl::CancelClearedHookWait(
    std::uint64_t cleared_through_id) {
  if (auto run = active_run) {
    run->CancelClearedHookWait(cleared_through_id);
  }
}

void SessionCoordinator::Impl::ClearAllQueuedPrompts(bool cancel_hook_wait) {
  if (next_queued_prompt_id > 1U) {
    cleared_through_prompt_id =
        std::max(cleared_through_prompt_id, next_queued_prompt_id - 1U);
  }
  const auto weak = lifetime.Weak();
  if (!broker.State().queued_prompts.empty()) {
    PublishQueue({});
  }
  if (cancel_hook_wait && weak.Alive()) {
    CancelClearedHookWait(cleared_through_prompt_id);
  }
}

Result<void> SessionCoordinator::Impl::SubmitResumeRun(
    const ResumeRun& /*command*/) {
  if (!detail::HasUnfinishedWork(history)) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot resume run: active branch has no unfinished work to "
                "resume");
  }
  if (!broker.State().queued_prompts.empty()) prompt_queue_held = true;
  const auto weak = lifetime.Weak();
  const std::string turn_id = detail::GenerateSessionId();
  last_run_error.reset();
  Publish(PromptAdmitted{.prompt = {}, .turn_id = turn_id});
  if (!weak.Alive() || broker.State().status == SessionStatus::kClosed) {
    return Ok();
  }
  StartResumeRun(turn_id);
  return Ok();
}

namespace detail {

bool HasUnfinishedWork(const ConversationHistory& history) {
  const ActiveWindow window = history.ResolveActiveWindow();
  for (std::size_t i = window.records.size(); i > 0; --i) {
    const auto& record = *window.records[i - 1].record;
    if (std::holds_alternative<UserPromptRecord>(record) ||
        detail::IsToolResult(record) ||
        std::holds_alternative<CustomMessageRecord>(record)) {
      return true;
    }
    if (const auto* delta = std::get_if<RuntimeContextDeltaRecord>(&record)) {
      if (delta->kind == "hook_context") {
        return true;
      }
      continue;
    }
    if (const auto* asst = std::get_if<AssistantTurnRecord>(&record)) {
      if (detail::IsAbortedOrErrorAssistant(record)) {
        continue;
      }
      return asst->stop_reason == "tool_calls" && !asst->tool_calls.empty();
    }
  }
  return false;
}

}  // namespace detail

}  // namespace pike::session
