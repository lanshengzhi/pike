#include "pike/tui/internal/Completion.hpp"

#include "pike/config/ResourceLoader.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <system_error>
#include <utility>

namespace pike::tui {
namespace {

constexpr auto kSlashCommands = std::to_array<SlashCommandSpec>({
    {"/clone", "clone the current session into a new session", false},
    {"/compact", "record a compaction boundary", false},
    {"/copy", "copy the last assistant message to clipboard", true},
    {"/export", "export session (HTML default, or specify path: .html/.jsonl)",
     false},
    {"/fork", "fork the session into a new session file", false},
    {"/help", "list slash commands", true},
    {"/hotkeys", "show active keybindings", true},
    {"/import", "import a JSONL session file", false},
    {"/login", "configure provider authentication or gateways", false},
    {"/logout", "remove stored provider authentication", false},
    {"/mcp", "inspect or manage MCP servers", false},
    {"/model", "switch the active model", false},
    {"/name", "set or show the session display name", true},
    {"/new", "start a new session", false},
    {"/quit", "leave the TUI", true},
    {"/reload", "reload settings, context files, skills, prompts, and MCP",
     false},
    {"/resume", "switch or resume a persisted session", false},
    {"/scoped-models", "configure models in the quick-cycle list", true},
    {"/session", "show current session statistics", true},
    {"/settings", "open interactive settings", true},
    {"/thinking", "set or pick the thinking level", true},
    {"/tree", "navigate the session branch tree", false},
    {"/trust", "manage project trust for this workspace", false},
});

bool IsAlwaysSkippedDir(std::string_view name) noexcept {
  return name == ".git";
}

// A token that should complete as a filesystem path rather than a fuzzy
// workspace query or slash command: contains a path separator, or starts
// with '.' or '~'. Shared by DetectCompletion and CompleteFilePaths so the
// trigger and the dispatch can never drift apart.
bool IsPathLikePrefix(std::string_view prefix) {
  return !prefix.empty() && (prefix.find('/') != std::string_view::npos ||
                             prefix.front() == '.' || prefix.front() == '~');
}
bool IsTokenBreak(char c) { return c == ' ' || c == '\t' || c == '\n'; }
bool IsSkillNameChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '-';
}

// Shared `$name` boundary rules for the picker and submit-time extraction.
// Quoted references ("$name", '$name', `$name`, “$name”) are prose, not
// invocations; only a bare mention with a valid left boundary is invoked.
bool IsSkillMentionStart(std::string_view text, std::size_t dollar) {
  return (dollar == 0 ||
          (!IsSkillNameChar(text[dollar - 1]) && text[dollar - 1] != '$')) &&
         !(dollar + 1 < text.size() && text[dollar + 1] == '$');
}

std::size_t ScanSkillNameEnd(std::string_view text, std::size_t dollar) {
  std::size_t end = dollar + 1;
  while (end < text.size() && IsSkillNameChar(text[end])) ++end;
  return end;
}

bool IsQuotedSkillMention(std::string_view text, std::size_t dollar,
                          std::size_t name_end) {
  if (dollar == 0 || name_end >= text.size()) return false;
  const char prev = text[dollar - 1];
  if ((prev == '"' || prev == '\'' || prev == '`') && text[name_end] == prev) {
    return true;
  }
  return text.substr(0, dollar).ends_with("“") &&
         text.substr(name_end).starts_with("”");
}
bool IsQuerySep(char c) { return pike::IsAsciiSpace(c) || c == '/'; }
bool IsOpenWrap(char c) {
  return c == '(' || c == '[' || c == '{' || c == '<' || c == '`';
}
bool IsBoundaryPrev(char c) {
  return IsQuerySep(c) || c == '-' || c == '_' || c == '.' || c == ':';
}

std::int64_t ScorePositionsTenths(std::string_view text,
                                  const std::vector<std::size_t>& pos) {
  std::int64_t score = 0, consecutive = 0;
  std::size_t last = 0;
  bool has_last = false;
  for (const std::size_t idx : pos) {
    if (has_last && last + 1 == idx) {
      score -= (++consecutive) * 50;
    } else {
      consecutive = 0;
      if (has_last) score += static_cast<std::int64_t>(idx - last - 1) * 20;
    }
    if (idx == 0 || IsBoundaryPrev(text[idx - 1])) score -= 100;
    score += static_cast<std::int64_t>(idx);
    last = idx;
    has_last = true;
  }
  return score;
}

std::optional<std::int64_t> MatchTokenTenths(std::string_view q,
                                             std::string_view t) {
  if (q.empty()) return 0;
  if (q.size() > t.size()) return std::nullopt;
  std::vector<std::size_t> pos;
  pos.reserve(q.size());
  std::size_t from = 0;
  for (const char ch : q) {
    const std::size_t f = t.find(ch, from);
    if (f == std::string_view::npos) return std::nullopt;
    pos.push_back(f);
    from = f + 1;
  }
  std::int64_t best = ScorePositionsTenths(t, pos);
  for (std::size_t s = t.find(q); s != std::string_view::npos;
       s = t.find(q, s + 1)) {
    for (std::size_t k = 0; k < pos.size(); ++k) pos[k] = s + k;
    best = std::min(best, ScorePositionsTenths(t, pos));
  }
  if (q == t) best -= 1000;
  return best;
}

std::string SwapAlphaNumeric(std::string_view tok) {
  if (tok.size() < 2) return {};
  auto is_a = [](char c) { return c >= 'a' && c <= 'z'; };
  auto is_d = [](char c) { return c >= '0' && c <= '9'; };
  const bool starts_alpha = is_a(tok.front());
  if (!starts_alpha && !is_d(tok.front())) return {};
  auto first_fn = [&](char c) { return starts_alpha ? is_a(c) : is_d(c); };
  auto second_fn = [&](char c) { return starts_alpha ? is_d(c) : is_a(c); };
  std::size_t split = 0;
  while (split < tok.size() && first_fn(tok[split])) ++split;
  if (split == 0 || split == tok.size()) return {};
  for (std::size_t i = split; i < tok.size(); ++i) {
    if (!second_fn(tok[i])) return {};
  }
  return std::string{tok.substr(split)} + std::string{tok.substr(0, split)};
}

std::optional<std::int64_t> MatchTokenWithSwap(std::string_view tok,
                                               std::string_view text) {
  if (const auto m = MatchTokenTenths(tok, text)) return m;
  if (const std::string sw = SwapAlphaNumeric(tok); !sw.empty()) {
    if (const auto m = MatchTokenTenths(sw, text)) return *m + 50;
  }
  return std::nullopt;
}

struct ScoredCompletion {
  CompletionItem item{};
  double score{0.0};
  bool deprioritized{false};
};

std::vector<CompletionItem> FinalizeScored(std::vector<ScoredCompletion>& s,
                                           std::size_t max_results = 0) {
  std::sort(s.begin(), s.end(), [](const auto& a, const auto& b) {
    if (a.deprioritized != b.deprioritized) return !a.deprioritized;
    return a.score != b.score ? a.score < b.score
                              : a.item.insert < b.item.insert;
  });
  if (max_results > 0 && s.size() > max_results) s.resize(max_results);
  std::vector<CompletionItem> out;
  out.reserve(s.size());
  for (auto& e : s) out.push_back(std::move(e.item));
  return out;
}

void ScanWorkspaceDirRecursive(const std::filesystem::path& dir,
                               const std::string& rel_dir, int depth,
                               int max_depth, int max_entries, int& visited,
                               pike::config::GitIgnoreStack& ig,
                               std::vector<WorkspaceFileEntry>& out) {
  if (depth >= max_depth || visited >= max_entries) return;
  const std::size_t pushed = ig.PushDirectory(dir.string(), rel_dir);
  std::error_code ec;
  std::filesystem::directory_iterator it{
      dir, std::filesystem::directory_options::skip_permission_denied, ec};
  if (!ec) {
    std::vector<std::filesystem::directory_entry> entries;
    for (; it != std::filesystem::directory_iterator{}; it.increment(ec)) {
      if (ec) {
        ec.clear();
        break;
      }
      entries.push_back(*it);
    }
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
      return a.path().filename().string() < b.path().filename().string();
    });
    for (const auto& ent : entries) {
      if (visited >= max_entries) break;
      const std::string name = ent.path().filename().string();
      if (name.empty()) continue;
      ec.clear();
      const bool is_dir = ent.is_directory(ec);
      if (ec) continue;
      if (is_dir && IsAlwaysSkippedDir(name)) continue;
      if (!is_dir) {
        ec.clear();
        if (!ent.is_regular_file(ec) || ec) continue;
      }
      const std::string rel = rel_dir.empty() ? name : (rel_dir + "/" + name);
      if (ig.IsIgnored(rel, name, is_dir)) continue;
      ++visited;
      std::string ins = is_dir ? (rel + "/") : rel;
      out.push_back({rel, std::move(ins), is_dir});
      if (is_dir) {
        ec.clear();
        const bool is_sym = ent.is_symlink(ec);
        if (!ec && !is_sym) {
          ScanWorkspaceDirRecursive(ent.path(), rel, depth + 1, max_depth,
                                    max_entries, visited, ig, out);
        }
      }
    }
  }
  ig.Pop(pushed);
}

}  // namespace

FuzzyMatchResult FuzzyMatch(std::string_view query, std::string_view text) {
  const std::string ql = pike::ToLowerAscii(query);
  const std::string tl = pike::ToLowerAscii(text);
  std::int64_t total = 0;
  for (std::size_t i = 0; i < ql.size();) {
    while (i < ql.size() && IsQuerySep(ql[i])) ++i;
    const std::size_t s = i;
    while (i < ql.size() && !IsQuerySep(ql[i])) ++i;
    if (i == s) break;
    const auto m =
        MatchTokenWithSwap(std::string_view{ql}.substr(s, i - s), tl);
    if (!m) return {false, 0.0};
    total += *m;
  }
  return {true, static_cast<double>(total) / 10.0};
}

CompletionInsertion FormatCompletionInsertion(const CompletionRequest& req,
                                              const CompletionItem& item) {
  if (req.kind == CompletionRequest::Kind::kSlashCommand) {
    std::string out = item.insert + " ";
    return {out, out.size()};
  }
  if (req.kind == CompletionRequest::Kind::kSkill) {
    std::string out = "$" + item.insert + " ";
    return {out, out.size()};
  }
  // Keep the `@` trigger on insert (like `$skill`) so the mention stays
  // visible in the editor. Bare paths starting with `!` get a `./` prefix so
  // they cannot start bash mode, and bare single-segment `/foo` paths are
  // quoted so they cannot trigger slash commands; `@` already keeps both inert.
  const bool bare_bang = !req.at_prefix && item.insert.starts_with('!');
  const bool bare_single_segment_abs =
      !req.at_prefix && item.insert.size() > 1U && item.insert.front() == '/' &&
      item.insert.find('/', 1U) == std::string::npos;
  const std::string path = bare_bang ? ("./" + item.insert) : item.insert;
  const std::string_view pfx = req.at_prefix ? "@" : "";
  const bool needs_quotes = req.quoted ||
                            path.find_first_of(" \t") != std::string::npos ||
                            bare_single_segment_abs;
  std::string out{pfx};
  if (needs_quotes) out += '"';
  out += path;
  if (needs_quotes) out += '"';
  const std::size_t off =
      needs_quotes && item.directory ? out.size() - 1 : out.size();
  return {std::move(out), off};
}

std::span<const SlashCommandSpec> BuiltinSlashCommands() noexcept {
  return kSlashCommands;
}

const SlashCommandSpec* FindBuiltinSlashCommand(
    std::string_view name) noexcept {
  for (const auto& s : kSlashCommands) {
    if (s.name == name) return &s;
  }
  return nullptr;
}

std::string FormatSlashHelpLine() {
  std::string out;
  for (const auto& s : kSlashCommands) {
    if (!out.empty()) out += ' ';
    out += s.name;
  }
  return out;
}

std::optional<CompletionRequest> DetectCompletion(std::string_view text,
                                                  std::size_t cursor) {
  cursor = std::min(cursor, text.size());
  const std::size_t line_start = cursor == 0 ? 0 : [&] {
    const auto nl = text.rfind('\n', cursor - 1);
    return nl == std::string_view::npos ? 0 : nl + 1;
  }();
  const std::size_t nl_after = text.find('\n', cursor);
  const std::size_t line_end =
      nl_after == std::string_view::npos ? text.size() : nl_after;

  bool in_quotes = false;
  std::size_t qstart = 0;
  for (std::size_t i = line_start; i < cursor; ++i) {
    if (text[i] == '"') {
      in_quotes = !in_quotes;
      if (in_quotes) qstart = i;
    }
  }
  if (in_quotes) {
    const bool has_at = qstart > line_start && text[qstart - 1] == '@';
    const std::size_t tok_start = has_at ? qstart - 1 : qstart;
    const std::string_view inside =
        text.substr(qstart + 1, cursor - qstart - 1);
    const bool valid_boundary = tok_start == line_start ||
                                IsTokenBreak(text[tok_start - 1]) ||
                                IsOpenWrap(text[tok_start - 1]);
    if (valid_boundary && (has_at || IsPathLikePrefix(inside))) {
      std::size_t rep_end = cursor;
      if (const auto cq = text.find('"', cursor);
          cq != std::string_view::npos && cq < line_end) {
        rep_end = cq + 1;
      } else {
        while (rep_end < line_end && !IsTokenBreak(text[rep_end])) ++rep_end;
      }
      return CompletionRequest{CompletionRequest::Kind::kFilePath,
                               std::string{inside},
                               tok_start,
                               rep_end,
                               true,
                               has_at};
    }
  }
  std::size_t begin = cursor, end = cursor;
  while (begin > 0 && !IsTokenBreak(text[begin - 1])) --begin;
  while (end < text.size() && !IsTokenBreak(text[end])) ++end;
  const std::string_view tok = text.substr(begin, cursor - begin);
  if (const auto at = tok.rfind('@'); at != std::string_view::npos) {
    if (at + 1 < tok.size() && tok[at + 1] == '"') return std::nullopt;
    return CompletionRequest{CompletionRequest::Kind::kFilePath,
                             std::string{tok.substr(at + 1)},
                             begin + at,
                             end,
                             false,
                             true};
  }
  if (const auto dollar = tok.rfind('$'); !in_quotes &&
                                          dollar != std::string_view::npos &&
                                          IsSkillMentionStart(tok, dollar)) {
    const std::string_view trimmed = pike::TrimAscii(text);
    if (!trimmed.starts_with('!')) {
      const std::size_t qend = ScanSkillNameEnd(tok, dollar);
      // A closed mention (e.g. `$why:` or a paired quote) is no longer being
      // typed; don't reopen the picker after it.
      if (qend == tok.size() &&
          !IsQuotedSkillMention(text, begin + dollar, begin + qend)) {
        return CompletionRequest{CompletionRequest::Kind::kSkill,
                                 std::string{tok.substr(dollar, qend - dollar)},
                                 begin + dollar, begin + qend, false};
      }
    }
  }
  if (begin == 0 && !tok.empty() && tok.front() == '/' &&
      tok.find('/', 1) == std::string_view::npos) {
    return CompletionRequest{CompletionRequest::Kind::kSlashCommand,
                             std::string{tok}, 0, cursor, false};
  }
  if (IsPathLikePrefix(tok)) {
    return CompletionRequest{CompletionRequest::Kind::kFilePath,
                             std::string{tok}, begin, end, false};
  }
  return std::nullopt;
}

std::vector<CompletionItem> CompleteSlashCommands(
    std::string_view prefix,
    std::span<const ExtraSlashCommand> extra_commands) {
  const std::string_view q =
      prefix.starts_with('/') ? prefix.substr(1) : prefix;
  std::vector<ScoredCompletion> scored;
  std::set<std::string> seen;
  for (const auto& c : kSlashCommands) {
    const auto name = c.name.starts_with('/') ? c.name.substr(1) : c.name;
    if (const auto m = FuzzyMatch(q, name); m.matches) {
      std::string ins{c.name};
      seen.insert(ins);
      scored.push_back(
          {{ins + "  " + std::string{c.description}, std::move(ins), false},
           m.score,
           false});
    }
  }
  for (const auto& e : extra_commands) {
    const auto raw = e.name.starts_with('/') ? e.name.substr(1) : e.name;
    if (raw.empty()) continue;
    std::string cmd = "/" + std::string{raw};
    if (seen.contains(cmd)) continue;
    const auto m = FuzzyMatch(q, raw);
    if (!m.matches) continue;
    seen.insert(cmd);
    scored.push_back(
        {{cmd + "  " + std::string{e.description}, std::move(cmd), false},
         m.score,
         false});
  }
  return FinalizeScored(scored);
}

std::vector<CompletionItem> CompleteSkills(
    std::string_view prefix, std::span<const SkillCompletionOption> skills) {
  const std::string_view q =
      prefix.starts_with('$') ? prefix.substr(1) : prefix;
  std::vector<ScoredCompletion> scored;
  scored.reserve(skills.size());
  for (const auto& s : skills) {
    if (s.name.empty()) continue;
    const auto m = FuzzyMatch(q, s.name);
    if (!m.matches) continue;
    std::string label = "$" + std::string{s.name};
    if (!s.description.empty()) {
      label += "  ";
      label += s.description;
    }
    scored.push_back(
        {{std::move(label), std::string{s.name}, false}, m.score, false});
  }
  return FinalizeScored(scored);
}

std::vector<std::string> ExtractSkillMentions(
    std::string_view text, std::span<const SkillCompletionOption> skills) {
  if (pike::TrimAscii(text).starts_with('!')) return {};
  std::vector<std::string> out;
  bool in_quotes = false;
  std::size_t i = 0;
  while (i < text.size()) {
    const char c = text[i];
    if (c == '"') {
      in_quotes = !in_quotes;
      ++i;
      continue;
    }
    if (c != '$') {
      ++i;
      continue;
    }
    if (in_quotes || !IsSkillMentionStart(text, i)) {
      ++i;
      continue;
    }
    const std::size_t end = ScanSkillNameEnd(text, i);
    if (IsQuotedSkillMention(text, i, end)) {
      i = end;
      continue;
    }
    const std::string_view name = text.substr(i + 1, end - (i + 1));
    if (!name.empty() &&
        std::ranges::any_of(
            skills, [&](const auto& opt) { return opt.name == name; }) &&
        std::ranges::find(out, name) == out.end()) {
      out.emplace_back(name);
    }
    i = end;
  }
  return out;
}

namespace {

// Lists the immediate children of the directory named by `prefix`, keeping
// the user's typed directory form (`../`, `./`, `~/`, absolute) in the
// inserted text, and matching the final component as a case-insensitive
// prefix. Directories sort before files.
std::vector<CompletionItem> CompletePathPrefix(
    std::string_view prefix, const std::string& workspace_root,
    const FileSearchLimits& limits) {
  std::string_view display_dir{};
  std::string_view name = prefix;
  if (const auto slash = prefix.rfind('/'); slash != std::string_view::npos) {
    display_dir = prefix.substr(0, slash + 1);
    name = prefix.substr(slash + 1);
  }
  if (display_dir.empty() && name == "~") {
    display_dir = "~/";
    name = {};
  }
  std::filesystem::path search;
  if (display_dir.starts_with("~")) {
    const char* home = std::getenv("HOME");
    if (home == nullptr || *home == '\0') return {};
    search = std::filesystem::path{home} / display_dir.substr(2);
  } else if (!display_dir.empty() && display_dir.front() == '/') {
    search = std::filesystem::path{display_dir};
  } else {
    if (workspace_root.empty()) return {};
    search = std::filesystem::path{workspace_root} / display_dir;
  }
  std::error_code ec;
  std::filesystem::directory_iterator it{
      search, std::filesystem::directory_options::skip_permission_denied, ec};
  if (ec) return {};
  const std::string name_lc = pike::ToLowerAscii(name);
  std::vector<CompletionItem> items;
  for (; it != std::filesystem::directory_iterator{}; it.increment(ec)) {
    if (ec) {
      ec.clear();
      break;
    }
    const std::string entry_name = it->path().filename().string();
    if (!name.empty() &&
        (entry_name.size() < name.size() ||
         pike::ToLowerAscii(
             std::string_view{entry_name}.substr(0, name.size())) != name_lc)) {
      continue;
    }
    const bool is_dir = it->is_directory(ec);
    if (ec) ec.clear();
    std::string ins{display_dir};
    ins += entry_name;
    if (is_dir) ins += '/';
    items.push_back({ins, ins, is_dir});
  }
  std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
    if (a.directory != b.directory) return a.directory;
    return a.insert < b.insert;
  });
  if (items.size() > limits.max_results) items.resize(limits.max_results);
  return items;
}

}  // namespace

WorkspaceFileIndex ScanWorkspaceFiles(std::string_view workspace_root,
                                      const FileSearchLimits& limits) {
  WorkspaceFileIndex idx{
      .root = std::string{workspace_root},
      .max_entries = std::min(limits.max_entries, 10000),
      .max_depth = limits.max_depth,
  };
  if (idx.root.empty() || idx.max_entries <= 0 || idx.max_depth <= 0) {
    return idx;
  }
  std::error_code ec;
  const std::filesystem::path root{idx.root};
  if (!std::filesystem::is_directory(root, ec) || ec) return idx;
  pike::config::GitIgnoreStack ig;
  ig.LoadAncestors(idx.root);
  int visited = 0;
  ScanWorkspaceDirRecursive(root, "", 0, idx.max_depth, idx.max_entries,
                            visited, ig, idx.entries);
  return idx;
}

std::vector<CompletionItem> FilterWorkspaceFiles(
    std::string_view query, const WorkspaceFileIndex& index,
    std::size_t max_results) {
  if (max_results == 0U || index.entries.empty()) return {};
  std::vector<ScoredCompletion> scored;
  for (const auto& e : index.entries) {
    if (e.directory && !query.empty() && query.back() == '/' &&
        e.insert == query) {
      continue;
    }
    if (const auto m = FuzzyMatch(query, e.relative); m.matches) {
      scored.push_back({{e.insert, e.insert, e.directory}, m.score, false});
    }
  }
  return FinalizeScored(scored, max_results);
}

std::vector<CompletionItem> CompleteFilePaths(std::string_view prefix,
                                              const std::string& workspace_root,
                                              const FileSearchLimits& limits) {
  if (limits.max_entries <= 0 || limits.max_depth <= 0 ||
      limits.max_results == 0) {
    return {};
  }
  const bool path_mode = IsPathLikePrefix(prefix);
  if (path_mode) return CompletePathPrefix(prefix, workspace_root, limits);
  if (workspace_root.empty()) return {};
  const WorkspaceFileIndex index = ScanWorkspaceFiles(workspace_root, limits);
  return FilterWorkspaceFiles(prefix, index, limits.max_results);
}

}  // namespace pike::tui
