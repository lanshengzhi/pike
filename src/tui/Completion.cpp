#include "Completion.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <set>
#include <system_error>
#include <utility>

namespace pike::tui {
namespace {

// Single source of truth for built-in slash commands: drives completion,
// `/help`, and running-vs-idle command admission.
constexpr auto kSlashCommands = std::to_array<SlashCommandSpec>({
    {"/approve", "approve pending tool call (optional: session)", true},
    {"/clone", "clone the current session into a new session", false},
    {"/compact", "record a compaction boundary", false},
    {"/copy", "copy the last assistant message to clipboard", true},
    {"/detach", "detach from daemon session without stopping active work",
     true},
    {"/exit", "leave the TUI", true},
    {"/export", "export the session to JSONL", false},
    {"/fork", "fork the session into a new session file", false},
    {"/help", "list slash commands", true},
    {"/hotkeys", "show active keybindings", true},
    {"/import", "import a JSONL session file", false},
    {"/mcp", "inspect or manage MCP servers", false},
    {"/model", "switch the active model", false},
    {"/name", "set or show the session display name", true},
    {"/new", "start a new session", false},
    {"/provider", "manage LLM providers and credentials", false},
    {"/quit", "leave the TUI", true},
    {"/reject", "reject pending tool call", true},
    {"/reload", "reload settings, context files, skills, prompts, and MCP",
     false},
    {"/resume", "switch or resume a persisted session", false},
    {"/scoped-models", "configure models in the quick-cycle list", true},
    {"/session", "show current session statistics", true},
    {"/settings", "open interactive settings", true},
    {"/thinking", "set or pick the thinking level", true},
    {"/tree", "navigate the session branch tree", false},
    {"/trust", "manage project trust for this workspace", false},
    {"/undo", "undo last turn and restore workspace snapshot", false},
});

bool IsSkippedDirectory(std::string_view name) {
  return name == ".git" || name == "node_modules" || name == "build" ||
         name == "out" || name == ".cache" || name == ".venv" ||
         name == "venv" || name == "target" || name == "dist" ||
         name == "__pycache__" || name == "vendor";
}

bool IsTokenBreak(char c) { return c == ' ' || c == '\t' || c == '\n'; }

bool IsQuerySeparator(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
         c == '\v' || c == '/';
}

bool IsOpeningWrapper(char c) {
  return c == '(' || c == '[' || c == '{' || c == '<' || c == '`';
}

bool IsFuzzyBoundaryPrev(char c) {
  return IsQuerySeparator(c) || c == '-' || c == '_' || c == '.' || c == ':';
}

std::string ToLowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::int64_t ScorePositionsTenths(std::string_view text_lower,
                                  const std::vector<std::size_t>& positions) {
  std::int64_t score = 0;
  std::size_t last_match = 0;
  bool has_last = false;
  std::int64_t consecutive = 0;

  for (const std::size_t idx : positions) {
    if (has_last && last_match + 1 == idx) {
      ++consecutive;
      score -= consecutive * 50;
    } else {
      consecutive = 0;
      if (has_last) {
        score += static_cast<std::int64_t>(idx - last_match - 1) * 20;
      }
    }
    if (idx == 0 || IsFuzzyBoundaryPrev(text_lower[idx - 1])) {
      score -= 100;
    }
    score += static_cast<std::int64_t>(idx);
    last_match = idx;
    has_last = true;
  }
  return score;
}

std::optional<std::int64_t> MatchTokenTenths(std::string_view query_lower,
                                             std::string_view text_lower) {
  if (query_lower.empty()) {
    return 0;
  }
  if (query_lower.size() > text_lower.size()) {
    return std::nullopt;
  }

  std::vector<std::size_t> positions;
  positions.reserve(query_lower.size());
  std::size_t search_from = 0;
  for (const char qch : query_lower) {
    const std::size_t found = text_lower.find(qch, search_from);
    if (found == std::string_view::npos) {
      return std::nullopt;
    }
    positions.push_back(found);
    search_from = found + 1;
  }

  std::int64_t best = ScorePositionsTenths(text_lower, positions);

  // Also test every contiguous substring occurrence and keep the lowest score.
  std::size_t start = text_lower.find(query_lower);
  while (start != std::string_view::npos) {
    for (std::size_t k = 0; k < positions.size(); ++k) {
      positions[k] = start + k;
    }
    best = std::min(best, ScorePositionsTenths(text_lower, positions));
    start = text_lower.find(query_lower, start + 1);
  }

  if (query_lower == text_lower) {
    best -= 1000;
  }
  return best;
}

std::string SwapAlphaNumeric(std::string_view token_lower) {
  if (token_lower.size() < 2) {
    return {};
  }
  const auto is_letter = [](char c) { return c >= 'a' && c <= 'z'; };
  const auto is_digit = [](char c) { return c >= '0' && c <= '9'; };

  std::size_t split = 0;
  if (is_letter(token_lower.front())) {
    while (split < token_lower.size() && is_letter(token_lower[split])) {
      ++split;
    }
    if (split == 0 || split == token_lower.size()) {
      return {};
    }
    for (std::size_t i = split; i < token_lower.size(); ++i) {
      if (!is_digit(token_lower[i])) {
        return {};
      }
    }
    return std::string{token_lower.substr(split)} +
           std::string{token_lower.substr(0, split)};
  }
  if (is_digit(token_lower.front())) {
    while (split < token_lower.size() && is_digit(token_lower[split])) {
      ++split;
    }
    if (split == 0 || split == token_lower.size()) {
      return {};
    }
    for (std::size_t i = split; i < token_lower.size(); ++i) {
      if (!is_letter(token_lower[i])) {
        return {};
      }
    }
    return std::string{token_lower.substr(split)} +
           std::string{token_lower.substr(0, split)};
  }
  return {};
}

std::optional<std::int64_t> MatchSingleTokenWithSwap(
    std::string_view token_lower, std::string_view text_lower) {
  if (const auto primary = MatchTokenTenths(token_lower, text_lower);
      primary.has_value()) {
    return primary;
  }
  const std::string swapped = SwapAlphaNumeric(token_lower);
  if (swapped.empty()) {
    return std::nullopt;
  }
  if (const auto swapped_match = MatchTokenTenths(swapped, text_lower);
      swapped_match.has_value()) {
    return *swapped_match + 50;
  }
  return std::nullopt;
}

struct ScoredItem {
  CompletionItem item{};
  double score{0.0};
};

}  // namespace

FuzzyMatchResult FuzzyMatch(std::string_view query, std::string_view text) {
  const std::string query_lower = ToLowerAscii(query);
  const std::string text_lower = ToLowerAscii(text);

  std::vector<std::string_view> tokens;
  std::size_t i = 0;
  while (i < query_lower.size()) {
    while (i < query_lower.size() && IsQuerySeparator(query_lower[i])) {
      ++i;
    }
    const std::size_t start = i;
    while (i < query_lower.size() && !IsQuerySeparator(query_lower[i])) {
      ++i;
    }
    if (i > start) {
      tokens.push_back(std::string_view{query_lower}.substr(start, i - start));
    }
  }

  if (tokens.empty()) {
    return FuzzyMatchResult{.matches = true, .score = 0.0};
  }

  std::int64_t total_tenths = 0;
  for (const std::string_view token : tokens) {
    const auto matched = MatchSingleTokenWithSwap(token, text_lower);
    if (!matched.has_value()) {
      return FuzzyMatchResult{.matches = false, .score = 0.0};
    }
    total_tenths += *matched;
  }
  return FuzzyMatchResult{.matches = true,
                          .score = static_cast<double>(total_tenths) / 10.0};
}

CompletionInsertion FormatCompletionInsertion(const CompletionRequest& request,
                                              const CompletionItem& item) {
  if (request.kind == CompletionRequest::Kind::kSlashCommand) {
    // Accepting a command name inserts a trailing space so the caret is ready
    // for arguments.
    std::string text = item.insert + " ";
    const std::size_t cursor_offset = text.size();
    return CompletionInsertion{.text = std::move(text),
                               .cursor_offset = cursor_offset};
  }
  const bool needs_quotes =
      request.quoted || item.insert.find_first_of(" \t") != std::string::npos;
  if (!needs_quotes) {
    std::string out = "@" + item.insert;
    const std::size_t offset = out.size();
    return CompletionInsertion{.text = std::move(out), .cursor_offset = offset};
  }
  std::string out = "@\"" + item.insert + "\"";
  const std::size_t offset = item.directory ? out.size() - 1 : out.size();
  return CompletionInsertion{.text = std::move(out), .cursor_offset = offset};
}

std::span<const SlashCommandSpec> BuiltinSlashCommands() noexcept {
  return kSlashCommands;
}

const SlashCommandSpec* FindBuiltinSlashCommand(
    std::string_view name) noexcept {
  for (const SlashCommandSpec& spec : kSlashCommands) {
    if (spec.name == name) {
      return &spec;
    }
  }
  return nullptr;
}

std::string FormatSlashHelpLine() {
  std::string out;
  for (const SlashCommandSpec& spec : kSlashCommands) {
    if (!out.empty()) {
      out += ' ';
    }
    out += spec.name;
  }
  return out;
}

std::optional<CompletionRequest> DetectCompletion(std::string_view text,
                                                  std::size_t cursor) {
  cursor = std::min(cursor, text.size());

  const std::size_t line_start = [&]() -> std::size_t {
    if (cursor == 0) return 0;
    const std::size_t nl = text.rfind('\n', cursor - 1);
    return nl == std::string_view::npos ? 0 : nl + 1;
  }();
  const std::size_t nl_after = text.find('\n', cursor);
  const std::size_t line_end =
      nl_after == std::string_view::npos ? text.size() : nl_after;

  bool in_quotes = false;
  std::size_t quote_start = 0;
  for (std::size_t i = line_start; i < cursor; ++i) {
    if (text[i] == '"') {
      in_quotes = !in_quotes;
      if (in_quotes) {
        quote_start = i;
      }
    }
  }
  if (in_quotes && quote_start > line_start && text[quote_start - 1] == '@') {
    const std::size_t at_pos = quote_start - 1;
    const bool valid_start = at_pos == line_start ||
                             IsTokenBreak(text[at_pos - 1]) ||
                             IsOpeningWrapper(text[at_pos - 1]);
    if (valid_start) {
      std::size_t replace_end = cursor;
      const std::size_t close_quote = text.find('"', cursor);
      if (close_quote != std::string_view::npos && close_quote < line_end) {
        replace_end = close_quote + 1;
      } else {
        while (replace_end < line_end && !IsTokenBreak(text[replace_end])) {
          ++replace_end;
        }
      }
      return CompletionRequest{
          .kind = CompletionRequest::Kind::kFilePath,
          .token = std::string{text.substr(quote_start + 1,
                                           cursor - (quote_start + 1))},
          .replace_begin = at_pos,
          .replace_end = replace_end,
          .quoted = true,
      };
    }
  }

  std::size_t begin = cursor;
  while (begin > 0 && !IsTokenBreak(text[begin - 1])) {
    --begin;
  }
  std::size_t end = cursor;
  while (end < text.size() && !IsTokenBreak(text[end])) {
    ++end;
  }
  const std::string_view token = text.substr(begin, cursor - begin);

  const std::size_t at = token.rfind('@');
  if (at != std::string_view::npos) {
    if (at + 1 < token.size() && token[at + 1] == '"') {
      return std::nullopt;
    }
    return CompletionRequest{
        .kind = CompletionRequest::Kind::kFilePath,
        .token = std::string{token.substr(at + 1)},
        .replace_begin = begin + at,
        .replace_end = end,
        .quoted = false,
    };
  }
  if (begin == 0 && !token.empty() && token.front() == '/') {
    return CompletionRequest{
        .kind = CompletionRequest::Kind::kSlashCommand,
        .token = std::string{token},
        .replace_begin = 0,
        .replace_end = end,
        .quoted = false,
    };
  }
  return std::nullopt;
}

std::vector<CompletionItem> CompleteSlashCommands(
    std::string_view prefix,
    std::span<const ExtraSlashCommand> extra_commands) {
  const std::string_view query =
      prefix.starts_with('/') ? prefix.substr(1) : prefix;
  struct ScoredSlashItem {
    CompletionItem item{};
    double score{0.0};
    bool matched_only_with_skill_prefix{false};
  };
  std::vector<ScoredSlashItem> scored;
  std::set<std::string> seen_inserts;
  for (const SlashCommandSpec& command : kSlashCommands) {
    const std::string_view name =
        command.name.starts_with('/') ? command.name.substr(1) : command.name;
    const FuzzyMatchResult match = FuzzyMatch(query, name);
    if (!match.matches) {
      continue;
    }
    std::string insert{command.name};
    seen_inserts.insert(insert);
    scored.push_back(ScoredSlashItem{
        .item =
            CompletionItem{
                .label = insert + "  " + std::string{command.description},
                .insert = std::move(insert),
                .directory = false,
            },
        .score = match.score,
        .matched_only_with_skill_prefix = false,
    });
  }
  for (const ExtraSlashCommand& extra : extra_commands) {
    const std::string_view extra_name{extra.name};
    const std::string_view raw =
        extra_name.starts_with('/') ? extra_name.substr(1) : extra_name;
    if (raw.empty()) {
      continue;
    }
    std::string cmd = "/" + std::string{raw};
    if (seen_inserts.contains(cmd)) {
      continue;
    }
    const bool is_skill = raw.starts_with("skill:");
    const std::string_view bare = is_skill ? raw.substr(6) : raw;
    const FuzzyMatchResult bare_match = FuzzyMatch(query, bare);
    const FuzzyMatchResult full_match =
        is_skill ? FuzzyMatch(query, raw) : FuzzyMatchResult{};
    if (!bare_match.matches && !full_match.matches) {
      continue;
    }
    const bool matched_bare_skill = bare_match.matches;
    const double score =
        matched_bare_skill ? bare_match.score : full_match.score;
    seen_inserts.insert(cmd);
    scored.push_back(ScoredSlashItem{
        .item =
            CompletionItem{
                .label = cmd + "  " + std::string{extra.description},
                .insert = std::move(cmd),
                .directory = false,
            },
        .score = score,
        .matched_only_with_skill_prefix = is_skill && !matched_bare_skill,
    });
  }
  std::sort(scored.begin(), scored.end(),
            [](const ScoredSlashItem& a, const ScoredSlashItem& b) {
              if (a.matched_only_with_skill_prefix !=
                  b.matched_only_with_skill_prefix) {
                return !a.matched_only_with_skill_prefix;
              }
              if (a.score != b.score) {
                return a.score < b.score;
              }
              return a.item.insert < b.item.insert;
            });
  std::vector<CompletionItem> items;
  items.reserve(scored.size());
  for (ScoredSlashItem& entry : scored) {
    items.push_back(std::move(entry.item));
  }
  return items;
}

struct PendingDirectory {
  std::filesystem::path path{};
  std::string relative{};
  int depth{0};
};

struct CachedWorkspaceEntry {
  std::string relative{};
  std::string insert{};
  bool directory{false};
};

struct WorkspaceScanCacheEntry {
  std::string workspace_root{};
  int max_entries{0};
  int max_depth{0};
  std::chrono::steady_clock::time_point expires_at{};
  std::vector<CachedWorkspaceEntry> entries{};
};

constexpr int kMaxAllowedVisitedEntries = 10000;
constexpr auto kWorkspaceScanCacheTtl = std::chrono::seconds{2};
constexpr std::size_t kMaxWorkspaceCacheEntries = 4;

std::vector<WorkspaceScanCacheEntry>& WorkspaceScanCache() {
  static std::vector<WorkspaceScanCacheEntry> cache{};
  return cache;
}

std::uint64_t& WorkspaceWalkCounter() noexcept {
  static std::uint64_t count = 0;
  return count;
}

void CollectDirectoryEntry(const std::filesystem::directory_entry& entry,
                           const PendingDirectory& current,
                           std::vector<CachedWorkspaceEntry>& out,
                           std::vector<PendingDirectory>& stack) {
  std::error_code ec;
  const std::string name = entry.path().filename().string();
  const bool is_directory = entry.is_directory(ec);
  if (ec || (is_directory && IsSkippedDirectory(name))) {
    return;
  }
  if (!is_directory) {
    const bool is_regular = entry.is_regular_file(ec);
    if (ec || !is_regular) {
      return;
    }
  }
  std::string relative =
      current.relative.empty() ? name : current.relative + "/" + name;
  std::string insert = is_directory ? relative + "/" : relative;
  if (is_directory) {
    const bool symlink = entry.is_symlink(ec);
    if (!ec && !symlink) {
      stack.push_back(PendingDirectory{
          .path = entry.path(),
          .relative = relative,
          .depth = current.depth + 1,
      });
    }
  }
  out.push_back(CachedWorkspaceEntry{
      .relative = std::move(relative),
      .insert = std::move(insert),
      .directory = is_directory,
  });
}

const std::vector<CachedWorkspaceEntry>* LookupOrScanWorkspace(
    const std::string& workspace_root, int max_entries, int max_depth) {
  const auto now = std::chrono::steady_clock::now();
  auto& cache = WorkspaceScanCache();
  for (WorkspaceScanCacheEntry& entry : cache) {
    if (entry.workspace_root == workspace_root &&
        entry.max_entries == max_entries && entry.max_depth == max_depth &&
        now < entry.expires_at) {
      return &entry.entries;
    }
  }

  std::error_code ec;
  const std::filesystem::path root{workspace_root};
  if (!std::filesystem::is_directory(root, ec) || ec) {
    return nullptr;
  }

  ++WorkspaceWalkCounter();
  std::vector<CachedWorkspaceEntry> scanned;
  std::vector<PendingDirectory> stack;
  stack.push_back(
      PendingDirectory{.path = root, .relative = std::string{}, .depth = 0});

  int visited = 0;
  while (!stack.empty() && visited < max_entries) {
    PendingDirectory current = std::move(stack.back());
    stack.pop_back();
    if (current.depth >= max_depth) {
      continue;
    }
    std::filesystem::directory_iterator iterator{
        current.path,
        std::filesystem::directory_options::skip_permission_denied, ec};
    if (ec) {
      ec.clear();
      continue;
    }
    const std::filesystem::directory_iterator end{};
    for (; iterator != end; iterator.increment(ec)) {
      if (ec) {
        ec.clear();
        break;
      }
      if (++visited > max_entries) {
        break;
      }
      CollectDirectoryEntry(*iterator, current, scanned, stack);
    }
  }

  cache.erase(std::remove_if(cache.begin(), cache.end(),
                             [&](const WorkspaceScanCacheEntry& e) {
                               return now >= e.expires_at ||
                                      (e.workspace_root == workspace_root &&
                                       e.max_entries == max_entries &&
                                       e.max_depth == max_depth);
                             }),
              cache.end());
  if (cache.size() >= kMaxWorkspaceCacheEntries) {
    cache.erase(cache.begin());
  }
  cache.push_back(WorkspaceScanCacheEntry{
      .workspace_root = workspace_root,
      .max_entries = max_entries,
      .max_depth = max_depth,
      .expires_at = now + kWorkspaceScanCacheTtl,
      .entries = std::move(scanned),
  });
  return &cache.back().entries;
}

void ClearFileCompletionCacheForTest() noexcept {
  WorkspaceScanCache().clear();
  WorkspaceWalkCounter() = 0;
}

std::uint64_t FileCompletionWalkCountForTest() noexcept {
  return WorkspaceWalkCounter();
}

std::vector<CompletionItem> CompleteFilePaths(std::string_view prefix,
                                              const std::string& workspace_root,
                                              const FileSearchLimits& limits) {
  std::vector<CompletionItem> items;
  if (workspace_root.empty() || limits.max_entries <= 0 ||
      limits.max_depth <= 0 || limits.max_results == 0) {
    return items;
  }

  const int capped_entries =
      std::min(limits.max_entries, kMaxAllowedVisitedEntries);
  const std::vector<CachedWorkspaceEntry>* entries =
      LookupOrScanWorkspace(workspace_root, capped_entries, limits.max_depth);
  if (entries == nullptr) {
    return items;
  }

  std::vector<ScoredItem> scored;
  for (const CachedWorkspaceEntry& entry : *entries) {
    const bool skip_self_dir = entry.directory && !prefix.empty() &&
                               prefix.back() == '/' && entry.insert == prefix;
    if (skip_self_dir) {
      continue;
    }
    const FuzzyMatchResult match = FuzzyMatch(prefix, entry.relative);
    if (match.matches) {
      scored.push_back(ScoredItem{
          .item =
              CompletionItem{
                  .label = entry.insert,
                  .insert = entry.insert,
                  .directory = entry.directory,
              },
          .score = match.score,
      });
    }
  }

  std::sort(scored.begin(), scored.end(),
            [](const ScoredItem& a, const ScoredItem& b) {
              if (a.score != b.score) {
                return a.score < b.score;
              }
              return a.item.insert < b.item.insert;
            });
  if (scored.size() > limits.max_results) {
    scored.resize(limits.max_results);
  }
  items.reserve(scored.size());
  for (ScoredItem& entry : scored) {
    items.push_back(std::move(entry.item));
  }
  return items;
}

}  // namespace pike::tui
