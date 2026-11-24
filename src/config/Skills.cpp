#include "pike/config/Skills.hpp"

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

constexpr std::size_t kMaxNameLength = 64;
constexpr std::size_t kMaxDescriptionLength = 1024;

using detail::ReadTextFile;
using detail::TrimAscii;

std::vector<std::string> ValidateSkillName(std::string_view name) {
  std::vector<std::string> errors;
  if (name.size() > kMaxNameLength) {
    errors.push_back("name exceeds " + std::to_string(kMaxNameLength) +
                     " characters (" + std::to_string(name.size()) + ")");
  }
  bool valid_chars = !name.empty();
  for (char c : name) {
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
      valid_chars = false;
      break;
    }
  }
  if (!valid_chars) {
    errors.push_back(
        "name contains invalid characters (must be lowercase a-z, 0-9, "
        "hyphens only)");
  }
  if (!name.empty() && (name.front() == '-' || name.back() == '-')) {
    errors.push_back("name must not start or end with a hyphen");
  }
  if (name.find("--") != std::string_view::npos) {
    errors.push_back("name must not contain consecutive hyphens");
  }
  return errors;
}

std::vector<std::string> ValidateSkillDescription(
    const std::optional<std::string>& description) {
  std::vector<std::string> errors;
  if (!description.has_value() || TrimAscii(*description).empty()) {
    errors.push_back("description is required");
  } else if (description->size() > kMaxDescriptionLength) {
    errors.push_back("description exceeds " +
                     std::to_string(kMaxDescriptionLength) + " characters (" +
                     std::to_string(description->size()) + ")");
  }
  return errors;
}

struct SingleSkillResult {
  std::optional<Skill> skill{};
  std::vector<ResourceDiagnostic> diagnostics{};
};

SingleSkillResult LoadSkillFromFile(const std::string& file_path,
                                    ResourceScope scope) {
  SingleSkillResult out;
  const fs::path p{file_path};
  const bool is_declared_skill = p.filename() == "SKILL.md";

  std::string read_err;
  const auto raw = ReadTextFile(file_path, read_err);
  if (!raw.has_value()) {
    out.diagnostics.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kWarning,
        .scope = "skill",
        .path = file_path,
        .message = "failed to read skill file: " + read_err,
    });
    return out;
  }

  const ParsedFrontmatter fm = ParseFrontmatter(*raw);
  const std::optional<std::string> description = fm.GetString("description");
  const bool has_description =
      description.has_value() && !TrimAscii(*description).empty();
  if (!is_declared_skill && !has_description) {
    return out;
  }

  for (const std::string& err : ValidateSkillDescription(description)) {
    out.diagnostics.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kWarning,
        .scope = "skill",
        .path = file_path,
        .message = err,
    });
  }

  const std::string skill_dir = p.parent_path().string();
  const std::string parent_name = p.parent_path().filename().string();
  const std::optional<std::string> fm_name = fm.GetString("name");
  const std::string name =
      (fm_name.has_value() && !fm_name->empty()) ? *fm_name : parent_name;

  for (const std::string& err : ValidateSkillName(name)) {
    out.diagnostics.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kWarning,
        .scope = "skill",
        .path = file_path,
        .message = err,
    });
  }

  if (!has_description) {
    return out;
  }

  out.skill = Skill{
      .name = name,
      .description = *description,
      .file_path = file_path,
      .base_dir = skill_dir,
      .scope = scope,
      .disable_model_invocation =
          fm.GetBool("disable-model-invocation").value_or(false),
  };
  return out;
}

void ScanSkillsDir(const std::string& dir, ResourceScope scope,
                   bool include_root_files, int depth,
                   std::vector<Skill>& skills_out,
                   std::vector<ResourceDiagnostic>& diagnostics_out) {
  if (depth > 16) {
    return;
  }
  std::error_code ec;
  const fs::path root{dir};
  if (!fs::is_directory(root, ec) || ec) {
    return;
  }

  const std::vector<fs::directory_entry> entries =
      detail::ReadSortedDirEntries(root);
  if (entries.empty()) {
    return;
  }

  // Rule 1: If directory contains SKILL.md, treat it as a skill root and do not
  // recurse further.
  for (const fs::directory_entry& entry : entries) {
    if (entry.path().filename() != "SKILL.md") {
      continue;
    }
    const fs::path& full_path = entry.path();
    ec.clear();
    if (!fs::is_regular_file(full_path, ec) || ec) {
      continue;
    }
    SingleSkillResult loaded = LoadSkillFromFile(full_path.string(), scope);
    if (loaded.skill.has_value()) {
      skills_out.push_back(std::move(*loaded.skill));
    }
    for (auto& d : loaded.diagnostics) {
      diagnostics_out.push_back(std::move(d));
    }
    return;
  }

  // Rule 2: Otherwise recurse into non-hidden subdirectories (skipping
  // node_modules) and load direct `.md` children when at the root level.
  for (const fs::directory_entry& entry : entries) {
    const std::string fname = entry.path().filename().string();
    if (fname.empty() || fname.front() == '.' || fname == "node_modules") {
      continue;
    }
    const fs::path& full_path = entry.path();
    ec.clear();
    const bool is_dir = fs::is_directory(full_path, ec);
    if (ec) {
      continue;
    }
    if (is_dir) {
      ScanSkillsDir(full_path.string(), scope, /*include_root_files=*/false,
                    depth + 1, skills_out, diagnostics_out);
      continue;
    }
    ec.clear();
    const bool is_file = fs::is_regular_file(full_path, ec);
    if (ec || !is_file || !include_root_files || !fname.ends_with(".md")) {
      continue;
    }
    SingleSkillResult loaded = LoadSkillFromFile(full_path.string(), scope);
    if (loaded.skill.has_value()) {
      skills_out.push_back(std::move(*loaded.skill));
    }
    for (auto& d : loaded.diagnostics) {
      diagnostics_out.push_back(std::move(d));
    }
  }
}

std::optional<std::string> FindGitRepoRoot(std::string_view start_dir) {
  std::string current = ResolvePath(start_dir);
  std::error_code ec;
  while (true) {
    const fs::path git_marker = fs::path{current} / ".git";
    if (fs::exists(git_marker, ec) && !ec) {
      return current;
    }
    ec.clear();
    const fs::path parent = fs::path{current}.parent_path();
    if (parent.empty() || parent.string() == current) {
      return std::nullopt;
    }
    current = parent.string();
  }
}

std::vector<std::string> CollectAncestorAgentsSkillDirs(
    std::string_view start_dir) {
  std::vector<std::string> dirs;
  const std::string resolved_start = ResolvePath(start_dir);
  const std::optional<std::string> git_root = FindGitRepoRoot(resolved_start);
  const std::string user_agents_skills =
      CanonicalizePath(UserAgentsSkillsDir());

  std::string current = resolved_start;
  while (true) {
    const std::string candidate = ResolvePath(".agents/skills", current);
    const std::string canonical_candidate = CanonicalizePath(candidate);
    if (user_agents_skills.empty() ||
        canonical_candidate != user_agents_skills) {
      dirs.push_back(candidate);
    }
    if (git_root.has_value() && current == *git_root) {
      break;
    }
    const fs::path parent = fs::path{current}.parent_path();
    if (parent.empty() || parent.string() == current) {
      break;
    }
    current = parent.string();
  }
  return dirs;
}

std::string EscapeXml(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    switch (c) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += "&quot;";
        break;
      case '\'':
        out += "&apos;";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

}  // namespace

LoadSkillsResult LoadSkills(const LoadSkillsOptions& options) {
  const std::string resolved_cwd = ResolvePath(options.cwd);
  const std::string resolved_config_dir = options.config_dir.empty()
                                              ? std::string{}
                                              : ResolvePath(options.config_dir);

  LoadSkillsResult out;
  std::unordered_map<std::string, std::size_t> by_name;
  std::set<std::string> seen_real_paths;
  std::vector<ResourceDiagnostic> collision_diagnostics;

  auto add_loaded = [&](std::vector<Skill> loaded,
                        std::vector<ResourceDiagnostic> diags) {
    for (auto& d : diags) {
      out.diagnostics.push_back(std::move(d));
    }
    for (Skill& skill : loaded) {
      const std::string real_path = CanonicalizePath(skill.file_path);
      if (seen_real_paths.contains(real_path)) {
        continue;
      }
      if (const auto it = by_name.find(skill.name); it != by_name.end()) {
        collision_diagnostics.push_back(ResourceDiagnostic{
            .severity = DiagnosticSeverity::kCollision,
            .scope = "skill",
            .path = skill.file_path,
            .message = "name \"" + skill.name + "\" collision",
            .collision =
                ResourceCollision{
                    .resource_type = "skill",
                    .name = skill.name,
                    .winner_path = out.skills[it->second].file_path,
                    .loser_path = skill.file_path,
                },
        });
      } else {
        seen_real_paths.insert(real_path);
        by_name[skill.name] = out.skills.size();
        out.skills.push_back(std::move(skill));
      }
    }
  };

  auto load_path_entry = [&](std::string_view raw_path, ResourceScope scope,
                             DiagnosticSeverity missing_severity) {
    const std::string resolved = ResolvePath(TrimAscii(raw_path), resolved_cwd);
    std::error_code ec;
    if (!fs::exists(fs::path{resolved}, ec) || ec) {
      out.diagnostics.push_back(ResourceDiagnostic{
          .severity = missing_severity,
          .scope = "skill",
          .path = resolved,
          .message = "Skill path does not exist",
      });
      return;
    }
    if (fs::is_directory(fs::path{resolved}, ec) && !ec) {
      std::vector<Skill> loaded;
      std::vector<ResourceDiagnostic> diags;
      ScanSkillsDir(resolved, scope, /*include_root_files=*/true, 0, loaded,
                    diags);
      add_loaded(std::move(loaded), std::move(diags));
      return;
    }
    ec.clear();
    if (fs::is_regular_file(fs::path{resolved}, ec) && !ec &&
        resolved.ends_with(".md")) {
      SingleSkillResult loaded = LoadSkillFromFile(resolved, scope);
      std::vector<Skill> one;
      if (loaded.skill.has_value()) {
        one.push_back(std::move(*loaded.skill));
      }
      add_loaded(std::move(one), std::move(loaded.diagnostics));
      return;
    }
    out.diagnostics.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kWarning,
        .scope = "skill",
        .path = resolved,
        .message = "skill path is not a markdown file",
    });
  };

  if (options.include_defaults) {
    if (options.project_trusted) {
      std::vector<Skill> loaded;
      std::vector<ResourceDiagnostic> diags;
      ScanSkillsDir(ProjectSkillsDir(resolved_cwd), ResourceScope::kProject,
                    /*include_root_files=*/true, 0, loaded, diags);
      add_loaded(std::move(loaded), std::move(diags));

      for (const std::string& agents_dir :
           CollectAncestorAgentsSkillDirs(resolved_cwd)) {
        std::vector<Skill> a_loaded;
        std::vector<ResourceDiagnostic> a_diags;
        ScanSkillsDir(agents_dir, ResourceScope::kProject,
                      /*include_root_files=*/true, 0, a_loaded, a_diags);
        add_loaded(std::move(a_loaded), std::move(a_diags));
      }
    }

    if (!resolved_config_dir.empty()) {
      std::vector<Skill> loaded;
      std::vector<ResourceDiagnostic> diags;
      ScanSkillsDir(UserSkillsDir(resolved_config_dir), ResourceScope::kUser,
                    /*include_root_files=*/true, 0, loaded, diags);
      add_loaded(std::move(loaded), std::move(diags));
    }

    if (const std::string user_agents = UserAgentsSkillsDir();
        !user_agents.empty()) {
      std::vector<Skill> loaded;
      std::vector<ResourceDiagnostic> diags;
      ScanSkillsDir(user_agents, ResourceScope::kUser,
                    /*include_root_files=*/true, 0, loaded, diags);
      add_loaded(std::move(loaded), std::move(diags));
    }

    for (const std::string& raw : options.settings_skill_paths) {
      load_path_entry(raw, ResourceScope::kExplicit,
                      DiagnosticSeverity::kWarning);
    }
  }

  for (const std::string& raw : options.explicit_skill_paths) {
    load_path_entry(raw, ResourceScope::kExplicit, DiagnosticSeverity::kError);
  }

  for (auto& d : collision_diagnostics) {
    out.diagnostics.push_back(std::move(d));
  }
  return out;
}

std::string FormatSkillsForPrompt(const std::vector<Skill>& skills,
                                  SkillFileReadTool file_read_tool) {
  std::vector<const Skill*> visible;
  for (const Skill& s : skills) {
    if (!s.disable_model_invocation) {
      visible.push_back(&s);
    }
  }
  if (visible.empty()) {
    return {};
  }

  std::string out =
      "The following skills provide specialized instructions for specific "
      "tasks.\n";
  if (file_read_tool == SkillFileReadTool::kRead) {
    out +=
        "Use the read tool to load a skill's file when the task matches its "
        "description.\n";
  } else if (file_read_tool == SkillFileReadTool::kBash) {
    out +=
        "Use bash to load a skill's file when the task matches its "
        "description.\n";
  } else {
    out += "Load a skill's file when the task matches its description.\n";
  }
  out +=
      "Resolve relative paths against the skill's directory (parent of "
      "SKILL.md). Use absolute paths in tool calls.\n\n<available_skills>\n";

  for (const Skill* skill : visible) {
    out += "  <skill>\n";
    out += "    <name>" + EscapeXml(skill->name) + "</name>\n";
    out += "    <description>" + EscapeXml(skill->description) +
           "</description>\n";
    out += "    <location>" + EscapeXml(skill->file_path) + "</location>\n";
    out += "  </skill>\n";
  }
  out += "</available_skills>";
  return out;
}

std::string ExpandSkillCommand(std::string_view text,
                               const std::vector<Skill>& skills,
                               std::vector<ResourceDiagnostic>* diagnostics) {
  constexpr std::string_view kPrefix = "/skill:";
  if (!text.starts_with(kPrefix)) {
    return std::string{text};
  }
  const std::size_t space = text.find_first_of(" \t\r\n");
  const std::string_view name =
      space == std::string_view::npos
          ? text.substr(kPrefix.size())
          : text.substr(kPrefix.size(), space - kPrefix.size());
  const std::string_view args = space == std::string_view::npos
                                    ? std::string_view{}
                                    : TrimAscii(text.substr(space + 1));

  const Skill* matched = nullptr;
  for (const Skill& s : skills) {
    if (s.name == name) {
      matched = &s;
      break;
    }
  }
  if (matched == nullptr) {
    return std::string{text};
  }

  std::string read_err;
  const auto content = ReadTextFile(matched->file_path, read_err);
  if (!content.has_value()) {
    if (diagnostics != nullptr) {
      diagnostics->push_back(ResourceDiagnostic{
          .severity = DiagnosticSeverity::kError,
          .scope = "skill",
          .path = matched->file_path,
          .message =
              "failed to expand skill '" + matched->name + "': " + read_err,
      });
    }
    return std::string{text};
  }

  const std::string body = std::string{TrimAscii(StripFrontmatter(*content))};
  std::string block = "<skill name=\"" + matched->name + "\" location=\"" +
                      matched->file_path + "\">\nReferences are relative to " +
                      matched->base_dir + ".\n\n" + body + "\n</skill>";
  if (!args.empty()) {
    block += "\n\n";
    block.append(args.data(), args.size());
  }
  return block;
}

}  // namespace pike::config
