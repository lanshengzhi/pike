#include "SessionInternal.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/session/ObservationMasking.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/Sha256.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/tools/HookOutputSpill.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {

namespace detail {

bool IsCompactionBoundary(const ConversationRecord& record) noexcept {
  return std::holds_alternative<CompactionBoundaryRecord>(record);
}

bool IsAbortedOrErrorAssistant(const ConversationRecord& record) noexcept {
  const auto* asst = std::get_if<AssistantTurnRecord>(&record);
  return asst != nullptr &&
         (asst->stop_reason == "aborted" || asst->stop_reason == "error");
}

bool IsToolResult(const ConversationRecord& record) noexcept {
  return std::holds_alternative<ToolExecutionRecord>(record);
}

bool IsVisibleContent(const ConversationRecord& record) noexcept {
  return std::visit(
      pike::Overloaded{
          [](const UserPromptRecord&) { return true; },
          [](const ToolExecutionRecord&) { return true; },
          [](const RuntimeContextDeltaRecord& r) { return !r.content.empty(); },
          [](const AssistantTurnRecord& r) {
            return r.stop_reason != "aborted" && r.stop_reason != "error";
          },
          [](const UserBashRecord& r) { return !r.exclude_from_context; },
          [](const CustomMessageRecord&) { return true; },
          [](const BranchSummaryRecord& r) { return !r.summary.empty(); },
          [](const BranchHeadRecord&) { return false; },
          [](const SessionGenesisRecord&) { return false; },
          [](const ModelChangeRecord&) { return false; },
          [](const ThinkingLevelChangeRecord&) { return false; },
          [](const UsageRecord&) { return false; },
          [](const CompactionBoundaryRecord&) { return false; },
          [](const LabelRecord&) { return false; },
          [](const SessionInfoRecord&) { return false; },
          [](const CodemodeStoreRecord&) { return false; },
          [](const ContextHandoffRecord& r) {
            return !r.context.empty() || !r.messages.empty();
          },
      },
      record);
}

ActiveWindow ResolveActiveWindow(
    std::span<const LineageEntry> entries) noexcept {
  const std::size_t count = entries.size();
  ActiveWindow window{.last_boundary = count, .span_start = 0};
  for (std::size_t i = count; i > 0; --i) {
    if (IsCompactionBoundary(*entries[i - 1].record)) {
      window.last_boundary = i - 1;
      break;
    }
  }
  if (window.last_boundary == count) {
    return window;
  }

  const auto& boundary =
      std::get<CompactionBoundaryRecord>(*entries[window.last_boundary].record);
  window.previous_summary = boundary.summary;

  std::size_t kept_start = window.last_boundary;
  bool resolved = false;
  if (!boundary.first_kept_record_id.empty()) {
    if (!entries[window.last_boundary].record_id.empty() &&
        boundary.first_kept_record_id ==
            entries[window.last_boundary].record_id) {
      resolved = true;
    } else {
      for (std::size_t i = 0; i < window.last_boundary; ++i) {
        if (entries[i].record_id == boundary.first_kept_record_id) {
          kept_start = i;
          resolved = true;
          break;
        }
      }
    }
  }
  if (!resolved && boundary.kept_record_count > 0 &&
      boundary.kept_record_count <= window.last_boundary) {
    kept_start = window.last_boundary - boundary.kept_record_count;
  }

  std::size_t min_start = 0;
  for (std::size_t i = window.last_boundary; i > 0; --i) {
    if (IsCompactionBoundary(*entries[i - 1].record)) {
      min_start = i;
      kept_start = std::max(kept_start, min_start);
      break;
    }
  }
  while (kept_start > min_start && kept_start < window.last_boundary &&
         IsToolResult(*entries[kept_start].record)) {
    --kept_start;
  }
  window.span_start = kept_start;
  return window;
}

std::vector<LineageEntry> CollectLineageEntries(
    const ConversationHistory& history) {
  const auto active = history.ActiveLineage();
  std::vector<LineageEntry> entries;
  entries.reserve(active.size());
  for (const HistoryEntry* entry : active) {
    if (!entry->record) {
      continue;
    }
    entries.push_back({.record_id = entry->id, .record = entry->record.get()});
  }
  return entries;
}

RecoveryConfig NormalizeRecoveryConfig(RecoveryConfig cfg) noexcept {
  constexpr auto kZero = std::chrono::milliseconds{0};
  constexpr auto kOne = std::chrono::milliseconds{1};
  cfg.base_retry_delay = std::max(cfg.base_retry_delay, kZero);
  cfg.max_retry_delay = std::max(cfg.max_retry_delay, cfg.base_retry_delay);
  cfg.countdown_tick = std::max(cfg.countdown_tick, kOne);
  return cfg;
}

bool IsTransientError(pike::ErrorCode code) noexcept {
  return code == pike::ErrorCode::kRateLimited ||
         code == pike::ErrorCode::kNetworkError ||
         code == pike::ErrorCode::kTimeout ||
         code == pike::ErrorCode::kUpstreamServerError;
}

std::chrono::milliseconds ComputeRetryDelay(const RecoveryConfig& cfg,
                                            const pike::Error& error,
                                            std::uint32_t attempt) noexcept {
  if (error.retry_after_ms > 0) {
    constexpr auto kMaxMs = std::chrono::milliseconds::max().count();
    return std::chrono::milliseconds{
        static_cast<std::int64_t>(std::min<std::uint64_t>(
            error.retry_after_ms, static_cast<std::uint64_t>(kMaxMs)))};
  }
  auto delay = cfg.base_retry_delay;
  if (delay <= std::chrono::milliseconds{0}) {
    return delay;
  }
  for (std::uint32_t i = 1; i < attempt && delay < cfg.max_retry_delay; ++i) {
    delay = std::min(delay * 2, cfg.max_retry_delay);
  }
  return delay;
}

}  // namespace detail

namespace ctx_detail {

// ---- ContextCompiler helpers ------------------------------------------------

pike::ai::ModelMessage CompileAssistantTurn(const AssistantTurnRecord& rec) {
  pike::ai::ModelMessage msg;
  msg.role = pike::ai::MessageRole::kAssistant;
  msg.content = rec.text;
  if (!rec.blocks.empty()) {
    msg.blocks = rec.blocks;
    if (msg.content.empty()) {
      for (const pike::ai::AssistantBlock& blk : rec.blocks) {
        if (const auto* tb = std::get_if<pike::ai::TextBlock>(&blk)) {
          msg.content += tb->text;
        }
      }
    }
    return msg;
  }
  if (rec.tool_calls.empty() && rec.reasoning.empty() &&
      rec.reasoning_signature.empty() && rec.text_signature.empty()) {
    return msg;
  }
  if (!rec.reasoning.empty() || !rec.reasoning_signature.empty()) {
    msg.blocks.push_back(pike::ai::ThinkingBlock{
        .thinking = rec.reasoning, .signature = rec.reasoning_signature});
  }
  if (!rec.text.empty() || !rec.text_signature.empty()) {
    msg.blocks.push_back(
        pike::ai::TextBlock{.text = rec.text, .signature = rec.text_signature});
  }
  for (const ToolCallRecord& call : rec.tool_calls) {
    if (!call.thought_signature.empty()) {
      msg.blocks.push_back(
          pike::ai::ThinkingBlock{.signature = call.thought_signature});
    }
    msg.blocks.push_back(pike::ai::ToolUseBlock{.id = call.id,
                                                .name = call.name,
                                                .input_json = call.arguments,
                                                .item_id = call.item_id});
  }
  return msg;
}

struct MediaHydrationState {
  const ContextCompiler::Options& options;
  bool known_modalities{false};
  bool supports_image{true};
  bool supports_document{true};
  bool protocol_supports_document{true};
  std::uint32_t active_pdf_pages{0};
  std::size_t active_base64_bytes{0};
  std::unordered_map<std::string, std::string> compiled_base64_cache{};

  explicit MediaHydrationState(const ContextCompiler::Options& opts)
      : options(opts) {
    known_modalities = opts.active_model.has_value() &&
                       opts.active_model->input_modalities_provenance !=
                           pike::ai::MetadataProvenance::kUnknown;
    if (known_modalities) {
      supports_image = opts.active_model->SupportsImageInput();
      supports_document = opts.active_model->SupportsDocumentInput();
    }
    if (opts.active_protocol.has_value() &&
        *opts.active_protocol ==
            pike::ai::ProviderProtocol::kOpenAiChatCompletions) {
      protocol_supports_document = false;
    }
  }

  void PushNotice(std::string msg) const {
    if (options.media_notices != nullptr) {
      options.media_notices->push_back(std::move(msg));
    }
  }
};

void AppendLineNote(std::string& dst, std::string_view note) {
  if (note.empty()) {
    return;
  }
  if (!dst.empty() && !dst.ends_with('\n')) {
    dst.push_back('\n');
  }
  dst.append(note);
}

void FilterContentBlocksForModel(pike::ai::ModelMessage& msg,
                                 MediaHydrationState& state) {
  if (msg.content_blocks.empty()) {
    return;
  }
  bool modified = false;
  bool has_media = false;
  std::vector<pike::ai::ContentBlock> out;
  out.reserve(msg.content_blocks.size());
  for (pike::ai::ContentBlock& blk : msg.content_blocks) {
    if (auto* img = std::get_if<pike::ai::ImageBlock>(&blk)) {
      if (!state.supports_image) {
        out.push_back(pike::ai::TextBlock{
            .text = "[Image omitted: model does not support image input]"});
        modified = true;
      } else {
        state.active_base64_bytes += img->data.size();
        out.push_back(std::move(*img));
        has_media = true;
      }
    } else if (auto* doc = std::get_if<pike::ai::DocumentBlock>(&blk)) {
      if (!state.supports_document) {
        out.push_back(pike::ai::TextBlock{
            .text = "[PDF omitted: model does not support document input]"});
        modified = true;
      } else if (!state.protocol_supports_document) {
        out.push_back(pike::ai::TextBlock{
            .text = "[PDF omitted: protocol does not support document input]"});
        modified = true;
      } else {
        state.active_base64_bytes += doc->data_base64.size();
        state.active_pdf_pages += doc->page_count.value_or(0U);
        out.push_back(std::move(*doc));
        has_media = true;
      }
    } else {
      out.push_back(std::move(blk));
    }
  }
  if (!modified) {
    // Elements were moved into `out` above; move them back so
    // `msg.content_blocks` is not left holding moved-from (empty) blocks.
    msg.content_blocks = std::move(out);
    return;
  }
  if (!has_media) {
    std::string flattened;
    for (const pike::ai::ContentBlock& blk : out) {
      if (const auto* tb = std::get_if<pike::ai::TextBlock>(&blk)) {
        AppendLineNote(flattened, tb->text);
      }
    }
    msg.content = std::move(flattened);
    msg.content_blocks.clear();
  } else {
    msg.content_blocks = std::move(out);
  }
}

std::optional<std::string> HydrateMediaBase64(const pike::MediaRef& ref,
                                              std::string_view label,
                                              MediaHydrationState& state,
                                              std::string& text) {
  if (const auto it = state.compiled_base64_cache.find(ref.sha256);
      it != state.compiled_base64_cache.end()) {
    return it->second;
  }
  std::string b64;
  if (state.options.read_media_blob_base64) {
    auto encoded = state.options.read_media_blob_base64(ref.sha256);
    if (!encoded.has_value()) {
      AppendLineNote(text,
                     "[Attachment unavailable: " + std::string{label} + "]");
      state.PushNotice("Attachment unavailable: " + std::string{label});
      return std::nullopt;
    }
    b64 = std::move(*encoded);
  } else {
    if (!state.options.read_media_blob) {
      AppendLineNote(text,
                     "[Attachment unavailable: " + std::string{label} + "]");
      return std::nullopt;
    }
    auto raw = state.options.read_media_blob(ref.sha256);
    if (!raw.has_value()) {
      AppendLineNote(text,
                     "[Attachment unavailable: " + std::string{label} + "]");
      state.PushNotice("Attachment unavailable: " + std::string{label});
      return std::nullopt;
    }
    b64 = pike::Base64Encode(std::span<const std::uint8_t>{
        reinterpret_cast<const std::uint8_t*>(raw->data()), raw->size()});
  }
  state.compiled_base64_cache.emplace(ref.sha256, b64);
  return b64;
}

pike::ai::ModelMessage CompileUserPrompt(const UserPromptRecord& r,
                                         MediaHydrationState& state) {
  pike::ai::ModelMessage msg;
  msg.role = pike::ai::MessageRole::kUser;
  std::string text = !r.expanded_text.empty() ? r.expanded_text : r.text;

  if (r.attachments.empty()) {
    msg.content = std::move(text);
    msg.content_blocks = r.content_blocks;
    FilterContentBlocksForModel(msg, state);
    return msg;
  }

  std::vector<pike::ai::ContentBlock> media_blocks;
  media_blocks.reserve(r.attachments.size());
  for (const pike::MediaRef& ref : r.attachments) {
    const bool is_pdf = (ref.mime_type == "application/pdf");
    const std::string label = !ref.filename.empty() ? ref.filename : ref.sha256;

    if (!is_pdf && !state.supports_image) {
      AppendLineNote(text,
                     "[Image omitted: model does not support image input]");
      continue;
    }
    if (is_pdf && !state.supports_document) {
      AppendLineNote(text,
                     "[PDF omitted: model does not support document input]");
      continue;
    }
    if (is_pdf && !state.protocol_supports_document) {
      AppendLineNote(text,
                     "[PDF attachment: " + label +
                         " (omitted: protocol does not support inline PDF)]");
      state.PushNotice("PDF attachment '" + label +
                       "' downgraded to text reference (protocol does not "
                       "support inline PDF)");
      continue;
    }

    const std::size_t est_b64 =
        ((static_cast<std::size_t>(ref.byte_size) + 2U) / 3U) * 4U;
    if (is_pdf) {
      if (!ref.page_count.has_value()) {
        AppendLineNote(text, "[PDF attachment: " + label +
                                 " (omitted: unparseable page count)]");
        state.PushNotice("PDF attachment '" + label +
                         "' downgraded to text reference (unparseable PDF "
                         "page count)");
        continue;
      }
      if (state.active_pdf_pages + *ref.page_count > pike::kMaxActivePdfPages) {
        AppendLineNote(text, "[PDF attachment: " + label +
                                 " (omitted: exceeds 100-page active budget)]");
        state.PushNotice("PDF attachment '" + label +
                         "' downgraded to text reference (exceeds 100-page "
                         "active PDF budget)");
        continue;
      }
    }
    if (state.active_base64_bytes + est_b64 > pike::kMaxActiveBase64Bytes) {
      AppendLineNote(
          text,
          std::string{is_pdf ? "[PDF attachment: " : "[Image attachment: "} +
              label + " (omitted: exceeds 24 MiB active budget)]");
      state.PushNotice(
          std::string{is_pdf ? "PDF attachment '" : "Image attachment '"} +
          label +
          "' downgraded to text reference (exceeds 24 MiB active "
          "base64 budget)");
      continue;
    }

    auto hydrated = HydrateMediaBase64(ref, label, state, text);
    if (!hydrated.has_value()) {
      continue;
    }
    std::string b64 = std::move(*hydrated);
    if (state.active_base64_bytes + b64.size() > pike::kMaxActiveBase64Bytes) {
      AppendLineNote(
          text,
          std::string{is_pdf ? "[PDF attachment: " : "[Image attachment: "} +
              label + " (omitted: exceeds 24 MiB active budget)]");
      state.PushNotice(
          std::string{is_pdf ? "PDF attachment '" : "Image attachment '"} +
          label +
          "' downgraded to text reference (exceeds 24 MiB active "
          "base64 budget)");
      continue;
    }
    state.active_base64_bytes += b64.size();
    if (is_pdf) {
      state.active_pdf_pages += ref.page_count.value_or(0U);
      media_blocks.push_back(pike::ai::DocumentBlock{
          .media_type = ref.mime_type,
          .data_base64 = std::move(b64),
          .filename = ref.filename,
          .page_count = ref.page_count,
      });
    } else {
      media_blocks.push_back(pike::ai::ImageBlock{
          .data = std::move(b64),
          .mime_type = ref.mime_type,
      });
    }
  }

  msg.content = text;
  if (!media_blocks.empty()) {
    msg.content_blocks.reserve(media_blocks.size() + (text.empty() ? 0U : 1U));
    if (!text.empty()) {
      msg.content_blocks.push_back(pike::ai::TextBlock{.text = text});
    }
    for (pike::ai::ContentBlock& blk : media_blocks) {
      msg.content_blocks.push_back(std::move(blk));
    }
  }
  return msg;
}

pike::ai::ModelMessage CompileRecord(const ConversationRecord& record,
                                     MediaHydrationState& media_state) {
  pike::ai::ModelMessage msg;
  std::visit(
      pike::Overloaded{
          [&](const UserPromptRecord& r) {
            msg = CompileUserPrompt(r, media_state);
          },
          [&](const RuntimeContextDeltaRecord& r) {
            msg.role = pike::ai::MessageRole::kUser;
            msg.content =
                "<system_reminder>\n" + r.content + "\n</system_reminder>";
          },
          [&](const AssistantTurnRecord& r) { msg = CompileAssistantTurn(r); },
          [&](const ToolExecutionRecord& r) {
            msg.role = pike::ai::MessageRole::kTool;
            msg.tool_call_id = r.tool_call_id;
            msg.content = r.content;
            msg.content_blocks = r.content_blocks;
            FilterContentBlocksForModel(msg, media_state);
          },
          [&](const UserBashRecord& r) {
            msg.role = pike::ai::MessageRole::kUser;
            msg.content = "User ran a shell command:\n" + r.command +
                          "\n\nOutput:\n" + r.output;
          },
          [&](const CustomMessageRecord& r) {
            msg.role = pike::ai::MessageRole::kUser;
            msg.content = r.text;
            msg.content_blocks = r.content_blocks;
            FilterContentBlocksForModel(msg, media_state);
          },
          [&](const BranchSummaryRecord& r) {
            msg.role = pike::ai::MessageRole::kUser;
            msg.content = "[Branch summary] " + r.summary;
          },
          [](const BranchHeadRecord&) {},
          [&](const CompactionBoundaryRecord& r) {
            msg.role = pike::ai::MessageRole::kUser;
            msg.content = "[Compaction summary] " + r.summary;
          },
          [](const SessionGenesisRecord&) {},
          [](const ModelChangeRecord&) {},
          [](const ThinkingLevelChangeRecord&) {},
          [](const UsageRecord&) {},
          [](const LabelRecord&) {},
          [](const SessionInfoRecord&) {},
          [](const CodemodeStoreRecord&) {},
          [](const ContextHandoffRecord&) {},
      },
      record);
  return msg;
}

std::vector<pike::ai::ModelMessage> CompileContextHandoff(
    const ContextHandoffRecord& rec) {
  std::vector<pike::ai::ModelMessage> out;
  if (rec.messages.empty()) {
    if (!rec.context.empty()) {
      out.push_back(pike::ai::ModelMessage{.role = pike::ai::MessageRole::kUser,
                                           .content = rec.context});
    }
    return out;
  }
  out.reserve(rec.messages.size() + (rec.context.empty() ? 0U : 1U));
  bool context_emitted = rec.context.empty();
  for (const ContextHandoffMessage& m : rec.messages) {
    const bool is_assistant = (m.role == "assistant");
    if (!context_emitted) {
      if (!is_assistant) {
        std::string combined = rec.context;
        if (!m.text.empty()) {
          if (!combined.ends_with('\n')) {
            combined += "\n\n";
          }
          combined += m.text;
        }
        out.push_back(
            pike::ai::ModelMessage{.role = pike::ai::MessageRole::kUser,
                                   .content = std::move(combined)});
        context_emitted = true;
        continue;
      }
      out.push_back(pike::ai::ModelMessage{.role = pike::ai::MessageRole::kUser,
                                           .content = rec.context});
      context_emitted = true;
    }
    out.push_back(pike::ai::ModelMessage{
        .role = is_assistant ? pike::ai::MessageRole::kAssistant
                             : pike::ai::MessageRole::kUser,
        .content = m.text});
  }
  return out;
}

void MergeUserMessage(pike::ai::ModelMessage& dst, pike::ai::ModelMessage src) {
  if (!dst.content_blocks.empty() || !src.content_blocks.empty()) {
    if (dst.content_blocks.empty() && !dst.content.empty()) {
      dst.content_blocks.push_back(pike::ai::TextBlock{.text = dst.content});
    }
    if (!src.content_blocks.empty()) {
      if (!dst.content_blocks.empty()) {
        if (auto* last =
                std::get_if<pike::ai::TextBlock>(&dst.content_blocks.back());
            last != nullptr && !last->text.empty() &&
            !last->text.ends_with('\n')) {
          last->text += "\n\n";
        } else if (std::holds_alternative<pike::ai::TextBlock>(
                       src.content_blocks.front())) {
          dst.content_blocks.push_back(pike::ai::TextBlock{.text = "\n"});
        }
      }
      for (pike::ai::ContentBlock& blk : src.content_blocks) {
        dst.content_blocks.push_back(std::move(blk));
      }
    } else if (!src.content.empty()) {
      if (!dst.content_blocks.empty()) {
        if (auto* last =
                std::get_if<pike::ai::TextBlock>(&dst.content_blocks.back())) {
          if (!last->text.empty() && !last->text.ends_with('\n')) {
            last->text += "\n\n";
          }
          last->text += src.content;
        } else {
          dst.content_blocks.push_back(
              pike::ai::TextBlock{.text = "\n\n" + src.content});
        }
      } else {
        dst.content_blocks.push_back(pike::ai::TextBlock{.text = src.content});
      }
    }
  }
  if (dst.content.empty()) {
    dst.content = std::move(src.content);
  } else if (!src.content.empty()) {
    if (!dst.content.ends_with('\n')) {
      dst.content += "\n\n";
    }
    dst.content += src.content;
  }
}

std::string ComputePrefixRoutingKey(
    std::string_view system, std::span<const pike::ai::ToolSchema> tools) {
  if (system.empty() && tools.empty()) {
    return {};
  }
  auto append_field = [](std::string& out, std::string_view tag,
                         std::string_view val) {
    out.append(tag);
    out.push_back(':');
    out.append(std::to_string(val.size()));
    out.push_back(':');
    out.append(val);
    out.push_back('\n');
  };
  std::size_t reserve_bytes = system.size() + 32;
  for (const pike::ai::ToolSchema& t : tools) {
    reserve_bytes +=
        t.name.size() + t.description.size() + t.parameters_json.size() +
        (t.openai_lark_grammar ? t.openai_lark_grammar->size() : 0U) + 64;
  }
  std::string canonical;
  canonical.reserve(reserve_bytes);
  append_field(canonical, "s", system);
  for (const pike::ai::ToolSchema& t : tools) {
    append_field(canonical, "tn", t.name);
    append_field(canonical, "td", t.description);
    append_field(canonical, "tp", t.parameters_json);
    if (t.openai_lark_grammar.has_value() && !t.openai_lark_grammar->empty()) {
      append_field(canonical, "tg", *t.openai_lark_grammar);
    }
  }
  return "pike-p-" + pike::Sha256Hex(canonical).substr(0, 32);
}

pike::ai::InferenceRequest CompileEntries(
    std::string_view system_prompt, std::string_view model,
    std::span<const detail::LineageEntry> entries,
    const ContextCompiler::Options& options) {
  pike::ai::InferenceRequest req;
  req.model.assign(model.data(), model.size());
  req.session_id = options.session_id;
  req.system_suffix = options.system_suffix;

  const SessionGenesisRecord* genesis = nullptr;
  for (const detail::LineageEntry& entry : entries) {
    if (const auto* g = std::get_if<SessionGenesisRecord>(entry.record)) {
      genesis = g;
      break;
    }
  }
  detail::BranchTools tools;
  if (genesis) {
    req.system = genesis->frozen_system_prompt;
    tools.Begin(*genesis);
  } else {
    req.system.assign(system_prompt);
    tools.Begin(SessionGenesisRecord{.frozen_tools = options.fallback_tools});
  }

  MediaHydrationState media_state{options};
  const std::size_t count = entries.size();
  const detail::ActiveWindow window = detail::ResolveActiveWindow(entries);
  const bool has_boundary = window.last_boundary < count;
  req.messages.reserve((has_boundary ? 1 : 0) + (count - window.span_start));
  if (has_boundary) {
    req.messages.push_back(
        CompileRecord(*entries[window.last_boundary].record, media_state));
  }

  // Replay the entire branch, including records outside the compacted window.
  auto apply_tools = [&](const ConversationRecord& rec, bool in_window) {
    const auto* d = std::get_if<RuntimeContextDeltaRecord>(&rec);
    if (!d || !d->tool_selection) return;
    const auto before = tools.schemas.size();
    const auto& change = *d->tool_selection;
    if (in_window && (!change.added.empty() || !change.removed.empty())) {
      if (req.tool_changes.empty()) req.initial_tools = tools.schemas;
      req.tool_changes.push_back({.message_index = req.messages.size(),
                                  .added = change.added,
                                  .removed = change.removed});
    }
    const bool reordered = tools.Apply(change);
    // Native append events cannot insert declarations before a retained tool.
    if (reordered) {
      req.initial_tools.clear();
      req.tool_changes.clear();
    }
    if (reordered || !in_window || !change.removed.empty() ||
        before + change.added.size() != tools.schemas.size()) {
      req.tool_additions.clear();
    } else if (tools.schemas.size() > before) {
      req.tool_additions.push_back(
          {.message_index = req.messages.size(), .first_tool = before});
    }
  };
  for (std::size_t i = 0; i < window.span_start; ++i)
    apply_tools(*entries[i].record, false);
  bool saw_elided_assistant = false;
  for (std::size_t i = window.span_start; i < count; ++i) {
    const ConversationRecord& rec = *entries[i].record;
    apply_tools(rec, true);
    if (!detail::IsVisibleContent(rec)) {
      if (detail::IsAbortedOrErrorAssistant(rec)) {
        saw_elided_assistant = true;
      }
      continue;
    }
    if (const auto* handoff = std::get_if<ContextHandoffRecord>(&rec)) {
      for (pike::ai::ModelMessage& compiled : CompileContextHandoff(*handoff)) {
        const bool coalesce =
            saw_elided_assistant &&
            compiled.role == pike::ai::MessageRole::kUser &&
            !req.messages.empty() &&
            req.messages.back().role == pike::ai::MessageRole::kUser &&
            !(has_boundary && req.messages.size() == 1);
        if (coalesce) {
          MergeUserMessage(req.messages.back(), std::move(compiled));
        } else {
          req.messages.push_back(std::move(compiled));
        }
        saw_elided_assistant = false;
      }
      continue;
    }
    pike::ai::ModelMessage compiled = CompileRecord(rec, media_state);
    const bool coalesce =
        saw_elided_assistant && compiled.role == pike::ai::MessageRole::kUser &&
        !req.messages.empty() &&
        req.messages.back().role == pike::ai::MessageRole::kUser &&
        !(has_boundary && req.messages.size() == 1);
    if (coalesce) {
      MergeUserMessage(req.messages.back(), std::move(compiled));
      if (std::holds_alternative<UserPromptRecord>(rec)) {
        saw_elided_assistant = false;
      }
    } else {
      req.messages.push_back(std::move(compiled));
      saw_elided_assistant = false;
    }
  }

  req.tools = std::move(tools.schemas);
  req.cache.retention = options.cache_retention;
  req.cache.scope_override = options.cache_scope_override;
  req.cache.cache_system =
      options.cache_retention != pike::ai::CacheRetention::kNone;
  req.cache.cache_tools =
      options.cache_retention != pike::ai::CacheRetention::kNone &&
      !req.tools.empty();
  if (options.cache_retention != pike::ai::CacheRetention::kNone) {
    if (options.cache_scope == pike::ai::PromptCacheScope::kPrefix) {
      req.cache.routing_key = ComputePrefixRoutingKey(req.system, req.tools);
      if (!req.tool_additions.empty()) {
        req.tool_prefix_key = ComputePrefixRoutingKey(
            req.system,
            std::span{req.tools}.first(req.tool_additions.front().first_tool));
      }
    } else if (options.cache_scope == pike::ai::PromptCacheScope::kSession &&
               !req.session_id.empty()) {
      req.cache.routing_key = req.session_id.substr(0, 64);
    }
    if (!req.messages.empty()) {
      req.cache.message_breakpoints.push_back(req.messages.size() - 1);
    }
  }
  return req;
}

// ---- Compaction & summarization helpers -------------------------------------

constexpr std::string_view kSummaryFormat =
    "Use this EXACT format:\n"
    "## Goal\n"
    "[What the user is trying to accomplish]\n\n"
    "## Constraints & Preferences\n"
    "- [Requirements mentioned by the user]\n\n"
    "## Progress\n"
    "### Done\n"
    "- [x] [Completed tasks]\n\n"
    "### In Progress\n"
    "- [ ] [Current work]\n\n"
    "### Blocked\n"
    "- [Issues, if any]\n\n"
    "## Key Decisions\n"
    "- **[Decision]**: [Rationale]\n\n"
    "## Next Steps\n"
    "1. [What should happen next]\n\n"
    "## Critical Context\n"
    "- [Data needed to continue: file paths, function names, errors]\n";

constexpr std::string_view kSummarizationSystemPrompt =
    "You are pike's context compaction summarizer. The messages you receive "
    "are a conversation to summarize, not a conversation to continue. Create "
    "a structured checkpoint summary that another model will use to continue "
    "the same coding task after the older history is discarded. Preserve exact "
    "file paths, function names, commands, tool results, decisions, errors, "
    "and unfinished work. Never call tools. Respond with the summary only.";

constexpr std::string_view kInitialSummarizationPrompt =
    "Create a structured context checkpoint summary from the conversation "
    "above.";

constexpr std::string_view kUpdateSummarizationPrompt =
    "The conversation above contains NEW messages to incorporate into the "
    "existing summary provided in <previous-summary> tags. Update the existing "
    "summary instead of replacing it: preserve all still-relevant information, "
    "move completed work to Done, refresh Next Steps, and keep exact file "
    "paths, function names, and error messages.";

constexpr std::string_view kTurnPrefixPrompt =
    "The messages above are earlier context from an ongoing conversation. "
    "Later messages are stored separately and do not need to be "
    "reconstructed.\n\n"
    "Create a concise checkpoint of the user's request and the progress shown "
    "above. This checkpoint will be placed before the later messages so the "
    "conversation can continue with the necessary context.\n\n"
    "## Original Request\n"
    "[What did the user ask for?]\n\n"
    "## Progress So Far\n"
    "- [Key decisions and work completed in these messages]\n\n"
    "## Context Needed to Continue\n"
    "- [Information from these messages needed to understand the later "
    "work]\n\n"
    "Only summarize information explicitly present above. Do not infer or "
    "recreate later messages.";

constexpr std::string_view kSplitTurnMergeSeparator =
    "\n\n---\n\n**Turn Context (split turn):**\n\n";

constexpr std::string_view kBranchSummarySystemPrompt =
    "You are pike's context compaction summarizer. The messages you receive "
    "are a conversation to summarize, not a conversation to continue. Create "
    "a structured checkpoint summary that another model will use to understand "
    "what was explored on this branch. Never call tools. Respond with the "
    "summary only.";

constexpr std::string_view kBranchSummaryPrompt =
    "Create a structured summary of this conversation branch for context when "
    "returning later.\n\n"
    "Use this EXACT format:\n\n"
    "## Goal\n"
    "[What was the user trying to accomplish in this branch?]\n\n"
    "## Constraints & Preferences\n"
    "- [Any constraints, preferences, or requirements mentioned]\n"
    "- [Or \"(none)\" if none were mentioned]\n\n"
    "## Progress\n"
    "### Done\n"
    "- [x] [Completed tasks/changes]\n\n"
    "### In Progress\n"
    "- [ ] [Work that was started but not finished]\n\n"
    "### Blocked\n"
    "- [Issues preventing progress, if any]\n\n"
    "## Key Decisions\n"
    "- **[Decision]**: [Brief rationale]\n\n"
    "## Next Steps\n"
    "1. [What should happen next to continue this work]\n\n"
    "Keep each section concise. Preserve exact file paths, function names, "
    "and error messages.";

constexpr std::string_view kBranchSummaryPreamble =
    "The user explored a different conversation branch before returning here.\n"
    "Summary of that exploration:\n\n";

struct FileOperations {
  std::set<std::string> read{};
  std::set<std::string> modified{};
};

struct FileLists {
  std::vector<std::string> read_files{};
  std::vector<std::string> modified_files{};
};

std::optional<std::string> ExtractTruncatedJsonStringField(
    std::string_view raw, std::string_view key) {
  const std::string needle = "\"" + std::string{key} + "\"";
  std::size_t pos = raw.find(needle);
  while (pos != std::string_view::npos) {
    std::size_t cur = pos + needle.size();
    while (cur < raw.size() &&
           std::isspace(static_cast<unsigned char>(raw[cur])) != 0) {
      ++cur;
    }
    if (cur < raw.size() && raw[cur] == ':') {
      ++cur;
      while (cur < raw.size() &&
             std::isspace(static_cast<unsigned char>(raw[cur])) != 0) {
        ++cur;
      }
      if (cur < raw.size() && raw[cur] == '"') {
        ++cur;
        std::string out;
        for (; cur < raw.size(); ++cur) {
          if (raw[cur] == '"') {
            return out;
          }
          if (raw[cur] == '\\' && cur + 1 < raw.size()) {
            const char esc = raw[++cur];
            switch (esc) {
              case '"':
              case '\\':
              case '/':
                out.push_back(esc);
                break;
              case 'n':
                out.push_back('\n');
                break;
              case 'r':
                out.push_back('\r');
                break;
              case 't':
                out.push_back('\t');
                break;
              default:
                out.push_back(esc);
                break;
            }
          } else {
            out.push_back(raw[cur]);
          }
        }
        return std::nullopt;
      }
    }
    pos = raw.find(needle, pos + 1);
  }
  return std::nullopt;
}

void AddFileOpFromToolArgs(std::string_view tool_name,
                           std::string_view args_json, FileOperations& ops) {
  if (tool_name != "read" && tool_name != "write" && tool_name != "edit" &&
      tool_name != "read_many" && tool_name != "edit_many") {
    return;
  }
  if (args_json.empty()) {
    return;
  }
  const auto doc = pike::json::ParseDoc(args_json);
  if (!doc || !doc->Root().IsObject()) {
    if (tool_name == "read" || tool_name == "write" || tool_name == "edit") {
      if (auto path = ExtractTruncatedJsonStringField(args_json, "path");
          path && !path->empty()) {
        if (tool_name == "read") {
          ops.read.insert(std::move(*path));
        } else {
          ops.modified.insert(std::move(*path));
        }
      }
    }
    return;
  }
  const pike::json::View root = doc->Root();
  if (tool_name == "read") {
    if (const auto path = root.GetString("path"); path && !path->empty()) {
      ops.read.emplace(*path);
    }
    return;
  }
  if (tool_name == "write" || tool_name == "edit") {
    if (const auto path = root.GetString("path"); path && !path->empty()) {
      ops.modified.emplace(*path);
    }
    return;
  }
  if (tool_name == "read_many") {
    if (const pike::json::View paths = root.Find("paths"); paths.IsArray()) {
      auto cur = paths.ArrayIter();
      while (cur.Next()) {
        if (const auto p = cur.Value().AsString(); p && !p->empty()) {
          ops.read.emplace(*p);
        }
      }
    }
    return;
  }
  if (tool_name == "edit_many") {
    if (const pike::json::View files = root.Find("files"); files.IsArray()) {
      auto cur = files.ArrayIter();
      while (cur.Next()) {
        const pike::json::View item = cur.Value();
        if (!item.IsObject()) continue;
        if (const auto p = item.GetString("path"); p && !p->empty()) {
          ops.modified.emplace(*p);
        }
      }
    }
  }
}

void MergeFileOpsFromDetailsJson(std::string_view details_json,
                                 FileOperations& ops) {
  if (details_json.empty()) {
    return;
  }
  const auto doc = pike::json::ParseDoc(details_json);
  if (!doc || !doc->Root().IsObject()) {
    return;
  }
  const pike::json::View root = doc->Root();
  auto collect = [&](std::string_view key, std::set<std::string>& dst) {
    if (const pike::json::View arr = root.Find(key); arr.IsArray()) {
      auto cur = arr.ArrayIter();
      while (cur.Next()) {
        if (const auto s = cur.Value().AsString(); s && !s->empty()) {
          dst.emplace(*s);
        }
      }
    }
  };
  collect("read_files", ops.read);
  collect("readFiles", ops.read);
  collect("modified_files", ops.modified);
  collect("modifiedFiles", ops.modified);
}

void ExtractFileOpsFromRecord(const ConversationRecord& record,
                              FileOperations& ops) {
  std::visit(
      pike::Overloaded{
          [&](const AssistantTurnRecord& r) {
            if (r.stop_reason == "aborted" || r.stop_reason == "error") {
              return;
            }
            if (!r.tool_calls.empty()) {
              for (const ToolCallRecord& tc : r.tool_calls) {
                AddFileOpFromToolArgs(tc.name, tc.arguments, ops);
              }
            } else {
              for (const pike::ai::AssistantBlock& blk : r.blocks) {
                if (const auto* tu =
                        std::get_if<pike::ai::ToolUseBlock>(&blk)) {
                  AddFileOpFromToolArgs(tu->name, tu->input_json, ops);
                }
              }
            }
          },
          [&](const ToolExecutionRecord& r) {
            if (!r.arguments_json.empty()) {
              AddFileOpFromToolArgs(r.tool_name, r.arguments_json, ops);
            }
            if (!r.details_json.empty()) {
              const auto doc = pike::json::ParseDoc(r.details_json);
              if (doc && doc->Root().IsObject()) {
                if (const pike::json::View calls = doc->Root().Find("calls");
                    calls.IsArray()) {
                  auto cur = calls.ArrayIter();
                  while (cur.Next()) {
                    const pike::json::View call = cur.Value();
                    if (!call.IsObject()) continue;
                    const auto name = call.GetString("name");
                    const auto preview = call.GetString("args_preview");
                    if (name && preview) {
                      AddFileOpFromToolArgs(*name, *preview, ops);
                    }
                  }
                }
              }
            }
          },
          [&](const CompactionBoundaryRecord& r) {
            MergeFileOpsFromDetailsJson(r.details_json, ops);
          },
          [&](const BranchSummaryRecord& r) {
            MergeFileOpsFromDetailsJson(r.details_json, ops);
          },
          [](const auto&) {},
      },
      record);
}

FileLists ComputeFileLists(const FileOperations& ops) {
  FileLists out;
  out.modified_files.assign(ops.modified.begin(), ops.modified.end());
  out.read_files.reserve(ops.read.size());
  for (const std::string& path : ops.read) {
    if (!ops.modified.contains(path)) {
      out.read_files.push_back(path);
    }
  }
  return out;
}

std::string FormatFileOperations(const FileLists& files) {
  std::string out;
  if (!files.read_files.empty()) {
    out += "\n\n<read-files>\n";
    for (std::size_t i = 0; i < files.read_files.size(); ++i) {
      if (i > 0) out.push_back('\n');
      out += files.read_files[i];
    }
    out += "\n</read-files>";
  }
  if (!files.modified_files.empty()) {
    out += "\n\n<modified-files>\n";
    for (std::size_t i = 0; i < files.modified_files.size(); ++i) {
      if (i > 0) out.push_back('\n');
      out += files.modified_files[i];
    }
    out += "\n</modified-files>";
  }
  return out;
}

std::string EncodeFileOpsDetailsJson(const FileLists& files) {
  pike::json::Writer w;
  w.BeginObject();
  w.BeginArray("read_files");
  for (const std::string& p : files.read_files) {
    w.Elem(p);
  }
  w.EndArray();
  w.BeginArray("modified_files");
  for (const std::string& p : files.modified_files) {
    w.Elem(p);
  }
  w.EndArray();
  w.EndObject();
  return w.Finish();
}

std::optional<pike::ai::TokenUsage> CombineTokenUsage(
    const std::optional<pike::ai::TokenUsage>& a,
    const std::optional<pike::ai::TokenUsage>& b) noexcept {
  if (!a.has_value()) return b;
  if (!b.has_value()) return a;
  pike::ai::TokenUsage out;
  out.input = a->input + b->input;
  out.output = a->output + b->output;
  out.cache_read = a->cache_read + b->cache_read;
  out.cache_write = a->cache_write + b->cache_write;
  if (a->cache_write_1h.has_value() || b->cache_write_1h.has_value()) {
    out.cache_write_1h =
        a->cache_write_1h.value_or(0) + b->cache_write_1h.value_or(0);
  }
  if (a->reasoning.has_value() || b->reasoning.has_value()) {
    out.reasoning = a->reasoning.value_or(0) + b->reasoning.value_or(0);
  }
  out.total_tokens = a->total_tokens + b->total_tokens;
  if (a->cost.has_value() && b->cost.has_value()) {
    pike::ai::TokenCost c;
    c.input = a->cost->input + b->cost->input;
    c.output = a->cost->output + b->cost->output;
    c.cache_read = a->cost->cache_read + b->cost->cache_read;
    c.cache_write = a->cost->cache_write + b->cost->cache_write;
    c.total = a->cost->total + b->cost->total;
    c.total_from_provider =
        a->cost->total_from_provider && b->cost->total_from_provider;
    if (a->cost->list_total.has_value() || b->cost->list_total.has_value()) {
      c.list_total = a->cost->list_total.value_or(a->cost->total) +
                     b->cost->list_total.value_or(b->cost->total);
    }
    out.cost = c;
  } else if (a->cost.has_value()) {
    out.cost = a->cost;
  } else if (b->cost.has_value()) {
    out.cost = b->cost;
  }
  return out;
}

struct CompactionPlan {
  std::size_t compacted_record_count{0};
  std::size_t kept_record_count{0};
  std::string first_kept_record_id{};
  std::int64_t tokens_before{0};
  std::string transcript_digest{};
  std::string turn_prefix_digest{};
  std::string previous_summary{};
  std::string custom_instructions{};
  std::optional<std::int32_t> max_summary_tokens{};
  FileLists file_lists{};
  bool is_split_turn{false};
};

std::size_t EstimateTextTokens(std::string_view text) noexcept {
  return (text.size() + 3) / 4;
}

std::string TruncateUtf8(std::string_view text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return std::string{text};
  }
  if (max_bytes == 0) {
    return {};
  }
  std::size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0U) == 0x80U) {
    --cut;
  }
  return std::string{text.substr(0, cut)};
}

std::string EscapeBoundaryTags(std::string_view text) {
  constexpr auto kTags = std::to_array<std::string_view>(
      {"<conversation>", "</conversation>", "<previous-summary>",
       "</previous-summary>"});
  auto starts_icase = [](std::string_view s, std::size_t pos,
                         std::string_view needle) noexcept {
    if (pos + needle.size() > s.size()) {
      return false;
    }
    for (std::size_t i = 0; i < needle.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(s[pos + i])) !=
          std::tolower(static_cast<unsigned char>(needle[i]))) {
        return false;
      }
    }
    return true;
  };
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '<' &&
        std::any_of(kTags.begin(), kTags.end(), [&](std::string_view tag) {
          return starts_icase(text, i, tag);
        })) {
      out += "&lt;";
    } else {
      out.push_back(text[i]);
    }
  }
  return out;
}

std::string TruncateToolResultForSummary(std::string_view text,
                                         std::size_t max_bytes) {
  if (max_bytes == 0 || text.size() <= max_bytes) {
    return std::string{text};
  }
  std::string head = TruncateUtf8(text, max_bytes);
  const std::size_t omitted = text.size() - head.size();
  return head + "\n\n[... " + std::to_string(omitted) +
         " more bytes truncated]";
}

bool StartsTurn(const ConversationRecord& record) noexcept {
  if (const auto* bash = std::get_if<UserBashRecord>(&record)) {
    return !bash->exclude_from_context;
  }
  return std::holds_alternative<UserPromptRecord>(record) ||
         std::holds_alternative<ContextHandoffRecord>(record) ||
         std::holds_alternative<CustomMessageRecord>(record) ||
         std::holds_alternative<BranchSummaryRecord>(record);
}

std::string RenderUserPromptSummary(const UserPromptRecord& v) {
  std::string text = "User: ";
  const std::string& body = !v.expanded_text.empty() ? v.expanded_text : v.text;
  if (!body.empty()) {
    text += body;
  } else {
    for (const pike::ai::ContentBlock& blk : v.content_blocks) {
      if (const auto* tb = std::get_if<pike::ai::TextBlock>(&blk)) {
        text += tb->text;
      }
    }
  }
  for (const pike::MediaRef& att : v.attachments) {
    const std::string label = !att.filename.empty() ? att.filename : att.sha256;
    AppendLineNote(text, std::string{att.mime_type == "application/pdf"
                                         ? "[PDF attachment: "
                                         : "[Image attachment: "} +
                             label + "]");
  }
  return text;
}

std::string RenderRecord(const ConversationRecord& record,
                         std::size_t max_record_bytes,
                         std::size_t max_tool_result_bytes,
                         bool include_runtime_and_tools) {
  std::string text;
  std::visit(
      pike::Overloaded{
          [&](const UserPromptRecord& v) { text = RenderUserPromptSummary(v); },
          [&](const RuntimeContextDeltaRecord& v) {
            if (include_runtime_and_tools && !v.content.empty()) {
              text = "Runtime context (" + v.kind + "): " + v.content;
            }
          },
          [&](const AssistantTurnRecord& v) {
            if (v.stop_reason == "aborted" || v.stop_reason == "error") {
              return;
            }
            text = "Assistant: ";
            if (v.text.empty() && v.tool_calls.empty() && !v.blocks.empty()) {
              for (const pike::ai::AssistantBlock& blk : v.blocks) {
                std::visit(
                    pike::Overloaded{
                        [&](const pike::ai::TextBlock& b) { text += b.text; },
                        [&](const pike::ai::ToolUseBlock& b) {
                          text += "\nAssistant tool call: " + b.name + "(" +
                                  b.input_json + ")";
                        },
                        [](const pike::ai::ThinkingBlock&) {},
                    },
                    blk);
              }
            } else {
              text += v.text;
              for (const ToolCallRecord& call : v.tool_calls) {
                text += "\nAssistant tool call: " + call.name + "(" +
                        call.arguments + ")";
              }
            }
          },
          [&](const ToolExecutionRecord& v) {
            if (!include_runtime_and_tools) {
              return;
            }
            text =
                "Tool result " + v.tool_name +
                (v.success ? " (ok): " : " (error): ") +
                TruncateToolResultForSummary(v.content, max_tool_result_bytes);
            if (!v.success && !v.error_message.empty()) {
              text += "\nError[" + v.error_code + "]: " + v.error_message;
            }
          },
          [&](const UserBashRecord& v) {
            if (!v.exclude_from_context) {
              text = "User shell: " + v.command + "\nOutput: " + v.output;
            }
          },
          [&](const CustomMessageRecord& v) {
            text = v.text;
            if (text.empty()) {
              for (const pike::ai::ContentBlock& blk : v.content_blocks) {
                if (const auto* tb = std::get_if<pike::ai::TextBlock>(&blk)) {
                  text += tb->text;
                }
              }
            }
          },
          [&](const BranchSummaryRecord& v) {
            text = "Branch summary: " + v.summary;
          },
          [](const BranchHeadRecord&) {},
          [&](const CompactionBoundaryRecord& v) {
            text = "Previous compaction summary: " + v.summary;
          },
          [](const SessionGenesisRecord&) {},
          [](const ModelChangeRecord&) {},
          [](const ThinkingLevelChangeRecord&) {},
          [](const UsageRecord&) {},
          [](const LabelRecord&) {},
          [](const SessionInfoRecord&) {},
          [](const CodemodeStoreRecord&) {},
          [&](const ContextHandoffRecord& v) {
            text = "Context handoff";
            if (!v.context.empty()) {
              text += ": " + v.context;
            }
            for (const ContextHandoffMessage& m : v.messages) {
              text += "\n";
              text += (m.role == "assistant" ? "Assistant: " : "User: ");
              text += m.text;
            }
          },
      },
      record);
  if (max_record_bytes > 0) {
    return TruncateUtf8(text, max_record_bytes);
  }
  return text;
}

std::size_t CountImageTokens(
    std::span<const pike::ai::ContentBlock> blocks) noexcept {
  std::size_t total = 0;
  for (const pike::ai::ContentBlock& blk : blocks) {
    if (std::holds_alternative<pike::ai::ImageBlock>(blk)) {
      total += kEstimatedTokensPerImage;
    }
  }
  return total;
}

std::size_t EstimateToolSchemasTokens(
    std::span<const pike::ai::ToolSchema> tools) {
  std::size_t total = 0;
  for (const pike::ai::ToolSchema& t : tools) {
    total += EstimateTextTokens(t.name) + EstimateTextTokens(t.description) +
             EstimateTextTokens(t.parameters_json);
  }
  return total;
}

std::size_t EstimateRequestTokensImpl(
    const pike::ai::InferenceRequest& request) {
  std::size_t total = EstimateTextTokens(request.system) +
                      EstimateToolSchemasTokens(request.tools);
  for (const pike::ai::ModelMessage& message : request.messages) {
    total += EstimateTextTokens(message.tool_call_id);
    if (message.role == pike::ai::MessageRole::kAssistant &&
        !message.blocks.empty()) {
      bool has_text = false;
      for (const pike::ai::AssistantBlock& block : message.blocks) {
        std::visit(pike::Overloaded{
                       [&](const pike::ai::TextBlock& v) {
                         has_text = true;
                         total += EstimateTextTokens(v.text);
                       },
                       [&](const pike::ai::ThinkingBlock& v) {
                         total += EstimateTextTokens(v.thinking);
                       },
                       [&](const pike::ai::ToolUseBlock& v) {
                         total += EstimateTextTokens(v.name) +
                                  EstimateTextTokens(v.input_json);
                       },
                   },
                   block);
      }
      if (!has_text && !message.content.empty()) {
        total += EstimateTextTokens(message.content);
      }
      continue;
    }
    if (!message.content_blocks.empty()) {
      bool has_text = false;
      for (const pike::ai::ContentBlock& block : message.content_blocks) {
        std::visit(
            pike::Overloaded{
                [&](const pike::ai::TextBlock& v) {
                  has_text = true;
                  total += EstimateTextTokens(v.text);
                },
                [&](const pike::ai::ImageBlock&) {
                  total += kEstimatedTokensPerImage;
                },
                [&](const pike::ai::DocumentBlock& d) {
                  total += static_cast<std::size_t>(d.page_count.value_or(1U)) *
                           kEstimatedTokensPerImage;
                },
            },
            block);
      }
      if (!has_text && !message.content.empty()) {
        total += EstimateTextTokens(message.content);
      }
      continue;
    }
    total += EstimateTextTokens(message.content);
  }
  return total;
}

std::size_t EstimateRecordTokens(const ConversationRecord& record) {
  std::size_t total = EstimateTextTokens(RenderRecord(record, 0, 0, true));
  if (const auto* user = std::get_if<UserPromptRecord>(&record)) {
    total += CountImageTokens(user->content_blocks);
    for (const pike::MediaRef& att : user->attachments) {
      const std::size_t units =
          att.mime_type == "application/pdf"
              ? static_cast<std::size_t>(att.page_count.value_or(1U))
              : 1U;
      total += units * kEstimatedTokensPerImage;
    }
  } else if (const auto* tool = std::get_if<ToolExecutionRecord>(&record)) {
    total += CountImageTokens(tool->content_blocks);
  } else if (const auto* asst = std::get_if<AssistantTurnRecord>(&record);
             asst && asst->stop_reason != "aborted" &&
             asst->stop_reason != "error") {
    if (!asst->blocks.empty()) {
      for (const pike::ai::AssistantBlock& blk : asst->blocks) {
        if (const auto* th = std::get_if<pike::ai::ThinkingBlock>(&blk)) {
          total += EstimateTextTokens(th->thinking);
        }
      }
    } else if (!asst->reasoning.empty()) {
      total += EstimateTextTokens(asst->reasoning);
    }
  }
  return total;
}

std::optional<std::size_t> EstimateAnchoredContextTokens(
    std::span<const detail::LineageEntry> entries,
    const detail::ActiveWindow& window) {
  const std::size_t count = entries.size();
  const std::size_t usage_floor = window.last_boundary < count
                                      ? (window.last_boundary + 1)
                                      : window.span_start;
  for (std::size_t i = count; i > usage_floor; --i) {
    const auto* asst = std::get_if<AssistantTurnRecord>(entries[i - 1].record);
    if (!asst || !asst->usage || asst->stop_reason == "aborted" ||
        asst->stop_reason == "error") {
      continue;
    }
    const std::int64_t measured = detail::CalculateContextTokens(*asst->usage);
    if (measured <= 0) {
      continue;
    }
    std::size_t trailing = 0;
    for (std::size_t j = i; j < count; ++j) {
      const ConversationRecord& rec = *entries[j].record;
      if (detail::IsVisibleContent(rec)) {
        trailing += EstimateRecordTokens(rec);
      }
    }
    return static_cast<std::size_t>(measured) + trailing;
  }
  return std::nullopt;
}

std::size_t ComputeDigestTokenBudget(const CompactionConfig& config,
                                     std::size_t reserve_tokens,
                                     std::size_t overhead_tokens = 0) noexcept {
  const std::size_t ctx_win =
      config.context_window_tokens > 0 ? config.context_window_tokens : 128000U;
  std::size_t avail = ctx_win > reserve_tokens
                          ? (ctx_win - reserve_tokens)
                          : std::max<std::size_t>(1024U, ctx_win / 2U);
  if (avail > overhead_tokens + 1024U) {
    avail -= overhead_tokens;
  } else {
    avail = std::min<std::size_t>(avail, 1024U);
  }
  return std::max<std::size_t>(1024U, avail);
}

std::optional<std::int32_t> ResolveSummaryMaxTokens(
    const CompactionConfig& config) noexcept {
  if (config.max_summary_bytes > 0) {
    std::size_t cap = std::max<std::size_t>(256U, config.max_summary_bytes / 4);
    if (config.max_output_tokens > 0) {
      cap = std::min(cap, config.max_output_tokens);
    }
    return static_cast<std::int32_t>(std::min<std::size_t>(
        cap,
        static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())));
  }
  if (config.max_output_tokens > 0) {
    return static_cast<std::int32_t>(std::min<std::size_t>(
        config.max_output_tokens,
        static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())));
  }
  return std::nullopt;
}

std::string AssembleBoundedDigest(std::span<const std::string> rendered,
                                  const CompactionConfig& config,
                                  std::size_t token_budget = 0) {
  if (rendered.empty()) {
    return {};
  }
  constexpr std::string_view kOmittedMarker = "[Earlier records omitted]\n";
  const std::size_t scaled_bytes =
      token_budget > 0
          ? (token_budget <= std::numeric_limits<std::size_t>::max() / 4U
                 ? token_budget * 4U
                 : std::numeric_limits<std::size_t>::max())
          : (std::size_t{128000} * std::size_t{4});
  const std::size_t max_bytes =
      config.max_digest_bytes > 0 ? config.max_digest_bytes : scaled_bytes;
  const std::size_t byte_budget =
      max_bytes > kOmittedMarker.size() ? max_bytes - kOmittedMarker.size() : 0;
  std::vector<std::string> selected;
  std::size_t used_bytes = 0;
  std::size_t used_tokens = 0;
  bool omitted = false;
  for (auto it = rendered.rbegin(); it != rendered.rend(); ++it) {
    const std::size_t sep = selected.empty() ? 0 : 1;
    const std::size_t entry_tokens = EstimateTextTokens(*it);
    if (used_bytes + sep + it->size() > byte_budget ||
        (token_budget > 0 && used_tokens + entry_tokens > token_budget)) {
      if (selected.empty()) {
        const std::size_t cap = token_budget > 0
                                    ? std::min(byte_budget, scaled_bytes)
                                    : byte_budget;
        if (cap > 0) {
          selected.push_back(TruncateUtf8(*it, cap));
        }
      }
      omitted = true;
      break;
    }
    used_bytes += sep + it->size();
    used_tokens += entry_tokens;
    selected.push_back(*it);
  }
  std::reverse(selected.begin(), selected.end());

  std::string digest =
      (omitted && !selected.empty()) ? std::string{kOmittedMarker} : "";
  for (const std::string& part : selected) {
    if (!digest.empty() && digest.back() != '\n') {
      digest.push_back('\n');
    }
    digest += part;
  }
  return TruncateUtf8(digest, max_bytes);
}

std::size_t ChooseCutPoint(const CompactionConfig& config,
                           std::span<const detail::LineageEntry> entries,
                           std::size_t span_start, bool force) {
  const std::size_t count = entries.size();
  std::vector<std::size_t> cut_points;
  cut_points.reserve(count - span_start);
  for (std::size_t i = span_start; i < count; ++i) {
    const ConversationRecord& rec = *entries[i].record;
    if (detail::IsVisibleContent(rec) && !detail::IsToolResult(rec)) {
      cut_points.push_back(i);
    }
  }
  if (cut_points.empty()) {
    return count;
  }
  std::size_t accumulated = 0;
  for (std::size_t i = count; i > span_start; --i) {
    const ConversationRecord& rec = *entries[i - 1].record;
    if (!detail::IsVisibleContent(rec)) {
      continue;
    }
    accumulated += EstimateRecordTokens(rec);
    if (accumulated >= config.keep_recent_tokens) {
      const auto it =
          std::lower_bound(cut_points.begin(), cut_points.end(), i - 1);
      return it != cut_points.end() ? *it : cut_points.back();
    }
  }
  return force ? count : span_start;
}

std::vector<std::string> RenderVisibleRange(
    const CompactionConfig& config,
    std::span<const detail::LineageEntry> entries, std::size_t begin,
    std::size_t end) {
  std::vector<std::string> out;
  if (end <= begin) return out;
  out.reserve(end - begin);
  for (std::size_t i = begin; i < end; ++i) {
    if (detail::IsVisibleContent(*entries[i].record)) {
      out.push_back(RenderRecord(*entries[i].record, config.max_record_bytes,
                                 config.max_tool_result_bytes, true));
    }
  }
  return out;
}

struct SplitCut {
  std::size_t cut{0};
  std::size_t turn_start{0};
  bool is_split_turn{false};
};

SplitCut ResolveSplitTurnCut(std::span<const detail::LineageEntry> entries,
                             const detail::ActiveWindow& window,
                             std::size_t cut) {
  const std::size_t count = entries.size();
  std::size_t turn_start = cut;
  bool is_split_turn = false;
  if (cut < count && !StartsTurn(*entries[cut].record)) {
    for (std::size_t i = cut; i > window.span_start; --i) {
      const ConversationRecord& rec = *entries[i - 1].record;
      if (detail::IsVisibleContent(rec) && StartsTurn(rec)) {
        turn_start = i - 1;
        is_split_turn = true;
        break;
      }
    }
  }
  // Avoid needlessly splitting a simple single-step User -> Assistant turn
  // when prior turns exist to compact (keeps the User prompt paired with its
  // reply and avoids a redundant second LLM call). Multi-step turns (with tool
  // calls / intermediate records before `cut`) still split cleanly into two
  // summarization passes.
  if (is_split_turn && turn_start > window.span_start &&
      (window.last_boundary >= count || turn_start > window.last_boundary)) {
    std::size_t prefix_visible = 0;
    for (std::size_t i = turn_start; i < cut; ++i) {
      if (detail::IsVisibleContent(*entries[i].record)) {
        ++prefix_visible;
      }
    }
    bool has_prior_visible = false;
    for (std::size_t i = window.span_start; i < turn_start; ++i) {
      if (detail::IsVisibleContent(*entries[i].record)) {
        has_prior_visible = true;
        break;
      }
    }
    if (prefix_visible == 1U && has_prior_visible) {
      cut = turn_start;
      is_split_turn = false;
    }
  }
  return {.cut = cut, .turn_start = turn_start, .is_split_turn = is_split_turn};
}

Result<std::optional<CompactionPlan>> BuildCompactionPlan(
    const CompactionConfig& config, const ConversationHistory& history,
    const CompactionRequest& request) {
  const auto entries = detail::CollectLineageEntries(history);
  const std::size_t count = entries.size();
  if (count == 0) {
    return std::optional<CompactionPlan>{std::nullopt};
  }
  const detail::ActiveWindow window = detail::ResolveActiveWindow(entries);
  std::size_t cut =
      ChooseCutPoint(config, entries, window.span_start, request.force);
  if (cut <= window.span_start) {
    if (!request.force) {
      return std::optional<CompactionPlan>{std::nullopt};
    }
    cut = count;
  }
  if (window.last_boundary < count && cut <= window.last_boundary) {
    cut = window.last_boundary + 1;
    while (cut < count && (!detail::IsVisibleContent(*entries[cut].record) ||
                           detail::IsToolResult(*entries[cut].record))) {
      ++cut;
    }
  }

  auto [resolved_cut, turn_start, is_split_turn] =
      ResolveSplitTurnCut(entries, window, cut);
  cut = resolved_cut;

  const std::size_t history_end = is_split_turn ? turn_start : cut;
  std::vector<std::string> history_rendered =
      RenderVisibleRange(config, entries, window.span_start, history_end);
  std::vector<std::string> turn_prefix_rendered =
      is_split_turn ? RenderVisibleRange(config, entries, turn_start, cut)
                    : std::vector<std::string>{};

  if (history_rendered.empty() && turn_prefix_rendered.empty()) {
    if (!request.force || cut >= count) {
      return std::optional<CompactionPlan>{std::nullopt};
    }
    // Forced compaction (e.g. reactive overflow) where `cut` landed on the
    // first visible entry after non-visible prefix metadata (such as
    // SessionGenesisRecord): compact the full active span instead of returning
    // noop.
    cut = count;
    is_split_turn = false;
    history_rendered =
        RenderVisibleRange(config, entries, window.span_start, cut);
    if (history_rendered.empty()) {
      return std::optional<CompactionPlan>{std::nullopt};
    }
  }

  FileOperations file_ops;
  if (window.last_boundary < count) {
    ExtractFileOpsFromRecord(*entries[window.last_boundary].record, file_ops);
  }
  for (std::size_t i = window.span_start; i < cut; ++i) {
    ExtractFileOpsFromRecord(*entries[i].record, file_ops);
  }

  CompactionPlan plan;
  plan.compacted_record_count =
      history_rendered.size() + turn_prefix_rendered.size();
  plan.kept_record_count = count - cut;
  if (const auto anchored = EstimateAnchoredContextTokens(entries, window)) {
    plan.tokens_before = static_cast<std::int64_t>(*anchored);
  } else {
    const ContextCompiler compiler;
    plan.tokens_before = static_cast<std::int64_t>(EstimateRequestTokensImpl(
        compiler.Compile(request.system_prompt, history, request.model,
                         {.fallback_tools = request.fallback_tools})));
  }
  if (window.last_boundary < cut) {
    plan.previous_summary = std::string{window.previous_summary};
  }
  plan.custom_instructions = request.custom_instructions;
  if (cut < count && !entries[cut].record_id.empty()) {
    plan.first_kept_record_id = std::string{entries[cut].record_id};
  }
  plan.is_split_turn = is_split_turn && !turn_prefix_rendered.empty();
  plan.max_summary_tokens = ResolveSummaryMaxTokens(config);
  const std::size_t overhead_tokens =
      EstimateTextTokens(plan.previous_summary) + 1024U;
  const std::size_t token_budget =
      ComputeDigestTokenBudget(config, config.reserve_tokens, overhead_tokens);
  plan.transcript_digest =
      AssembleBoundedDigest(history_rendered, config, token_budget);
  if (plan.is_split_turn) {
    plan.turn_prefix_digest =
        AssembleBoundedDigest(turn_prefix_rendered, config, token_budget);
  }
  plan.file_lists = ComputeFileLists(file_ops);
  return std::optional<CompactionPlan>{std::move(plan)};
}

std::optional<CompactionPlan> BuildBranchSummaryPlan(
    const CompactionConfig& config, const ConversationHistory& history,
    const BranchSummaryRequest& request) {
  if (request.old_leaf_id.empty() || request.old_leaf_id == request.target_id) {
    return std::nullopt;
  }
  const auto old_lineage = history.BranchLineage(request.old_leaf_id);
  if (old_lineage.empty()) {
    return std::nullopt;
  }
  std::size_t start_idx = 0;
  if (!request.target_id.empty()) {
    std::unordered_set<std::string_view> old_ids;
    old_ids.reserve(old_lineage.size());
    for (const HistoryEntry* e : old_lineage) {
      old_ids.insert(e->id);
    }
    const auto target_lineage = history.BranchLineage(request.target_id);
    std::string_view common_id;
    for (auto it = target_lineage.rbegin(); it != target_lineage.rend(); ++it) {
      if (old_ids.contains((*it)->id)) {
        common_id = (*it)->id;
        break;
      }
    }
    if (!common_id.empty()) {
      bool found = false;
      for (std::size_t i = 0; i < old_lineage.size(); ++i) {
        if (old_lineage[i]->id == common_id) {
          start_idx = i + 1;
          found = true;
          break;
        }
      }
      if (!found) {
        return std::nullopt;
      }
    }
  }

  FileOperations file_ops;
  std::vector<std::string> rendered;
  for (std::size_t i = start_idx; i < old_lineage.size(); ++i) {
    if (old_lineage[i] == nullptr || !old_lineage[i]->record) {
      continue;
    }
    ExtractFileOpsFromRecord(*old_lineage[i]->record, file_ops);
    if (std::string line =
            RenderRecord(*old_lineage[i]->record, config.max_record_bytes,
                         config.max_tool_result_bytes, false);
        !line.empty()) {
      rendered.push_back(std::move(line));
    }
  }
  if (rendered.empty()) {
    return std::nullopt;
  }
  const std::size_t token_budget =
      ComputeDigestTokenBudget(config, request.reserve_tokens, 1024U);
  CompactionPlan plan;
  plan.compacted_record_count = rendered.size();
  plan.custom_instructions = request.custom_instructions;
  plan.max_summary_tokens = ResolveSummaryMaxTokens(config);
  plan.transcript_digest =
      AssembleBoundedDigest(rendered, config, token_budget);
  plan.file_lists = ComputeFileLists(file_ops);
  return plan;
}

pike::ai::InferenceRequest BuildSummaryInferenceRequest(
    std::string_view model, std::string_view system_prompt,
    std::string user_prompt, std::optional<std::int32_t> max_summary_tokens) {
  pike::ai::InferenceRequest req;
  req.model.assign(model.data(), model.size());
  req.system.assign(system_prompt.data(), system_prompt.size());
  req.cache.retention = pike::ai::CacheRetention::kNone;
  req.messages.push_back({.role = pike::ai::MessageRole::kUser,
                          .content = std::move(user_prompt)});
  req.sampling.max_tokens = max_summary_tokens;
  return req;
}

struct StreamedSummary {
  std::string text{};
  std::optional<pike::ai::TokenUsage> usage{};
};

pike::Task<Result<StreamedSummary>> StreamSummary(
    pike::ai::ModelRuntime::InferenceView inference,
    pike::ai::InferenceRequest request, std::string_view label,
    pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return Fail(ErrorCode::kCancelled, std::string{label} + " cancelled");
  }
  StreamedSummary out{};
  bool saw_tool_call = false;
  pike::ai::FinishReason finish_reason = pike::ai::FinishReason::kStop;
  const pike::Status status = co_await inference.Stream(
      std::move(request),
      [&out, &saw_tool_call,
       &finish_reason](const pike::ai::StreamEvent& event) {
        std::visit(
            pike::Overloaded{
                [&](const pike::ai::TextDelta& item) { out.text += item.text; },
                [&](const pike::ai::TokenUsage& item) { out.usage = item; },
                [&](const pike::ai::ToolCallDelta&) { saw_tool_call = true; },
                [&](const pike::ai::ToolCall&) { saw_tool_call = true; },
                [&](const pike::ai::StreamFinished& item) {
                  finish_reason = item.reason;
                  if (item.reason == pike::ai::FinishReason::kToolCalls) {
                    saw_tool_call = true;
                  }
                },
                [](const pike::ai::TextSignature&) {},
                [](const pike::ai::ReasoningDelta&) {},
                [](const pike::ai::ThinkingSignature&) {},
            },
            event);
      },
      token);
  if (token.IsCancelled()) {
    co_return Fail(ErrorCode::kCancelled, std::string{label} + " cancelled");
  }
  if (!status.has_value()) {
    co_return std::unexpected(status.error());
  }
  if (finish_reason == pike::ai::FinishReason::kLength) {
    co_return Fail(ErrorCode::kProtocolError,
                   std::string{label} +
                       " failed: generation hit the output token cap and the "
                       "summary is incomplete");
  }
  if (saw_tool_call) {
    co_return Fail(ErrorCode::kProtocolError,
                   std::string{label} + " attempted to call a tool");
  }
  if (pike::TrimAscii(out.text).empty()) {
    co_return Fail(ErrorCode::kProtocolError,
                   std::string{label} + " returned an empty summary");
  }
  co_return out;
}

pike::Task<Result<StreamedSummary>> StreamSummaryWithRetry(
    pike::EventLoop* loop, pike::ai::ModelRuntime::InferenceView inference,
    const pike::ai::InferenceRequest& request,
    const RetryPolicySource& retry_policy, std::string_view label,
    pike::CancelToken token) {
  std::uint32_t attempt = 0;
  while (true) {
    auto res = co_await StreamSummary(inference, request, label, token);
    if (res.has_value()) {
      co_return res;
    }
    if (token.IsCancelled() || res.error().code == ErrorCode::kCancelled) {
      co_return std::unexpected(std::move(res.error()));
    }
    const RetryPolicy policy = retry_policy ? retry_policy() : RetryPolicy{};
    const RecoveryConfig norm =
        detail::NormalizeRecoveryConfig(policy.recovery);
    if (!policy.enabled || !detail::IsTransientError(res.error().code) ||
        attempt >= norm.max_retries) {
      co_return std::unexpected(std::move(res.error()));
    }
    ++attempt;
    const auto delay = detail::ComputeRetryDelay(norm, res.error(), attempt);
    if (loop != nullptr && delay > std::chrono::milliseconds{0}) {
      const auto slept = co_await pike::Sleep(*loop, delay, token);
      if (!slept || token.IsCancelled()) {
        co_return Fail(ErrorCode::kCancelled,
                       std::string{label} + " cancelled");
      }
    }
  }
}

std::string BuildHistorySummaryPrompt(const CompactionPlan& plan) {
  std::string prompt;
  if (!plan.transcript_digest.empty()) {
    prompt += "<conversation>\n" + EscapeBoundaryTags(plan.transcript_digest) +
              "\n</conversation>\n\n";
  }
  if (!plan.previous_summary.empty()) {
    prompt += "<previous-summary>\n" +
              EscapeBoundaryTags(plan.previous_summary) +
              "\n</previous-summary>\n\n";
  }
  prompt += plan.previous_summary.empty() ? kInitialSummarizationPrompt
                                          : kUpdateSummarizationPrompt;
  prompt += "\n\n";
  prompt += kSummaryFormat;
  if (!plan.custom_instructions.empty()) {
    prompt +=
        "\nAdditional focus for this summary: " + plan.custom_instructions;
  }
  return prompt;
}

std::string BuildTurnPrefixSummaryPrompt(const CompactionPlan& plan) {
  std::string prompt;
  prompt += "<conversation>\n" + EscapeBoundaryTags(plan.turn_prefix_digest) +
            "\n</conversation>\n\n";
  prompt += kTurnPrefixPrompt;
  if (!plan.custom_instructions.empty()) {
    prompt +=
        "\n\nAdditional focus for this summary: " + plan.custom_instructions;
  }
  return prompt;
}

pike::Task<Result<std::optional<CompactionBoundaryRecord>>> CompactTask(
    CompactionConfig config, const ConversationHistory& history,
    pike::ai::ModelRuntime::InferenceView inference, CompactionRequest request,
    pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return Fail(ErrorCode::kCancelled, "compaction cancelled");
  }
  auto plan_res = BuildCompactionPlan(config, history, request);
  if (!plan_res.has_value()) {
    co_return std::unexpected(std::move(plan_res.error()));
  }
  // Bind a local so the guard and the dereference name the same object:
  // clang-tidy-19's bugprone-unchecked-optional-access cannot track nested
  // optional<expected<T>> indirection through **.
  auto& plan_res_value = *plan_res;
  if (!plan_res_value.has_value()) {
    co_return std::optional<CompactionBoundaryRecord>{std::nullopt};
  }
  CompactionPlan plan = std::move(*plan_res_value);

  std::string summary;
  std::optional<pike::ai::TokenUsage> total_usage;

  if (plan.is_split_turn && !plan.turn_prefix_digest.empty()) {
    std::string history_text = !plan.previous_summary.empty()
                                   ? plan.previous_summary
                                   : "No prior history.";
    std::optional<pike::ai::TokenUsage> history_usage;
    if (!plan.transcript_digest.empty()) {
      auto hist_req = BuildSummaryInferenceRequest(
          request.model, kSummarizationSystemPrompt,
          BuildHistorySummaryPrompt(plan), plan.max_summary_tokens);
      auto hist_res = co_await StreamSummaryWithRetry(
          request.loop, inference, hist_req, request.retry_policy,
          "Summarization", token);
      if (!hist_res.has_value()) {
        co_return std::unexpected(std::move(hist_res.error()));
      }
      history_text = std::move(hist_res->text);
      history_usage = std::move(hist_res->usage);
    }

    auto prefix_req = BuildSummaryInferenceRequest(
        request.model, kSummarizationSystemPrompt,
        BuildTurnPrefixSummaryPrompt(plan), plan.max_summary_tokens);
    auto prefix_res = co_await StreamSummaryWithRetry(
        request.loop, inference, prefix_req, request.retry_policy,
        "Turn prefix summarization", token);
    if (!prefix_res.has_value()) {
      co_return std::unexpected(std::move(prefix_res.error()));
    }

    summary = history_text;
    summary += kSplitTurnMergeSeparator;
    summary += prefix_res->text;
    total_usage = CombineTokenUsage(history_usage, prefix_res->usage);
  } else {
    auto hist_req = BuildSummaryInferenceRequest(
        request.model, kSummarizationSystemPrompt,
        BuildHistorySummaryPrompt(plan), plan.max_summary_tokens);
    auto streamed = co_await StreamSummaryWithRetry(
        request.loop, inference, hist_req, request.retry_policy,
        "Summarization", std::move(token));
    if (!streamed.has_value()) {
      co_return std::unexpected(std::move(streamed.error()));
    }
    summary = std::move(streamed->text);
    total_usage = std::move(streamed->usage);
  }

  summary += FormatFileOperations(plan.file_lists);
  if (config.max_summary_bytes > 0) {
    summary = TruncateUtf8(summary, config.max_summary_bytes);
  }
  if (pike::TrimAscii(summary).empty()) {
    co_return Fail(ErrorCode::kInternal,
                   "context compaction produced an empty summary");
  }
  co_return std::optional<CompactionBoundaryRecord>{CompactionBoundaryRecord{
      .summary = std::move(summary),
      .compacted_record_count = plan.compacted_record_count,
      .first_kept_record_id = std::move(plan.first_kept_record_id),
      .kept_record_count = plan.kept_record_count,
      .tokens_before = plan.tokens_before,
      .usage = std::move(total_usage),
      .details_json = EncodeFileOpsDetailsJson(plan.file_lists),
      .provider = std::move(request.provider),
      .model = std::move(request.model),
  }};
}

pike::Task<Result<std::optional<BranchSummaryResult>>> SummarizeBranchTask(
    CompactionConfig config, const ConversationHistory& history,
    pike::ai::ModelRuntime::InferenceView inference,
    BranchSummaryRequest request, pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return Fail(ErrorCode::kCancelled, "branch summarization cancelled");
  }
  auto maybe_plan = BuildBranchSummaryPlan(config, history, request);
  if (!maybe_plan) {
    co_return std::optional<BranchSummaryResult>{std::nullopt};
  }
  CompactionPlan plan = std::move(*maybe_plan);
  std::string prompt;
  if (!plan.transcript_digest.empty()) {
    prompt += "<conversation>\n" + EscapeBoundaryTags(plan.transcript_digest) +
              "\n</conversation>\n\n";
  }
  prompt += kBranchSummaryPrompt;
  if (!plan.custom_instructions.empty()) {
    prompt += "\n\nAdditional focus: " + plan.custom_instructions;
  }
  auto sum_req =
      BuildSummaryInferenceRequest(request.model, kBranchSummarySystemPrompt,
                                   std::move(prompt), plan.max_summary_tokens);
  auto streamed = co_await StreamSummaryWithRetry(
      request.loop, inference, sum_req, request.retry_policy,
      "Branch summarization", std::move(token));
  if (!streamed.has_value()) {
    co_return std::unexpected(std::move(streamed.error()));
  }
  std::string combined = std::string{kBranchSummaryPreamble} + streamed->text;
  combined += FormatFileOperations(plan.file_lists);
  if (config.max_summary_bytes > 0) {
    combined = TruncateUtf8(combined, config.max_summary_bytes);
  }
  co_return std::optional<BranchSummaryResult>{BranchSummaryResult{
      .summary = std::move(combined),
      .usage = std::move(streamed->usage),
      .details_json = EncodeFileOpsDetailsJson(plan.file_lists),
  }};
}

// ---- Observation masking helpers --------------------------------------------

constexpr std::string_view kMaskedToolOutputPrefix =
    "[masked stale tool output: ";
constexpr std::string_view kMaskedToolOutputSuffix =
    " \xE2\x80\x94 re-read file or inspect spill log if needed]";
constexpr std::string_view kSupersededReadPrefix = "[stale read of ";
constexpr std::string_view kSupersededReadSuffix = " superseded by later edit]";
constexpr std::string_view kPrunedBashMarker = "[... stale bash output (";
constexpr std::string_view kPrunedBashSuffix = " pruned ...]";
constexpr std::size_t kMaxBashSummaryBytes = 280;
constexpr std::size_t kMaxBashFirstLineBytes = 100;
constexpr std::size_t kMaxBashErrorLineBytes = 120;

std::size_t CountTextLines(std::string_view text) noexcept {
  if (text.empty()) {
    return 0;
  }
  std::size_t lines = 1;
  for (const char c : text) {
    if (c == '\n') {
      ++lines;
    }
  }
  if (text.back() == '\n' && lines > 0) {
    --lines;
  }
  return lines;
}

bool IsMaskedToolOutput(std::string_view text) noexcept {
  if (text.starts_with(kMaskedToolOutputPrefix) &&
      text.ends_with(kMaskedToolOutputSuffix)) {
    return true;
  }
  if (text.starts_with(kSupersededReadPrefix) &&
      text.ends_with(kSupersededReadSuffix)) {
    return true;
  }
  return text.find(kPrunedBashMarker) != std::string_view::npos &&
         text.ends_with(kPrunedBashSuffix);
}

std::string NormalizeLexicalPath(std::string_view raw) {
  if (raw.empty()) {
    return {};
  }
  const bool is_absolute = raw.front() == '/';
  std::vector<std::string_view> parts;
  std::size_t pos = 0;
  while (pos < raw.size()) {
    while (pos < raw.size() && raw[pos] == '/') {
      ++pos;
    }
    if (pos >= raw.size()) {
      break;
    }
    const std::size_t end = raw.find('/', pos);
    const std::string_view seg = (end == std::string_view::npos)
                                     ? raw.substr(pos)
                                     : raw.substr(pos, end - pos);
    pos = (end == std::string_view::npos) ? raw.size() : end + 1;
    if (seg.empty() || seg == ".") {
      continue;
    }
    if (seg == "..") {
      if (!parts.empty() && parts.back() != "..") {
        parts.pop_back();
      } else if (!is_absolute) {
        parts.push_back(seg);
      }
      continue;
    }
    parts.push_back(seg);
  }
  std::string out;
  out.reserve(raw.size());
  if (is_absolute) {
    out.push_back('/');
  }
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) {
      out.push_back('/');
    }
    out.append(parts[i]);
  }
  return out;
}

struct ToolCallMeta {
  std::string_view name{};
  std::string target_path{};
};

std::unordered_map<std::string_view, ToolCallMeta> BuildToolCallMetaById(
    std::span<const pike::ai::ModelMessage> messages) {
  std::unordered_map<std::string_view, ToolCallMeta> meta_by_id;
  for (const pike::ai::ModelMessage& msg : messages) {
    if (msg.role != pike::ai::MessageRole::kAssistant) {
      continue;
    }
    for (const pike::ai::AssistantBlock& blk : msg.blocks) {
      if (const auto* tu = std::get_if<pike::ai::ToolUseBlock>(&blk)) {
        if (tu->id.empty() || tu->name.empty()) {
          continue;
        }
        ToolCallMeta meta{.name = tu->name};
        if ((tu->name == "read" || tu->name == "edit" || tu->name == "write") &&
            !tu->input_json.empty()) {
          if (const auto doc = pike::json::ParseDoc(tu->input_json);
              doc && doc->Root().IsObject()) {
            if (const auto path = doc->Root().GetString("path");
                path && !path->empty()) {
              meta.target_path = NormalizeLexicalPath(*path);
            }
          }
        }
        meta_by_id.emplace(tu->id, std::move(meta));
      }
    }
  }
  return meta_by_id;
}

bool IsToolResultError(const pike::ai::ModelMessage& msg) noexcept {
  std::string_view text = msg.content;
  if (text.empty()) {
    for (const pike::ai::ContentBlock& blk : msg.content_blocks) {
      if (const auto* tb = std::get_if<pike::ai::TextBlock>(&blk)) {
        text = tb->text;
        break;
      }
    }
  }
  return text.starts_with("Error[") || text.starts_with("Error:") ||
         text.starts_with("error:") || text.starts_with("Could not find ") ||
         text.starts_with("Found ") || text.starts_with("cannot ");
}

std::string FormatMaskedToolOutput(std::string_view tool_name,
                                   std::size_t bytes, std::size_t lines) {
  const std::string_view effective_name =
      tool_name.empty() ? std::string_view{"tool"} : tool_name;
  std::string out;
  out.reserve(kMaskedToolOutputPrefix.size() + effective_name.size() + 32U +
              kMaskedToolOutputSuffix.size());
  out.append(kMaskedToolOutputPrefix);
  out.append(effective_name);
  out.append(" (");
  out.append(std::to_string(bytes));
  out.append(" bytes, ");
  out.append(std::to_string(lines));
  out.append(" lines)");
  out.append(kMaskedToolOutputSuffix);
  return out;
}

std::string FormatSupersededReadOutput(std::string_view target_path,
                                       std::size_t bytes) {
  std::string out;
  out.reserve(kSupersededReadPrefix.size() + target_path.size() + 24U +
              kSupersededReadSuffix.size());
  out.append(kSupersededReadPrefix);
  out.append(target_path);
  out.append(" (");
  out.append(std::to_string(bytes));
  out.append(" bytes)");
  out.append(kSupersededReadSuffix);
  return out;
}

bool ContainsBashErrorMarker(std::string_view line) noexcept {
  constexpr std::array<std::string_view, 8> kErrorMarkers{
      "error:",         "ERROR:",    "FAILED", "FAIL:",
      "AssertionError", "Traceback", "panic:", "undefined reference",
  };
  for (const std::string_view marker : kErrorMarkers) {
    if (line.find(marker) != std::string_view::npos) {
      return true;
    }
  }
  return false;
}

bool HasNonWhitespace(std::string_view line) noexcept {
  for (const char c : line) {
    if (std::isspace(static_cast<unsigned char>(c)) == 0) {
      return true;
    }
  }
  return false;
}

std::string FormatSupersededBashOutput(std::string_view text, std::size_t bytes,
                                       std::size_t lines) {
  std::string_view first_line{};
  std::size_t first_line_idx = std::numeric_limits<std::size_t>::max();
  std::string_view error_line{};

  std::size_t pos = 0;
  std::size_t line_idx = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    std::string_view line = (nl == std::string_view::npos)
                                ? text.substr(pos)
                                : text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (first_line_idx == std::numeric_limits<std::size_t>::max() &&
        HasNonWhitespace(line)) {
      first_line = line;
      first_line_idx = line_idx;
    } else if (error_line.empty() && line_idx != first_line_idx &&
               ContainsBashErrorMarker(line)) {
      error_line = line;
    }
    if (first_line_idx != std::numeric_limits<std::size_t>::max() &&
        !error_line.empty()) {
      break;
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
    ++line_idx;
  }

  const std::string suffix = "\n[... stale bash output (" +
                             std::to_string(bytes) + " bytes, " +
                             std::to_string(lines) + " lines) pruned ...]";
  std::string body;
  if (!first_line.empty()) {
    body = TruncateUtf8(first_line, kMaxBashFirstLineBytes);
  }
  if (!error_line.empty()) {
    std::string err = TruncateUtf8(error_line, kMaxBashErrorLineBytes);
    if (!body.empty()) {
      body.push_back('\n');
    }
    body += err;
  }

  if (body.empty()) {
    return suffix.substr(1);
  }
  if (body.size() + suffix.size() > kMaxBashSummaryBytes) {
    if (suffix.size() < kMaxBashSummaryBytes) {
      body = TruncateUtf8(body, kMaxBashSummaryBytes - suffix.size());
    } else {
      body.clear();
    }
  }
  if (body.empty()) {
    return suffix.substr(1);
  }
  return body + suffix;
}

struct EpochMaskBounds {
  std::size_t cutoff{0};
  std::size_t observe_limit{0};
};

EpochMaskBounds ResolveEpochMaskBounds(
    std::span<const pike::ai::ModelMessage> messages,
    std::size_t keep_recent_turns, std::size_t epoch_step_turns) noexcept {
  if (keep_recent_turns == 0 && epoch_step_turns <= 1) {
    return {.cutoff = messages.size(), .observe_limit = messages.size()};
  }
  std::size_t total_assistant = 0;
  for (const pike::ai::ModelMessage& msg : messages) {
    if (msg.role == pike::ai::MessageRole::kAssistant) {
      ++total_assistant;
    }
  }
  if (total_assistant <= keep_recent_turns) {
    return {};
  }
  const std::size_t eligible_turns = total_assistant - keep_recent_turns;
  const std::size_t quantized_turns =
      (epoch_step_turns > 1)
          ? ((eligible_turns / epoch_step_turns) * epoch_step_turns)
          : eligible_turns;
  if (quantized_turns == 0) {
    return {};
  }
  const std::size_t epoch_total_turns = quantized_turns + keep_recent_turns;
  EpochMaskBounds bounds{.cutoff = messages.size(),
                         .observe_limit = messages.size()};
  std::size_t assistant_seen = 0;
  for (std::size_t i = 0; i < messages.size(); ++i) {
    if (messages[i].role == pike::ai::MessageRole::kAssistant) {
      if (assistant_seen == quantized_turns) {
        bounds.cutoff = i;
      }
      if (assistant_seen == epoch_total_turns) {
        bounds.observe_limit = i;
        break;
      }
      ++assistant_seen;
    }
  }
  return bounds;
}

struct PendingToolMask {
  std::size_t msg_idx{0};
  std::size_t orig_bytes{0};
  std::string replacement{};
  bool use_content_blocks{false};
  bool has_media_block{false};
};

struct ExtractedToolText {
  std::string_view text_view{};
  std::string joined_storage{};
  std::size_t orig_bytes{0};
  std::size_t orig_lines{0};
  bool use_content_blocks{false};
  bool has_media_block{false};
  bool already_masked{false};
};

ExtractedToolText ExtractUnmaskedToolText(const pike::ai::ModelMessage& msg) {
  ExtractedToolText out{};
  if (!msg.content_blocks.empty()) {
    std::size_t text_block_count = 0;
    std::string_view single_text{};
    for (const pike::ai::ContentBlock& blk : msg.content_blocks) {
      if (const auto* tb = std::get_if<pike::ai::TextBlock>(&blk)) {
        ++text_block_count;
        single_text = tb->text;
        out.orig_bytes += tb->text.size();
        out.orig_lines += CountTextLines(tb->text);
      } else {
        out.has_media_block = true;
      }
    }
    if (text_block_count > 0U) {
      if (text_block_count == 1U && IsMaskedToolOutput(single_text)) {
        out.already_masked = true;
        return out;
      }
      out.use_content_blocks = true;
      if (text_block_count == 1U) {
        out.text_view = single_text;
      } else {
        out.joined_storage.reserve(out.orig_bytes);
        for (const pike::ai::ContentBlock& blk : msg.content_blocks) {
          if (const auto* tb = std::get_if<pike::ai::TextBlock>(&blk)) {
            out.joined_storage += tb->text;
          }
        }
        out.text_view = out.joined_storage;
      }
      return out;
    }
  }
  if (IsMaskedToolOutput(msg.content)) {
    out.already_masked = true;
    return out;
  }
  out.orig_bytes = msg.content.size();
  out.orig_lines = CountTextLines(msg.content);
  out.text_view = msg.content;
  return out;
}

struct SupersessionIndex {
  std::unordered_map<std::string_view, std::size_t> last_mutation_msg_idx{};
  std::optional<std::size_t> last_bash_msg_idx{};
};

SupersessionIndex BuildSupersessionIndex(
    std::span<const pike::ai::ModelMessage> messages,
    const std::unordered_map<std::string_view, ToolCallMeta>& meta_by_id) {
  SupersessionIndex idx{};
  for (std::size_t i = 0; i < messages.size(); ++i) {
    const pike::ai::ModelMessage& msg = messages[i];
    if (msg.role != pike::ai::MessageRole::kTool || msg.tool_call_id.empty()) {
      continue;
    }
    const auto it = meta_by_id.find(msg.tool_call_id);
    if (it == meta_by_id.end()) {
      continue;
    }
    const ToolCallMeta& meta = it->second;
    if (meta.name == "bash") {
      idx.last_bash_msg_idx = i;
    } else if ((meta.name == "edit" || meta.name == "write") &&
               !meta.target_path.empty() && !IsToolResultError(msg)) {
      auto& slot = idx.last_mutation_msg_idx[meta.target_path];
      slot = std::max(slot, i);
    }
  }
  return idx;
}

void ApplyPendingToolMask(pike::ai::ModelMessage& msg,
                          PendingToolMask& pending) {
  if (!pending.use_content_blocks) {
    msg.content = std::move(pending.replacement);
    return;
  }
  msg.content = pending.replacement;
  if (!pending.has_media_block) {
    msg.content_blocks.clear();
    return;
  }
  std::vector<pike::ai::ContentBlock> updated;
  updated.reserve(msg.content_blocks.size());
  bool placed_placeholder = false;
  for (pike::ai::ContentBlock& blk : msg.content_blocks) {
    if (std::holds_alternative<pike::ai::TextBlock>(blk)) {
      if (!placed_placeholder) {
        updated.push_back(
            pike::ai::TextBlock{.text = std::move(pending.replacement)});
        placed_placeholder = true;
      }
    } else {
      updated.push_back(std::move(blk));
    }
  }
  msg.content_blocks = std::move(updated);
}

}  // namespace ctx_detail

// ---- Observation masking ----------------------------------------------------

bool ShouldMaskObservations(std::size_t estimated_tokens,
                            std::size_t context_window_tokens,
                            const ObservationMaskingConfig& config) noexcept {
  if (!config.enabled) {
    return false;
  }
  if (config.soft_trigger_tokens > 0 &&
      estimated_tokens >= config.soft_trigger_tokens) {
    return true;
  }
  if (context_window_tokens > 0 && config.trigger_ratio > 0.0) {
    const double watermark =
        config.trigger_ratio * static_cast<double>(context_window_tokens);
    if (static_cast<double>(estimated_tokens) >= watermark) {
      return true;
    }
  }
  return false;
}

ObservationMaskingResult MaskStaleToolOutputs(
    pike::ai::InferenceRequest& request, const ObservationMaskingConfig& config,
    std::size_t context_window_tokens,
    std::optional<std::size_t> estimated_tokens,
    std::optional<bool> active_override) {
  ObservationMaskingResult result{};
  bool active = false;
  if (active_override.has_value()) {
    active = *active_override;
  } else if (config.enabled &&
             (config.soft_trigger_tokens > 0 ||
              (context_window_tokens > 0 && config.trigger_ratio > 0.0))) {
    const std::size_t tokens =
        estimated_tokens.has_value()
            ? *estimated_tokens
            : ctx_detail::EstimateRequestTokensImpl(request);
    active = ShouldMaskObservations(tokens, context_window_tokens, config);
  }
  if (!active) {
    return result;
  }

  const auto bounds = ctx_detail::ResolveEpochMaskBounds(
      request.messages, config.keep_recent_turns, config.epoch_step_turns);
  const std::size_t cutoff = bounds.cutoff;
  if (cutoff == 0) {
    return result;
  }

  const auto observed =
      std::span<const pike::ai::ModelMessage>{request.messages}.subspan(
          0, bounds.observe_limit);
  const auto meta_by_id = ctx_detail::BuildToolCallMetaById(observed);
  const auto supersession =
      ctx_detail::BuildSupersessionIndex(observed, meta_by_id);

  std::vector<ctx_detail::PendingToolMask> pending;
  std::size_t total_saved_bytes = 0;

  for (std::size_t i = 0; i < cutoff; ++i) {
    const pike::ai::ModelMessage& msg = request.messages[i];
    if (msg.role != pike::ai::MessageRole::kTool) {
      continue;
    }

    std::string_view tool_name = "tool";
    std::string_view target_path{};
    if (const auto it = meta_by_id.find(msg.tool_call_id);
        !msg.tool_call_id.empty() && it != meta_by_id.end()) {
      tool_name = it->second.name;
      target_path = it->second.target_path;
    }

    const auto extracted = ctx_detail::ExtractUnmaskedToolText(msg);
    if (extracted.already_masked) {
      continue;
    }

    std::string replacement;
    if (tool_name == "read" && !target_path.empty() &&
        extracted.orig_bytes >= config.min_superseded_read_bytes) {
      if (const auto it = supersession.last_mutation_msg_idx.find(target_path);
          it != supersession.last_mutation_msg_idx.end() && it->second > i) {
        replacement = ctx_detail::FormatSupersededReadOutput(
            target_path, extracted.orig_bytes);
      }
    }
    if (replacement.empty() && tool_name == "bash" &&
        supersession.last_bash_msg_idx.has_value() &&
        *supersession.last_bash_msg_idx > i &&
        extracted.orig_bytes >= config.min_superseded_bash_bytes) {
      replacement = ctx_detail::FormatSupersededBashOutput(
          extracted.text_view, extracted.orig_bytes, extracted.orig_lines);
    }
    if (replacement.empty() && extracted.orig_bytes >= config.min_mask_bytes) {
      replacement = ctx_detail::FormatMaskedToolOutput(
          tool_name, extracted.orig_bytes, extracted.orig_lines);
    }

    if (replacement.empty() || replacement.size() >= extracted.orig_bytes) {
      continue;
    }

    total_saved_bytes += (extracted.orig_bytes - replacement.size());
    pending.push_back(ctx_detail::PendingToolMask{
        .msg_idx = i,
        .orig_bytes = extracted.orig_bytes,
        .replacement = std::move(replacement),
        .use_content_blocks = extracted.use_content_blocks,
        .has_media_block = extracted.has_media_block,
    });
  }

  if (!active_override.has_value() && config.min_batch_saved_bytes > 0 &&
      total_saved_bytes < config.min_batch_saved_bytes) {
    return ObservationMaskingResult{.active = false};
  }

  result.active = true;
  for (ctx_detail::PendingToolMask& item : pending) {
    result.bytes_before += item.orig_bytes;
    result.bytes_after += item.replacement.size();
    ++result.masked_count;
    ctx_detail::ApplyPendingToolMask(request.messages[item.msg_idx], item);
  }
  return result;
}

// ---- ContextCompiler --------------------------------------------------------

pike::ai::InferenceRequest ContextCompiler::Compile(
    std::string_view system_prompt, std::span<const ConversationRecord> records,
    std::string_view model, const Options& options) const {
  std::vector<detail::LineageEntry> entries;
  entries.reserve(records.size());
  for (const ConversationRecord& rec : records) {
    entries.push_back({.record_id = {}, .record = &rec});
  }
  return ctx_detail::CompileEntries(system_prompt, model, entries, options);
}

pike::ai::InferenceRequest ContextCompiler::Compile(
    std::string_view system_prompt, const ConversationHistory& history,
    std::string_view model, const Options& options) const {
  Options effective = options;
  if (effective.session_id.empty() && !history.session_id().empty()) {
    effective.session_id = std::string{history.session_id()};
  }
  return ctx_detail::CompileEntries(
      system_prompt, model, detail::CollectLineageEntries(history), effective);
}

// ---- ContextCompaction ------------------------------------------------------

ContextCompaction::ContextCompaction(CompactionConfig config)
    : config_(std::move(config)) {
  config_.max_tool_result_bytes =
      std::max<std::size_t>(1, config_.max_tool_result_bytes);
}

pike::Task<Result<std::optional<CompactionBoundaryRecord>>>
ContextCompaction::Compact(const ConversationHistory& history,
                           pike::ai::ModelRuntime::InferenceView inference,
                           CompactionRequest request,
                           pike::CancelToken token) const {
  return ctx_detail::CompactTask(config_, history, inference,
                                 std::move(request), std::move(token));
}

pike::Task<Result<std::optional<BranchSummaryResult>>>
ContextCompaction::SummarizeBranch(
    const ConversationHistory& history,
    pike::ai::ModelRuntime::InferenceView inference,
    BranchSummaryRequest request, pike::CancelToken token) const {
  return ctx_detail::SummarizeBranchTask(config_, history, inference,
                                         std::move(request), std::move(token));
}

std::size_t ContextCompaction::EstimateRequestTokens(
    const pike::ai::InferenceRequest& request) const {
  return ctx_detail::EstimateRequestTokensImpl(request);
}

std::size_t ContextCompaction::EstimateContextTokens(
    const ConversationHistory& history,
    std::span<const ConversationRecord> trailing_records,
    const pike::ai::InferenceRequest& fallback_request) const {
  auto entries = detail::CollectLineageEntries(history);
  entries.reserve(entries.size() + trailing_records.size());
  for (const ConversationRecord& rec : trailing_records) {
    entries.push_back({.record_id = {}, .record = &rec});
  }
  const detail::ActiveWindow window = detail::ResolveActiveWindow(entries);
  if (const auto anchored =
          ctx_detail::EstimateAnchoredContextTokens(entries, window)) {
    return *anchored;
  }
  return EstimateRequestTokens(fallback_request);
}

bool ContextCompaction::ProactiveEnabled() const noexcept {
  return config_.enabled && config_.context_window_tokens > 0 &&
         config_.context_window_tokens > config_.reserve_tokens;
}

std::size_t ContextCompaction::ContextTokenLimit() const noexcept {
  return ProactiveEnabled()
             ? (config_.context_window_tokens - config_.reserve_tokens)
             : 0;
}

bool ContextCompaction::ShouldCompact(
    std::size_t estimated_tokens) const noexcept {
  const std::size_t limit = ContextTokenLimit();
  return limit > 0 && estimated_tokens > limit;
}

bool ContextCompaction::ShouldCompact(
    const ConversationHistory& history,
    std::span<const ConversationRecord> trailing_records,
    const pike::ai::InferenceRequest& fallback_request) const {
  return ProactiveEnabled() &&
         ShouldCompact(EstimateContextTokens(history, trailing_records,
                                             fallback_request));
}

// ---- RunCompactionCommit ----------------------------------------------------

namespace pre_compact_hook_detail {

std::string_view HookTriggerForReason(std::string_view reason) noexcept {
  if (reason == "manual") return "manual";
  if (reason == "threshold" || reason == "proactive") return "proactive";
  return "overflow";
}

bool ShouldRunHooks(const CompactionRunSpec& spec) {
  if (spec.hook_runner == nullptr || spec.active_hooks == nullptr ||
      spec.active_hooks->pre_compact.empty() ||
      pike::tools::HookRunner::HooksDisabledByDepth()) {
    return false;
  }
  const std::string_view hook_trigger = HookTriggerForReason(spec.reason);
  for (const auto& def : spec.active_hooks->pre_compact) {
    if (def.Matches(hook_trigger)) return true;
  }
  return false;
}

void AppendAdditionalContext(
    CompactionRunSpec& spec,
    const std::vector<pike::tools::HookRunOutcome>& outcomes) {
  bool any_context = false;
  for (const auto& o : outcomes) {
    if (!o.additional_context.empty()) {
      any_context = true;
      break;
    }
  }
  if (!any_context) return;

  std::string artifacts_dir;
  if (auto state_dir = pike::config::ResolveStateDir(); state_dir.has_value()) {
    artifacts_dir = pike::config::ArtifactsDir(*state_dir);
  }
  pike::tools::HookOutputSpillContext spill{};
  spill.artifacts_dir = std::move(artifacts_dir);
  spill.cwd = spec.hook_context.cwd;
  spill.session_id = spec.hook_context.session_id;
  spill.label = "pre_compact";

  std::string joined;
  for (const auto& o : outcomes) {
    if (o.additional_context.empty()) continue;
    const std::string piece = pike::tools::BudgetHookAdditionalContext(
        o.additional_context, o.additional_context_limit, spill);
    if (piece.empty()) continue;
    if (!joined.empty()) joined += "\n\n";
    joined += piece;
  }
  const std::string block = pike::tools::WrapHookContextBlock(joined);
  if (block.empty()) return;
  if (!spec.custom_instructions.empty()) spec.custom_instructions += "\n\n";
  spec.custom_instructions += block;
}

pike::Task<pike::Status> RunHooks(CompactionRunSpec& spec,
                                  pike::CancelToken token) {
  if (!ShouldRunHooks(spec)) {
    co_return pike::Ok();
  }
  const std::string hook_trigger{HookTriggerForReason(spec.reason)};
  pike::tools::HookRunRequest req{};
  req.event_kind = pike::tools::HookEventKind::kPreCompact;
  req.hooks = spec.active_hooks->pre_compact;
  req.matcher_subject = hook_trigger;
  req.context = spec.hook_context;
  req.write_event_fields = [hook_trigger](pike::json::Writer& w) {
    w.Field("trigger", hook_trigger);
  };
  req.default_sandbox = spec.active_hooks->sandbox;
  req.sandbox_writable_roots = spec.hook_sandbox_writable_roots;
  req.cancel_token = token;
  // Never stop early on a decision: `pre_compact` hooks all run sequentially
  // and `deny` is already normalized to a non-blocking warning by the runner.

  const auto summary = co_await spec.hook_runner->RunSync(std::move(req));
  if (summary.cancelled || token.IsCancelled()) {
    co_return pike::Fail(pike::ErrorCode::kCancelled, "compaction cancelled");
  }
  AppendAdditionalContext(spec, summary.outcomes);
  co_return pike::Ok();
}

}  // namespace pre_compact_hook_detail

pike::Task<pike::Result<bool>> RunCompactionCommit(
    CompactionConfig config, const ConversationHistory& history,
    pike::ai::ModelRuntime::InferenceView inference, CompactionRunSpec spec,
    std::function<bool()> is_active,
    std::move_only_function<pike::Status(ConversationRecord)> commit,
    std::function<void(ReadModelPatchPayload)> publish,
    pike::CancelToken token) {
  const ContextCompaction compaction{config};
  const std::string model_name = spec.model;
  const std::string system_prompt = spec.system_prompt;
  const auto fallback_tools = spec.fallback_tools;
  const std::string reason = spec.reason;
  const std::string trigger{CompactionTriggerForReason(reason)};
  const bool will_retry = spec.will_retry_on_success;
  std::string empty_err = std::move(spec.nothing_to_compact_error);

  auto publish_fail = [&](bool aborted, std::string msg) {
    publish(CompactionCompleted{
        .status = "failed",
        .trigger = trigger,
        .aborted = aborted,
        .error = msg,
    });
    if (is_active && !is_active()) {
      return;
    }
    publish(CompactionFinished{.reason = reason,
                               .success = false,
                               .aborted = aborted,
                               .will_retry = false,
                               .error_message = std::move(msg)});
  };

  if (!token.IsCancelled()) {
    pike::Status hook_st =
        co_await pre_compact_hook_detail::RunHooks(spec, token);
    if (is_active && !is_active()) {
      co_return false;
    }
    if (!hook_st.has_value()) {
      publish_fail(hook_st.error().code == pike::ErrorCode::kCancelled,
                   hook_st.error().message);
      co_return pike::Fail(hook_st.error().code, hook_st.error().message);
    }
  }

  auto boundary = co_await compaction.Compact(
      history, inference,
      {.provider = std::move(spec.provider),
       .model = std::move(spec.model),
       .system_prompt = system_prompt,
       .fallback_tools = fallback_tools,
       .custom_instructions = std::move(spec.custom_instructions),
       .force = spec.force,
       .loop = spec.loop,
       .retry_policy = std::move(spec.retry_policy)},
      token);
  if (is_active && !is_active()) {
    co_return false;
  }
  if (!boundary.has_value()) {
    publish_fail(boundary.error().code == pike::ErrorCode::kCancelled,
                 boundary.error().message);
    co_return std::unexpected(std::move(boundary.error()));
  }
  // Bind a local so the guard and the dereference name the same object:
  // clang-tidy-19's bugprone-unchecked-optional-access cannot track nested
  // optional<expected<T>> indirection through **.
  auto& boundary_value = *boundary;
  if (!boundary_value.has_value()) {
    if (!empty_err.empty()) {
      publish_fail(false, empty_err);
      co_return pike::Fail(pike::ErrorCode::kInvalidArgument,
                           std::move(empty_err));
    }
    const auto active_entries = detail::CollectLineageEntries(history);
    std::size_t kept_count = 0;
    std::int64_t current_tokens = 0;
    if (!active_entries.empty()) {
      const detail::ActiveWindow window =
          detail::ResolveActiveWindow(active_entries);
      kept_count = active_entries.size() - window.span_start;
      const ContextCompiler compiler;
      current_tokens =
          static_cast<std::int64_t>(compaction.EstimateRequestTokens(
              compiler.Compile(system_prompt, history, model_name,
                               {.fallback_tools = fallback_tools})));
    }
    publish(CompactionCompleted{
        .status = "noop",
        .trigger = trigger,
        .before_tokens = current_tokens,
        .after_tokens = current_tokens,
        .summary = {},
        .compacted_record_count = 0,
        .kept_record_count = kept_count,
    });
    if (is_active && !is_active()) {
      co_return false;
    }
    publish(CompactionFinished{
        .reason = reason,
        .success = true,
        .aborted = false,
        .will_retry = false,
        .tokens_before = current_tokens,
        .estimated_tokens_after = current_tokens,
    });
    co_return false;
  }

  CompactionBoundaryRecord rec = std::move(*boundary_value);
  const std::size_t compacted_count = rec.compacted_record_count;
  const std::size_t kept_count = rec.kept_record_count;
  CompactionFinished finished{
      .reason = reason,
      .success = true,
      .aborted = false,
      .will_retry = will_retry,
      .summary = rec.summary,
      .first_kept_record_id = rec.first_kept_record_id,
      .tokens_before = rec.tokens_before,
      .usage = rec.usage,
      .details_json = rec.details_json,
  };
  const pike::Status committed = commit(ConversationRecord{std::move(rec)});
  if (is_active && !is_active()) {
    co_return committed.has_value()
        ? pike::Result<bool>{false}
        : pike::Result<bool>{std::unexpected(committed.error())};
  }
  if (!committed.has_value()) {
    publish_fail(false, committed.error().message);
    co_return std::unexpected(committed.error());
  }

  const ContextCompiler compiler;
  const std::int64_t after_tokens =
      static_cast<std::int64_t>(compaction.EstimateRequestTokens(
          compiler.Compile(system_prompt, history, model_name,
                           {.fallback_tools = fallback_tools})));
  finished.estimated_tokens_after = after_tokens;
  publish(CompactionCompleted{
      .status = "completed",
      .trigger = trigger,
      .before_tokens = finished.tokens_before,
      .after_tokens = after_tokens,
      .summary = finished.summary,
      .compacted_record_count = compacted_count,
      .kept_record_count = kept_count,
      .first_kept_record_id = finished.first_kept_record_id,
  });
  if (is_active && !is_active()) {
    co_return true;
  }
  publish(std::move(finished));
  co_return true;
}

}  // namespace pike::session
