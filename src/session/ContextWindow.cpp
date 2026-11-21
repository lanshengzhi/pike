#include "ContextWindow.hpp"

#include "pike/session/ConversationHistory.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <algorithm>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session::detail {

bool IsCompactionBoundary(const ConversationRecord& record) noexcept {
  return std::holds_alternative<CompactionBoundaryRecord>(record);
}

bool IsAbortedOrErrorAssistant(const ConversationRecord& record) noexcept {
  if (const auto* asst = std::get_if<AssistantTurnRecord>(&record)) {
    return asst->stop_reason == "aborted" || asst->stop_reason == "error";
  }
  return false;
}

bool IsToolResult(const ConversationRecord& record) noexcept {
  return std::holds_alternative<ToolExecutionRecord>(record);
}

bool IsVisibleContent(const ConversationRecord& record) noexcept {
  return std::visit(
      [](const auto& value) -> bool {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          return true;
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          return value.stop_reason != "aborted" && value.stop_reason != "error";
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          return true;
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          return !value.exclude_from_context;
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          return !value.summary.empty();
        } else if constexpr (std::is_same_v<T, CustomMessageRecord>) {
          return true;
        } else if constexpr (std::is_same_v<T, SystemMessageRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, CompactionBoundaryRecord> ||
                             std::is_same_v<T, ContextEditRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord> ||
                             std::is_same_v<T, CustomEntryRecord> ||
                             std::is_same_v<T, UnknownEntryRecord>) {
          return false;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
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

  // Resolve the retained suffix. A stable id wins; the pi convention
  // `firstKeptEntryId == compaction.id` explicitly means zero pre-compaction
  // entries are kept. The durable record count is the fallback for detached
  // in-memory runs, legacy boundaries, or a fork that removed the identified
  // record.
  std::size_t kept_start = window.last_boundary;
  bool resolved = false;
  if (!boundary.first_kept_record_id.empty()) {
    if (!entries[window.last_boundary].record_id.empty() &&
        boundary.first_kept_record_id ==
            entries[window.last_boundary].record_id) {
      kept_start = window.last_boundary;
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

  // Never reopen an older boundary summary inside the retained suffix: the
  // model-visible chain is always one summary followed by retained records.
  std::size_t min_start = 0;
  for (std::size_t i = window.last_boundary; i > 0; --i) {
    if (IsCompactionBoundary(*entries[i - 1].record)) {
      min_start = i;
      if (kept_start < min_start) {
        kept_start = min_start;
      }
      break;
    }
  }

  // A retained suffix must not start with an orphan tool result; walking back
  // includes the assistant tool call that produced it without crossing an
  // earlier boundary.
  while (kept_start > min_start && kept_start < window.last_boundary &&
         IsToolResult(*entries[kept_start].record)) {
    --kept_start;
  }

  window.span_start = kept_start;
  return window;
}

std::optional<SystemMessageRecord> ReplayActiveSystemMessage(
    std::span<const LineageEntry> entries, const ActiveWindow& window) {
  std::vector<std::string> content_parts;
  std::vector<std::pair<std::string, std::string>> ordered_sections;
  std::vector<pike::ai::ToolSchema> ordered_tools;
  std::int64_t first_timestamp = 0;
  bool saw_any = false;

  auto apply_system = [&](const SystemMessageRecord& msg) {
    if (!saw_any) {
      saw_any = true;
      first_timestamp = msg.timestamp_ms;
    }
    if (!msg.content.empty()) {
      content_parts.push_back(msg.content);
    }
    for (const SystemSectionDelta& delta : msg.sections) {
      if (!delta.value.has_value()) {
        ordered_sections.erase(
            std::remove_if(
                ordered_sections.begin(), ordered_sections.end(),
                [&](const auto& kv) { return kv.first == delta.name; }),
            ordered_sections.end());
      } else {
        bool updated = false;
        for (auto& kv : ordered_sections) {
          if (kv.first == delta.name) {
            kv.second = *delta.value;
            updated = true;
            break;
          }
        }
        if (!updated) {
          ordered_sections.emplace_back(delta.name, *delta.value);
        }
      }
    }
    for (const std::string& removed : msg.tools_removed) {
      ordered_tools.erase(
          std::remove_if(
              ordered_tools.begin(), ordered_tools.end(),
              [&](const pike::ai::ToolSchema& t) { return t.name == removed; }),
          ordered_tools.end());
    }
    for (const pike::ai::ToolSchema& added : msg.tools_added) {
      bool replaced = false;
      for (auto& existing : ordered_tools) {
        if (existing.name == added.name) {
          existing = added;
          replaced = true;
          break;
        }
      }
      if (!replaced) {
        ordered_tools.push_back(added);
      }
    }
  };

  const std::size_t count = entries.size();
  if (window.last_boundary < count) {
    const auto& boundary = std::get<CompactionBoundaryRecord>(
        *entries[window.last_boundary].record);
    if (boundary.system_message.has_value()) {
      apply_system(*boundary.system_message);
      // Pre-compaction system messages are already folded into
      // boundary.system_message; replay post-compaction deltas only.
      for (std::size_t i = window.last_boundary + 1; i < count; ++i) {
        if (const auto* sys =
                std::get_if<SystemMessageRecord>(entries[i].record)) {
          apply_system(*sys);
        }
      }
    } else {
      // Compaction without an embedded systemMessage snapshot preserves prior
      // incremental system deltas across the full branch lineage.
      for (std::size_t i = 0; i < count; ++i) {
        if (const auto* sys =
                std::get_if<SystemMessageRecord>(entries[i].record)) {
          apply_system(*sys);
        }
      }
    }
  } else {
    for (std::size_t i = 0; i < count; ++i) {
      if (const auto* sys =
              std::get_if<SystemMessageRecord>(entries[i].record)) {
        apply_system(*sys);
      }
    }
  }

  if (!saw_any) {
    return std::nullopt;
  }

  SystemMessageRecord result;
  for (std::size_t i = 0; i < content_parts.size(); ++i) {
    if (i > 0) {
      result.content += "\n\n";
    }
    result.content += content_parts[i];
  }
  result.sections.reserve(ordered_sections.size());
  for (auto& [name, val] : ordered_sections) {
    result.sections.push_back(
        SystemSectionDelta{.name = std::move(name), .value = std::move(val)});
  }
  result.tools_added = std::move(ordered_tools);
  result.timestamp_ms = first_timestamp;
  return result;
}

std::string RenderSystemMessageText(const SystemMessageRecord& message) {
  std::string out;
  auto append_part = [&](std::string_view part) {
    if (part.empty()) {
      return;
    }
    if (!out.empty()) {
      out += "\n\n";
    }
    out.append(part.data(), part.size());
  };
  append_part(message.content);
  for (const SystemSectionDelta& delta : message.sections) {
    if (delta.value.has_value()) {
      append_part(*delta.value);
    }
  }
  return out;
}

std::vector<LineageEntry> CollectLineageEntries(
    const ConversationHistory& history) {
  const std::vector<const HistoryEntry*> active = history.ActiveLineage();
  std::vector<LineageEntry> entries;
  entries.reserve(active.size());
  for (const HistoryEntry* entry : active) {
    entries.push_back(LineageEntry{
        .record_id = entry->id,
        .record = &entry->record,
    });
  }
  return entries;
}

}  // namespace pike::session::detail
