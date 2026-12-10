#include "SessionInternal.hpp"

#include "pike/support/Overloaded.hpp"
#include "pike/support/Sha256.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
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
    msg.blocks.push_back(pike::ai::ToolUseBlock{
        .id = call.id, .name = call.name, .input_json = call.arguments});
  }
  return msg;
}

pike::ai::ModelMessage CompileRecord(const ConversationRecord& record) {
  pike::ai::ModelMessage msg;
  std::visit(
      pike::Overloaded{
          [&](const UserPromptRecord& r) {
            msg.role = pike::ai::MessageRole::kUser;
            msg.content = r.text;
            msg.content_blocks = r.content_blocks;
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
    std::string_view system, const std::vector<pike::ai::ToolSchema>& tools) {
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
  std::unordered_set<std::string> active_tools;
  auto append_tools = [&](const std::vector<pike::ai::ToolSchema>& tools) {
    for (const pike::ai::ToolSchema& t : tools) {
      if (!t.name.empty() && active_tools.insert(t.name).second) {
        req.tools.push_back(t);
      }
    }
  };
  if (genesis != nullptr) {
    req.system = genesis->frozen_system_prompt;
    append_tools(genesis->frozen_tools);
  } else {
    req.system.assign(system_prompt.data(), system_prompt.size());
    append_tools(options.fallback_tools);
  }

  const std::size_t count = entries.size();
  const detail::ActiveWindow window = detail::ResolveActiveWindow(entries);
  const bool has_boundary = window.last_boundary < count;
  req.messages.reserve((has_boundary ? 1 : 0) + (count - window.span_start));
  if (has_boundary) {
    req.messages.push_back(
        CompileRecord(*entries[window.last_boundary].record));
  }

  bool saw_elided_assistant = false;
  for (std::size_t i = window.span_start; i < count; ++i) {
    const ConversationRecord& rec = *entries[i].record;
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
    pike::ai::ModelMessage compiled = CompileRecord(rec);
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
    "The conversation ends in the middle of a user turn. Keep the original "
    "request and the progress made before the cut, because the later messages "
    "in that turn are retained verbatim after the summary.";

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

struct CompactionPlan {
  std::size_t compacted_record_count{0};
  std::size_t kept_record_count{0};
  std::string first_kept_record_id{};
  std::int64_t tokens_before{0};
  std::string transcript_digest{};
  std::string fallback_summary{};
  std::string previous_summary{};
  std::string custom_instructions{};
  std::size_t max_summary_tokens{2048};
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

bool StartsTurn(const ConversationRecord& record) noexcept {
  if (const auto* bash = std::get_if<UserBashRecord>(&record)) {
    return !bash->exclude_from_context;
  }
  return std::holds_alternative<UserPromptRecord>(record) ||
         std::holds_alternative<ContextHandoffRecord>(record) ||
         std::holds_alternative<CustomMessageRecord>(record) ||
         std::holds_alternative<BranchSummaryRecord>(record) ||
         std::holds_alternative<CompactionBoundaryRecord>(record);
}

std::string RenderRecord(const ConversationRecord& record,
                         std::size_t max_record_bytes,
                         bool include_runtime_and_tools) {
  std::string text;
  std::visit(
      pike::Overloaded{
          [&](const UserPromptRecord& v) {
            text = "User: ";
            if (!v.text.empty()) {
              text += v.text;
            } else {
              for (const pike::ai::ContentBlock& blk : v.content_blocks) {
                if (const auto* tb = std::get_if<pike::ai::TextBlock>(&blk)) {
                  text += tb->text;
                }
              }
            }
          },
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
            text = "Tool result " + v.tool_name +
                   (v.success ? " (ok): " : " (error): ") + v.content;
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
  return TruncateUtf8(text, max_record_bytes);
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
        std::visit(pike::Overloaded{
                       [&](const pike::ai::TextBlock& v) {
                         has_text = true;
                         total += EstimateTextTokens(v.text);
                       },
                       [&](const pike::ai::ImageBlock&) {
                         total += kEstimatedTokensPerImage;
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
  std::size_t total = EstimateTextTokens(
      RenderRecord(record, std::numeric_limits<std::size_t>::max(), true));
  if (const auto* user = std::get_if<UserPromptRecord>(&record)) {
    total += CountImageTokens(user->content_blocks);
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

std::string AssembleBoundedDigest(std::span<const std::string> rendered,
                                  const CompactionConfig& config,
                                  std::size_t token_budget = 0) {
  if (rendered.empty()) {
    return {};
  }
  constexpr std::string_view kOmittedMarker = "[Earlier records omitted]\n";
  const std::size_t byte_budget =
      config.max_digest_bytes > kOmittedMarker.size()
          ? config.max_digest_bytes - kOmittedMarker.size()
          : 0;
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
                                    ? std::min(byte_budget, token_budget * 4)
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
  return TruncateUtf8(digest, config.max_digest_bytes);
}

std::string BuildFallbackSummary(std::string_view label, std::size_t count,
                                 std::string_view digest,
                                 std::size_t max_summary_bytes) {
  std::string fallback = std::string{label} + std::to_string(count) +
                         (count == 1 ? " record." : " records.");
  if (!digest.empty()) {
    fallback += "\n";
    fallback += digest;
  }
  return TruncateUtf8(fallback, max_summary_bytes);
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

  std::vector<std::string> rendered;
  rendered.reserve(cut - window.span_start);
  for (std::size_t i = window.span_start; i < cut; ++i) {
    if (detail::IsVisibleContent(*entries[i].record)) {
      rendered.push_back(
          RenderRecord(*entries[i].record, config.max_record_bytes, true));
    }
  }
  if (rendered.empty()) {
    return std::optional<CompactionPlan>{std::nullopt};
  }

  CompactionPlan plan;
  plan.compacted_record_count = rendered.size();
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
  if (cut < count && !StartsTurn(*entries[cut].record)) {
    for (std::size_t i = cut; i > window.span_start; --i) {
      if (StartsTurn(*entries[i - 1].record)) {
        plan.is_split_turn = true;
        break;
      }
    }
  }
  plan.max_summary_tokens =
      std::max<std::size_t>(256, config.max_summary_bytes / 4);
  plan.transcript_digest = AssembleBoundedDigest(rendered, config);
  plan.fallback_summary = BuildFallbackSummary(
      "Context compacted after ", plan.compacted_record_count,
      plan.transcript_digest, config.max_summary_bytes);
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

  std::vector<std::string> rendered;
  for (std::size_t i = start_idx; i < old_lineage.size(); ++i) {
    if (old_lineage[i] == nullptr || !old_lineage[i]->record) {
      continue;
    }
    if (std::string line = RenderRecord(*old_lineage[i]->record,
                                        config.max_record_bytes, false);
        !line.empty()) {
      rendered.push_back(std::move(line));
    }
  }
  if (rendered.empty()) {
    return std::nullopt;
  }
  const std::size_t ctx_win =
      config.context_window_tokens > 0 ? config.context_window_tokens : 128000;
  const std::size_t token_budget = ctx_win > request.reserve_tokens
                                       ? ctx_win - request.reserve_tokens
                                       : 1024;
  CompactionPlan plan;
  plan.compacted_record_count = rendered.size();
  plan.custom_instructions = request.custom_instructions;
  plan.max_summary_tokens =
      std::max<std::size_t>(256, config.max_summary_bytes / 4);
  plan.transcript_digest =
      AssembleBoundedDigest(rendered, config, token_budget);
  plan.fallback_summary = BuildFallbackSummary(
      "Abandoned branch summary after ", plan.compacted_record_count,
      plan.transcript_digest, config.max_summary_bytes);
  return plan;
}

pike::ai::InferenceRequest BuildSummaryInferenceRequest(
    std::string_view model, std::string_view system_prompt,
    std::string user_prompt, std::size_t max_summary_tokens) {
  pike::ai::InferenceRequest req;
  req.model.assign(model.data(), model.size());
  req.system.assign(system_prompt.data(), system_prompt.size());
  req.cache.retention = pike::ai::CacheRetention::kNone;
  req.messages.push_back({.role = pike::ai::MessageRole::kUser,
                          .content = std::move(user_prompt)});
  req.sampling.max_tokens = static_cast<std::int32_t>(std::min<std::size_t>(
      std::max<std::size_t>(256, max_summary_tokens),
      static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())));
  return req;
}

struct StreamedSummary {
  std::string text{};
  std::optional<pike::ai::TokenUsage> usage{};
};

pike::Task<Result<StreamedSummary>> StreamSummary(
    pike::ai::ModelRuntime::InferenceView inference,
    pike::ai::InferenceRequest request, pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return Fail(ErrorCode::kCancelled, "summarization cancelled");
  }
  StreamedSummary out{};
  bool saw_tool_call = false;
  const pike::Status status = co_await inference.Stream(
      std::move(request),
      [&out, &saw_tool_call](const pike::ai::StreamEvent& event) {
        std::visit(
            pike::Overloaded{
                [&](const pike::ai::TextDelta& item) { out.text += item.text; },
                [&](const pike::ai::TokenUsage& item) { out.usage = item; },
                [&](const pike::ai::ToolCallDelta&) { saw_tool_call = true; },
                [&](const pike::ai::ToolCall&) { saw_tool_call = true; },
                [&](const pike::ai::StreamFinished& item) {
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
    co_return Fail(ErrorCode::kCancelled, "summarization cancelled");
  }
  if (!status.has_value()) {
    co_return std::unexpected(status.error());
  }
  if (saw_tool_call) {
    out.text.clear();
  }
  co_return out;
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
  if (plan.is_split_turn) {
    prompt += "\n";
    prompt += kTurnPrefixPrompt;
    prompt += "\n";
  }
  if (!plan.custom_instructions.empty()) {
    prompt +=
        "\nAdditional focus for this summary: " + plan.custom_instructions;
  }

  auto streamed = co_await StreamSummary(
      inference,
      BuildSummaryInferenceRequest(request.model, kSummarizationSystemPrompt,
                                   std::move(prompt), plan.max_summary_tokens),
      std::move(token));
  if (!streamed.has_value()) {
    co_return std::unexpected(std::move(streamed.error()));
  }
  std::string summary = TruncateUtf8(
      streamed->text.empty() ? plan.fallback_summary : streamed->text,
      config.max_summary_bytes);
  if (summary.empty()) {
    co_return Fail(ErrorCode::kInternal,
                   "context compaction produced an empty summary");
  }
  co_return std::optional<CompactionBoundaryRecord>{CompactionBoundaryRecord{
      .summary = std::move(summary),
      .compacted_record_count = plan.compacted_record_count,
      .first_kept_record_id = std::move(plan.first_kept_record_id),
      .kept_record_count = plan.kept_record_count,
      .tokens_before = plan.tokens_before,
      .usage = std::move(streamed->usage),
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
  auto streamed = co_await StreamSummary(
      inference,
      BuildSummaryInferenceRequest(request.model, kBranchSummarySystemPrompt,
                                   std::move(prompt), plan.max_summary_tokens),
      std::move(token));
  if (!streamed.has_value()) {
    co_return std::unexpected(std::move(streamed.error()));
  }
  const std::string combined =
      streamed->text.empty()
          ? plan.fallback_summary
          : (std::string{kBranchSummaryPreamble} + streamed->text);
  co_return std::optional<BranchSummaryResult>{BranchSummaryResult{
      .summary = TruncateUtf8(combined, config.max_summary_bytes),
      .usage = std::move(streamed->usage),
  }};
}

}  // namespace ctx_detail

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
  config_.max_record_bytes = std::max<std::size_t>(1, config_.max_record_bytes);
  config_.max_digest_bytes = std::max<std::size_t>(1, config_.max_digest_bytes);
  config_.max_summary_bytes =
      std::max<std::size_t>(1, config_.max_summary_bytes);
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
  const bool reemit_plan_mode = spec.reemit_active_plan_mode;
  std::string empty_err = std::move(spec.nothing_to_compact_error);

  auto boundary = co_await compaction.Compact(
      history, inference,
      {.provider = std::move(spec.provider),
       .model = std::move(spec.model),
       .system_prompt = system_prompt,
       .fallback_tools = fallback_tools,
       .custom_instructions = std::move(spec.custom_instructions),
       .force = spec.force},
      token);
  if (is_active && !is_active()) {
    co_return false;
  }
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

  if (reemit_plan_mode) {
    const pike::Status pm_committed =
        commit(ConversationRecord{MakePlanModeDeltaRecord(true)});
    if (is_active && !is_active()) {
      co_return pm_committed.has_value()
          ? pike::Result<bool>{false}
          : pike::Result<bool>{std::unexpected(pm_committed.error())};
    }
    if (!pm_committed.has_value()) {
      publish_fail(false, pm_committed.error().message);
      co_return std::unexpected(pm_committed.error());
    }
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
