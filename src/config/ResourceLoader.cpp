#include "pike/config/ResourceLoader.hpp"

#include "ConfigUtil.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Frontmatter.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <filesystem>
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

void LoadThemeFile(const std::string& file_path, ResourceScope scope,
                   std::vector<ThemeResource>& themes_out,
                   std::vector<ResourceDiagnostic>& diagnostics_out) {
  std::string read_err;
  const auto content =
      detail::ReadTextFile(file_path, read_err, /*strip_bom=*/true);
  if (!content.has_value()) {
    diagnostics_out.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kWarning,
        .scope = "theme",
        .path = file_path,
        .message = "failed to read theme file: " + read_err,
    });
    return;
  }
  glz::generic parsed{};
  if (const auto ec = glz::read_json(parsed, *content);
      ec || !parsed.is_object()) {
    diagnostics_out.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kWarning,
        .scope = "theme",
        .path = file_path,
        .message = "invalid theme JSON",
    });
    return;
  }
  std::string name;
  const auto& obj = parsed.get_object();
  if (const auto it = obj.find("name"); it != obj.end() &&
                                        it->second.is_string() &&
                                        !it->second.get_string().empty()) {
    name = it->second.get_string();
  } else {
    name = fs::path{file_path}.filename().string();
    if (name.ends_with(".json")) {
      name.resize(name.size() - 5);
    }
  }
  themes_out.push_back(ThemeResource{
      .name = std::move(name),
      .file_path = file_path,
      .scope = scope,
  });
}

void LoadThemesFromDir(const std::string& dir, ResourceScope scope,
                       std::vector<ThemeResource>& themes_out,
                       std::vector<ResourceDiagnostic>& diagnostics_out) {
  std::error_code ec;
  for (const fs::directory_entry& entry : detail::ReadSortedDirEntries(dir)) {
    const std::string fname = entry.path().filename().string();
    if (fname.empty() || fname.front() == '.' || !fname.ends_with(".json")) {
      continue;
    }
    ec.clear();
    if (!fs::is_regular_file(entry.path(), ec) || ec) {
      continue;
    }
    LoadThemeFile(entry.path().string(), scope, themes_out, diagnostics_out);
  }
}

std::vector<std::string> MergeSettingsResourcePaths(
    const std::vector<std::string>& project_paths,
    const std::vector<std::string>& user_paths, const std::string& cwd,
    const std::string& agent_dir, bool project_trusted) {
  std::vector<std::string> resolved;
  if (project_trusted) {
    const std::string project_base = ProjectConfigDir(cwd);
    for (const std::string& p : project_paths) {
      const std::string_view trimmed = detail::TrimAscii(p);
      if (!trimmed.empty()) {
        resolved.push_back(ResolvePath(trimmed, project_base));
      }
    }
  }
  if (!agent_dir.empty()) {
    for (const std::string& p : user_paths) {
      const std::string_view trimmed = detail::TrimAscii(p);
      if (!trimmed.empty()) {
        resolved.push_back(ResolvePath(trimmed, agent_dir));
      }
    }
  }
  return resolved;
}

void DiscoverThemes(const std::string& cwd, const std::string& agent_dir,
                    bool project_trusted, bool no_themes,
                    const std::vector<std::string>& settings_theme_paths,
                    const std::vector<std::string>& explicit_theme_paths,
                    std::vector<ThemeResource>& themes_out,
                    std::vector<ResourceDiagnostic>& diagnostics_out) {
  std::vector<ThemeResource> raw;
  auto load_path = [&](std::string_view path_str, ResourceScope scope,
                       DiagnosticSeverity missing_sev) {
    const std::string resolved = ResolvePath(detail::TrimAscii(path_str), cwd);
    std::error_code ec;
    if (!fs::exists(fs::path{resolved}, ec) || ec) {
      diagnostics_out.push_back(ResourceDiagnostic{
          .severity = missing_sev,
          .scope = "theme",
          .path = resolved,
          .message = "Theme path does not exist",
      });
      return;
    }
    if (fs::is_directory(fs::path{resolved}, ec) && !ec) {
      LoadThemesFromDir(resolved, scope, raw, diagnostics_out);
      return;
    }
    ec.clear();
    if (fs::is_regular_file(fs::path{resolved}, ec) && !ec &&
        resolved.ends_with(".json")) {
      LoadThemeFile(resolved, scope, raw, diagnostics_out);
      return;
    }
    diagnostics_out.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kWarning,
        .scope = "theme",
        .path = resolved,
        .message = "theme path is not a json file",
    });
  };

  if (!no_themes) {
    if (project_trusted) {
      LoadThemesFromDir(ProjectThemesDir(cwd), ResourceScope::kProject, raw,
                        diagnostics_out);
    }
    if (!agent_dir.empty()) {
      LoadThemesFromDir(UserThemesDir(agent_dir), ResourceScope::kUser, raw,
                        diagnostics_out);
    }
    for (const std::string& p : settings_theme_paths) {
      load_path(p, ResourceScope::kExplicit, DiagnosticSeverity::kWarning);
    }
  }
  for (const std::string& p : explicit_theme_paths) {
    load_path(p, ResourceScope::kExplicit, DiagnosticSeverity::kError);
  }

  std::unordered_map<std::string, std::size_t> by_name;
  for (ThemeResource& t : raw) {
    if (const auto it = by_name.find(t.name); it != by_name.end()) {
      diagnostics_out.push_back(ResourceDiagnostic{
          .severity = DiagnosticSeverity::kCollision,
          .scope = "theme",
          .path = t.file_path,
          .message = "name \"" + t.name + "\" collision",
          .collision =
              ResourceCollision{
                  .resource_type = "theme",
                  .name = t.name,
                  .winner_path = themes_out[it->second].file_path,
                  .loser_path = t.file_path,
              },
      });
    } else {
      by_name[t.name] = themes_out.size();
      themes_out.push_back(std::move(t));
    }
  }
}

KeybindingsResource LoadKeybindings(
    const std::string& agent_dir,
    std::vector<ResourceDiagnostic>& diagnostics_out) {
  KeybindingsResource kb;
  if (agent_dir.empty()) {
    return kb;
  }
  kb.file_path = KeybindingsPath(agent_dir);
  std::error_code ec;
  if (!fs::exists(fs::path{kb.file_path}, ec) || ec) {
    return kb;
  }
  kb.exists = true;
  std::string read_err;
  const auto content =
      detail::ReadTextFile(kb.file_path, read_err, /*strip_bom=*/true);
  if (!content.has_value()) {
    diagnostics_out.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kError,
        .scope = "keybindings",
        .path = kb.file_path,
        .message = "failed to read keybindings.json: " + read_err,
    });
    return kb;
  }
  glz::generic parsed{};
  if (const auto parse_ec = glz::read_json(parsed, *content);
      parse_ec || !parsed.is_object()) {
    diagnostics_out.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kError,
        .scope = "keybindings",
        .path = kb.file_path,
        .message = "invalid keybindings.json: expected a JSON object",
    });
    return kb;
  }
  kb.raw_json = *content;
  return kb;
}

}  // namespace

ResourceLoader::ResourceLoader(ResourceLoaderOptions options)
    : options_(std::move(options)) {}

void ResourceLoader::SetSessionTrustOverride(std::optional<bool> trusted) {
  session_trust_override_ = trusted;
}

void ResourceLoader::ClearCliTrustOverride() {
  options_.project_trust_override.reset();
}

pike::Result<ResourceSnapshot> ResourceLoader::Reload() {
  ResourceSnapshot next;
  next.cwd = ResolvePath(options_.cwd);
  if (auto resolved_agent = ResolveAgentDir(options_.agent_dir);
      resolved_agent.has_value()) {
    next.agent_dir = std::move(*resolved_agent);
  }

  // 1. Read global user settings first to determine global-only
  //    `defaultProjectTrust`.
  const LoadedSettings user_only =
      LoadSettings(next.cwd, next.agent_dir, /*project_trusted=*/false);

  // 2. Resolve Project Trust (session override > CLI override > trust.json >
  //    defaultProjectTrust > interactive prompt / false).
  const std::optional<bool> effective_override =
      session_trust_override_.has_value() ? session_trust_override_
                                          : options_.project_trust_override;
  next.trust = ResolveProjectTrust(ResolveProjectTrustOptions{
      .cwd = next.cwd,
      .agent_dir = next.agent_dir,
      .trust_override = effective_override,
      .default_project_trust = user_only.user.default_project_trust,
      .has_ui = options_.has_ui,
      .prompt = options_.trust_prompt,
  });

  // 3. Load user + (if trusted) project settings.json.
  next.settings = LoadSettings(next.cwd, next.agent_dir, next.trust.trusted);

  // 4. Context Files: always load regardless of trust unless
  //    `-nc`/`--no-context-files` is set.
  if (!options_.no_context_files) {
    next.context_files = DiscoverContextFiles(next.cwd, next.agent_dir);
  }

  // 5. System prompt (`--system-prompt` overrides `SYSTEM.md`; project
  //    `.pike/SYSTEM.md` is trust-gated).
  if (options_.system_prompt.has_value() && !options_.system_prompt->empty()) {
    ResolvedPromptInput resolved =
        ResolvePromptInput(*options_.system_prompt, next.cwd);
    next.system_prompt = std::move(resolved.text);
    next.system_prompt_source_path = std::move(resolved.source_path);
  } else if (const auto sys_file = DiscoverSystemPromptFile(
                 next.cwd, next.agent_dir, next.trust.trusted)) {
    ResolvedPromptInput resolved = ResolvePromptInput(*sys_file, next.cwd);
    next.system_prompt = std::move(resolved.text);
    next.system_prompt_source_path = std::move(resolved.source_path);
  }

  // 6. Append system prompt (`--append-system-prompt` overrides
  //    `APPEND_SYSTEM.md`; project `.pike/APPEND_SYSTEM.md` is trust-gated).
  if (!options_.append_system_prompt.empty()) {
    for (const std::string& item : options_.append_system_prompt) {
      ResolvedPromptInput resolved = ResolvePromptInput(item, next.cwd);
      if (!resolved.text.empty()) {
        next.append_system_prompt.push_back(std::move(resolved.text));
      }
      if (resolved.source_path.has_value()) {
        next.append_system_prompt_source_paths.push_back(
            std::move(*resolved.source_path));
      }
    }
  } else if (const auto append_file = DiscoverAppendSystemPromptFile(
                 next.cwd, next.agent_dir, next.trust.trusted)) {
    ResolvedPromptInput resolved = ResolvePromptInput(*append_file, next.cwd);
    if (!resolved.text.empty()) {
      next.append_system_prompt.push_back(std::move(resolved.text));
    }
    if (resolved.source_path.has_value()) {
      next.append_system_prompt_source_paths.push_back(
          std::move(*resolved.source_path));
    }
  }

  // 7. Skills (resolve project settings relative to .pike/, user settings
  //    relative to <agent-dir>, preserving both layers).
  LoadSkillsResult skills_res = LoadSkills(LoadSkillsOptions{
      .cwd = next.cwd,
      .agent_dir = next.agent_dir,
      .project_trusted = next.trust.trusted,
      .include_defaults = !options_.no_skills,
      .settings_skill_paths = MergeSettingsResourcePaths(
          next.settings.project.skills, next.settings.user.skills, next.cwd,
          next.agent_dir, next.trust.trusted),
      .explicit_skill_paths = options_.additional_skill_paths,
  });
  next.skills = std::move(skills_res.skills);

  // 8. Prompt Templates.
  LoadPromptTemplatesResult prompts_res =
      LoadPromptTemplates(LoadPromptTemplatesOptions{
          .cwd = next.cwd,
          .agent_dir = next.agent_dir,
          .project_trusted = next.trust.trusted,
          .include_defaults = !options_.no_prompt_templates,
          .settings_prompt_paths = MergeSettingsResourcePaths(
              next.settings.project.prompts, next.settings.user.prompts,
              next.cwd, next.agent_dir, next.trust.trusted),
          .explicit_prompt_paths = options_.additional_prompt_template_paths,
      });
  next.prompt_templates = std::move(prompts_res.templates);

  // 9. Themes.
  std::vector<ResourceDiagnostic> theme_diags;
  DiscoverThemes(next.cwd, next.agent_dir, next.trust.trusted,
                 options_.no_themes,
                 MergeSettingsResourcePaths(next.settings.project.themes,
                                            next.settings.user.themes, next.cwd,
                                            next.agent_dir, next.trust.trusted),
                 options_.additional_theme_paths, next.themes, theme_diags);

  // 10. Keybindings.
  std::vector<ResourceDiagnostic> kb_diags;
  next.keybindings = LoadKeybindings(next.agent_dir, kb_diags);

  // Aggregate diagnostics in deterministic order.
  auto append_diags = [&](const std::vector<ResourceDiagnostic>& src) {
    next.diagnostics.insert(next.diagnostics.end(), src.begin(), src.end());
  };
  append_diags(next.trust.diagnostics);
  append_diags(next.settings.diagnostics);
  append_diags(skills_res.diagnostics);
  append_diags(prompts_res.diagnostics);
  append_diags(theme_diags);
  append_diags(kb_diags);

  snapshot_ = next;
  return next;
}

}  // namespace pike::config
