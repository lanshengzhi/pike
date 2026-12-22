#include "pike/config/AgentPaths.hpp"

#include "pike/support/PathUtils.hpp"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

namespace pike::config {
namespace {

namespace fs = std::filesystem;

std::string CurrentProcessCwd() {
  std::error_code ec;
  const fs::path p = fs::current_path(ec);
  return (!ec && !p.empty()) ? p.string() : std::string{"."};
}

std::string TrimTrailingSlashes(std::string s) {
  while (s.size() > 1 && s.back() == '/') {
    s.pop_back();
  }
  return s;
}

std::string NormalizeLexical(const fs::path& p) {
  return TrimTrailingSlashes(p.lexically_normal().string());
}

const char* NonEmptyEnv(const char* name) noexcept {
  const char* val = std::getenv(name);
  return (val != nullptr && val[0] != '\0') ? val : nullptr;
}

std::string CanonicalizeLexicalPath(const fs::path& abs_path) {
  fs::path current = abs_path;
  for (int hop = 0; hop < 40; ++hop) {
    std::error_code ec;
    if (const fs::path wc = fs::weakly_canonical(current, ec);
        !ec && !wc.empty()) {
      current = wc;
    }
    fs::path probe;
    bool expanded_dangling = false;
    for (auto it = current.begin(); it != current.end(); ++it) {
      probe /= *it;
      std::error_code sym_ec, ex_ec, rd_ec;
      if (fs::is_symlink(probe, sym_ec) && !sym_ec &&
          (!fs::exists(probe, ex_ec) || ex_ec)) {
        if (const fs::path target = fs::read_symlink(probe, rd_ec);
            !rd_ec && !target.empty()) {
          fs::path next =
              target.is_absolute() ? target : (probe.parent_path() / target);
          for (auto rem = std::next(it); rem != current.end(); ++rem) {
            next /= *rem;
          }
          current = next.lexically_normal();
          expanded_dangling = true;
        }
        break;
      }
    }
    if (!expanded_dangling) break;
  }
  return NormalizeLexical(current);
}

bool IsNormalizedPathWithin(std::string_view root,
                            std::string_view candidate) noexcept {
  if (root == candidate) return true;
  if (root == "/") return !candidate.empty() && candidate.front() == '/';
  return candidate.size() > root.size() && candidate.starts_with(root) &&
         candidate[root.size()] == '/';
}

pike::Result<std::string> ResolveXdgDir(std::string_view override_dir,
                                        const char* pike_env,
                                        const char* xdg_env,
                                        std::string_view home_suffix,
                                        std::string_view label) {
  if (!override_dir.empty()) return ResolvePath(override_dir);
  if (const char* v = NonEmptyEnv(pike_env)) return ResolvePath(v);
  if (const char* v = NonEmptyEnv("PIKE_AGENT_DIR")) return ResolvePath(v);
  if (const char* v = NonEmptyEnv(xdg_env)) {
    return ResolvePath(std::string{v} + "/pike");
  }
  if (const char* home = NonEmptyEnv("HOME")) {
    return ResolvePath(std::string{home} + "/" + std::string{home_suffix});
  }
  return pike::Fail(pike::ErrorCode::kNotFound,
                    "cannot resolve " + std::string{label} + ": set " +
                        std::string{pike_env} + ", PIKE_AGENT_DIR, " +
                        std::string{xdg_env} + ", or HOME");
}

}  // namespace

std::string ExpandTilde(std::string_view path) {
  if (path.empty()) return {};
  if (path == "~" || path.starts_with("~/")) {
    if (const char* home = NonEmptyEnv("HOME")) {
      std::string out = TrimTrailingSlashes(std::string{home});
      if (path.size() > 1) out.append(path.substr(1));
      return out;
    }
  }
  return std::string{path};
}

std::string ResolvePath(std::string_view path, std::string_view base_dir) {
  if (path.empty()) {
    return base_dir.empty() ? NormalizeLexical(fs::path{CurrentProcessCwd()})
                            : ResolvePath(base_dir);
  }
  fs::path candidate{ExpandTilde(path)};
  if (!candidate.is_absolute()) {
    const std::string base =
        base_dir.empty() ? CurrentProcessCwd() : ResolvePath(base_dir);
    candidate = fs::path{base} / candidate;
  }
  return NormalizeLexical(candidate);
}

std::string CanonicalizePath(std::string_view path, std::string_view base_dir) {
  return CanonicalizeLexicalPath(fs::path{ResolvePath(path, base_dir)});
}

std::string ResolveWorkspaceCandidatePath(std::string_view raw_path,
                                          std::string_view base_dir) {
  const std::string stripped = pike::NormalizePathInput(raw_path);
  const std::string canonical_base =
      base_dir.empty() ? std::string{} : CanonicalizePath(base_dir);
  if (stripped.empty()) {
    return canonical_base.empty() ? CanonicalizePath({}) : canonical_base;
  }
  return CanonicalizePath(stripped, canonical_base);
}

bool IsPathWithin(std::string_view root, std::string_view candidate) {
  return IsNormalizedPathWithin(ResolvePath(root), ResolvePath(candidate));
}

bool IsPathWithinCanonical(std::string_view root, std::string_view candidate) {
  const std::string canon_root = ResolveWorkspaceCandidatePath(root);
  return IsNormalizedPathWithin(
      canon_root, ResolveWorkspaceCandidatePath(candidate, canon_root));
}

pike::Result<std::string> ResolveConfigDir(std::string_view override_dir) {
  return ResolveXdgDir(override_dir, "PIKE_CONFIG_DIR", "XDG_CONFIG_HOME",
                       ".config/pike", "config directory");
}
pike::Result<std::string> DefaultConfigDir() { return ResolveConfigDir({}); }

pike::Result<std::string> ResolveDataDir(std::string_view override_dir) {
  return ResolveXdgDir(override_dir, "PIKE_DATA_DIR", "XDG_DATA_HOME",
                       ".local/share/pike", "data directory");
}
pike::Result<std::string> DefaultDataDir() { return ResolveDataDir({}); }

pike::Result<std::string> ResolveStateDir(std::string_view override_dir) {
  return ResolveXdgDir(override_dir, "PIKE_STATE_DIR", "XDG_STATE_HOME",
                       ".local/state/pike", "state directory");
}
pike::Result<std::string> DefaultStateDir() { return ResolveStateDir({}); }

std::string ProjectConfigDir(std::string_view cwd) {
  return ResolvePath(kProjectConfigDirName, cwd);
}
std::string UserConfigPath(std::string_view d) {
  return ResolvePath("config.json", d);
}
std::string ProjectConfigPath(std::string_view cwd) {
  return ResolvePath("config.json", ProjectConfigDir(cwd));
}
std::string TrustStorePath(std::string_view d) {
  return ResolvePath("trust.json", d);
}
std::string UserMcpConfigPath(std::string_view d) {
  return ResolvePath("mcp.json", d);
}
std::string ProjectMcpConfigPath(std::string_view cwd) {
  return ResolvePath("mcp.json", ProjectConfigDir(cwd));
}
std::string UserHooksConfigPath(std::string_view d) {
  return ResolvePath("hooks.json", d);
}
std::string ProjectHooksConfigPath(std::string_view cwd) {
  return ResolvePath("hooks.json", ProjectConfigDir(cwd));
}
std::string KeybindingsPath(std::string_view d) {
  return ResolvePath("keybindings.json", d);
}
std::string UserSkillsDir(std::string_view d) {
  return ResolvePath("skills", d);
}
std::string ProjectSkillsDir(std::string_view cwd) {
  return ResolvePath("skills", ProjectConfigDir(cwd));
}
std::string UserAgentsSkillsDir() {
  const char* home = NonEmptyEnv("HOME");
  return home != nullptr ? ResolvePath(std::string{home} + "/.agents/skills")
                         : std::string{};
}
std::string UserPromptsDir(std::string_view d) {
  return ResolvePath("prompts", d);
}
std::string ProjectPromptsDir(std::string_view cwd) {
  return ResolvePath("prompts", ProjectConfigDir(cwd));
}
std::string UserThemesDir(std::string_view d) {
  return ResolvePath("themes", d);
}
std::string ProjectThemesDir(std::string_view cwd) {
  return ResolvePath("themes", ProjectConfigDir(cwd));
}
std::string SessionsDir(std::string_view d) {
  return ResolvePath("sessions", d);
}
std::string McpCredentialsPath(std::string_view d) {
  return ResolvePath("mcp-credentials.json", d);
}
std::string ProviderCredentialsPath(std::string_view d) {
  return ResolvePath("provider-credentials.json", d);
}
std::string ArtifactsDir(std::string_view d) {
  return ResolvePath("artifacts", d);
}
std::string ModelCatalogCachePath(std::string_view d) {
  return ResolvePath("model-catalog-cache.json", d);
}

}  // namespace pike::config
