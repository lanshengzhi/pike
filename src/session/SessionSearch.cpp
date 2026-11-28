#include "SessionSearch.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <variant>
#include <vector>

namespace pike::session::detail {
namespace {

void AppendAssistantBlockSearchableText(const pike::ai::AssistantBlock& block,
                                        std::string& out) {
  std::visit(
      [&out](const auto& item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
          if (!item.text.empty()) {
            if (!out.empty()) {
              out += '\n';
            }
            out += item.text;
          }
        } else if constexpr (std::is_same_v<T, pike::ai::ToolUseBlock>) {
          if (!out.empty()) {
            out += '\n';
          }
          out += item.name + " " + item.input_json;
        } else if constexpr (std::is_same_v<T, pike::ai::ThinkingBlock>) {
          // Reasoning blocks are excluded from transcript search snippets.
        } else {
          static_assert(false, "unhandled assistant block");
        }
      },
      block);
}

std::string ToLowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    const auto c = static_cast<unsigned char>(ch);
    out.push_back(static_cast<char>(std::tolower(c)));
  }
  return out;
}

std::vector<std::string> TokenizeQuery(std::string_view query) {
  std::vector<std::string> tokens;
  std::unordered_set<std::string> seen;
  std::string cur;
  auto flush = [&]() {
    if (!cur.empty()) {
      if (seen.insert(cur).second) {
        tokens.push_back(cur);
      }
      cur.clear();
    }
  };
  for (const char ch : query) {
    const auto c = static_cast<unsigned char>(ch);
    if (std::isalnum(c) != 0 || c == '_') {
      cur.push_back(static_cast<char>(std::tolower(c)));
    } else {
      flush();
    }
  }
  flush();
  return tokens;
}

std::string BuildHighlightedSnippet(std::string_view text,
                                    std::string_view lower_text,
                                    const std::vector<std::string>& terms) {
  std::size_t best_pos = std::string::npos;
  std::size_t best_len = 0;
  for (const std::string& term : terms) {
    const std::size_t pos = lower_text.find(term);
    if (pos != std::string::npos && pos < best_pos) {
      best_pos = pos;
      best_len = term.size();
    }
  }
  if (best_pos == std::string::npos) {
    return std::string{text.substr(0, std::min<std::size_t>(text.size(), 96))};
  }
  const std::size_t window_start = best_pos > 32 ? best_pos - 32 : 0;
  const std::size_t window_end =
      std::min<std::size_t>(text.size(), best_pos + best_len + 64);
  std::string snippet;
  if (window_start > 0) {
    snippet += "...";
  }
  snippet.append(text.substr(window_start, best_pos - window_start));
  snippet.push_back('[');
  snippet.append(text.substr(best_pos, best_len));
  snippet.push_back(']');
  snippet.append(
      text.substr(best_pos + best_len, window_end - (best_pos + best_len)));
  if (window_end < text.size()) {
    snippet += "...";
  }
  return snippet;
}

}  // namespace

std::string ExtractSearchableText(const ConversationRecord& record) {
  std::string out;
  std::visit(
      [&out](const auto& rec) {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          out = rec.text;
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          out = rec.text;
          for (const auto& tc : rec.tool_calls) {
            if (!out.empty()) {
              out += '\n';
            }
            out += tc.name + " " + tc.arguments;
          }
          if (out.empty() && !rec.blocks.empty()) {
            for (const pike::ai::AssistantBlock& blk : rec.blocks) {
              AppendAssistantBlockSearchableText(blk, out);
            }
          }
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          out = rec.tool_name + "\n" + rec.content.substr(0, 16384);
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          out = rec.command + "\n" + rec.output.substr(0, 16384);
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord> ||
                             std::is_same_v<T, CompactionBoundaryRecord>) {
          out = rec.summary;
        } else if constexpr (std::is_same_v<T, SessionInfoRecord>) {
          out = rec.name.value_or("");
        } else if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                             std::is_same_v<T, RuntimeContextDeltaRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, LabelRecord>) {
          // Non-searchable metadata.
        } else {
          static_assert(false, "unhandled conversation record");
        }
      },
      record);
  return out;
}

std::vector<SessionSearchHit> SearchSessionSnapshots(
    std::span<const SessionSnapshot> snapshots, std::string_view query,
    std::size_t limit) {
  std::vector<SessionSearchHit> hits;
  if (limit == 0) {
    return hits;
  }
  const std::vector<std::string> terms = TokenizeQuery(query);
  if (terms.empty()) {
    return hits;
  }

  for (const SessionSnapshot& snap : snapshots) {
    for (const StoredRecord& rec : snap.records) {
      const std::string text = ExtractSearchableText(rec.record);
      if (text.empty()) {
        continue;
      }
      const std::string lower = ToLowerAscii(text);
      std::size_t matched_terms = 0;
      std::size_t total_occurrences = 0;
      for (const std::string& term : terms) {
        std::size_t pos = lower.find(term);
        if (pos == std::string::npos) {
          continue;
        }
        ++matched_terms;
        while (pos != std::string::npos) {
          ++total_occurrences;
          pos = lower.find(term, pos + term.size());
        }
      }
      if (matched_terms == 0) {
        continue;
      }
      const double score =
          static_cast<double>(matched_terms * 100U + total_occurrences);
      hits.push_back(SessionSearchHit{
          .session_id = snap.header.id,
          .record_id = rec.id,
          .title = snap.summary.title,
          .workspace_root = snap.header.cwd,
          .kind = std::string{ConversationRecordKind(rec.record)},
          .snippet = BuildHighlightedSnippet(text, lower, terms),
          .created_at_ms = rec.created_at_ms,
          .score = score,
      });
    }
  }

  std::sort(hits.begin(), hits.end(),
            [](const SessionSearchHit& a, const SessionSearchHit& b) {
              if (a.score != b.score) {
                return a.score > b.score;
              }
              if (a.created_at_ms != b.created_at_ms) {
                return a.created_at_ms > b.created_at_ms;
              }
              return a.record_id < b.record_id;
            });
  if (hits.size() > limit) {
    hits.resize(limit);
  }
  return hits;
}

}  // namespace pike::session::detail
