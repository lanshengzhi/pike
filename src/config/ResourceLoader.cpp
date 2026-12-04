#include "pike/config/ResourceLoader.hpp"

#include "ConfigUtil.hpp"
#include "ResourceDiscovery.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Frontmatter.hpp"
#include "pike/support/Json.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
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
  const auto parsed = pike::json::ParseDoc(*content);
  if (!parsed.has_value() || !parsed->Root().IsObject()) {
    diagnostics_out.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kWarning,
        .scope = "theme",
        .path = file_path,
        .message = "invalid theme JSON",
    });
    return;
  }
  std::string name;
  if (const auto n = parsed->Root().GetString("name"); n && !n->empty()) {
    name = std::string{*n};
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
  std::vector<detail::DiscoverySourceDir> default_dirs;
  if (!no_themes) {
    if (project_trusted) {
      default_dirs.push_back({ProjectThemesDir(cwd), ResourceScope::kProject});
    }
    if (!agent_dir.empty()) {
      default_dirs.push_back({UserThemesDir(agent_dir), ResourceScope::kUser});
    }
  }

  constexpr detail::NamedResourceSpec<ThemeResource> kThemeSpec{
      .scope = "theme",
      .file_extension = ".json",
      .missing_message = "Theme path does not exist",
      .invalid_file_message = "theme path is not a json file",
      .collision_name_prefix = "",
      .dedup_real_paths = false,
      .load_file = &LoadThemeFile,
  };

  detail::DiscoverNamedResources(
      detail::DiscoveryRequest{
          .cwd = cwd,
          .include_defaults = !no_themes,
          .default_dirs = std::move(default_dirs),
          .settings_paths = settings_theme_paths,
          .explicit_paths = explicit_theme_paths,
      },
      kThemeSpec, themes_out, diagnostics_out);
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
  const auto parsed = pike::json::ParseDoc(*content);
  if (!parsed.has_value() || !parsed->Root().IsObject()) {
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
  if (auto resolved_cfg = ResolveConfigDir(options_.config_dir);
      resolved_cfg.has_value()) {
    next.config_dir = std::move(*resolved_cfg);
  }

  // 1. Read global user config.json first to determine global-only
  //    `default_project_trust`.
  const LoadedSettings user_only =
      LoadSettings(next.cwd, next.config_dir, /*project_trusted=*/false);

  // 2. Resolve Project Trust (session override > CLI override > trust.json >
  //    default_project_trust > interactive prompt / false).
  const std::optional<bool> effective_override =
      session_trust_override_.has_value() ? session_trust_override_
                                          : options_.project_trust_override;
  next.trust = ResolveProjectTrust(ResolveProjectTrustOptions{
      .cwd = next.cwd,
      .config_dir = next.config_dir,
      .trust_override = effective_override,
      .default_project_trust = user_only.user.default_project_trust,
      .has_ui = options_.has_ui,
      .prompt = options_.trust_prompt,
  });

  // 3. Load user + (if trusted) project config.json.
  next.settings = LoadSettings(next.cwd, next.config_dir, next.trust.trusted);

  // 4. Context Files: always load regardless of trust unless
  //    `-nc`/`--no-context-files` is set.
  if (!options_.no_context_files) {
    next.context_files = DiscoverContextFiles(next.cwd, next.config_dir);
  }

  // 5. System prompt (`--system-prompt` overrides `SYSTEM.md`; project
  //    `.pike/SYSTEM.md` is trust-gated).
  if (options_.system_prompt.has_value() && !options_.system_prompt->empty()) {
    ResolvedPromptInput resolved =
        ResolvePromptInput(*options_.system_prompt, next.cwd);
    next.system_prompt = std::move(resolved.text);
    next.system_prompt_source_path = std::move(resolved.source_path);
  } else if (const auto sys_file = DiscoverSystemPromptFile(
                 next.cwd, next.config_dir, next.trust.trusted)) {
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
                 next.cwd, next.config_dir, next.trust.trusted)) {
    ResolvedPromptInput resolved = ResolvePromptInput(*append_file, next.cwd);
    if (!resolved.text.empty()) {
      next.append_system_prompt.push_back(std::move(resolved.text));
    }
    if (resolved.source_path.has_value()) {
      next.append_system_prompt_source_paths.push_back(
          std::move(*resolved.source_path));
    }
  }

  // 7. Skills (resolve project skill_dirs relative to .pike/, user skill_dirs
  //    relative to <config_dir>, preserving both layers).
  LoadSkillsResult skills_res = LoadSkills(LoadSkillsOptions{
      .cwd = next.cwd,
      .config_dir = next.config_dir,
      .project_trusted = next.trust.trusted,
      .include_defaults = !options_.no_skills,
      .settings_skill_paths = MergeSettingsResourcePaths(
          next.settings.project.skill_dirs, next.settings.user.skill_dirs,
          next.cwd, next.config_dir, next.trust.trusted),
      .explicit_skill_paths = options_.additional_skill_paths,
  });
  next.skills = std::move(skills_res.skills);

  // 8. Prompt Templates.
  LoadPromptTemplatesResult prompts_res =
      LoadPromptTemplates(LoadPromptTemplatesOptions{
          .cwd = next.cwd,
          .config_dir = next.config_dir,
          .project_trusted = next.trust.trusted,
          .include_defaults = !options_.no_prompt_templates,
          .settings_prompt_paths = MergeSettingsResourcePaths(
              next.settings.project.prompt_dirs, next.settings.user.prompt_dirs,
              next.cwd, next.config_dir, next.trust.trusted),
          .explicit_prompt_paths = options_.additional_prompt_template_paths,
      });
  next.prompt_templates = std::move(prompts_res.templates);

  // 9. Themes.
  std::vector<ResourceDiagnostic> theme_diags;
  DiscoverThemes(
      next.cwd, next.config_dir, next.trust.trusted, options_.no_themes,
      MergeSettingsResourcePaths(next.settings.project.theme_dirs,
                                 next.settings.user.theme_dirs, next.cwd,
                                 next.config_dir, next.trust.trusted),
      options_.additional_theme_paths, next.themes, theme_diags);

  // 10. Keybindings.
  std::vector<ResourceDiagnostic> kb_diags;
  next.keybindings = LoadKeybindings(next.config_dir, kb_diags);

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
