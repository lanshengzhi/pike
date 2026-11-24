#include "pike/config/ContextFiles.hpp"

#include "ConfigUtil.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Frontmatter.hpp"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::config {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kContextFileCandidates[] = {
    "AGENTS.override.md", "AGENTS.md", "AGENTS.MD", "CLAUDE.md", "CLAUDE.MD",
};

using detail::TrimAscii;

std::optional<std::string> ReadFileContent(const std::string& path) {
  std::string ignored_err;
  return detail::ReadTextFile(path, ignored_err, /*strip_bom=*/true);
}

std::optional<std::string> DiscoverProjectOrUserFile(
    std::string_view cwd, std::string_view agent_dir, bool project_trusted,
    std::string_view filename) {
  std::error_code ec;
  if (project_trusted) {
    const std::string project_path =
        ResolvePath(filename, ProjectConfigDir(cwd));
    if (fs::is_regular_file(fs::path{project_path}, ec) && !ec) {
      return project_path;
    }
  }
  if (!agent_dir.empty()) {
    ec.clear();
    const std::string global_path = ResolvePath(filename, agent_dir);
    if (fs::is_regular_file(fs::path{global_path}, ec) && !ec) {
      return global_path;
    }
  }
  return std::nullopt;
}

std::optional<ContextFile> LoadContextFileFromDir(const std::string& dir) {
  std::error_code ec;
  for (std::string_view candidate : kContextFileCandidates) {
    const fs::path file_path = fs::path{dir} / candidate;
    ec.clear();
    if (!fs::is_regular_file(file_path, ec) || ec) {
      continue;
    }
    if (auto content = ReadFileContent(file_path.string())) {
      return ContextFile{
          .path = file_path.string(),
          .content = std::move(*content),
      };
    }
  }
  return std::nullopt;
}

struct GitPaths {
  std::string repo_dir{};
  std::string common_git_dir{};
};

std::optional<GitPaths> FindGitPaths(std::string_view start_dir) {
  std::string current = ResolvePath(start_dir);
  std::error_code ec;
  while (true) {
    const fs::path dot_git = fs::path{current} / ".git";
    ec.clear();
    if (fs::is_directory(dot_git, ec) && !ec) {
      return GitPaths{
          .repo_dir = current,
          .common_git_dir = dot_git.string(),
      };
    }
    ec.clear();
    if (fs::is_regular_file(dot_git, ec) && !ec) {
      const auto text = ReadFileContent(dot_git.string());
      if (text.has_value()) {
        std::string_view trimmed = TrimAscii(*text);
        if (trimmed.starts_with("gitdir:")) {
          const std::string_view raw_gitdir = TrimAscii(trimmed.substr(7));
          const std::string git_dir = ResolvePath(raw_gitdir, current);
          std::string common_dir = git_dir;
          const fs::path commondir_file = fs::path{git_dir} / "commondir";
          ec.clear();
          if (fs::is_regular_file(commondir_file, ec) && !ec) {
            if (const auto cd = ReadFileContent(commondir_file.string())) {
              const std::string_view cd_trim = TrimAscii(*cd);
              if (!cd_trim.empty()) {
                common_dir = ResolvePath(cd_trim, git_dir);
              }
            }
          }
          return GitPaths{
              .repo_dir = current,
              .common_git_dir = common_dir,
          };
        }
      }
    }
    const fs::path parent = fs::path{current}.parent_path();
    if (parent.empty() || parent.string() == current) {
      return std::nullopt;
    }
    current = parent.string();
  }
}

// Matches pi's findShadowedContextFile(): avoids loading the main repo's
// AGENTS.md twice when cwd is inside a nested linked git worktree that already
// has its own checked-out copy.
std::optional<std::string> FindShadowedContextFile(std::string_view cwd) {
  const auto git_paths = FindGitPaths(cwd);
  if (!git_paths.has_value()) {
    return std::nullopt;
  }
  const std::string common_git_dir =
      CanonicalizePath(git_paths->common_git_dir);
  const std::string worktree_root = CanonicalizePath(git_paths->repo_dir);
  const std::string main_repo_root =
      fs::path{common_git_dir}.parent_path().string();
  if (!IsPathWithin(main_repo_root, worktree_root) ||
      worktree_root == main_repo_root) {
    return std::nullopt;
  }
  const std::string main_dot_git =
      CanonicalizePath((fs::path{main_repo_root} / ".git").string());
  if (main_dot_git != common_git_dir) {
    return std::nullopt;
  }
  const auto wt_ctx = LoadContextFileFromDir(worktree_root);
  if (!wt_ctx.has_value()) {
    return std::nullopt;
  }
  return (fs::path{main_repo_root} / fs::path{wt_ctx->path}.filename())
      .string();
}

std::string DefaultToolSnippet(std::string_view name) {
  if (name == "read") {
    return "Read file contents";
  }
  if (name == "write") {
    return "Create or overwrite files";
  }
  if (name == "edit") {
    return "Make surgical edits to files using exact oldText/newText matches";
  }
  if (name == "bash") {
    return "Execute bash commands";
  }
  if (name == "grep") {
    return "Search file contents for patterns";
  }
  if (name == "find") {
    return "Find files by glob pattern";
  }
  if (name == "ls") {
    return "List directory contents";
  }
  if (name == "session_search") {
    return "Search past coding sessions via FTS5 full-text search";
  }
  if (name == "exec_command") {
    return "Run commands in an interactive PTY/sandbox session with background "
           "yield";
  }
  if (name == "write_stdin") {
    return "Send input to or poll output from a running exec_command session";
  }
  if (name == "manage_process") {
    return "List, kill, or resize background process sessions";
  }
  if (name == "apply_patch") {
    return "Atomically apply multi-file '*** Begin Patch' changes";
  }
  if (name == "repo_outline") {
    return "Extract AST symbol outlines across files using tree-sitter";
  }
  if (name == "read_symbol") {
    return "Read the exact source lines of a named symbol definition";
  }
  if (name == "tool_search") {
    return "Search deferred tools and activate matching tools";
  }
  return {};
}

std::string RenderProjectContext(const std::vector<ContextFile>& files) {
  std::string out = "Project-specific instructions and guidelines:";
  for (const ContextFile& file : files) {
    out += "\n\n<project_instructions path=\"" + file.path + "\">\n";
    out += file.content;
    out += "\n</project_instructions>";
  }
  return out;
}

std::string BuildRules(const std::vector<std::string>& selected_tools,
                       const std::vector<std::string>& extra_guidelines,
                       bool has_mcp_tools) {
  std::vector<std::string> rules;
  std::set<std::string> seen;
  auto add_rule = [&](std::string_view rule) {
    const std::string normalized{TrimAscii(rule)};
    if (normalized.empty() || !seen.insert(normalized).second) {
      return;
    }
    rules.push_back(normalized);
  };

  auto has_tool = [&](std::string_view name) {
    return std::find(selected_tools.begin(), selected_tools.end(), name) !=
           selected_tools.end();
  };

  if (has_tool("read")) {
    add_rule("Use read to examine files instead of cat or sed");
  }
  if (has_tool("write")) {
    add_rule("Use write only for new files or complete rewrites");
  }
  if (has_tool("edit")) {
    add_rule(
        "Use edit for targeted changes; every oldText must uniquely match and "
        "non-overlapping edits to one file can be batched in a single call");
  }
  if (has_tool("bash") && !has_tool("grep") && !has_tool("find") &&
      !has_tool("ls")) {
    add_rule("Use bash for file operations like ls, rg, find");
  }
  if (has_mcp_tools) {
    add_rule(
        "MCP server tools are available under mcp__<server>__<tool> names");
  }
  for (const std::string& g : extra_guidelines) {
    add_rule(g);
  }
  add_rule("Be concise in your responses");
  add_rule("Show file paths clearly when working with files");

  std::string out;
  for (std::size_t i = 0; i < rules.size(); ++i) {
    if (i > 0) {
      out += '\n';
    }
    out += "- ";
    out += rules[i];
  }
  return out;
}

}  // namespace

std::vector<ContextFile> DiscoverContextFiles(std::string_view cwd,
                                              std::string_view agent_dir) {
  const std::string resolved_cwd = ResolvePath(cwd);
  const std::string resolved_agent_dir =
      agent_dir.empty() ? std::string{} : ResolvePath(agent_dir);

  std::vector<ContextFile> out;
  std::set<std::string> seen_paths;

  if (!resolved_agent_dir.empty()) {
    if (auto global_ctx = LoadContextFileFromDir(resolved_agent_dir)) {
      seen_paths.insert(global_ctx->path);
      out.push_back(std::move(*global_ctx));
    }
  }

  std::vector<ContextFile> ancestors;
  const std::optional<std::string> shadowed =
      FindShadowedContextFile(resolved_cwd);
  std::string current = resolved_cwd;
  while (true) {
    if (auto ctx = LoadContextFileFromDir(current)) {
      const std::string canonical_dir_file =
          (fs::path{CanonicalizePath(current)} / fs::path{ctx->path}.filename())
              .string();
      const bool is_shadowed =
          shadowed.has_value() && canonical_dir_file == *shadowed;
      if (!is_shadowed && seen_paths.insert(ctx->path).second) {
        ancestors.push_back(std::move(*ctx));
      }
    }
    const fs::path parent = fs::path{current}.parent_path();
    if (parent.empty() || parent.string() == current) {
      break;
    }
    current = parent.string();
  }

  std::reverse(ancestors.begin(), ancestors.end());
  for (auto& ctx : ancestors) {
    out.push_back(std::move(ctx));
  }
  return out;
}

std::optional<std::string> DiscoverSystemPromptFile(std::string_view cwd,
                                                    std::string_view agent_dir,
                                                    bool project_trusted) {
  return DiscoverProjectOrUserFile(cwd, agent_dir, project_trusted,
                                   "SYSTEM.md");
}

std::optional<std::string> DiscoverAppendSystemPromptFile(
    std::string_view cwd, std::string_view agent_dir, bool project_trusted) {
  return DiscoverProjectOrUserFile(cwd, agent_dir, project_trusted,
                                   "APPEND_SYSTEM.md");
}

ResolvedPromptInput ResolvePromptInput(std::string_view input,
                                       std::string_view cwd) {
  ResolvedPromptInput out;
  if (input.empty()) {
    return out;
  }
  const std::string candidate = ResolvePath(input, cwd);
  std::error_code ec;
  if (fs::is_regular_file(fs::path{candidate}, ec) && !ec) {
    if (auto content = ReadFileContent(candidate)) {
      out.text = std::move(*content);
      out.source_path = candidate;
      return out;
    }
  }
  out.text = std::string{input};
  return out;
}

std::vector<SystemPromptSection> BuildSystemPromptSections(
    const BuildSystemPromptOptions& options) {
  std::vector<std::string> selected_tools = options.selected_tools;
  if (selected_tools.empty()) {
    selected_tools = {"read",         "bash",           "edit",
                      "write",        "grep",           "find",
                      "ls",           "session_search", "exec_command",
                      "write_stdin",  "manage_process", "apply_patch",
                      "repo_outline", "read_symbol"};
  }

  std::vector<SystemPromptSection> sections;
  auto push_tagged = [&](std::string name, std::string body) {
    if (body.empty()) {
      return;
    }
    std::string wrapped = "<" + name + ">\n" + body + "\n</" + name + ">";
    sections.push_back(SystemPromptSection{
        .name = std::move(name),
        .text = std::move(wrapped),
    });
  };

  if (options.custom_prompt.has_value() && !options.custom_prompt->empty()) {
    sections.push_back(SystemPromptSection{
        .name = "preamble",
        .text = *options.custom_prompt,
    });
  } else {
    sections.push_back(SystemPromptSection{
        .name = "preamble",
        .text =
            "You are a coding assistant running inside pike, a deterministic "
            "C++23 coding agent harness. Help users inspect files, run "
            "commands, and modify code.",
    });

    std::string tools_body;
    for (const std::string& name : selected_tools) {
      std::string desc;
      if (const auto it = options.tool_snippets.find(name);
          it != options.tool_snippets.end() && !it->second.empty()) {
        desc = it->second;
      } else {
        desc = DefaultToolSnippet(name);
      }
      if (desc.empty()) {
        continue;
      }
      if (!tools_body.empty()) {
        tools_body += '\n';
      }
      tools_body += "- " + name + ": " + desc;
    }
    if (tools_body.empty()) {
      tools_body = "(none)";
    }
    tools_body += "\n\nAdditional tools may be available.";
    push_tagged("tools", std::move(tools_body));

    push_tagged("rules", BuildRules(selected_tools, options.prompt_guidelines,
                                    options.has_mcp_tools));
  }

  if (!options.append_system_prompt.empty()) {
    push_tagged("addendum", options.append_system_prompt);
  }
  if (!options.context_files.empty()) {
    push_tagged("project_context", RenderProjectContext(options.context_files));
  }

  auto has_tool = [&](std::string_view name) {
    return std::find(selected_tools.begin(), selected_tools.end(), name) !=
           selected_tools.end();
  };
  if (!options.skills.empty()) {
    std::optional<SkillFileReadTool> reader;
    if (has_tool("read")) {
      reader = SkillFileReadTool::kRead;
    } else if (has_tool("bash")) {
      reader = SkillFileReadTool::kBash;
    } else {
      reader = SkillFileReadTool::kIndirect;
    }
    const std::string formatted =
        FormatSkillsForPrompt(options.skills, *reader);
    if (!formatted.empty()) {
      push_tagged("skills", formatted);
    }
  }

  if (!options.mcp_servers_section.empty()) {
    push_tagged("mcp_servers", options.mcp_servers_section);
  }
  if (!options.cwd.empty()) {
    push_tagged("cwd", ResolvePath(options.cwd));
  }
  return sections;
}

std::string RenderSystemPromptSections(
    const std::vector<SystemPromptSection>& sections) {
  std::string out;
  for (const SystemPromptSection& s : sections) {
    if (s.text.empty()) {
      continue;
    }
    if (!out.empty()) {
      out += "\n\n";
    }
    out += s.text;
  }
  return out;
}

std::vector<SystemPromptSectionDelta> DiffSystemPromptSections(
    const std::vector<SystemPromptSection>& previous,
    const std::vector<SystemPromptSection>& current) {
  std::unordered_map<std::string_view, std::string_view> prev_map;
  prev_map.reserve(previous.size());
  for (const SystemPromptSection& s : previous) {
    prev_map[s.name] = s.text;
  }
  std::unordered_map<std::string_view, std::string_view> curr_map;
  curr_map.reserve(current.size());
  for (const SystemPromptSection& s : current) {
    curr_map[s.name] = s.text;
  }

  std::vector<SystemPromptSectionDelta> deltas;
  for (const SystemPromptSection& s : current) {
    const auto it = prev_map.find(s.name);
    if (it == prev_map.end() || it->second != s.text) {
      deltas.push_back(SystemPromptSectionDelta{
          .name = s.name,
          .value = s.text,
      });
    }
  }
  for (const SystemPromptSection& s : previous) {
    if (!curr_map.contains(s.name)) {
      deltas.push_back(SystemPromptSectionDelta{
          .name = s.name,
          .value = std::nullopt,
      });
    }
  }
  return deltas;
}

}  // namespace pike::config
