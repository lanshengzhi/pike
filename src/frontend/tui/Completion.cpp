#include "Completion.hpp"

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <utility>

namespace pike::tui {
namespace {

struct SlashCommand {
  std::string_view name;
  std::string_view description;
};

// Kept in sync with TuiApp::HandleSlash; the completion list is the only
// discovery surface for commands.
constexpr SlashCommand kSlashCommands[] = {
    {"/clone", "clone the current session into a new session"},
    {"/compact", "record a compaction boundary"},
    {"/copy", "copy the last assistant message to clipboard"},
    {"/exit", "leave the TUI"},
    {"/export", "export the session to HTML or JSONL"},
    {"/fork", "fork the session into a new session file"},
    {"/help", "list slash commands"},
    {"/hotkeys", "show active keybindings"},
    {"/import", "import a JSONL session file"},
    {"/mcp", "inspect or manage MCP servers"},
    {"/model", "switch the active model"},
    {"/name", "set or show the session display name"},
    {"/new", "start a new session"},
    {"/quit", "leave the TUI"},
    {"/reload", "reload settings, context files, skills, prompts, and MCP"},
    {"/resume", "switch or resume a persisted session"},
    {"/scoped-models", "configure models in the quick-cycle list"},
    {"/session", "show current session statistics"},
    {"/settings", "open interactive settings"},
    {"/thinking", "set or pick the thinking level"},
    {"/tree", "navigate the session branch tree"},
    {"/trust", "manage project trust for this workspace"},
};

bool StartsWith(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() &&
         text.substr(0, prefix.size()) == prefix;
}

bool IsSkippedDirectory(std::string_view name) {
  return name == ".git" || name == "node_modules";
}

bool IsTokenBreak(char c) { return c == ' ' || c == '\t' || c == '\n'; }

}  // namespace

std::optional<CompletionRequest> DetectCompletion(std::string_view text,
                                                  std::size_t cursor) {
  cursor = std::min(cursor, text.size());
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
    return CompletionRequest{
        .kind = CompletionRequest::Kind::kFilePath,
        .token = std::string{token.substr(at + 1)},
        .replace_begin = begin + at,
        .replace_end = end,
    };
  }
  if (begin == 0 && !token.empty() && token.front() == '/') {
    return CompletionRequest{
        .kind = CompletionRequest::Kind::kSlashCommand,
        .token = std::string{token},
        .replace_begin = 0,
        .replace_end = end,
    };
  }
  return std::nullopt;
}

std::vector<CompletionItem> CompleteSlashCommands(std::string_view prefix) {
  std::vector<CompletionItem> items;
  for (const SlashCommand& command : kSlashCommands) {
    if (!StartsWith(command.name, prefix)) {
      continue;
    }
    items.push_back(CompletionItem{
        .label =
            std::string{command.name} + "  " + std::string{command.description},
        .insert = std::string{command.name},
        .directory = false,
    });
  }
  return items;
}

struct PendingDirectory {
  std::filesystem::path path{};
  std::string relative{};
  int depth{0};
};

void ProcessDirectoryEntry(const std::filesystem::directory_entry& entry,
                           const PendingDirectory& current,
                           std::string_view prefix,
                           std::vector<CompletionItem>& items,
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
  const std::string relative =
      current.relative.empty() ? name : current.relative + "/" + name;
  if (StartsWith(relative, prefix)) {
    const std::string insert = is_directory ? relative + "/" : relative;
    items.push_back(CompletionItem{
        .label = insert,
        .insert = insert,
        .directory = is_directory,
    });
  }
  if (!is_directory) {
    return;
  }
  const bool symlink = entry.is_symlink(ec);
  if (ec || symlink) {
    return;  // Never follow directory symlinks outside the workspace.
  }
  stack.push_back(PendingDirectory{
      .path = entry.path(), .relative = relative, .depth = current.depth + 1});
}

std::vector<CompletionItem> CompleteFilePaths(std::string_view prefix,
                                              const std::string& workspace_root,
                                              const FileSearchLimits& limits) {
  std::vector<CompletionItem> items;
  if (workspace_root.empty() || limits.max_entries <= 0 ||
      limits.max_depth <= 0 || limits.max_results == 0) {
    return items;
  }

  std::error_code ec;
  const std::filesystem::path root{workspace_root};
  if (!std::filesystem::is_directory(root, ec) || ec) {
    return items;
  }

  std::vector<PendingDirectory> stack;
  stack.push_back(
      PendingDirectory{.path = root, .relative = std::string{}, .depth = 0});

  int visited = 0;
  while (!stack.empty() && visited < limits.max_entries) {
    PendingDirectory current = std::move(stack.back());
    stack.pop_back();
    if (current.depth >= limits.max_depth) {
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
      if (++visited > limits.max_entries) {
        break;
      }
      ProcessDirectoryEntry(*iterator, current, prefix, items, stack);
    }
  }

  std::sort(items.begin(), items.end(),
            [](const CompletionItem& a, const CompletionItem& b) {
              return a.insert < b.insert;
            });
  if (items.size() > limits.max_results) {
    items.resize(limits.max_results);
  }
  return items;
}

}  // namespace pike::tui
