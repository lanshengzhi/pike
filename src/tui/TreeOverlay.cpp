#include "OverlayController.hpp"

#include "BuiltinToolCall.hpp"
#include "Completion.hpp"
#include "PromptEditor.hpp"
#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui::detail {
namespace {

constexpr int kTreeGutterWidth = 2;
constexpr int kMinVisibleAnchorContentWidth = 4;
constexpr int kMaxVisibleAnchorContentWidth = 20;
constexpr int kMinAnchorContextWidth = 2;
constexpr int kMaxAnchorContextWidth = 12;
constexpr std::size_t kMaxPreviewChars = 200;
constexpr std::size_t kMaxSearchableCopyBytes = 4096;

struct ToolCallSummary {
  std::string name{};
  std::string arguments{};
};

using pike::HasNonWhitespace;

std::string BoundedUtf8Prefix(std::string_view text, std::size_t max_bytes) {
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

std::string ExtractTextFromContentBlocks(
    const std::vector<pike::ai::ContentBlock>& blocks) {
  std::string combined;
  for (const pike::ai::ContentBlock& block : blocks) {
    if (const auto* text = std::get_if<pike::ai::TextBlock>(&block)) {
      combined += text->text;
    }
  }
  return combined;
}

bool HasImageContentBlock(const std::vector<pike::ai::ContentBlock>& blocks) {
  for (const pike::ai::ContentBlock& block : blocks) {
    if (std::holds_alternative<pike::ai::ImageBlock>(block)) {
      return true;
    }
  }
  return false;
}

std::string FormatPreviewTargetPath(const std::optional<std::string>& raw_path,
                                    std::string_view empty_fallback = {}) {
  if (raw_path.has_value() && !raw_path->empty()) {
    return SanitizeUntrustedOneLine(*raw_path);
  }
  return std::string{empty_fallback};
}

std::string FormatBoundedPreviewText(std::string_view raw,
                                     std::size_t max_bytes) {
  const std::string clean = SanitizeUntrustedOneLine(raw);
  if (clean.size() > max_bytes) {
    return BoundedUtf8Prefix(clean, max_bytes) + "...";
  }
  return clean;
}

std::string FormatToolCallPreview(std::string_view tool_name,
                                  std::string_view arguments_json) {
  const DecodedToolCall decoded =
      DecodeBuiltinToolCall(tool_name, arguments_json);
  return std::visit(
      pike::Overloaded{
          [](const ReadToolCall& call) -> std::string {
            return "[read: " + FormatPreviewTargetPath(call.path) +
                   FormatReadRange(call) + "]";
          },
          [](const WriteToolCall& call) -> std::string {
            return "[write: " + FormatPreviewTargetPath(call.path) + "]";
          },
          [](const EditToolCall& call) -> std::string {
            return "[edit: " + FormatPreviewTargetPath(call.path) + "]";
          },
          [](const BashToolCall& call) -> std::string {
            return "[bash: " +
                   FormatBoundedPreviewText(call.command.value_or(""), 50) +
                   "]";
          },
          [](const BashStopToolCall& call) -> std::string {
            const std::string id =
                SanitizeUntrustedOneLine(call.id.value_or(""));
            if (id.empty()) {
              return "[bash_stop]";
            }
            return "[bash_stop: " + id + "]";
          },
          [](const GrepToolCall& call) -> std::string {
            const std::string pat =
                SanitizeUntrustedOneLine(call.pattern.value_or(""));
            return "[grep: /" + pat + "/ in " +
                   FormatPreviewTargetPath(call.path, ".") + "]";
          },
          [](const FindToolCall& call) -> std::string {
            const std::string pat =
                SanitizeUntrustedOneLine(call.pattern.value_or(""));
            return "[find: " + pat + " in " +
                   FormatPreviewTargetPath(call.path, ".") + "]";
          },
          [](const LsToolCall& call) -> std::string {
            return "[ls: " + FormatPreviewTargetPath(call.path, ".") + "]";
          },
          [](const ToolSearchToolCall& call) -> std::string {
            const std::string query =
                FormatBoundedPreviewText(call.query.value_or(""), 50);
            if (query.empty()) {
              return "[tool_search]";
            }
            return "[tool_search: " + query + "]";
          },
          [](const CodemodeToolCall& call) -> std::string {
            std::string_view first_line;
            if (call.code.has_value()) {
              std::string_view rem = *call.code;
              while (!rem.empty()) {
                const std::size_t nl = rem.find('\n');
                const std::string_view line =
                    nl == std::string_view::npos ? rem : rem.substr(0, nl);
                const std::string_view trimmed = pike::TrimAscii(line);
                if (!trimmed.empty()) {
                  first_line = trimmed;
                  break;
                }
                if (nl == std::string_view::npos) {
                  break;
                }
                rem.remove_prefix(nl + 1);
              }
            }
            const std::string preview =
                FormatBoundedPreviewText(first_line, 50);
            if (preview.empty()) {
              return "[codemode]";
            }
            return "[codemode: " + preview + "]";
          },
          [tool_name, arguments_json](const GenericToolCall&) -> std::string {
            const std::string name_clean =
                tool_name.empty() ? std::string{"tool"}
                                  : SanitizeUntrustedOneLine(tool_name);
            if (arguments_json.empty()) {
              return "[" + name_clean + "]";
            }
            return "[" + name_clean + ": " +
                   FormatBoundedPreviewText(arguments_json, 40) + "]";
          },
      },
      decoded);
}

std::string MakeSearchableText(const TreeNode& node) {
  std::string out;
  if (node.label.has_value() && !node.label->empty()) {
    out += *node.label;
    out += ' ';
  }
  out += node.role_tag;
  const bool need_display_text = node.raw_copy_text.empty() ||
                                 node.kind == TreeNodeKind::kToolResult ||
                                 node.kind == TreeNodeKind::kCompaction;
  if (need_display_text && !node.display_text.empty()) {
    out += ' ';
    out += node.display_text;
  }
  if (!node.raw_copy_text.empty()) {
    out += ' ';
    out += BoundedUtf8Prefix(node.raw_copy_text, kMaxSearchableCopyBytes);
  }
  if (!node.id.empty()) {
    out += ' ';
    out += node.id;
  }
  return out;
}

void PopulateUserNode(const pike::session::UserPromptRecord& rec,
                      TreeNode& node) {
  node.kind = TreeNodeKind::kUser;
  node.role_tag = "user";
  std::string raw = rec.text;
  if (raw.empty() && !rec.content_blocks.empty()) {
    raw = ExtractTextFromContentBlocks(rec.content_blocks);
  }
  node.raw_copy_text = raw;
  if (!raw.empty()) {
    node.display_text =
        SanitizeUntrustedOneLine(BoundedUtf8Prefix(raw, kMaxPreviewChars));
  } else if (HasImageContentBlock(rec.content_blocks)) {
    node.display_text = "[image]";
  }
  node.timestamp_ms = rec.timestamp_ms;
}

void PopulateAssistantNode(
    const pike::session::AssistantTurnRecord& rec,
    std::unordered_map<std::string, ToolCallSummary>& tool_calls,
    TreeNode& node) {
  node.kind = TreeNodeKind::kAssistant;
  node.role_tag = "assistant";
  for (const pike::session::ToolCallRecord& tc : rec.tool_calls) {
    if (!tc.id.empty()) {
      tool_calls.insert_or_assign(
          tc.id, ToolCallSummary{.name = tc.name, .arguments = tc.arguments});
    }
  }
  if (HasNonWhitespace(rec.text)) {
    node.raw_copy_text = rec.text;
    node.display_text =
        SanitizeUntrustedOneLine(BoundedUtf8Prefix(rec.text, kMaxPreviewChars));
  } else if (rec.stop_reason == "aborted") {
    node.display_text = "(aborted)";
  } else if (rec.stop_reason == "error" || !rec.error_message.empty()) {
    node.raw_copy_text = rec.error_message;
    node.display_text = rec.error_message.empty()
                            ? std::string{"(error)"}
                            : SanitizeUntrustedOneLine(
                                  BoundedUtf8Prefix(rec.error_message, 80));
  } else {
    node.display_text =
        rec.tool_calls.empty() ? "(no content)" : "(tool calls)";
    node.hide_in_default_unless_leaf = true;
  }
  node.timestamp_ms = rec.timestamp_ms;
}

void PopulateToolResultNode(
    const pike::session::ToolExecutionRecord& rec,
    const std::unordered_map<std::string, ToolCallSummary>& tool_calls,
    TreeNode& node) {
  node.kind = TreeNodeKind::kToolResult;
  node.role_tag = "tool_result";
  if (const auto it = tool_calls.find(rec.tool_call_id);
      it != tool_calls.end()) {
    node.display_text =
        FormatToolCallPreview(it->second.name, it->second.arguments);
  } else {
    node.display_text =
        FormatToolCallPreview(rec.tool_name, rec.arguments_json);
  }
  node.raw_copy_text = !rec.content.empty() ? rec.content : rec.error_message;
  node.timestamp_ms = rec.timestamp_ms;
}

void PopulateNodeFromRecord(
    const pike::session::ReadRecord& record,
    std::unordered_map<std::string, ToolCallSummary>& tool_calls,
    TreeNode& node) {
  std::visit(
      [&](const auto& rec) {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, pike::session::UserPromptRecord>) {
          PopulateUserNode(rec, node);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantTurnRecord>) {
          PopulateAssistantNode(rec, tool_calls, node);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ToolExecutionRecord>) {
          PopulateToolResultNode(rec, tool_calls, node);
        } else if constexpr (std::is_same_v<T, pike::session::UserBashRecord>) {
          node.kind = TreeNodeKind::kBashExecution;
          node.role_tag = "bash_execution";
          node.display_text = SanitizeUntrustedOneLine(
              BoundedUtf8Prefix(rec.command, kMaxPreviewChars));
          node.raw_copy_text = rec.command;
          node.timestamp_ms = rec.timestamp_ms;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CompactionBoundaryRecord>) {
          node.kind = TreeNodeKind::kCompaction;
          node.role_tag = "compaction";
          const std::int64_t k_tokens = (rec.tokens_before + 500) / 1000;
          node.display_text = std::to_string(k_tokens) + "k tokens";
          node.raw_copy_text = rec.summary;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BranchSummaryRecord>) {
          node.kind = TreeNodeKind::kBranchSummary;
          node.role_tag = "branch summary";
          node.raw_copy_text = rec.summary;
          node.display_text = SanitizeUntrustedOneLine(
              BoundedUtf8Prefix(rec.summary, kMaxPreviewChars));
        } else if constexpr (std::is_same_v<T,
                                            pike::session::ModelChangeRecord>) {
          node.kind = TreeNodeKind::kMetadata;
          node.role_tag = "model";
          node.display_text = SanitizeUntrustedOneLine(rec.model_id);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ThinkingLevelChangeRecord>) {
          node.kind = TreeNodeKind::kMetadata;
          node.role_tag = "thinking";
          node.display_text = SanitizeUntrustedOneLine(rec.thinking_level);
        } else if constexpr (std::is_same_v<T, pike::session::UsageRecord>) {
          node.kind = TreeNodeKind::kUsage;
          node.role_tag = "usage";
          node.display_text = SanitizeUntrustedOneLine(rec.kind);
        } else if constexpr (std::is_same_v<T, pike::session::LabelRecord>) {
          node.kind = TreeNodeKind::kMetadata;
          node.role_tag = "label";
          node.display_text = (rec.label.has_value() && !rec.label->empty())
                                  ? SanitizeUntrustedOneLine(*rec.label)
                                  : "(cleared)";
        } else if constexpr (std::is_same_v<T,
                                            pike::session::SessionInfoRecord>) {
          node.kind = TreeNodeKind::kMetadata;
          node.role_tag = "title";
          node.display_text = (rec.name.has_value() && !rec.name->empty())
                                  ? SanitizeUntrustedOneLine(*rec.name)
                                  : "(empty)";
        } else if constexpr (std::is_same_v<
                                 T, pike::session::SessionGenesisRecord>) {
          node.kind = TreeNodeKind::kMetadata;
          node.role_tag = "genesis";
          node.display_text =
              std::to_string(rec.frozen_tools.size()) + " frozen tools";
          node.timestamp_ms = rec.timestamp_ms;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::RuntimeContextDeltaRecord>) {
          node.kind = TreeNodeKind::kMetadata;
          node.role_tag = rec.kind.empty() ? std::string{"context"}
                                           : SanitizeUntrustedOneLine(rec.kind);
          node.display_text = SanitizeUntrustedOneLine(
              BoundedUtf8Prefix(rec.content, kMaxPreviewChars));
          node.timestamp_ms = rec.timestamp_ms;
        } else {
          static_assert(false, "unhandled conversation record");
        }
      },
      record.record);
}

bool NodeMatchesFilter(const TreeNode& node, TreeFilterMode mode,
                       std::string_view search_query, bool is_active_leaf) {
  if (node.kind == TreeNodeKind::kUsage) {
    return false;
  }
  const bool has_label = node.label.has_value() && !node.label->empty();
  if (node.hide_in_default_unless_leaf && !is_active_leaf &&
      mode != TreeFilterMode::kAll && !has_label) {
    return false;
  }

  bool passes_mode = true;
  switch (mode) {
    case TreeFilterMode::kUserOnly:
      passes_mode = node.kind == TreeNodeKind::kUser;
      break;
    case TreeFilterMode::kNoTools:
      passes_mode = node.kind != TreeNodeKind::kToolResult &&
                    (node.kind != TreeNodeKind::kMetadata || has_label);
      break;
    case TreeFilterMode::kLabeledOnly:
      passes_mode = has_label;
      break;
    case TreeFilterMode::kAll:
      passes_mode = true;
      break;
    case TreeFilterMode::kDefault:
      passes_mode = node.kind != TreeNodeKind::kMetadata || has_label;
      break;
  }
  if (!passes_mode) {
    return false;
  }
  if (!search_query.empty()) {
    return FuzzyMatch(search_query, node.searchable_text).matches;
  }
  return true;
}

std::string FindNearestMatchingAncestor(
    const std::vector<TreeNode>& nodes,
    const std::unordered_map<std::string, std::size_t>& id_to_index,
    const std::unordered_set<std::string>& matching_ids, std::size_t node_idx) {
  std::string current = nodes[node_idx].parent_id;
  std::size_t steps = 0;
  while (!current.empty() && steps < nodes.size()) {
    if (matching_ids.contains(current)) {
      return current;
    }
    const auto it = id_to_index.find(current);
    if (it == id_to_index.end()) {
      break;
    }
    current = nodes[it->second].parent_id;
    ++steps;
  }
  return {};
}

std::size_t CountSubtreeNodes(
    const std::unordered_map<std::string, std::vector<std::size_t>>&
        children_by_parent,
    const std::vector<TreeNode>& nodes, const std::string& root_id) {
  std::size_t total = 0;
  std::vector<std::string> stack;
  if (const auto it = children_by_parent.find(root_id);
      it != children_by_parent.end()) {
    for (const std::size_t child_idx : it->second) {
      stack.push_back(nodes[child_idx].id);
    }
  }
  while (!stack.empty()) {
    const std::string cur = std::move(stack.back());
    stack.pop_back();
    ++total;
    if (const auto it = children_by_parent.find(cur);
        it != children_by_parent.end()) {
      for (const std::size_t child_idx : it->second) {
        stack.push_back(nodes[child_idx].id);
      }
    }
  }
  return total;
}

bool IsIsoTimestampPrefix(std::string_view ts) noexcept {
  if (ts.size() < 16) {
    return false;
  }
  const auto is_dig = [](char c) { return c >= '0' && c <= '9'; };
  return is_dig(ts[0]) && is_dig(ts[1]) && is_dig(ts[2]) && is_dig(ts[3]) &&
         ts[4] == '-' && is_dig(ts[5]) && is_dig(ts[6]) && ts[7] == '-' &&
         is_dig(ts[8]) && is_dig(ts[9]) && (ts[10] == 'T' || ts[10] == ' ') &&
         is_dig(ts[11]) && is_dig(ts[12]) && ts[13] == ':' && is_dig(ts[14]) &&
         is_dig(ts[15]);
}

std::string FormatEpochMsUtc(std::int64_t epoch_ms) {
  const std::time_t sec = static_cast<std::time_t>(epoch_ms / 1000);
  std::tm utc{};
  if (::gmtime_r(&sec, &utc) == nullptr) {
    return {};
  }
  std::array<char, 80> buf{};
  std::snprintf(buf.data(), buf.size(), "%04d-%02d-%02d %02d:%02d",
                utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour,
                utc.tm_min);
  return std::string{buf.data()};
}

std::string FormatTreeTimestamp(const TreeNode& node) {
  const std::string_view preferred =
      (node.label.has_value() && !node.label->empty() &&
       !node.label_timestamp.empty())
          ? std::string_view{node.label_timestamp}
          : std::string_view{node.timestamp};
  if (IsIsoTimestampPrefix(preferred)) {
    std::string out{preferred.substr(0, 16)};
    out[10] = ' ';
    return out;
  }
  if (node.timestamp_ms > 0) {
    return FormatEpochMsUtc(node.timestamp_ms);
  }
  if (!preferred.empty()) {
    return SanitizeUntrustedOneLine(preferred);
  }
  return {};
}

struct RenderedTreeRow {
  std::string gutter{};
  std::string body{};
  int anchor_col{0};
  int body_width{0};
  bool is_selected{false};
};

std::string FormatNodeContentStyled(const TreeNode& node, const Theme& theme,
                                    bool selected) {
  std::string styled;
  switch (node.kind) {
    case TreeNodeKind::kRoot:
      styled = theme.Fg(ThemeToken::kAccent, "(root)");
      break;
    case TreeNodeKind::kUser:
      styled = theme.Fg(ThemeToken::kAccent, "user: ") + node.display_text;
      break;
    case TreeNodeKind::kAssistant:
      styled =
          theme.Fg(ThemeToken::kSuccess, "assistant: ") + node.display_text;
      break;
    case TreeNodeKind::kToolResult:
      styled = theme.Fg(ThemeToken::kMuted, node.display_text);
      break;
    case TreeNodeKind::kBashExecution:
      styled = theme.Fg(ThemeToken::kDim, "[bash]: " + node.display_text);
      break;
    case TreeNodeKind::kCustomMessage:
      styled = theme.Fg(ThemeToken::kCustomMessageLabel,
                        "[" + SanitizeUntrustedOneLine(node.role_tag) + "]: ") +
               node.display_text;
      break;
    case TreeNodeKind::kCompaction:
      styled = theme.Fg(ThemeToken::kBorderAccent,
                        "[compaction: " + node.display_text + "]");
      break;
    case TreeNodeKind::kBranchSummary:
      styled = theme.Fg(ThemeToken::kWarning, "[branch summary]: ") +
               node.display_text;
      break;
    case TreeNodeKind::kMetadata:
    case TreeNodeKind::kUsage:
      styled = theme.Fg(ThemeToken::kDim,
                        "[" + SanitizeUntrustedOneLine(node.role_tag) + ": " +
                            node.display_text + "]");
      break;
  }
  return selected ? theme.Bold(styled) : styled;
}

std::vector<std::string> RenderHorizontalTreeViewport(
    const std::vector<RenderedTreeRow>& rows, const Theme& theme, int inner_w) {
  const int viewport_w = std::max(1, inner_w - kTreeGutterWidth);
  int max_body_w = 0;
  int selected_anchor = 0;
  bool has_selected = false;
  for (const RenderedTreeRow& row : rows) {
    max_body_w = std::max(max_body_w, row.body_width);
    if (row.is_selected) {
      selected_anchor = row.anchor_col;
      has_selected = true;
    }
  }

  const int max_horiz_scroll = std::max(0, max_body_w - viewport_w);
  int horiz_scroll = 0;
  if (has_selected && max_horiz_scroll > 0) {
    const int min_visible =
        std::min(kMaxVisibleAnchorContentWidth,
                 std::max(kMinVisibleAnchorContentWidth, viewport_w / 3));
    if (selected_anchor > viewport_w - min_visible) {
      const int anchor_context =
          std::min(kMaxAnchorContextWidth,
                   std::max(kMinAnchorContextWidth, viewport_w / 4));
      horiz_scroll = std::min(max_horiz_scroll,
                              std::max(0, selected_anchor - anchor_context));
    }
  }

  std::vector<std::string> out;
  out.reserve(rows.size());
  for (const RenderedTreeRow& row : rows) {
    std::string line;
    if (horiz_scroll > 0) {
      const SlicedSegment sliced =
          SliceByColumn(row.body, horiz_scroll, horiz_scroll + viewport_w);
      line = row.gutter + sliced.text;
    } else {
      line = row.gutter + row.body;
    }
    out.push_back(WrapModalRow(line, theme, inner_w));
  }
  return out;
}

struct TreeFilterDescriptor {
  TreeFilterMode mode{};
  std::string_view name{};
  std::string_view badge{};
};

constexpr auto kTreeFilterDescriptors = std::to_array<TreeFilterDescriptor>({
    {.mode = TreeFilterMode::kDefault, .name = "default", .badge = "[default]"},
    {.mode = TreeFilterMode::kNoTools,
     .name = "no_tools",
     .badge = "[no_tools]"},
    {.mode = TreeFilterMode::kUserOnly, .name = "user_only", .badge = "[user]"},
    {.mode = TreeFilterMode::kLabeledOnly,
     .name = "labeled_only",
     .badge = "[labeled]"},
    {.mode = TreeFilterMode::kAll, .name = "all", .badge = "[all]"},
});
constexpr std::size_t kTreeFilterCount = kTreeFilterDescriptors.size();

const TreeFilterDescriptor& DescriptorFor(TreeFilterMode mode) noexcept {
  for (const TreeFilterDescriptor& desc : kTreeFilterDescriptors) {
    if (desc.mode == mode) {
      return desc;
    }
  }
  return kTreeFilterDescriptors[0];
}

TreeFilterMode CycleTreeFilterMode(TreeFilterMode current, int delta) noexcept {
  std::size_t idx = 0;
  for (std::size_t i = 0; i < kTreeFilterCount; ++i) {
    if (kTreeFilterDescriptors[i].mode == current) {
      idx = i;
      break;
    }
  }
  const std::size_t next = delta < 0
                               ? (idx + kTreeFilterCount - 1) % kTreeFilterCount
                               : (idx + 1) % kTreeFilterCount;
  return kTreeFilterDescriptors[next].mode;
}

std::string TreeFilterBadge(TreeFilterMode mode) {
  return std::string{DescriptorFor(mode).badge};
}

constexpr std::array<const char*, 3> kSummaryChoices = {
    "No summary",
    "Summarize branch",
    "Summarize with custom instructions...",
};
constexpr std::size_t kSummaryChoiceCount = kSummaryChoices.size();

std::vector<std::size_t> BuildActiveFirstFlatOrder(
    const std::vector<TreeNode>& nodes,
    const std::unordered_map<std::string, std::size_t>& id_to_index,
    const std::unordered_set<std::string>& active_path_ids) {
  std::vector<std::size_t> roots;
  std::vector<std::vector<std::size_t>> children(nodes.size());
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    const TreeNode& node = nodes[i];
    if (node.parent_id.empty() || node.parent_id == node.id) {
      roots.push_back(i);
      continue;
    }
    const auto pit = id_to_index.find(node.parent_id);
    if (pit == id_to_index.end()) {
      roots.push_back(i);
    } else {
      children[pit->second].push_back(i);
    }
  }

  std::vector<std::size_t> pre_order;
  pre_order.reserve(nodes.size());
  std::vector<std::size_t> stack(roots.rbegin(), roots.rend());
  std::vector<bool> seen(nodes.size(), false);
  while (!stack.empty()) {
    const std::size_t idx = stack.back();
    stack.pop_back();
    if (seen[idx]) {
      continue;
    }
    seen[idx] = true;
    pre_order.push_back(idx);
    for (auto it = children[idx].rbegin(); it != children[idx].rend(); ++it) {
      stack.push_back(*it);
    }
  }

  std::vector<bool> contains_active(nodes.size(), false);
  for (auto it = pre_order.rbegin(); it != pre_order.rend(); ++it) {
    const std::size_t idx = *it;
    bool has = active_path_ids.contains(nodes[idx].id);
    for (const std::size_t child_idx : children[idx]) {
      if (contains_active[child_idx]) {
        has = true;
      }
    }
    contains_active[idx] = has;
  }

  auto sort_active_first = [&](std::vector<std::size_t>& list) {
    std::stable_sort(list.begin(), list.end(),
                     [&](std::size_t a, std::size_t b) {
                       return contains_active[a] && !contains_active[b];
                     });
  };
  sort_active_first(roots);
  for (std::vector<std::size_t>& kids : children) {
    sort_active_first(kids);
  }

  std::vector<std::size_t> flat_order;
  flat_order.reserve(nodes.size());
  std::fill(seen.begin(), seen.end(), false);
  stack.assign(roots.rbegin(), roots.rend());
  while (!stack.empty()) {
    const std::size_t idx = stack.back();
    stack.pop_back();
    if (seen[idx]) {
      continue;
    }
    seen[idx] = true;
    flat_order.push_back(idx);
    for (auto it = children[idx].rbegin(); it != children[idx].rend(); ++it) {
      stack.push_back(*it);
    }
  }
  return flat_order;
}

}  // namespace

TreeFilterMode ParseTreeFilterMode(std::string_view value) noexcept {
  for (const TreeFilterDescriptor& desc : kTreeFilterDescriptors) {
    if (desc.name == value) {
      return desc.mode;
    }
  }
  return TreeFilterMode::kDefault;
}

std::string_view TreeFilterModeName(TreeFilterMode mode) noexcept {
  return DescriptorFor(mode).name;
}

std::vector<TreeNode> BuildTreeNodes(const pike::session::ReadModelBase& base) {
  std::unordered_map<std::string_view, const pike::session::ReadLabel*>
      labels_by_id;
  labels_by_id.reserve(base.labels.size());
  for (const pike::session::ReadLabel& lbl : base.labels) {
    labels_by_id.emplace(lbl.target_id, &lbl);
  }

  std::unordered_set<std::string_view> active_lineage_ids;
  active_lineage_ids.reserve(base.lineage.size());
  for (const std::string& id : base.lineage) {
    active_lineage_ids.insert(id);
  }

  std::unordered_map<std::string, ToolCallSummary> tool_calls;
  std::vector<TreeNode> nodes;
  nodes.reserve(base.records.size());

  for (const pike::session::ReadRecord& rec : base.records) {
    TreeNode node;
    node.id = rec.id;
    node.parent_id = rec.parent_id;
    node.timestamp = rec.timestamp;
    node.is_active_leaf =
        (!base.active_cursor.empty() && rec.id == base.active_cursor);
    node.on_active_branch = active_lineage_ids.contains(rec.id);
    if (const auto lit = labels_by_id.find(rec.id); lit != labels_by_id.end()) {
      node.label = lit->second->label;
      node.label_timestamp = lit->second->timestamp;
    }
    PopulateNodeFromRecord(rec, tool_calls, node);
    node.searchable_text = MakeSearchableText(node);
    nodes.push_back(std::move(node));
  }
  return nodes;
}

void OverlayController::ResetTreeState() { tree_ = TreeState{}; }

void OverlayController::PopulateTreeGraph(std::vector<TreeNode> nodes,
                                          std::string active_leaf_id) {
  tree_.nodes = std::move(nodes);
  tree_.active_leaf_id = std::move(active_leaf_id);
  tree_.id_to_index.clear();
  tree_.active_path_ids.clear();
  tree_.flat_order.clear();
  tree_.visible_rows.clear();
  tree_.visible_parent.clear();
  tree_.visible_children.clear();

  tree_.id_to_index.reserve(tree_.nodes.size());
  for (std::size_t i = 0; i < tree_.nodes.size(); ++i) {
    tree_.id_to_index.emplace(tree_.nodes[i].id, i);
    if (tree_.nodes[i].on_active_branch) {
      tree_.active_path_ids.insert(tree_.nodes[i].id);
    }
    if (!tree_.active_leaf_id.empty()) {
      tree_.nodes[i].is_active_leaf =
          (tree_.nodes[i].id == tree_.active_leaf_id);
    }
  }

  // Walk from active_leaf_id up through parent_id so manually constructed
  // tests (without pre-populated on_active_branch) also get active-path info.
  if (!tree_.active_leaf_id.empty()) {
    std::string cur = tree_.active_leaf_id;
    std::size_t steps = 0;
    while (!cur.empty() && steps < tree_.nodes.size()) {
      tree_.active_path_ids.insert(cur);
      const auto it = tree_.id_to_index.find(cur);
      if (it == tree_.id_to_index.end()) {
        break;
      }
      tree_.nodes[it->second].on_active_branch = true;
      cur = tree_.nodes[it->second].parent_id;
      ++steps;
    }
  }

  tree_.flat_order = BuildActiveFirstFlatOrder(tree_.nodes, tree_.id_to_index,
                                               tree_.active_path_ids);
}

void OverlayController::OpenTreeOverlay(std::vector<TreeNode> nodes,
                                        std::string active_leaf_id,
                                        TreeFilterMode initial_filter_mode,
                                        std::string_view initial_selected_id) {
  ResetTreeState();
  kind_ = OverlayKind::kTree;
  filter_.clear();
  session_.pending_delete_path.clear();

  tree_.filter_mode = initial_filter_mode;
  PopulateTreeGraph(std::move(nodes), std::move(active_leaf_id));
  RebuildTreeView();

  const std::string_view initial_target =
      initial_selected_id.empty() ? std::string_view{tree_.active_leaf_id}
                                  : initial_selected_id;
  tree_.selected_index = FindNearestVisibleTreeIndex(initial_target);
  if (!tree_.visible_rows.empty()) {
    tree_.last_selected_id =
        tree_.nodes[tree_.visible_rows[tree_.selected_index].node_index].id;
  }
}

void OverlayController::RefreshTreeNodes(std::vector<TreeNode> nodes,
                                         std::string active_leaf_id,
                                         std::string_view focus_id) {
  kind_ = OverlayKind::kTree;
  filter_.clear();
  session_.pending_delete_path.clear();
  tree_.sub_mode = TreeSubMode::kBrowse;
  tree_.pending_target_id.clear();
  tree_.summary_instructions.clear();

  PopulateTreeGraph(std::move(nodes), std::move(active_leaf_id));
  if (!focus_id.empty()) {
    tree_.last_selected_id = std::string{focus_id};
  }
  RebuildTreeView();
}

std::size_t OverlayController::FindNearestVisibleTreeIndex(
    std::string_view entry_id) const {
  if (tree_.visible_rows.empty()) {
    return 0;
  }
  std::unordered_map<std::string_view, std::size_t> visible_by_id;
  visible_by_id.reserve(tree_.visible_rows.size());
  for (std::size_t i = 0; i < tree_.visible_rows.size(); ++i) {
    visible_by_id.emplace(tree_.nodes[tree_.visible_rows[i].node_index].id, i);
  }
  std::string current{entry_id};
  std::size_t steps = 0;
  while (!current.empty() && steps < tree_.nodes.size()) {
    if (const auto vit = visible_by_id.find(current);
        vit != visible_by_id.end()) {
      return vit->second;
    }
    const auto nit = tree_.id_to_index.find(current);
    if (nit == tree_.id_to_index.end()) {
      break;
    }
    current = tree_.nodes[nit->second].parent_id;
    ++steps;
  }
  return tree_.visible_rows.size() - 1;
}

std::pair<std::vector<std::size_t>,
          std::unordered_map<std::string, std::size_t>>
OverlayController::CollectVisibleTreeIndices() const {
  std::vector<std::size_t> matching_indices;
  matching_indices.reserve(tree_.flat_order.size());
  std::unordered_set<std::string> matching_ids;
  matching_ids.reserve(tree_.flat_order.size());

  for (const std::size_t node_idx : tree_.flat_order) {
    const TreeNode& node = tree_.nodes[node_idx];
    const bool is_leaf =
        !tree_.active_leaf_id.empty() && node.id == tree_.active_leaf_id;
    if (NodeMatchesFilter(node, tree_.filter_mode, tree_.search_query,
                          is_leaf)) {
      matching_indices.push_back(node_idx);
      matching_ids.insert(node.id);
    }
  }
  if (matching_indices.empty()) {
    return {};
  }

  std::vector<std::size_t> matching_roots;
  std::unordered_map<std::string, std::vector<std::size_t>> matching_children;
  for (const std::size_t node_idx : matching_indices) {
    const std::string ancestor_id = FindNearestMatchingAncestor(
        tree_.nodes, tree_.id_to_index, matching_ids, node_idx);
    if (ancestor_id.empty()) {
      matching_roots.push_back(node_idx);
    } else {
      matching_children[ancestor_id].push_back(node_idx);
    }
  }

  std::vector<std::size_t> visible_indices;
  visible_indices.reserve(matching_indices.size());
  std::unordered_map<std::string, std::size_t> hidden_counts;
  std::vector<std::size_t> stack;
  for (auto it = matching_roots.rbegin(); it != matching_roots.rend(); ++it) {
    stack.push_back(*it);
  }
  while (!stack.empty()) {
    const std::size_t idx = stack.back();
    stack.pop_back();
    visible_indices.push_back(idx);
    const std::string& id = tree_.nodes[idx].id;
    if (tree_.folded_ids.contains(id)) {
      const std::size_t hidden =
          CountSubtreeNodes(matching_children, tree_.nodes, id);
      if (hidden > 0) {
        hidden_counts[id] = hidden;
      }
      continue;
    }
    if (const auto cit = matching_children.find(id);
        cit != matching_children.end()) {
      for (auto it = cit->second.rbegin(); it != cit->second.rend(); ++it) {
        stack.push_back(*it);
      }
    }
  }
  return {std::move(visible_indices), std::move(hidden_counts)};
}

void OverlayController::LayoutVisibleTreeRows(
    const std::vector<std::size_t>& visible_indices,
    const std::unordered_map<std::string, std::size_t>& hidden_counts) {
  std::unordered_set<std::string> visible_id_set;
  visible_id_set.reserve(visible_indices.size());
  for (const std::size_t idx : visible_indices) {
    visible_id_set.insert(tree_.nodes[idx].id);
  }

  std::vector<std::string> visible_roots;
  for (const std::size_t idx : visible_indices) {
    const std::string& id = tree_.nodes[idx].id;
    const std::string parent_id = FindNearestMatchingAncestor(
        tree_.nodes, tree_.id_to_index, visible_id_set, idx);
    tree_.visible_parent[id] = parent_id;
    if (parent_id.empty()) {
      visible_roots.push_back(id);
    } else {
      tree_.visible_children[parent_id].push_back(id);
    }
  }

  tree_.multiple_roots = visible_roots.size() > 1;

  struct LayoutFrame {
    std::string id{};
    int indent{0};
    bool just_branched{false};
    bool show_connector{false};
    bool is_last{false};
    std::vector<TreeGutterInfo> gutters{};
    bool is_virtual_root_child{false};
  };

  std::vector<LayoutFrame> layout_stack;
  for (std::size_t i = visible_roots.size(); i > 0; --i) {
    const std::size_t idx = i - 1;
    layout_stack.push_back(LayoutFrame{
        .id = visible_roots[idx],
        .indent = tree_.multiple_roots ? 1 : 0,
        .just_branched = tree_.multiple_roots,
        .show_connector = tree_.multiple_roots,
        .is_last = (idx + 1 == visible_roots.size()),
        .gutters = {},
        .is_virtual_root_child = tree_.multiple_roots,
    });
  }

  const std::vector<std::string> empty_kids;
  tree_.visible_rows.reserve(visible_indices.size());
  while (!layout_stack.empty()) {
    LayoutFrame frame = std::move(layout_stack.back());
    layout_stack.pop_back();

    const auto nit = tree_.id_to_index.find(frame.id);
    if (nit == tree_.id_to_index.end()) {
      continue;
    }
    const std::size_t node_idx = nit->second;
    std::size_t hidden = 0;
    if (const auto hit = hidden_counts.find(frame.id);
        hit != hidden_counts.end()) {
      hidden = hit->second;
    }

    tree_.visible_rows.push_back(TreeFlatRow{
        .node_index = node_idx,
        .indent = frame.indent,
        .show_connector = frame.show_connector,
        .is_last = frame.is_last,
        .gutters = frame.gutters,
        .is_virtual_root_child = frame.is_virtual_root_child,
        .hidden_descendants = hidden,
    });

    const auto cit = tree_.visible_children.find(frame.id);
    const std::vector<std::string>& kids =
        cit != tree_.visible_children.end() ? cit->second : empty_kids;
    const bool multiple_children = kids.size() > 1;
    const int child_indent =
        (multiple_children || (frame.just_branched && frame.indent > 0))
            ? frame.indent + 1
            : frame.indent;

    const bool connector_displayed =
        frame.show_connector && !frame.is_virtual_root_child;
    const int current_display_indent =
        tree_.multiple_roots ? std::max(0, frame.indent - 1) : frame.indent;
    const int connector_pos = std::max(0, current_display_indent - 1);
    std::vector<TreeGutterInfo> child_gutters = frame.gutters;
    if (connector_displayed) {
      child_gutters.push_back(
          TreeGutterInfo{.position = connector_pos, .show = !frame.is_last});
    }

    for (std::size_t i = kids.size(); i > 0; --i) {
      const std::size_t k = i - 1;
      layout_stack.push_back(LayoutFrame{
          .id = kids[k],
          .indent = child_indent,
          .just_branched = multiple_children,
          .show_connector = multiple_children,
          .is_last = (k + 1 == kids.size()),
          .gutters = child_gutters,
          .is_virtual_root_child = false,
      });
    }
  }
}

void OverlayController::RebuildTreeView() {
  if (!tree_.visible_rows.empty() &&
      tree_.selected_index < tree_.visible_rows.size()) {
    tree_.last_selected_id =
        tree_.nodes[tree_.visible_rows[tree_.selected_index].node_index].id;
  }

  tree_.visible_rows.clear();
  tree_.visible_parent.clear();
  tree_.visible_children.clear();
  tree_.multiple_roots = false;

  auto [visible_indices, hidden_counts] = CollectVisibleTreeIndices();
  if (visible_indices.empty()) {
    tree_.selected_index = 0;
    return;
  }

  LayoutVisibleTreeRows(visible_indices, hidden_counts);

  if (!tree_.last_selected_id.empty()) {
    tree_.selected_index = FindNearestVisibleTreeIndex(tree_.last_selected_id);
  } else if (tree_.selected_index >= tree_.visible_rows.size()) {
    tree_.selected_index =
        tree_.visible_rows.empty() ? 0 : tree_.visible_rows.size() - 1;
  }
  if (!tree_.visible_rows.empty()) {
    tree_.last_selected_id =
        tree_.nodes[tree_.visible_rows[tree_.selected_index].node_index].id;
  }
}

bool OverlayController::HasAbandonedBranchRecords(
    std::string_view target_id) const {
  if (tree_.active_leaf_id.empty() || target_id == tree_.active_leaf_id) {
    return false;
  }
  std::unordered_set<std::string> active_ancestors;
  {
    std::string cur = tree_.active_leaf_id;
    std::size_t steps = 0;
    while (!cur.empty() && steps < tree_.nodes.size()) {
      active_ancestors.insert(cur);
      const auto it = tree_.id_to_index.find(cur);
      if (it == tree_.id_to_index.end()) {
        break;
      }
      cur = tree_.nodes[it->second].parent_id;
      ++steps;
    }
  }
  std::string common_ancestor;
  {
    std::string cur{target_id};
    std::size_t steps = 0;
    while (!cur.empty() && steps < tree_.nodes.size()) {
      if (active_ancestors.contains(cur)) {
        common_ancestor = cur;
        break;
      }
      const auto it = tree_.id_to_index.find(cur);
      if (it == tree_.id_to_index.end()) {
        break;
      }
      cur = tree_.nodes[it->second].parent_id;
      ++steps;
    }
  }

  std::string cur = tree_.active_leaf_id;
  std::size_t steps = 0;
  while (!cur.empty() && cur != common_ancestor && steps < tree_.nodes.size()) {
    const auto it = tree_.id_to_index.find(cur);
    if (it == tree_.id_to_index.end()) {
      break;
    }
    const TreeNode& node = tree_.nodes[it->second];
    if (node.kind != TreeNodeKind::kMetadata &&
        node.kind != TreeNodeKind::kUsage) {
      return true;
    }
    cur = node.parent_id;
    ++steps;
  }
  return false;
}

std::pair<std::string, std::string> OverlayController::TreeOverlayHeaderMeta()
    const {
  if (tree_.sub_mode == TreeSubMode::kSummaryChoice) {
    return {"Summarize abandoned branch?", "up/down, Enter select, Esc back"};
  }
  if (tree_.sub_mode == TreeSubMode::kSummaryCustomInput) {
    return {"Custom summarization instructions", "Enter summarize, Esc back"};
  }
  std::string title = "Session tree ";
  title += TreeFilterBadge(tree_.filter_mode);
  title += " (" + std::to_string(tree_.visible_rows.size()) + "/" +
           std::to_string(tree_.nodes.size()) + ")";
  if (tree_.show_timestamps) {
    title += " [+label time]";
  }
  return {std::move(title),
          "↑↓ move, ←→ fold, Ctrl+O cycle, Ctrl+X copy, Shift+L label, Shift+T "
          "time, Esc"};
}

std::string OverlayController::BuildTreePrefix(const TreeFlatRow& row,
                                               bool multiple_roots) {
  const int display_indent =
      multiple_roots ? std::max(0, row.indent - 1) : row.indent;
  const int connector_pos = (row.show_connector && !row.is_virtual_root_child)
                                ? (display_indent - 1)
                                : -1;
  std::string prefix;
  for (int level = 0; level < display_indent; ++level) {
    bool found_gutter = false;
    bool show_pipe = false;
    for (const TreeGutterInfo& g : row.gutters) {
      if (g.position == level) {
        found_gutter = true;
        show_pipe = g.show;
        break;
      }
    }
    if (found_gutter) {
      prefix += show_pipe ? "│  " : "   ";
    } else if (level == connector_pos) {
      prefix += row.is_last ? "└─ " : "├─ ";
    } else {
      prefix += "   ";
    }
  }
  return prefix;
}

void OverlayController::AppendTreeSummaryChoiceBody(
    std::vector<std::string>& lines, const Theme& theme, int inner_w) const {
  std::string target_label = tree_.pending_target_id.empty()
                                 ? std::string{"(root)"}
                                 : tree_.pending_target_id;
  if (const auto it = tree_.id_to_index.find(tree_.pending_target_id);
      it != tree_.id_to_index.end()) {
    const TreeNode& target_node = tree_.nodes[it->second];
    if (!target_node.display_text.empty()) {
      target_label = target_node.role_tag + ": " + target_node.display_text;
    }
  }
  lines.push_back(WrapModalRow(
      theme.Fg(ThemeToken::kMuted,
               "Target: " + TruncateToWidth(target_label, inner_w - 8)),
      theme, inner_w));
  lines.push_back(WrapModalRow("", theme, inner_w));
  for (std::size_t i = 0; i < kSummaryChoiceCount; ++i) {
    const bool sel = (i == tree_.summary_choice_index);
    const std::string row_text =
        std::string{sel ? "› " : "  "} + kSummaryChoices[i];
    lines.push_back(
        WrapModalRow(sel ? theme.Fg(ThemeToken::kAccent, theme.Bold(row_text))
                         : theme.Fg(ThemeToken::kText, row_text),
                     theme, inner_w));
  }
}

void OverlayController::AppendTreeSummaryInputBody(
    std::vector<std::string>& lines, const Theme& theme, int inner_w) const {
  lines.push_back(WrapModalRow(
      theme.Fg(ThemeToken::kMuted, "Focus instructions for branch summary:"),
      theme, inner_w));
  lines.push_back(WrapModalRow(
      theme.Fg(ThemeToken::kWarning,
               "instructions: " + tree_.summary_instructions + "_"),
      theme, inner_w));
}

void OverlayController::AppendTreeOverlayBody(
    std::vector<std::string>& lines, const pike::session::ReadModelBase& base,
    const Theme& theme, int inner_w, int max_h) {
  if (tree_.sub_mode == TreeSubMode::kSummaryChoice) {
    AppendTreeSummaryChoiceBody(lines, theme, inner_w);
    return;
  }
  if (tree_.sub_mode == TreeSubMode::kSummaryCustomInput) {
    AppendTreeSummaryInputBody(lines, theme, inner_w);
    return;
  }

  if (!tree_.search_query.empty()) {
    lines.push_back(WrapModalRow(
        theme.Fg(ThemeToken::kWarning, "search: " + tree_.search_query + "_"),
        theme, inner_w));
  }

  const std::string mode_badge = TreeFilterBadge(tree_.filter_mode);

  if (tree_.visible_rows.empty()) {
    lines.push_back(WrapModalRow(
        theme.Fg(ThemeToken::kMuted, "  No entries found"), theme, inner_w));
    lines.push_back(WrapModalRow(
        theme.Fg(ThemeToken::kMuted, "  (0/0) " + mode_badge), theme, inner_w));
    return;
  }

  const int count = static_cast<int>(tree_.visible_rows.size());
  tree_.selected_index =
      std::min(tree_.selected_index, static_cast<std::size_t>(count - 1));
  const int body_rows =
      std::max(1, max_h - (tree_.search_query.empty() ? 5 : 6));
  const int start =
      count > body_rows
          ? std::clamp(static_cast<int>(tree_.selected_index) - body_rows / 2,
                       0, count - body_rows)
          : 0;
  const int end = std::min(count, start + body_rows);

  std::vector<RenderedTreeRow> rendered_rows;
  rendered_rows.reserve(static_cast<std::size_t>(end - start));

  for (int i = start; i < end; ++i) {
    const TreeFlatRow& row = tree_.visible_rows[static_cast<std::size_t>(i)];
    const TreeNode& node = tree_.nodes[row.node_index];
    const bool sel = static_cast<std::size_t>(i) == tree_.selected_index;
    const bool on_active =
        node.on_active_branch || tree_.active_path_ids.contains(node.id) ||
        (!base.active_cursor.empty() && node.id == base.active_cursor);

    const std::string prefix = BuildTreePrefix(row, tree_.multiple_roots);
    const std::string prefix_styled = theme.Fg(ThemeToken::kDim, prefix);
    const std::string path_marker =
        on_active ? theme.Fg(ThemeToken::kAccent, "• ") : std::string{};
    const std::string prefix_and_marker = prefix_styled + path_marker;

    std::string label_part;
    if (node.label.has_value() && !node.label->empty()) {
      label_part = theme.Fg(ThemeToken::kWarning,
                            "[" + SanitizeUntrustedOneLine(*node.label) + "] ");
    }

    const std::string ts =
        tree_.show_timestamps ? FormatTreeTimestamp(node) : std::string{};
    const std::string time_part =
        ts.empty() ? std::string{} : theme.Fg(ThemeToken::kMuted, ts + " ");

    const std::string content_part = FormatNodeContentStyled(node, theme, sel);
    std::string fold_badge;
    if (row.hidden_descendants > 0) {
      fold_badge =
          theme.Fg(ThemeToken::kAccent,
                   " [+" + std::to_string(row.hidden_descendants) + "]");
    }

    const std::string gutter =
        sel ? theme.Fg(ThemeToken::kAccent, "› ") : std::string{"  "};
    const std::string body =
        prefix_and_marker + label_part + time_part + content_part + fold_badge;
    rendered_rows.push_back(RenderedTreeRow{
        .gutter = gutter,
        .body = body,
        .anchor_col = VisibleWidth(prefix_and_marker),
        .body_width = VisibleWidth(body),
        .is_selected = sel,
    });
  }

  for (std::string& row_line :
       RenderHorizontalTreeViewport(rendered_rows, theme, inner_w)) {
    lines.push_back(std::move(row_line));
  }

  const std::string status_line =
      "  (" + std::to_string(tree_.selected_index + 1) + "/" +
      std::to_string(tree_.visible_rows.size()) + ") " + mode_badge;
  lines.push_back(
      WrapModalRow(theme.Fg(ThemeToken::kMuted, status_line), theme, inner_w));
}

void OverlayController::SelectVisibleTreeIndex(std::size_t index,
                                               OverlayHost& host) {
  if (tree_.visible_rows.empty()) {
    return;
  }
  tree_.selected_index = std::min(index, tree_.visible_rows.size() - 1);
  tree_.last_selected_id =
      tree_.nodes[tree_.visible_rows[tree_.selected_index].node_index].id;
  host.OnRequestRender();
}

void OverlayController::ApplyTreeFilterMode(TreeFilterMode mode,
                                            OverlayHost& host) {
  tree_.filter_mode = mode;
  tree_.folded_ids.clear();
  RebuildTreeView();
  host.OnRequestRender();
}

bool OverlayController::HandleTreeNavigationKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    OverlayHost& host) {
  constexpr std::size_t kPageStep = 8;
  if (keybindings.Matches(event, "tui.select.up")) {
    if (!tree_.visible_rows.empty()) {
      const std::size_t n = tree_.visible_rows.size();
      SelectVisibleTreeIndex((tree_.selected_index + n - 1) % n, host);
    }
    return true;
  }
  if (keybindings.Matches(event, "tui.select.down")) {
    if (!tree_.visible_rows.empty()) {
      const std::size_t n = tree_.visible_rows.size();
      SelectVisibleTreeIndex((tree_.selected_index + 1) % n, host);
    }
    return true;
  }
  if (keybindings.Matches(event, "tui.select.page_up") ||
      keybindings.Matches(event, "tui.editor.cursor_left")) {
    if (!tree_.visible_rows.empty()) {
      const std::size_t next = tree_.selected_index > kPageStep
                                   ? tree_.selected_index - kPageStep
                                   : 0;
      SelectVisibleTreeIndex(next, host);
    }
    return true;
  }
  if (keybindings.Matches(event, "tui.select.page_down") ||
      keybindings.Matches(event, "tui.editor.cursor_right")) {
    if (!tree_.visible_rows.empty()) {
      SelectVisibleTreeIndex(tree_.selected_index + kPageStep, host);
    }
    return true;
  }
  if (keybindings.Matches(event, "app.tree.fold_or_up")) {
    if (tree_.visible_rows.empty()) {
      return true;
    }
    const std::string cur_id =
        tree_.nodes[tree_.visible_rows[tree_.selected_index].node_index].id;
    const auto cit = tree_.visible_children.find(cur_id);
    const bool has_visible_children =
        cit != tree_.visible_children.end() && !cit->second.empty();
    if (!tree_.folded_ids.contains(cur_id) && has_visible_children) {
      tree_.folded_ids.insert(cur_id);
      tree_.last_selected_id = cur_id;
      RebuildTreeView();
      host.OnRequestRender();
      return true;
    }
    if (const auto pit = tree_.visible_parent.find(cur_id);
        pit != tree_.visible_parent.end() && !pit->second.empty()) {
      SelectVisibleTreeIndex(FindNearestVisibleTreeIndex(pit->second), host);
    }
    return true;
  }
  if (keybindings.Matches(event, "app.tree.unfold_or_down")) {
    if (tree_.visible_rows.empty()) {
      return true;
    }
    const std::string cur_id =
        tree_.nodes[tree_.visible_rows[tree_.selected_index].node_index].id;
    if (tree_.folded_ids.contains(cur_id)) {
      tree_.folded_ids.erase(cur_id);
      tree_.last_selected_id = cur_id;
      RebuildTreeView();
      host.OnRequestRender();
      return true;
    }
    if (const auto cit = tree_.visible_children.find(cur_id);
        cit != tree_.visible_children.end() && !cit->second.empty()) {
      SelectVisibleTreeIndex(FindNearestVisibleTreeIndex(cit->second.front()),
                             host);
    }
    return true;
  }
  return false;
}

bool OverlayController::HandleTreeFilterKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    OverlayHost& host) {
  if (keybindings.Matches(event, "app.tree.filter.default")) {
    ApplyTreeFilterMode(TreeFilterMode::kDefault, host);
    return true;
  }
  struct ToggleFilter {
    std::string_view action;
    TreeFilterMode mode;
  };
  constexpr std::array<ToggleFilter, 4> kToggleFilters = {{
      {"app.tree.filter.no_tools", TreeFilterMode::kNoTools},
      {"app.tree.filter.user_only", TreeFilterMode::kUserOnly},
      {"app.tree.filter.labeled_only", TreeFilterMode::kLabeledOnly},
      {"app.tree.filter.all", TreeFilterMode::kAll},
  }};
  for (const auto& entry : kToggleFilters) {
    if (keybindings.Matches(event, entry.action)) {
      const TreeFilterMode next = tree_.filter_mode == entry.mode
                                      ? TreeFilterMode::kDefault
                                      : entry.mode;
      ApplyTreeFilterMode(next, host);
      return true;
    }
  }
  if (keybindings.Matches(event, "app.tree.filter.cycle_backward")) {
    ApplyTreeFilterMode(CycleTreeFilterMode(tree_.filter_mode, -1), host);
    return true;
  }
  if (keybindings.Matches(event, "app.tree.filter.cycle_forward")) {
    ApplyTreeFilterMode(CycleTreeFilterMode(tree_.filter_mode, 1), host);
    return true;
  }
  return false;
}

bool OverlayController::HandleTreeActionKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    const pike::session::ReadModelBase& base, OverlayHost& host) {
  if (keybindings.Matches(event, "app.tree.toggle_label_timestamp")) {
    tree_.show_timestamps = !tree_.show_timestamps;
    host.OnRequestRender();
    return true;
  }
  if (keybindings.Matches(event, "app.message.copy")) {
    if (!tree_.visible_rows.empty()) {
      const TreeNode& node =
          tree_.nodes[tree_.visible_rows[tree_.selected_index].node_index];
      host.OnCopyTreeNode(node.raw_copy_text);
    }
    return true;
  }
  if (keybindings.Matches(event, "app.tree.edit_label")) {
    if (!tree_.visible_rows.empty()) {
      const TreeNode& node =
          tree_.nodes[tree_.visible_rows[tree_.selected_index].node_index];
      if (!node.id.empty()) {
        label_target_id_ = node.id;
        filter_ = node.label.value_or(std::string{});
        kind_ = OverlayKind::kTreeLabelInput;
        host.OnRequestRender();
      }
    }
    return true;
  }
  if (keybindings.Matches(event, "tui.select.cancel")) {
    if (!tree_.search_query.empty()) {
      tree_.search_query.clear();
      tree_.folded_ids.clear();
      RebuildTreeView();
    } else {
      Close();
    }
    host.OnRequestRender();
    return true;
  }
  if (keybindings.Matches(event, "tui.select.confirm")) {
    if (tree_.visible_rows.empty()) {
      Close();
      host.OnRequestRender();
      return true;
    }
    const std::string target_id =
        tree_.nodes[tree_.visible_rows[tree_.selected_index].node_index].id;
    if (!tree_.active_leaf_id.empty() && target_id == tree_.active_leaf_id) {
      Close();
      host.OnStatusMessage("already at selected point");
      host.OnRequestRender();
      return true;
    }
    if (!base.resources.settings.tui.branch_summary.skip_prompt &&
        HasAbandonedBranchRecords(target_id)) {
      tree_.sub_mode = TreeSubMode::kSummaryChoice;
      tree_.pending_target_id = target_id;
      tree_.summary_choice_index = 0;
      tree_.summary_instructions.clear();
      host.OnRequestRender();
      return true;
    }
    Close();
    host.OnSwitchBranch(BranchSwitchRequest{
        .record_id = target_id,
        .generate_summary = false,
    });
    return true;
  }
  return false;
}

void OverlayController::HandleTreeBrowseKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    const pike::session::ReadModelBase& base, OverlayHost& host) {
  if (HandleTreeNavigationKey(event, keybindings, host) ||
      HandleTreeFilterKey(event, keybindings, host) ||
      HandleTreeActionKey(event, keybindings, base, host)) {
    return;
  }
  if (keybindings.Matches(event, "tui.editor.delete_char_backward") ||
      event.key == Key::kBackspace) {
    if (!tree_.search_query.empty()) {
      tree_.search_query.resize(
          PreviousCodepoint(tree_.search_query, tree_.search_query.size()));
      tree_.folded_ids.clear();
      RebuildTreeView();
      host.OnRequestRender();
    }
    return;
  }
  if (event.key == Key::kText && !event.ctrl && !event.alt && !event.super &&
      !event.text.empty()) {
    tree_.search_query += event.text;
    tree_.folded_ids.clear();
    RebuildTreeView();
    host.OnRequestRender();
  }
}

void OverlayController::HandleTreeSummaryChoiceKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    OverlayHost& host) {
  if (keybindings.Matches(event, "tui.select.cancel")) {
    tree_.sub_mode = TreeSubMode::kBrowse;
    tree_.pending_target_id.clear();
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.select.up")) {
    tree_.summary_choice_index =
        (tree_.summary_choice_index + kSummaryChoiceCount - 1) %
        kSummaryChoiceCount;
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.select.down")) {
    tree_.summary_choice_index =
        (tree_.summary_choice_index + 1) % kSummaryChoiceCount;
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.select.confirm")) {
    const std::string target_id = tree_.pending_target_id;
    if (tree_.summary_choice_index == 0) {
      Close();
      host.OnSwitchBranch(BranchSwitchRequest{
          .record_id = target_id,
          .generate_summary = false,
      });
    } else if (tree_.summary_choice_index == 1) {
      Close();
      host.OnSwitchBranch(BranchSwitchRequest{
          .record_id = target_id,
          .generate_summary = true,
      });
    } else {
      tree_.sub_mode = TreeSubMode::kSummaryCustomInput;
      tree_.summary_instructions.clear();
      host.OnRequestRender();
    }
  }
}

void OverlayController::HandleTreeSummaryInputKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    OverlayHost& host) {
  if (keybindings.Matches(event, "tui.select.cancel")) {
    tree_.sub_mode = TreeSubMode::kSummaryChoice;
    tree_.summary_instructions.clear();
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.select.confirm")) {
    const std::string target_id = tree_.pending_target_id;
    const std::string instructions = tree_.summary_instructions;
    Close();
    host.OnSwitchBranch(BranchSwitchRequest{
        .record_id = target_id,
        .generate_summary = true,
        .summary_instructions = instructions,
    });
    return;
  }
  if ((keybindings.Matches(event, "tui.editor.delete_char_backward") ||
       event.key == Key::kBackspace) &&
      !tree_.summary_instructions.empty()) {
    tree_.summary_instructions.resize(PreviousCodepoint(
        tree_.summary_instructions, tree_.summary_instructions.size()));
    host.OnRequestRender();
  } else if (event.key == Key::kText && !event.ctrl && !event.alt &&
             !event.super && !event.text.empty()) {
    tree_.summary_instructions += event.text;
    host.OnRequestRender();
  }
}

void OverlayController::HandleTreeKey(const InputEvent& event,
                                      const KeybindingsManager& keybindings,
                                      const pike::session::ReadModelBase& base,
                                      OverlayHost& host) {
  switch (tree_.sub_mode) {
    case TreeSubMode::kBrowse:
      HandleTreeBrowseKey(event, keybindings, base, host);
      return;
    case TreeSubMode::kSummaryChoice:
      HandleTreeSummaryChoiceKey(event, keybindings, host);
      return;
    case TreeSubMode::kSummaryCustomInput:
      HandleTreeSummaryInputKey(event, keybindings, host);
      return;
  }
}

}  // namespace pike::tui::detail
