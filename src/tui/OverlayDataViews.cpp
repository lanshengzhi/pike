#include "OverlayInternal.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "ToolRenderers.hpp"
#include "Unicode.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Utf8.hpp"

#include <regex.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui::detail {
namespace {

// ---- Session Overlay Helpers ----------------------------------------------

constexpr double kTierNameScore = 0.0;
constexpr double kTierTextScore = 1'000'000.0;
constexpr double kTierFuzzyScore = 2'000'000.0;
constexpr std::size_t kMaxRegexPatternLen = 512;
constexpr std::size_t kNoParent = std::string::npos;
constexpr TextInputOptions kLineEditOpts{
    .allow_ctrl_u = true,
    .allow_ctrl_w = true,
    .allow_paste = true,
    .ignore_newlines = false,
};

std::string NormalizeWhitespaceLower(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  bool pending = false;
  for (const char c : text) {
    if (pike::IsAsciiSpace(c)) {
      if (!out.empty()) pending = true;
    } else {
      if (std::exchange(pending, false)) out.push_back(' ');
      out.push_back(pike::ToLowerAsciiChar(c));
    }
  }
  return out;
}

bool IsActiveSession(const pike::session::SessionSummary& s,
                     std::string_view cur_path, std::string_view cur_id) {
  if (!cur_path.empty() && !s.path.empty()) {
    return CanonicalPathKey(s.path) == CanonicalPathKey(cur_path);
  }
  return !cur_id.empty() && s.session_id == cur_id;
}

std::string FormatRelativeAge(std::int64_t ts_ms, std::int64_t now_ms) {
  if (ts_ms <= 0 || now_ms <= ts_ms) return "now";
  const std::int64_t diff = now_ms - ts_ms;
  if (diff < 60'000) return "now";
  if (diff < 3'600'000) return std::to_string(diff / 60'000) + "m";
  if (diff < 86'400'000) return std::to_string(diff / 3'600'000) + "h";
  const std::int64_t days = diff / 86'400'000;
  if (days < 7) return std::to_string(days) + "d";
  if (days < 30) return std::to_string(days / 7) + "w";
  if (days < 365) return std::to_string(days / 30) + "mo";
  return std::to_string(days / 365) + "y";
}

std::string CompactTailPath(std::string_view raw_path, int max_w) {
  const std::string s = SanitizeUntrustedOneLine(ShortenHomePath(raw_path));
  if (max_w <= 0 || VisibleWidth(s) <= max_w) return s;
  if (max_w <= 3) return TruncateToWidth(s, max_w, "");
  std::size_t pos = s.size();
  while (pos > 0) {
    const std::size_t prev = PreviousCodepoint(s, pos);
    if (VisibleWidth(std::string_view{s}.substr(prev)) > max_w - 3) break;
    pos = prev;
  }
  return "..." + s.substr(pos);
}

std::string TranslateRegexShorthands(std::string_view pattern) {
  struct Map {
    char code;
    std::string_view outside, inside;
  };
  constexpr std::array<Map, 6> kMap = {{
      {'d', "[0-9]", "0-9"},
      {'D', "[^0-9]", ""},
      {'w', "[[:alnum:]_]", "[:alnum:]_"},
      {'W', "[^[:alnum:]_]", ""},
      {'s', "[[:space:]]", "[:space:]"},
      {'S', "[^[:space:]]", ""},
  }};
  std::string out;
  out.reserve(pattern.size() + 16U);
  bool in_class = false;
  for (std::size_t i = 0; i < pattern.size(); ++i) {
    const char c = pattern[i];
    if (c == '\\' && i + 1 < pattern.size()) {
      const char next = pattern[++i];
      std::string_view repl;
      for (const auto& m : kMap) {
        if (m.code == next) repl = in_class ? m.inside : m.outside;
      }
      if (!repl.empty()) {
        out += repl;
      } else {
        out.push_back(c);
        out.push_back(next);
      }
      continue;
    }
    if (!in_class && c == '(' && i + 2 < pattern.size() &&
        pattern[i + 1] == '?' && pattern[i + 2] == ':') {
      out.push_back('(');
      i += 2;
      continue;
    }
    if (c == '[' && !in_class)
      in_class = true;
    else if (c == ']' && in_class)
      in_class = false;
    out.push_back(c);
  }
  return out;
}

class CompiledRegex {
 public:
  CompiledRegex() = default;
  ~CompiledRegex() { Reset(); }
  CompiledRegex(const CompiledRegex&) = delete;
  CompiledRegex& operator=(const CompiledRegex&) = delete;
  CompiledRegex(CompiledRegex&& o) noexcept
      : re_(o.re_), compiled_(std::exchange(o.compiled_, false)) {}
  CompiledRegex& operator=(CompiledRegex&& o) noexcept {
    if (this != &o) {
      Reset();
      re_ = o.re_;
      compiled_ = std::exchange(o.compiled_, false);
    }
    return *this;
  }

  bool Compile(std::string_view pattern, std::string& error_out) {
    Reset();
    error_out.clear();
    if (pattern.empty() || pattern.size() > kMaxRegexPatternLen) {
      error_out = pattern.empty() ? "Empty regex" : "Regex pattern too long";
      return false;
    }
    const std::string translated = TranslateRegexShorthands(pattern);
    if (const int rc = ::regcomp(&re_, translated.c_str(),
                                 REG_EXTENDED | REG_ICASE | REG_NOSUB);
        rc != 0) {
      std::array<char, 256> buf{};
      (void)::regerror(rc, &re_, buf.data(), buf.size());
      error_out = buf[0] != '\0' ? std::string{buf.data()} : "Invalid regex";
      return false;
    }
    return (compiled_ = true);
  }

  [[nodiscard]] bool Match(std::string_view text) const {
    return compiled_ &&
           ::regexec(&re_, std::string{text}.c_str(), 0U, nullptr, 0) == 0;
  }

 private:
  void Reset() noexcept {
    if (std::exchange(compiled_, false)) ::regfree(&re_);
  }
  regex_t re_{};
  bool compiled_{false};
};

struct ParsedSessionQuery {
  enum class Mode : std::uint8_t { kAll = 0, kTokens, kRegex };
  struct Token {
    bool is_phrase{false};
    std::string value{};
  };
  Mode mode{Mode::kAll};
  std::vector<Token> tokens{};
  CompiledRegex regex{};
  std::string error{};
};

ParsedSessionQuery ParseSessionQuery(std::string_view raw) {
  const std::string trimmed{pike::TrimAscii(raw)};
  if (trimmed.empty()) return {};
  if (trimmed.starts_with("re:")) {
    ParsedSessionQuery q{.mode = ParsedSessionQuery::Mode::kRegex};
    q.regex.Compile(pike::TrimAscii(std::string_view{trimmed}.substr(3)),
                    q.error);
    return q;
  }
  ParsedSessionQuery q{.mode = ParsedSessionQuery::Mode::kTokens};
  std::string buf;
  bool in_quote = false;
  auto flush = [&](bool phrase) {
    const std::string val{pike::TrimAscii(buf)};
    buf.clear();
    if (!val.empty()) q.tokens.push_back({phrase, val});
  };
  for (const char ch : trimmed) {
    if (ch == '"') {
      flush(in_quote);
      in_quote = !in_quote;
    } else if (!in_quote && pike::IsAsciiSpace(ch)) {
      flush(false);
    } else {
      buf.push_back(ch);
    }
  }
  if (in_quote) {
    q.tokens.clear();
    buf.clear();
    for (const char ch : trimmed) {
      pike::IsAsciiSpace(ch) ? flush(false) : buf.push_back(ch);
    }
  }
  flush(false);
  return q;
}

std::optional<double> ScoreSession(const pike::session::SessionSummary& s,
                                   const ParsedSessionQuery& q) {
  if (q.mode == ParsedSessionQuery::Mode::kAll) return 0.0;
  const std::array<std::string_view, 4> others = {s.title, s.session_id,
                                                  s.first_message, s.cwd};
  if (q.mode == ParsedSessionQuery::Mode::kRegex) {
    if (!q.error.empty()) return std::nullopt;
    if (!s.name.empty() && q.regex.Match(s.name)) return kTierNameScore;
    for (const auto f : others) {
      if (!f.empty() && q.regex.Match(f)) return kTierTextScore;
    }
    return std::nullopt;
  }
  double total = 0.0;
  for (const auto& tok : q.tokens) {
    auto norm = [&](std::string_view v) {
      return tok.is_phrase ? NormalizeWhitespaceLower(v)
                           : pike::ToLowerAscii(v);
    };
    const std::string needle = norm(tok.value);
    if (needle.empty()) continue;
    std::optional<double> score;
    if (const std::string name_n = norm(s.name);
        !name_n.empty() && name_n.find(needle) != std::string::npos) {
      score = kTierNameScore + FuzzyMatch(needle, name_n).score;
    } else {
      for (const auto f : others) {
        if (const std::string fn = norm(f);
            !fn.empty() && fn.find(needle) != std::string::npos) {
          score = kTierTextScore;
          break;
        }
      }
      if (!score && !tok.is_phrase) {
        double best = std::numeric_limits<double>::infinity();
        for (const std::string_view f :
             {std::string_view{s.name}, std::string_view{s.title},
              std::string_view{s.first_message}, std::string_view{s.session_id},
              std::string_view{s.cwd}}) {
          if (f.empty()) continue;
          if (const auto r = FuzzyMatch(tok.value, f);
              r.matches && r.score < best) {
            best = r.score;
            score = kTierFuzzyScore + best;
          }
        }
      }
    }
    if (!score) return std::nullopt;
    total += *score;
  }
  return total;
}

bool CompareSummariesRecent(const pike::session::SessionSummary& a,
                            const pike::session::SessionSummary& b) noexcept {
  if (a.updated_ms != b.updated_ms) return a.updated_ms > b.updated_ms;
  if (a.created_ms != b.created_ms) return a.created_ms > b.created_ms;
  return a.session_id < b.session_id;
}

std::vector<SessionRow> BuildThreadedSessionRows(
    const std::vector<pike::session::SessionSummary>& summaries,
    const std::vector<std::size_t>& candidates) {
  struct Node {
    std::size_t idx{0}, parent{kNoParent};
    std::vector<std::size_t> children{};
    std::int64_t latest{0};
  };
  std::vector<Node> nodes;
  nodes.reserve(candidates.size());
  std::unordered_map<std::string, std::size_t> by_path;
  for (const std::size_t idx : candidates) {
    const std::size_t id = nodes.size();
    nodes.push_back({idx, kNoParent, {}, summaries[idx].updated_ms});
    if (!summaries[idx].path.empty()) {
      by_path.try_emplace(CanonicalPathKey(summaries[idx].path), id);
    }
  }
  auto creates_cycle = [&](std::size_t node_idx, std::size_t cand) {
    std::size_t steps = 0;
    for (std::size_t cur = cand; cur != kNoParent && steps < nodes.size();
         ++steps) {
      if (cur == node_idx) return true;
      cur = nodes[cur].parent;
    }
    return steps >= nodes.size();
  };
  std::vector<std::size_t> roots;
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    const auto& s = summaries[nodes[i].idx];
    std::size_t parent = kNoParent;
    if (!s.parent_session_path.empty()) {
      if (const auto it = by_path.find(CanonicalPathKey(s.parent_session_path));
          it != by_path.end() && !creates_cycle(i, it->second)) {
        parent = it->second;
      }
    }
    if (parent != kNoParent) {
      nodes[i].parent = parent;
      nodes[parent].children.push_back(i);
    } else {
      roots.push_back(i);
    }
  }
  std::vector<bool> visited(nodes.size(), false);
  auto compute = [&](auto& self, std::size_t i) -> std::int64_t {
    if (visited[i]) return nodes[i].latest;
    visited[i] = true;
    for (const std::size_t c : nodes[i].children)
      nodes[i].latest = std::max(nodes[i].latest, self(self, c));
    return nodes[i].latest;
  };
  for (const std::size_t r : roots) compute(compute, r);

  auto cmp = [&](std::size_t a, std::size_t b) {
    return nodes[a].latest != nodes[b].latest
               ? nodes[a].latest > nodes[b].latest
               : CompareSummariesRecent(summaries[nodes[a].idx],
                                        summaries[nodes[b].idx]);
  };
  auto sort_sub = [&](auto& self, std::vector<std::size_t>& kids) -> void {
    std::sort(kids.begin(), kids.end(), cmp);
    for (const std::size_t id : kids) self(self, nodes[id].children);
  };
  sort_sub(sort_sub, roots);

  std::vector<SessionRow> rows;
  rows.reserve(nodes.size());
  auto flatten = [&](auto& self, std::size_t i, int depth,
                     std::vector<bool> anc, bool last) -> void {
    const auto& n = nodes[i];
    rows.push_back({false, n.idx, depth, last, anc});
    for (std::size_t k = 0; k < n.children.size(); ++k) {
      auto next = anc;
      if (next.size() < 8) next.push_back(depth > 0 ? !last : false);
      self(self, n.children[k], depth + 1, std::move(next),
           k + 1 == n.children.size());
    }
  };
  for (std::size_t i = 0; i < roots.size(); ++i) {
    flatten(flatten, roots[i], 0, {}, i + 1 == roots.size());
  }
  return rows;
}

struct SessionTarget {
  bool new_session{false};
  std::string path{}, id{};
};

SessionTarget CaptureSessionTarget(const SessionOverlay& s) {
  if (s.list.index >= s.rows.size()) return {};
  const auto& row = s.rows[s.list.index];
  if (row.is_new_session) return {.new_session = true};
  if (row.summary_index < s.summaries.size()) {
    const auto& sum = s.summaries[row.summary_index];
    return {false, sum.path, sum.session_id};
  }
  return {};
}

void ResetSessionRename(SessionOverlay& s) noexcept {
  s.renaming = false;
  s.rename_target_path.clear();
  s.rename_input.Clear();
}

void RebuildSessionRows(SessionOverlay& s, const SessionTarget& target = {}) {
  s.rows.clear();
  const std::string trimmed{pike::TrimAscii(s.list.filter.value)};
  const auto parsed = ParseSessionQuery(trimmed);
  s.search_error = parsed.error;

  std::vector<std::pair<std::size_t, double>> cands;
  cands.reserve(s.summaries.size());
  for (std::size_t i = 0; i < s.summaries.size(); ++i) {
    if (s.named_only && pike::TrimAscii(s.summaries[i].name).empty()) continue;
    if (const auto sc = ScoreSession(s.summaries[i], parsed)) {
      cands.emplace_back(i, *sc);
    }
  }
  if (trimmed.empty() && !s.named_only)
    s.rows.push_back({.is_new_session = true});
  if (s.sort_mode == SessionSortMode::kThreaded && trimmed.empty()) {
    std::vector<std::size_t> ids;
    ids.reserve(cands.size());
    for (const auto& [idx, _] : cands) ids.push_back(idx);
    auto tree = BuildThreadedSessionRows(s.summaries, ids);
    s.rows.insert(s.rows.end(), std::make_move_iterator(tree.begin()),
                  std::make_move_iterator(tree.end()));
  } else {
    auto cmp_recent = [&](auto a, auto b) {
      return CompareSummariesRecent(s.summaries[a.first], s.summaries[b.first]);
    };
    if (s.sort_mode == SessionSortMode::kRecent) {
      std::sort(cands.begin(), cands.end(), cmp_recent);
    } else if (s.sort_mode == SessionSortMode::kMessages) {
      std::sort(cands.begin(), cands.end(), [&](auto a, auto b) {
        const auto &sa = s.summaries[a.first], &sb = s.summaries[b.first];
        return sa.message_count != sb.message_count
                   ? sa.message_count > sb.message_count
               : sa.record_count != sb.record_count
                   ? sa.record_count > sb.record_count
                   : cmp_recent(a, b);
      });
    } else {
      std::sort(cands.begin(), cands.end(), [&](auto a, auto b) {
        return a.second != b.second ? a.second < b.second : cmp_recent(a, b);
      });
    }
    for (const auto& [idx, _] : cands) s.rows.push_back({false, idx});
  }
  if (s.rows.empty()) {
    s.list.index = 0;
    return;
  }
  if (target.new_session && s.rows.front().is_new_session) {
    s.list.index = 0;
    return;
  }
  if (!target.path.empty() || !target.id.empty()) {
    const std::string key = CanonicalPathKey(target.path);
    if (const auto pos = FindIndexIf(s.rows.size(), [&](std::size_t i) {
          if (s.rows[i].is_new_session) return false;
          const auto& sum = s.summaries[s.rows[i].summary_index];
          return (!key.empty() && !sum.path.empty() &&
                  CanonicalPathKey(sum.path) == key) ||
                 (!target.id.empty() && sum.session_id == target.id);
        })) {
      s.list.index = *pos;
      return;
    }
  }
  s.list.Clamp(s.rows.size());
}

// ---- Tree Overlay Helpers -------------------------------------------------

constexpr int kTreeGutterWidth = 2;
constexpr std::size_t kMaxPreviewChars = 200;
constexpr std::size_t kMaxSearchableCopyBytes = 4096;

struct TreeFilterDesc {
  TreeFilterMode mode;
  std::string_view name, badge, action_id;
};

constexpr std::array<TreeFilterDesc, 5> kTreeFilters = {{
    {TreeFilterMode::kDefault, "default", "[default]",
     "app.tree.filter.default"},
    {TreeFilterMode::kNoTools, "no_tools", "[no_tools]",
     "app.tree.filter.no_tools"},
    {TreeFilterMode::kUserOnly, "user_only", "[user]",
     "app.tree.filter.user_only"},
    {TreeFilterMode::kLabeledOnly, "labeled_only", "[labeled]",
     "app.tree.filter.labeled_only"},
    {TreeFilterMode::kAll, "all", "[all]", "app.tree.filter.all"},
}};

const TreeFilterDesc& TreeFilterInfo(TreeFilterMode m) noexcept {
  for (const auto& d : kTreeFilters) {
    if (d.mode == m) return d;
  }
  return kTreeFilters[0];
}

const TreeNode& SelectedTreeNode(const TreeOverlay& t) {
  return t.nodes[t.visible_rows[t.selected_index].node_index];
}

template <typename Fn>
void WalkTreeAncestors(
    const std::vector<TreeNode>& nodes,
    const std::unordered_map<std::string, std::size_t>& id_map,
    std::string_view start_id, const Fn& fn) {
  std::string cur{start_id};
  for (std::size_t steps = 0; !cur.empty() && steps < nodes.size(); ++steps) {
    const auto it = id_map.find(cur);
    if (!fn(cur, it == id_map.end() ? std::optional<std::size_t>{}
                                    : std::optional<std::size_t>{it->second}) ||
        it == id_map.end()) {
      return;
    }
    cur = nodes[it->second].parent_id;
  }
}

std::string BoundedUtf8(std::string_view text, std::size_t max_bytes) {
  return std::string{text.substr(0, pike::utf8::SafeCutHead(text, max_bytes))};
}

std::string BoundedPreview(std::string_view raw, std::size_t max_bytes) {
  const std::string clean = SanitizeUntrustedOneLine(raw);
  return clean.size() > max_bytes ? (BoundedUtf8(clean, max_bytes) + "...")
                                  : clean;
}

std::string FormatToolCallPreview(std::string_view tool_name,
                                  std::string_view args_json) {
  auto path_or = [](const std::optional<std::string>& p,
                    std::string_view fb = {}) {
    return (p && !p->empty()) ? SanitizeUntrustedOneLine(*p) : std::string{fb};
  };
  auto tagged = [](std::string_view name, std::string_view detail) {
    return detail.empty()
               ? ("[" + std::string{name} + "]")
               : ("[" + std::string{name} + ": " + std::string{detail} + "]");
  };
  const auto c = DecodeBuiltinToolCall(tool_name, args_json);
  switch (c.kind) {
    case BuiltinToolCall::Kind::kRead:
      return "[read: " + path_or(c.path) + FormatReadRange(c) + "]";
    case BuiltinToolCall::Kind::kWrite:
      return "[write: " + path_or(c.path) + "]";
    case BuiltinToolCall::Kind::kEdit:
      return "[edit: " + path_or(c.path) + "]";
    case BuiltinToolCall::Kind::kBash:
      return "[bash: " + BoundedPreview(c.command.value_or(""), 50) + "]";
    case BuiltinToolCall::Kind::kGrep:
      return "[grep: /" + SanitizeUntrustedOneLine(c.pattern.value_or("")) +
             "/ in " + path_or(c.path, ".") + "]";
    case BuiltinToolCall::Kind::kFind:
      return "[find: " + SanitizeUntrustedOneLine(c.pattern.value_or("")) +
             " in " + path_or(c.path, ".") + "]";
    case BuiltinToolCall::Kind::kLs:
      return "[ls: " + path_or(c.path, ".") + "]";
    case BuiltinToolCall::Kind::kToolSearch:
      return tagged("tool_search", BoundedPreview(c.query.value_or(""), 50));
    case BuiltinToolCall::Kind::kCodemode: {
      std::string_view first;
      if (c.code) {
        for (std::string_view rem = *c.code; !rem.empty();) {
          const auto nl = rem.find('\n');
          const auto line = pike::TrimAscii(
              nl == std::string_view::npos ? rem : rem.substr(0, nl));
          if (!line.empty()) {
            first = line;
            break;
          }
          if (nl == std::string_view::npos) break;
          rem.remove_prefix(nl + 1);
        }
      }
      return tagged("codemode", BoundedPreview(first, 50));
    }
    case BuiltinToolCall::Kind::kGeneric:
      return tagged(
          tool_name.empty() ? "tool" : SanitizeUntrustedOneLine(tool_name),
          args_json.empty() ? "" : BoundedPreview(args_json, 40));
  }
  return "[tool]";
}

bool NodeMatchesTreeFilter(const TreeNode& n, TreeFilterMode mode,
                           std::string_view query, bool is_leaf) {
  if (n.kind == TreeNodeKind::kUsage) return false;
  const bool has_lbl = n.label && !n.label->empty();
  if (n.hide_in_default_unless_leaf && !is_leaf &&
      mode != TreeFilterMode::kAll && !has_lbl) {
    return false;
  }
  const bool ok = mode == TreeFilterMode::kAll ? true
                  : mode == TreeFilterMode::kUserOnly
                      ? (n.kind == TreeNodeKind::kUser)
                  : mode == TreeFilterMode::kLabeledOnly ? has_lbl
                  : mode == TreeFilterMode::kNoTools
                      ? (n.kind != TreeNodeKind::kToolResult &&
                         (n.kind != TreeNodeKind::kMetadata || has_lbl))
                      : (n.kind != TreeNodeKind::kMetadata || has_lbl);
  return ok && (query.empty() || FuzzyMatch(query, n.searchable_text).matches);
}

std::string NearestAncestorIn(
    const std::vector<TreeNode>& nodes,
    const std::unordered_map<std::string, std::size_t>& id_map,
    const std::unordered_set<std::string>& allowed, std::size_t idx) {
  std::string found;
  WalkTreeAncestors(nodes, id_map, nodes[idx].parent_id,
                    [&](std::string_view id, std::optional<std::size_t>) {
                      if (!allowed.contains(std::string{id})) return true;
                      found = std::string{id};
                      return false;
                    });
  return found;
}

std::size_t FindNearestVisibleTree(const TreeOverlay& t, std::string_view id) {
  if (t.visible_rows.empty()) return 0;
  std::unordered_map<std::string_view, std::size_t> by_id;
  by_id.reserve(t.visible_rows.size());
  for (std::size_t i = 0; i < t.visible_rows.size(); ++i) {
    by_id.emplace(t.nodes[t.visible_rows[i].node_index].id, i);
  }
  std::size_t result = t.visible_rows.size() - 1;
  WalkTreeAncestors(t.nodes, t.id_to_index, id,
                    [&](std::string_view cur, std::optional<std::size_t>) {
                      if (const auto it = by_id.find(cur); it != by_id.end()) {
                        result = it->second;
                        return false;
                      }
                      return true;
                    });
  return result;
}

void PopulateTreeGraph(TreeOverlay& t, std::vector<TreeNode> nodes,
                       std::string active_leaf_id) {
  t.nodes = std::move(nodes);
  t.active_leaf_id = std::move(active_leaf_id);
  t.id_to_index.clear();
  t.active_path_ids.clear();
  t.flat_order.clear();
  t.visible_rows.clear();
  t.visible_parent.clear();
  t.visible_children.clear();
  t.id_to_index.reserve(t.nodes.size());
  for (std::size_t i = 0; i < t.nodes.size(); ++i) {
    t.id_to_index.emplace(t.nodes[i].id, i);
    if (t.nodes[i].on_active_branch) t.active_path_ids.insert(t.nodes[i].id);
    if (!t.active_leaf_id.empty()) {
      t.nodes[i].is_active_leaf = (t.nodes[i].id == t.active_leaf_id);
    }
  }
  if (!t.active_leaf_id.empty()) {
    WalkTreeAncestors(t.nodes, t.id_to_index, t.active_leaf_id,
                      [&](std::string_view id, std::optional<std::size_t> idx) {
                        t.active_path_ids.emplace(id);
                        if (idx) t.nodes[*idx].on_active_branch = true;
                        return true;
                      });
  }

  std::vector<std::size_t> roots;
  std::vector<std::vector<std::size_t>> kids(t.nodes.size());
  for (std::size_t i = 0; i < t.nodes.size(); ++i) {
    const auto& n = t.nodes[i];
    const auto pit = (n.parent_id.empty() || n.parent_id == n.id)
                         ? t.id_to_index.end()
                         : t.id_to_index.find(n.parent_id);
    (pit == t.id_to_index.end() ? roots : kids[pit->second]).push_back(i);
  }
  auto dfs = [&](const std::vector<std::size_t>& r) {
    std::vector<std::size_t> out, st(r.rbegin(), r.rend());
    out.reserve(t.nodes.size());
    std::vector<bool> seen(t.nodes.size(), false);
    while (!st.empty()) {
      const std::size_t i = st.back();
      st.pop_back();
      if (seen[i]) continue;
      seen[i] = true;
      out.push_back(i);
      st.insert(st.end(), kids[i].rbegin(), kids[i].rend());
    }
    return out;
  };
  const auto pre = dfs(roots);
  std::vector<bool> has_act(t.nodes.size(), false);
  for (auto it = pre.rbegin(); it != pre.rend(); ++it) {
    bool act = t.active_path_ids.contains(t.nodes[*it].id);
    for (const std::size_t c : kids[*it]) act = act || has_act[c];
    has_act[*it] = act;
  }
  auto sort_act = [&](std::vector<std::size_t>& list) {
    std::stable_sort(list.begin(), list.end(),
                     [&](std::size_t a, std::size_t b) {
                       return has_act[a] && !has_act[b];
                     });
  };
  sort_act(roots);
  for (auto& c : kids) sort_act(c);
  t.flat_order = dfs(roots);
}

std::size_t CountFoldedDescendants(
    const std::vector<TreeNode>& nodes,
    const std::unordered_map<std::string, std::vector<std::size_t>>& m_kids,
    const std::string& root_id) {
  std::size_t cnt = 0;
  std::vector<std::string> hst;
  auto push_kids = [&](const std::string& id) {
    if (const auto it = m_kids.find(id); it != m_kids.end()) {
      for (const std::size_t c : it->second) hst.push_back(nodes[c].id);
    }
  };
  push_kids(root_id);
  while (!hst.empty()) {
    const std::string cur = std::move(hst.back());
    hst.pop_back();
    ++cnt;
    push_kids(cur);
  }
  return cnt;
}

void RebuildTreeView(TreeOverlay& t) {
  if (t.selected_index < t.visible_rows.size())
    t.last_selected_id = SelectedTreeNode(t).id;
  t.visible_rows.clear();
  t.visible_parent.clear();
  t.visible_children.clear();
  t.multiple_roots = false;

  std::vector<std::size_t> matching;
  std::unordered_set<std::string> match_ids;
  for (const std::size_t idx : t.flat_order) {
    const bool leaf =
        !t.active_leaf_id.empty() && t.nodes[idx].id == t.active_leaf_id;
    if (NodeMatchesTreeFilter(t.nodes[idx], t.filter_mode, t.search.value,
                              leaf)) {
      matching.push_back(idx);
      match_ids.insert(t.nodes[idx].id);
    }
  }
  if (matching.empty()) {
    t.selected_index = 0;
    return;
  }
  std::vector<std::size_t> m_roots;
  std::unordered_map<std::string, std::vector<std::size_t>> m_kids;
  for (const std::size_t idx : matching) {
    const std::string anc =
        NearestAncestorIn(t.nodes, t.id_to_index, match_ids, idx);
    (anc.empty() ? m_roots : m_kids[anc]).push_back(idx);
  }
  std::vector<std::size_t> vis_idx, st(m_roots.rbegin(), m_roots.rend());
  std::unordered_map<std::string, std::size_t> hidden_cnt;
  while (!st.empty()) {
    const std::size_t idx = st.back();
    st.pop_back();
    vis_idx.push_back(idx);
    const std::string& id = t.nodes[idx].id;
    if (t.folded_ids.contains(id)) {
      if (const std::size_t cnt = CountFoldedDescendants(t.nodes, m_kids, id);
          cnt > 0) {
        hidden_cnt[id] = cnt;
      }
      continue;
    }
    if (const auto kit = m_kids.find(id); kit != m_kids.end()) {
      st.insert(st.end(), kit->second.rbegin(), kit->second.rend());
    }
  }

  std::unordered_set<std::string> vis_set;
  for (const std::size_t idx : vis_idx) vis_set.insert(t.nodes[idx].id);
  std::vector<std::string> vis_roots;
  for (const std::size_t idx : vis_idx) {
    const std::string& id = t.nodes[idx].id;
    const std::string par =
        NearestAncestorIn(t.nodes, t.id_to_index, vis_set, idx);
    t.visible_parent[id] = par;
    (par.empty() ? vis_roots : t.visible_children[par]).push_back(id);
  }
  t.multiple_roots = vis_roots.size() > 1;

  struct Frame {
    std::string id;
    int indent;
    bool branched, conn, last;
    std::vector<TreeOverlay::GutterInfo> gutters;
    bool vroot_child;
  };
  std::vector<Frame> lstack;
  for (std::size_t i = vis_roots.size(); i > 0; --i) {
    lstack.push_back({vis_roots[i - 1],
                      t.multiple_roots ? 1 : 0,
                      t.multiple_roots,
                      t.multiple_roots,
                      i == vis_roots.size(),
                      {},
                      t.multiple_roots});
  }
  const std::vector<std::string> no_kids;
  t.visible_rows.reserve(vis_idx.size());
  while (!lstack.empty()) {
    auto f = std::move(lstack.back());
    lstack.pop_back();
    const auto nit = t.id_to_index.find(f.id);
    if (nit == t.id_to_index.end()) continue;
    const auto hit = hidden_cnt.find(f.id);
    t.visible_rows.push_back({nit->second, f.indent, f.conn, f.last, f.gutters,
                              f.vroot_child,
                              hit != hidden_cnt.end() ? hit->second : 0});
    const auto cit = t.visible_children.find(f.id);
    const auto& kids = cit != t.visible_children.end() ? cit->second : no_kids;
    const bool multi = kids.size() > 1;
    const int next_indent =
        (multi || (f.branched && f.indent > 0)) ? f.indent + 1 : f.indent;
    auto next_gutters = f.gutters;
    if (f.conn && !f.vroot_child) {
      const int disp = t.multiple_roots ? std::max(0, f.indent - 1) : f.indent;
      next_gutters.push_back({std::max(0, disp - 1), !f.last});
    }
    for (std::size_t i = kids.size(); i > 0; --i) {
      lstack.push_back({kids[i - 1], next_indent, multi, multi,
                        i == kids.size(), next_gutters, false});
    }
  }

  if (!t.last_selected_id.empty()) {
    t.selected_index = FindNearestVisibleTree(t, t.last_selected_id);
  } else if (t.selected_index >= t.visible_rows.size()) {
    t.selected_index = t.visible_rows.empty() ? 0 : t.visible_rows.size() - 1;
  }
  if (!t.visible_rows.empty()) t.last_selected_id = SelectedTreeNode(t).id;
}

bool HasAbandonedRecords(const TreeOverlay& t, std::string_view target_id) {
  if (t.active_leaf_id.empty() || target_id == t.active_leaf_id) return false;
  std::unordered_set<std::string> active_anc;
  WalkTreeAncestors(t.nodes, t.id_to_index, t.active_leaf_id,
                    [&](std::string_view id, std::optional<std::size_t>) {
                      active_anc.emplace(id);
                      return true;
                    });
  std::string lca;
  WalkTreeAncestors(t.nodes, t.id_to_index, target_id,
                    [&](std::string_view id, std::optional<std::size_t>) {
                      if (!active_anc.contains(std::string{id})) return true;
                      lca = std::string{id};
                      return false;
                    });
  bool abandoned = false;
  WalkTreeAncestors(
      t.nodes, t.id_to_index, t.active_leaf_id,
      [&](std::string_view id, std::optional<std::size_t> idx) {
        if (id == lca || !idx) return false;
        const auto k = t.nodes[*idx].kind;
        if (k != TreeNodeKind::kMetadata && k != TreeNodeKind::kUsage) {
          abandoned = true;
          return false;
        }
        return true;
      });
  return abandoned;
}

std::string FormatTreeTimestamp(const TreeNode& n) {
  const std::string_view pref =
      (n.label && !n.label->empty() && !n.label_timestamp.empty())
          ? std::string_view{n.label_timestamp}
          : std::string_view{n.timestamp};
  auto dig = [](char c) { return c >= '0' && c <= '9'; };
  if (pref.size() >= 16 && dig(pref[0]) && dig(pref[3]) && pref[4] == '-' &&
      pref[7] == '-' && (pref[10] == 'T' || pref[10] == ' ') &&
      pref[13] == ':' && dig(pref[15])) {
    std::string out{pref.substr(0, 16)};
    out[10] = ' ';
    return out;
  }
  if (n.timestamp_ms > 0) {
    const auto sec = static_cast<std::time_t>(n.timestamp_ms / 1000);
    std::tm utc{};
    if (::gmtime_r(&sec, &utc) != nullptr) {
      std::array<char, 64> buf{};
      std::snprintf(buf.data(), buf.size(), "%04d-%02d-%02d %02d:%02d",
                    utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                    utc.tm_hour, utc.tm_min);
      return buf.data();
    }
  }
  return pref.empty() ? std::string{} : SanitizeUntrustedOneLine(pref);
}

std::string BuildTreePrefix(const TreeOverlay::FlatRow& row, bool multi_roots,
                            bool is_folded, bool is_foldable) {
  const int disp = multi_roots ? std::max(0, row.indent - 1) : row.indent;
  const int conn =
      (row.show_connector && !row.is_virtual_root_child) ? (disp - 1) : -1;
  std::string out;
  for (int lvl = 0; lvl < disp; ++lvl) {
    const auto it =
        std::find_if(row.gutters.begin(), row.gutters.end(),
                     [&](const auto& g) { return g.position == lvl; });
    if (it != row.gutters.end()) {
      out += it->show ? "│  " : "   ";
    } else if (lvl == conn) {
      out += row.is_last ? "└" : "├";
      out += is_folded ? "⊞" : (is_foldable ? "⊟" : "─");
      out += " ";
    } else {
      out += "   ";
    }
  }
  return out;
}

std::string StyleTreeNode(const TreeNode& n, const Theme& t, bool sel) {
  std::string s;
  switch (n.kind) {
    case TreeNodeKind::kRoot:
      s = t.Fg(ThemeToken::kAccent, "(root)");
      break;
    case TreeNodeKind::kUser:
      s = t.Fg(ThemeToken::kAccent, "user: ") + n.display_text;
      break;
    case TreeNodeKind::kAssistant:
      s = t.Fg(ThemeToken::kSuccess, "assistant: ") + n.display_text;
      break;
    case TreeNodeKind::kToolResult:
      s = t.Fg(ThemeToken::kMuted, n.display_text);
      break;
    case TreeNodeKind::kBashExecution:
      s = t.Fg(ThemeToken::kDim, "[bash]: " + n.display_text);
      break;
    case TreeNodeKind::kCustomMessage:
      s = t.Fg(ThemeToken::kCustomMessageLabel,
               "[" + SanitizeUntrustedOneLine(n.role_tag) + "]: ") +
          n.display_text;
      break;
    case TreeNodeKind::kCompaction:
      s = t.Fg(ThemeToken::kBorderAccent,
               "[compaction: " + n.display_text + "]");
      break;
    case TreeNodeKind::kBranchSummary:
      s = t.Fg(ThemeToken::kWarning, "[branch summary]: ") + n.display_text;
      break;
    case TreeNodeKind::kMetadata:
    case TreeNodeKind::kUsage:
      s = t.Fg(ThemeToken::kDim, "[" + SanitizeUntrustedOneLine(n.role_tag) +
                                     ": " + n.display_text + "]");
      break;
  }
  return sel ? t.Bold(s) : s;
}

constexpr std::array<const char*, 3> kSummaryChoices = {
    "No summary",
    "Summarize branch",
    "Summarize with custom instructions...",
};

void PopulateTreeNodeRecord(
    TreeNode& n, const pike::session::ReadRecord& rec,
    std::unordered_map<std::string, std::pair<std::string, std::string>>&
        calls) {
  auto preview = [](std::string_view text, std::size_t cap = kMaxPreviewChars) {
    return SanitizeUntrustedOneLine(BoundedUtf8(text, cap));
  };
  if (!rec.record) return;
  std::visit(
      pike::Overloaded{
          [&](const pike::session::UserPromptRecord& r) {
            n.kind = TreeNodeKind::kUser;
            n.role_tag = "user";
            std::string raw = r.text;
            bool has_img = false;
            for (const auto& b : r.content_blocks) {
              if (const auto* tb = std::get_if<pike::ai::TextBlock>(&b)) {
                if (r.text.empty()) raw += tb->text;
              } else if (std::holds_alternative<pike::ai::ImageBlock>(b)) {
                has_img = true;
              }
            }
            n.raw_copy_text = raw;
            n.display_text =
                !raw.empty() ? preview(raw) : (has_img ? "[image]" : "");
            n.timestamp_ms = r.timestamp_ms;
          },
          [&](const pike::session::AssistantTurnRecord& r) {
            n.kind = TreeNodeKind::kAssistant;
            n.role_tag = "assistant";
            for (const auto& tc : r.tool_calls) {
              if (!tc.id.empty())
                calls.insert_or_assign(tc.id, std::pair{tc.name, tc.arguments});
            }
            if (pike::HasNonWhitespace(r.text)) {
              n.raw_copy_text = r.text;
              n.display_text = preview(r.text);
            } else if (r.stop_reason == "aborted") {
              n.display_text = "(aborted)";
            } else if (r.stop_reason == "error" || !r.error_message.empty()) {
              n.raw_copy_text = r.error_message;
              n.display_text = r.error_message.empty()
                                   ? "(error)"
                                   : preview(r.error_message, 80);
            } else {
              n.display_text =
                  r.tool_calls.empty() ? "(no content)" : "(tool calls)";
              n.hide_in_default_unless_leaf = true;
            }
            n.timestamp_ms = r.timestamp_ms;
          },
          [&](const pike::session::ToolExecutionRecord& r) {
            n.kind = TreeNodeKind::kToolResult;
            n.role_tag = "tool_result";
            const auto it = calls.find(r.tool_call_id);
            n.display_text =
                it != calls.end()
                    ? FormatToolCallPreview(it->second.first, it->second.second)
                    : FormatToolCallPreview(r.tool_name, r.arguments_json);
            n.raw_copy_text = !r.content.empty() ? r.content : r.error_message;
            n.timestamp_ms = r.timestamp_ms;
          },
          [&](const pike::session::UserBashRecord& r) {
            n.kind = TreeNodeKind::kBashExecution;
            n.role_tag = "bash_execution";
            n.display_text = preview(r.command);
            n.raw_copy_text = r.command;
            n.timestamp_ms = r.timestamp_ms;
          },
          [&](const pike::session::CompactionBoundaryRecord& r) {
            n.kind = TreeNodeKind::kCompaction;
            n.role_tag = "compaction";
            n.display_text =
                std::to_string((r.tokens_before + 500) / 1000) + "k tokens";
            n.raw_copy_text = r.summary;
          },
          [&](const pike::session::CustomMessageRecord& r) {
            n.kind = TreeNodeKind::kCustomMessage;
            n.role_tag = SanitizeUntrustedOneLine(r.custom_type);
            n.display_text = preview(r.text);
            n.raw_copy_text = r.text;
            n.timestamp_ms = r.timestamp_ms;
          },
          [&](const pike::session::BranchSummaryRecord& r) {
            n.kind = TreeNodeKind::kBranchSummary;
            n.role_tag = "branch summary";
            n.raw_copy_text = r.summary;
            n.display_text = preview(r.summary);
          },
          [&](const pike::session::BranchHeadRecord& r) {
            n.role_tag = "branch_head";
            n.display_text = (r.target_id && !r.target_id->empty())
                                 ? SanitizeUntrustedOneLine(*r.target_id)
                                 : "(root)";
          },
          [&](const pike::session::ModelChangeRecord& r) {
            n.role_tag = "model";
            n.display_text = SanitizeUntrustedOneLine(r.model_id);
          },
          [&](const pike::session::ThinkingLevelChangeRecord& r) {
            n.role_tag = "thinking";
            n.display_text = SanitizeUntrustedOneLine(r.thinking_level);
          },
          [&](const pike::session::UsageRecord& r) {
            n.kind = TreeNodeKind::kUsage;
            n.role_tag = "usage";
            n.display_text = SanitizeUntrustedOneLine(r.kind);
          },
          [&](const pike::session::LabelRecord& r) {
            n.role_tag = "label";
            n.display_text = (r.label && !r.label->empty())
                                 ? SanitizeUntrustedOneLine(*r.label)
                                 : "(cleared)";
          },
          [&](const pike::session::SessionInfoRecord& r) {
            n.role_tag = "title";
            n.display_text = (r.name && !r.name->empty())
                                 ? SanitizeUntrustedOneLine(*r.name)
                                 : "(empty)";
          },
          [&](const pike::session::SessionGenesisRecord& r) {
            n.role_tag = "genesis";
            n.display_text =
                std::to_string(r.frozen_tools.size()) + " frozen tools";
            n.timestamp_ms = r.timestamp_ms;
          },
          [&](const pike::session::RuntimeContextDeltaRecord& r) {
            n.role_tag =
                r.kind.empty() ? "context" : SanitizeUntrustedOneLine(r.kind);
            n.display_text = preview(pike::session::FormatContextDelta(r));
            n.timestamp_ms = r.timestamp_ms;
          },
          [&](const pike::session::CodemodeStoreRecord& r) {
            n.role_tag = "store";
            n.display_text = std::to_string(r.writes.size()) +
                             (r.writes.size() == 1U ? " key" : " keys");
          },
          [&](const pike::session::ContextHandoffRecord& r) {
            n.role_tag = "handoff";
            if (!r.context.empty()) {
              n.raw_copy_text = r.context;
              n.display_text = preview(r.context);
            } else {
              n.display_text =
                  std::to_string(r.messages.size()) +
                  (r.messages.size() == 1U ? " message" : " messages");
            }
            n.timestamp_ms = r.timestamp_ms;
          },
      },
      *rec.record);
}

std::string FormatSessionListRow(const SessionOverlay& s, std::size_t i,
                                 bool sel,
                                 const pike::session::ReadModelBase& base,
                                 const Theme& t, int inner_w,
                                 std::int64_t now_ms,
                                 std::string_view del_key) {
  const auto& row = s.rows[i];
  const std::string cur = Cursor(sel, t, "› ");
  if (row.is_new_session) {
    const std::string lbl = t.Fg(ThemeToken::kAccent, "+ new session");
    return cur + (sel ? t.Bold(lbl) : lbl);
  }
  const auto& sum = s.summaries[row.summary_index];
  const bool active =
      IsActiveSession(sum, base.session_locator, base.session_id);
  const bool del = !del_key.empty() && !sum.path.empty() &&
                   CanonicalPathKey(sum.path) == del_key;
  std::string tpref;
  if (row.depth > 0) {
    for (const bool cont : row.ancestor_continues)
      tpref += cont ? "│  " : "   ";
    tpref += row.is_last ? "└─ " : "├─ ";
  }
  std::string right = std::to_string(sum.message_count > 0 ? sum.message_count
                                                           : sum.record_count) +
                      " " + FormatRelativeAge(sum.updated_ms, now_ms);
  const int max_rw = std::max(12, inner_w - 22);
  if (s.all_dirs && !sum.cwd.empty()) {
    right = CompactTailPath(sum.cwd,
                            std::max(8, max_rw - VisibleWidth(right) - 1)) +
            " " + right;
  }
  if (s.show_path && !sum.path.empty()) {
    right = CompactTailPath(sum.path,
                            std::max(10, max_rw - VisibleWidth(right) - 1)) +
            " " + right;
  }
  const std::string& raw = !sum.name.empty()            ? sum.name
                           : !sum.first_message.empty() ? sum.first_message
                           : !sum.title.empty() ? sum.title
                                                : std::string{"(untitled)"};
  const std::string msg = TruncateToWidth(
      del ? RevealUntrusted(raw, /*keep_newlines=*/false)
          : SanitizeUntrustedOneLine(raw),
      std::max(8, inner_w - 2 - VisibleWidth(tpref) - VisibleWidth(right) - 2),
      "...");
  const int gap = std::max(
      1, inner_w - VisibleWidth("  " + tpref + msg) - VisibleWidth(right));
  std::string styled = del                 ? t.Fg(ThemeToken::kError, msg)
                       : active            ? t.Fg(ThemeToken::kAccent, msg)
                       : !sum.name.empty() ? t.Fg(ThemeToken::kWarning, msg)
                                           : msg;
  if (sel) styled = t.Bold(styled);
  return cur + t.Dim(tpref) + styled +
         std::string(static_cast<std::size_t>(gap), ' ') +
         t.Fg(del ? ThemeToken::kError : ThemeToken::kDim, right);
}

void RenderTreeBrowseBody(TreeOverlay& t, const OverlayRenderCtx& ctx,
                          ModalFrame& frame) {
  const auto& th = ctx.theme;
  if (!t.search.Empty()) {
    frame.Row(
        th.Fg(ThemeToken::kWarning,
              "search: " + SanitizeUntrustedOutput(t.search.value) + "_"));
  }
  const auto badge = TreeFilterInfo(t.filter_mode).badge;
  if (t.visible_rows.empty()) {
    frame.Muted("  No entries found");
    frame.Muted("  (0/0) " + std::string{badge});
    return;
  }
  const int count = static_cast<int>(t.visible_rows.size());
  t.selected_index =
      std::min(t.selected_index, static_cast<std::size_t>(count - 1));
  const auto [start, end] =
      ComputeWindow(count, t.selected_index,
                    std::max(1, frame.max_h() - (t.search.Empty() ? 5 : 6)));
  std::vector<std::pair<std::string, std::string>> rows;
  rows.reserve(static_cast<std::size_t>(end - start));
  int max_w = 0, sel_anchor = 0;
  bool has_sel = false;
  for (int i = start; i < end; ++i) {
    const auto& fr = t.visible_rows[static_cast<std::size_t>(i)];
    const auto& node = t.nodes[fr.node_index];
    const bool sel = static_cast<std::size_t>(i) == t.selected_index;
    const bool on_act =
        node.on_active_branch || t.active_path_ids.contains(node.id) ||
        (!ctx.base.active_cursor.empty() && node.id == ctx.base.active_cursor);
    const bool is_folded = t.folded_ids.contains(node.id);
    const auto cit = t.visible_children.find(node.id);
    const bool has_vis_kids =
        cit != t.visible_children.end() && !cit->second.empty();
    bool is_foldable = is_folded;
    if (!is_foldable && has_vis_kids) {
      const auto pit = t.visible_parent.find(node.id);
      if (pit == t.visible_parent.end() || pit->second.empty()) {
        is_foldable = true;
      } else {
        const auto sit = t.visible_children.find(pit->second);
        is_foldable = sit != t.visible_children.end() && sit->second.size() > 1;
      }
    }
    const bool shows_fold_in_conn =
        fr.show_connector && !fr.is_virtual_root_child;
    const std::string fold_marker = (is_folded && !shows_fold_in_conn)
                                        ? th.Fg(ThemeToken::kAccent, "⊞ ")
                                        : std::string{};
    const std::string pm =
        th.Fg(ThemeToken::kDim,
              BuildTreePrefix(fr, t.multiple_roots, is_folded, is_foldable)) +
        fold_marker +
        (on_act ? th.Fg(ThemeToken::kAccent, "• ") : std::string{});
    std::string body = pm;
    if (node.label && !node.label->empty()) {
      body += th.Fg(ThemeToken::kWarning,
                    "[" + SanitizeUntrustedOneLine(*node.label) + "] ");
    }
    if (t.show_timestamps) {
      if (const std::string ts = FormatTreeTimestamp(node); !ts.empty())
        body += th.Fg(ThemeToken::kMuted, ts + " ");
    }
    body += StyleTreeNode(node, th, sel);
    if (fr.hidden_descendants > 0) {
      body += th.Fg(ThemeToken::kAccent,
                    " [+" + std::to_string(fr.hidden_descendants) + "]");
    }
    max_w = std::max(max_w, VisibleWidth(body));
    if (sel) {
      sel_anchor = VisibleWidth(pm);
      has_sel = true;
    }
    rows.emplace_back(Cursor(sel, th, "› "), std::move(body));
  }
  const int vp_w = std::max(1, frame.inner_w() - kTreeGutterWidth);
  const int max_hs = std::max(0, max_w - vp_w);
  int hscroll = 0;
  if (has_sel && max_hs > 0) {
    const int min_vis = std::min(20, std::max(4, vp_w / 3));
    if (sel_anchor > vp_w - min_vis) {
      const int ctx_w = std::min(12, std::max(2, vp_w / 4));
      hscroll = std::min(max_hs, std::max(0, sel_anchor - ctx_w));
    }
  }
  const std::string left_trunc = th.Fg(ThemeToken::kDim, "…");
  for (const auto& [gutter, body] : rows) {
    if (hscroll > 0 && vp_w >= 2) {
      const auto sliced = SliceByColumn(body, hscroll + 1, hscroll + vp_w);
      frame.Row(gutter + left_trunc + sliced.text + "\x1b[0m");
    } else if (hscroll > 0) {
      frame.Row(gutter + SliceByColumn(body, hscroll, hscroll + vp_w).text +
                "\x1b[0m");
    } else {
      frame.Row(gutter + body);
    }
  }
  frame.Muted("  (" + std::to_string(t.selected_index + 1) + "/" +
              std::to_string(t.visible_rows.size()) + ") " +
              std::string{badge});
}

OverlayKeyStep HandleTreeBrowseKey(TreeOverlay& t, const OverlayKeyCtx& ctx) {
  const auto& kb = ctx.kb;
  constexpr TextInputOptions kTreeInputOpts{.ignore_newlines = false,
                                            .match_backspace_action = true};
  auto select_idx = [&](std::size_t idx) -> OverlayKeyStep {
    if (t.visible_rows.empty()) return HandledStep();
    t.selected_index = std::min(idx, t.visible_rows.size() - 1);
    t.last_selected_id = SelectedTreeNode(t).id;
    return HandledStep(/*needs_render=*/true);
  };
  auto apply_filter = [&](TreeFilterMode mode) -> OverlayKeyStep {
    t.filter_mode = mode;
    t.folded_ids.clear();
    RebuildTreeView(t);
    return HandledStep(/*needs_render=*/true);
  };

  if (const bool up = kb.MatchesKeyId(ctx.key_id, "tui.select.up");
      up || kb.MatchesKeyId(ctx.key_id, "tui.select.down")) {
    return select_idx(
        StepIndex(t.selected_index, t.visible_rows.size(), up ? -1 : 1));
  }
  if (const bool pu = kb.MatchesKeyId(ctx.key_id, "tui.select.page_up") ||
                      kb.MatchesKeyId(ctx.key_id, "tui.editor.cursor_left");
      pu || kb.MatchesKeyId(ctx.key_id, "tui.select.page_down") ||
      kb.MatchesKeyId(ctx.key_id, "tui.editor.cursor_right")) {
    return select_idx(
        PageIndex(t.selected_index, t.visible_rows.size(), pu ? -1 : 1, 8));
  }
  if (const bool fold = kb.MatchesKeyId(ctx.key_id, "app.tree.fold_or_up");
      fold || kb.MatchesKeyId(ctx.key_id, "app.tree.unfold_or_down")) {
    if (t.visible_rows.empty()) return HandledStep();
    const std::string id = SelectedTreeNode(t).id;
    const auto cit = t.visible_children.find(id);
    const bool has_kids =
        cit != t.visible_children.end() && !cit->second.empty();
    if (fold) {
      if (!t.folded_ids.contains(id) && has_kids) {
        t.folded_ids.insert(id);
        t.last_selected_id = id;
        RebuildTreeView(t);
        return HandledStep(/*needs_render=*/true);
      }
      if (const auto pit = t.visible_parent.find(id);
          pit != t.visible_parent.end() && !pit->second.empty()) {
        return select_idx(FindNearestVisibleTree(t, pit->second));
      }
    } else if (t.folded_ids.erase(id) > 0) {
      t.last_selected_id = id;
      RebuildTreeView(t);
      return HandledStep(/*needs_render=*/true);
    } else if (has_kids) {
      return select_idx(FindNearestVisibleTree(t, cit->second.front()));
    }
    return HandledStep();
  }
  for (const auto& f : kTreeFilters) {
    if (kb.MatchesKeyId(ctx.key_id, f.action_id)) {
      return apply_filter(f.mode == TreeFilterMode::kDefault ||
                                  t.filter_mode == f.mode
                              ? TreeFilterMode::kDefault
                              : f.mode);
    }
  }
  if (const bool back =
          kb.MatchesKeyId(ctx.key_id, "app.tree.filter.cycle_backward");
      back || kb.MatchesKeyId(ctx.key_id, "app.tree.filter.cycle_forward")) {
    const std::size_t cur =
        FindIndexIf(kTreeFilters.size(), [&](std::size_t i) {
          return kTreeFilters[i].mode == t.filter_mode;
        }).value_or(0);
    return apply_filter(
        kTreeFilters[StepIndex(cur, kTreeFilters.size(), back ? -1 : 1)].mode);
  }
  if (kb.MatchesKeyId(ctx.key_id, "app.tree.toggle_label_timestamp")) {
    t.show_timestamps = !t.show_timestamps;
    return HandledStep(/*needs_render=*/true);
  }
  if (kb.MatchesKeyId(ctx.key_id, "app.message.copy")) {
    if (!t.visible_rows.empty()) {
      return IntentStep(
          CopyTreeNodeIntent{.text = SelectedTreeNode(t).raw_copy_text});
    }
    return HandledStep();
  }
  if (kb.MatchesKeyId(ctx.key_id, "app.tree.edit_label")) {
    if (!t.visible_rows.empty() && !SelectedTreeNode(t).id.empty()) {
      const auto& node = SelectedTreeNode(t);
      t.pending_target_id = node.id;
      t.label_input.value = node.label.value_or(std::string{});
      t.sub_mode = TreeOverlay::SubMode::kLabelInput;
      return HandledStep(/*needs_render=*/true);
    }
    return HandledStep();
  }
  if (kb.MatchesKeyId(ctx.key_id, "tui.select.cancel")) {
    if (!t.search.Empty()) {
      t.search.Clear();
      t.folded_ids.clear();
      RebuildTreeView(t);
      return HandledStep(/*needs_render=*/true);
    }
    return HandledStep(/*needs_render=*/true, /*close=*/true);
  }
  if (kb.MatchesKeyId(ctx.key_id, "tui.select.confirm")) {
    if (t.visible_rows.empty()) {
      return HandledStep(/*needs_render=*/true, /*close=*/true);
    }
    const std::string target = SelectedTreeNode(t).id;
    if (!t.active_leaf_id.empty() && target == t.active_leaf_id) {
      return StatusStep("already at selected point", /*close=*/true);
    }
    if (!ctx.base.resources.settings.tui.branch_summary.skip_prompt &&
        HasAbandonedRecords(t, target)) {
      t.sub_mode = TreeOverlay::SubMode::kSummaryChoice;
      t.pending_target_id = target;
      t.summary_choice_index = 0;
      t.summary_input.Clear();
      return HandledStep(/*needs_render=*/true);
    }
    return IntentStep(SwitchBranchIntent{.request = {target, false, {}}},
                      /*close=*/true);
  }
  if (HandleTextInputKey(t.search, ctx.event, ctx.key_id, kb, kTreeInputOpts)) {
    t.folded_ids.clear();
    RebuildTreeView(t);
    return HandledStep(/*needs_render=*/true);
  }
  return HandledStep();
}

}  // namespace

// ---- Public Tree Helpers & OverlayEngine Openers --------------------------

TreeFilterMode ParseTreeFilterMode(std::string_view value) noexcept {
  for (const auto& d : kTreeFilters) {
    if (d.name == value) return d.mode;
  }
  return TreeFilterMode::kDefault;
}

std::vector<TreeNode> BuildTreeNodes(const pike::session::ReadModelBase& base) {
  std::unordered_map<std::string_view, const pike::session::ReadLabel*> labels;
  for (const auto& l : base.labels) labels.emplace(l.target_id, &l);
  std::unordered_set<std::string_view> lineage(base.lineage.begin(),
                                               base.lineage.end());
  std::unordered_map<std::string, std::pair<std::string, std::string>> calls;
  std::vector<TreeNode> nodes;
  nodes.reserve(base.records.size());
  for (const auto& rec : base.records) {
    TreeNode n{.id = rec.id,
               .parent_id = rec.parent_id,
               .timestamp = rec.timestamp,
               .is_active_leaf =
                   !base.active_cursor.empty() && rec.id == base.active_cursor,
               .on_active_branch = lineage.contains(rec.id)};
    if (const auto it = labels.find(rec.id); it != labels.end()) {
      n.label = it->second->label;
      n.label_timestamp = it->second->timestamp;
    }
    PopulateTreeNodeRecord(n, rec, calls);
    if (n.label && !n.label->empty()) n.searchable_text += *n.label + " ";
    n.searchable_text += n.role_tag;
    if ((n.raw_copy_text.empty() || n.kind == TreeNodeKind::kToolResult ||
         n.kind == TreeNodeKind::kCompaction) &&
        !n.display_text.empty()) {
      n.searchable_text += " " + n.display_text;
    }
    if (!n.raw_copy_text.empty()) {
      n.searchable_text +=
          " " + BoundedUtf8(n.raw_copy_text, kMaxSearchableCopyBytes);
    }
    if (!n.id.empty()) n.searchable_text += " " + n.id;
    nodes.push_back(std::move(n));
  }
  return nodes;
}

void OverlayEngine::OpenSession(
    std::vector<pike::session::SessionSummary> sessions, bool all_dirs,
    std::string_view cur_path, std::string_view cur_id) {
  auto& s = active_.emplace<SessionOverlay>();
  s.all_dirs = all_dirs;
  s.summaries = std::move(sessions);
  RebuildSessionRows(s, {false, std::string{cur_path}, std::string{cur_id}});
}

void OverlayEngine::RefreshSession(
    std::vector<pike::session::SessionSummary> sessions, bool all_dirs) {
  auto* s = std::get_if<SessionOverlay>(&active_);
  if (s == nullptr) return OpenSession(std::move(sessions), all_dirs);
  const auto target = CaptureSessionTarget(*s);
  s->pending_delete_path.clear();
  ResetSessionRename(*s);
  s->all_dirs = all_dirs;
  s->summaries = std::move(sessions);
  RebuildSessionRows(*s, target);
}

void OverlayEngine::OpenTree(const pike::session::ReadModelBase& base,
                             TreeFilterMode initial_filter_mode,
                             std::string_view initial_selected_id) {
  auto& t = active_.emplace<TreeOverlay>();
  t.filter_mode = initial_filter_mode;
  PopulateTreeGraph(t, BuildTreeNodes(base), base.active_cursor);
  RebuildTreeView(t);
  t.selected_index = FindNearestVisibleTree(
      t, initial_selected_id.empty() ? std::string_view{t.active_leaf_id}
                                     : initial_selected_id);
  if (!t.visible_rows.empty()) t.last_selected_id = SelectedTreeNode(t).id;
}

void OverlayEngine::RefreshTree(const pike::session::ReadModelBase& base,
                                std::string_view focus_id) {
  auto* t = std::get_if<TreeOverlay>(&active_);
  if (t == nullptr) {
    return OpenTree(base, TreeFilterMode::kDefault, focus_id);
  }
  t->sub_mode = TreeOverlay::SubMode::kBrowse;
  t->pending_target_id.clear();
  t->summary_input.Clear();
  t->label_input.Clear();
  PopulateTreeGraph(*t, BuildTreeNodes(base), base.active_cursor);
  if (!focus_id.empty()) t->last_selected_id = std::string{focus_id};
  RebuildTreeView(*t);
}

// ---- Session Overlay Render & Key Handling --------------------------------

OverlaySpec RenderOverlay(SessionOverlay& s, const OverlayRenderCtx& ctx) {
  const auto& t = ctx.theme;
  constexpr std::array<std::string_view, 3> kSortLbls = {"Threaded", "Recent",
                                                         "Messages"};
  const std::string title =
      s.renaming
          ? "Rename session"
          : (std::string{s.all_dirs ? "Select session (all directories)"
                                    : "Select session"} +
             "  [" +
             std::string{kSortLbls[static_cast<std::size_t>(s.sort_mode)]} +
             " · " + (s.named_only ? "Named" : "All") + "]");
  ModalFrame frame(t, ctx.screen_w, ctx.screen_h, title);

  if (s.renaming) {
    std::string target_lbl = ShortenHomePath(s.rename_target_path);
    const std::string key = CanonicalPathKey(s.rename_target_path);
    for (const auto& sum : s.summaries) {
      if (CanonicalPathKey(sum.path) == key && !sum.title.empty()) {
        target_lbl = sum.title;
        break;
      }
    }
    frame.Dim("Target: " +
              RevealUntrusted(target_lbl, /*keep_newlines=*/false));
    frame.Blank();
    frame.InputRow("name: ", DisplayTextInput(s.rename_input),
                   ThemeToken::kWarning);
    frame.Footer("Enter save · Esc cancel");
    return frame.Finish();
  }

  const std::string safe_q = DisplayTextInput(s.list.filter);
  if (!s.search_error.empty()) {
    frame.Row(
        t.Fg(ThemeToken::kWarning, "search: " + safe_q + "_") + "  " +
        t.Fg(ThemeToken::kError, SanitizeUntrustedOutput(s.search_error)));
  } else if (s.list.filter.Empty()) {
    frame.Muted("search: _  (fuzzy, \"phrase\", re:<pattern>)");
  } else {
    frame.Row(t.Fg(ThemeToken::kWarning, "search: " + safe_q + "_"));
  }

  int reserved = 1;
  if (!s.pending_delete_path.empty()) {
    frame.Row(t.Fg(ThemeToken::kError,
                   "Confirm delete? Press Ctrl+D or Enter (Esc to cancel)"));
    ++reserved;
  }
  if (s.rows.empty()) {
    frame.Dim(
        !s.search_error.empty()
            ? ("  Invalid regex: " + SanitizeUntrustedOutput(s.search_error))
        : s.named_only
            ? (s.all_dirs ? "  No named sessions found (Ctrl+N to show all)."
                          : "  No named sessions here (Ctrl+N all, Tab all "
                            "dirs).")
        : !s.list.filter.Empty() ? "  No matching sessions."
        : s.all_dirs ? "  No sessions found."
                     : "  No sessions in current folder (Tab to view "
                       "all).");
  } else {
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    const std::string del_key = CanonicalPathKey(s.pending_delete_path);
    RenderListWindowed(s.list, frame, s.rows.size(),
                       std::max(1, frame.avail_body() - reserved),
                       [&](std::size_t i, bool sel) {
                         return FormatSessionListRow(s, i, sel, ctx.base, t,
                                                     frame.inner_w(), now_ms,
                                                     del_key);
                       });
  }
  frame.Footer(
      !s.pending_delete_path.empty()
          ? std::string{"Delete session? Enter/Ctrl+D confirm · Esc cancel"}
          : ("Tab scope · Ctrl+S sort · Ctrl+N named · Ctrl+P path (" +
             std::string{s.show_path ? "on" : "off"} +
             ") · Ctrl+R rename · Ctrl+D del"));
  return frame.Finish();
}

std::optional<OverlayKeyStep> HandleSessionSubModeKey(SessionOverlay& s,
                                                      const OverlayKeyCtx& ctx,
                                                      bool cancel,
                                                      bool confirm) {
  if (s.renaming) {
    if (cancel) {
      ResetSessionRename(s);
      return HandledStep(/*needs_render=*/true);
    }
    if (confirm) {
      const std::string trimmed{pike::TrimAscii(s.rename_input.value)};
      if (trimmed.empty()) {
        return StatusStep("session name cannot be empty");
      }
      const std::string target = s.rename_target_path;
      const bool all_dirs = s.all_dirs;
      ResetSessionRename(s);
      return IntentStep(RenameSessionIntent{
          .path = target, .new_name = trimmed, .all_dirs = all_dirs});
    }
    if (HandleTextInputKey(s.rename_input, ctx.event, ctx.key_id, ctx.kb,
                           kLineEditOpts)) {
      return HandledStep(/*needs_render=*/true);
    }
    return HandledStep();
  }
  if (!s.pending_delete_path.empty()) {
    if (ctx.kb.MatchesKeyId(ctx.key_id, "app.session.delete") ||
        ctx.event.IsCtrl('d') || confirm) {
      std::string path = std::exchange(s.pending_delete_path, {});
      return IntentStep(
          DeleteSessionIntent{.path = std::move(path), .all_dirs = s.all_dirs});
    }
    s.pending_delete_path.clear();
    return cancel ? StatusStep("delete cancelled")
                  : HandledStep(/*needs_render=*/true);
  }
  return std::nullopt;
}

OverlayKeyStep HandleOverlayKey(SessionOverlay& s, const OverlayKeyCtx& ctx) {
  const auto& kb = ctx.kb;
  const bool cancel = kb.MatchesKeyId(ctx.key_id, "tui.select.cancel");
  const bool confirm = kb.MatchesKeyId(ctx.key_id, "tui.select.confirm");
  if (auto step = HandleSessionSubModeKey(s, ctx, cancel, confirm)) {
    return std::move(*step);
  }

  if (kb.MatchesKeyId(ctx.key_id, "tui.input.tab")) {
    return IntentStep(ToggleSessionScopeIntent{.all_dirs = !s.all_dirs});
  }
  if (kb.MatchesKeyId(ctx.key_id, "app.session.toggle_sort")) {
    s.sort_mode =
        static_cast<SessionSortMode>((static_cast<int>(s.sort_mode) + 1) % 3);
    RebuildSessionRows(s, CaptureSessionTarget(s));
    return HandledStep(/*needs_render=*/true);
  }
  if (kb.MatchesKeyId(ctx.key_id, "app.session.toggle_named_filter")) {
    s.named_only = !s.named_only;
    auto target = CaptureSessionTarget(s);
    target.new_session = false;
    RebuildSessionRows(s, target);
    return HandledStep(/*needs_render=*/true);
  }
  if (kb.MatchesKeyId(ctx.key_id, "app.session.toggle_path")) {
    s.show_path = !s.show_path;
    return HandledStep(/*needs_render=*/true);
  }
  if (kb.MatchesKeyId(ctx.key_id, "app.session.rename")) {
    if (s.list.index < s.rows.size()) {
      const auto& row = s.rows[s.list.index];
      if (!row.is_new_session && row.summary_index < s.summaries.size() &&
          !s.summaries[row.summary_index].path.empty()) {
        s.renaming = true;
        s.rename_target_path = s.summaries[row.summary_index].path;
        s.rename_input.value = s.summaries[row.summary_index].name;
        return HandledStep(/*needs_render=*/true);
      }
    }
    return HandledStep();
  }
  if (kb.MatchesKeyId(ctx.key_id, "app.session.delete") ||
      (kb.MatchesKeyId(ctx.key_id, "app.session.delete_noninvasive") &&
       s.list.filter.Empty())) {
    if (s.list.index < s.rows.size()) {
      const auto& row = s.rows[s.list.index];
      if (!row.is_new_session && row.summary_index < s.summaries.size()) {
        const auto& sum = s.summaries[row.summary_index];
        if (!sum.path.empty() || !sum.session_id.empty()) {
          if (IsActiveSession(sum, ctx.base.session_locator,
                              ctx.base.session_id)) {
            return StatusStep("cannot delete active session");
          }
          s.pending_delete_path = !sum.path.empty() ? sum.path : sum.session_id;
          return StatusStep("press Ctrl+D again to delete session");
        }
      }
    }
    return HandledStep();
  }
  if (confirm) {
    if (s.rows.empty()) {
      return HandledStep(/*needs_render=*/true, /*close=*/true);
    }
    const auto& row = s.rows[std::min(s.list.index, s.rows.size() - 1)];
    std::string target;
    if (row.is_new_session) {
      target = "@new";
    } else if (row.summary_index < s.summaries.size()) {
      const auto& sum = s.summaries[row.summary_index];
      target = sum.path.empty() ? sum.session_id : sum.path;
    }
    if (!target.empty()) {
      return IntentStep(SelectSessionIntent{.value = std::move(target)},
                        /*close=*/true);
    }
    return HandledStep(/*needs_render=*/true, /*close=*/true);
  }
  return DispatchStandardListKeys(
      s.list, ctx, s.rows.size(),
      [&]() {
        RebuildSessionRows(s);
        s.list.index = 0;
      },
      /*esc_clears_filter=*/false, /*handle_ctrl_c=*/false, kLineEditOpts);
}

// ---- Tree Overlay Render & Key Handling -----------------------------------

OverlaySpec RenderOverlay(TreeOverlay& t, const OverlayRenderCtx& ctx) {
  const auto& th = ctx.theme;
  std::string title;
  std::string_view hint;
  switch (t.sub_mode) {
    case TreeOverlay::SubMode::kSummaryChoice:
      title = "Summarize abandoned branch?";
      hint = "up/down, Enter select, Esc back";
      break;
    case TreeOverlay::SubMode::kSummaryCustomInput:
      title = "Custom summarization instructions";
      hint = "Enter summarize, Esc back";
      break;
    case TreeOverlay::SubMode::kLabelInput:
      title = "Edit bookmark label";
      hint = "Enter save (empty clears), Esc cancel";
      break;
    case TreeOverlay::SubMode::kBrowse:
      title = "Session tree " +
              std::string{TreeFilterInfo(t.filter_mode).badge} + " (" +
              std::to_string(t.visible_rows.size()) + "/" +
              std::to_string(t.nodes.size()) + ")" +
              (t.show_timestamps ? " [+label time]" : "");
      hint =
          "↑↓ move, ←→ fold, Ctrl+O cycle, Ctrl+X copy, Shift+L label, Shift+T "
          "time, Esc";
      break;
  }
  ModalFrame frame(th, ctx.screen_w, ctx.screen_h, title);

  if (t.sub_mode == TreeOverlay::SubMode::kLabelInput) {
    frame.Row(
        th.Fg(ThemeToken::kWarning,
              "label: " + SanitizeUntrustedOutput(t.label_input.value) + "_"));
    frame.Dim("Target: " +
              RevealUntrusted(t.pending_target_id, /*keep_newlines=*/false));
  } else if (t.sub_mode == TreeOverlay::SubMode::kSummaryChoice) {
    std::string target_lbl =
        t.pending_target_id.empty()
            ? "(root)"
            : RevealUntrusted(t.pending_target_id, /*keep_newlines=*/false);
    if (const auto it = t.id_to_index.find(t.pending_target_id);
        it != t.id_to_index.end()) {
      const auto& node = t.nodes[it->second];
      if (!node.raw_copy_text.empty()) {
        target_lbl = node.role_tag + ": " +
                     RevealUntrusted(BoundedUtf8(node.raw_copy_text, 256),
                                     /*keep_newlines=*/false);
      }
    }
    frame.Muted("Target: " + TruncateToWidth(target_lbl, frame.inner_w() - 8));
    frame.Blank();
    for (std::size_t i = 0; i < kSummaryChoices.size(); ++i) {
      const bool sel = i == t.summary_choice_index;
      const std::string row =
          std::string{sel ? "› " : "  "} + kSummaryChoices[i];
      frame.Row(sel ? th.Fg(ThemeToken::kAccent, th.Bold(row))
                    : th.Fg(ThemeToken::kText, row));
    }
  } else if (t.sub_mode == TreeOverlay::SubMode::kSummaryCustomInput) {
    frame.Muted("Focus instructions for branch summary:");
    frame.Row(th.Fg(ThemeToken::kWarning,
                    "instructions: " +
                        SanitizeUntrustedOutput(t.summary_input.value) + "_"));
  } else {
    RenderTreeBrowseBody(t, ctx, frame);
  }
  frame.Footer(hint);
  return frame.Finish();
}

OverlayKeyStep HandleOverlayKey(TreeOverlay& t, const OverlayKeyCtx& ctx) {
  const auto& kb = ctx.kb;
  const bool cancel = kb.MatchesKeyId(ctx.key_id, "tui.select.cancel");
  const bool confirm = kb.MatchesKeyId(ctx.key_id, "tui.select.confirm");
  constexpr TextInputOptions kTreeInputOpts{.ignore_newlines = false,
                                            .match_backspace_action = true};
  auto handle_sub_input = [&](TextInputState& field, TreeOverlay::SubMode back,
                              auto on_confirm) -> OverlayKeyStep {
    if (cancel) {
      t.sub_mode = back;
      field.Clear();
      return HandledStep(/*needs_render=*/true);
    }
    if (confirm) return on_confirm();
    if (HandleTextInputKey(field, ctx.event, ctx.key_id, kb, kTreeInputOpts)) {
      return HandledStep(/*needs_render=*/true);
    }
    return HandledStep();
  };

  if (t.sub_mode == TreeOverlay::SubMode::kLabelInput) {
    return handle_sub_input(
        t.label_input, TreeOverlay::SubMode::kBrowse, [&]() {
          auto lbl = t.label_input.Empty()
                         ? std::nullopt
                         : std::optional<std::string>{t.label_input.value};
          return IntentStep(SetEntryLabelIntent{
              .target_id = t.pending_target_id, .label = std::move(lbl)});
        });
  }
  if (t.sub_mode == TreeOverlay::SubMode::kSummaryChoice) {
    if (cancel) {
      t.sub_mode = TreeOverlay::SubMode::kBrowse;
      t.pending_target_id.clear();
      return HandledStep(/*needs_render=*/true);
    }
    if (const bool up = kb.MatchesKeyId(ctx.key_id, "tui.select.up");
        up || kb.MatchesKeyId(ctx.key_id, "tui.select.down")) {
      t.summary_choice_index = StepIndex(t.summary_choice_index,
                                         kSummaryChoices.size(), up ? -1 : 1);
      return HandledStep(/*needs_render=*/true);
    }
    if (confirm) {
      if (t.summary_choice_index <= 1) {
        const bool sum = t.summary_choice_index == 1;
        return IntentStep(
            SwitchBranchIntent{.request = {t.pending_target_id, sum, {}}},
            /*close=*/true);
      }
      t.sub_mode = TreeOverlay::SubMode::kSummaryCustomInput;
      t.summary_input.Clear();
      return HandledStep(/*needs_render=*/true);
    }
    return HandledStep();
  }
  if (t.sub_mode == TreeOverlay::SubMode::kSummaryCustomInput) {
    return handle_sub_input(
        t.summary_input, TreeOverlay::SubMode::kSummaryChoice, [&]() {
          return IntentStep(
              SwitchBranchIntent{.request = {t.pending_target_id, true,
                                             t.summary_input.value}},
              /*close=*/true);
        });
  }
  return HandleTreeBrowseKey(t, ctx);
}

}  // namespace pike::tui::detail
