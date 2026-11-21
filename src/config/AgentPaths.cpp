#include "pike/config/AgentPaths.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits.h>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>

namespace pike::config {
namespace {

namespace fs = std::filesystem;

std::string CurrentProcessCwd() {
  char buf[PATH_MAX];
  if (::getcwd(buf, sizeof(buf)) != nullptr) {
    return std::string{buf};
  }
  return ".";
}

std::string NormalizeLexical(const fs::path& p) {
  std::string out = p.lexically_normal().string();
  while (out.size() > 1 && out.back() == '/') {
    out.pop_back();
  }
  return out;
}

}  // namespace

std::string ExpandTilde(std::string_view path) {
  if (path.empty()) {
    return {};
  }
  if (path == "~" || path.starts_with("~/")) {
    if (const char* home = std::getenv("HOME");
        home != nullptr && home[0] != '\0') {
      std::string out{home};
      while (out.size() > 1 && out.back() == '/') {
        out.pop_back();
      }
      if (path.size() > 1) {
        out.append(path.data() + 1, path.size() - 1);
      }
      return out;
    }
  }
  return std::string{path};
}

std::string ResolvePath(std::string_view path, std::string_view base_dir) {
  if (path.empty()) {
    if (!base_dir.empty()) {
      return ResolvePath(base_dir);
    }
    return NormalizeLexical(fs::path{CurrentProcessCwd()});
  }
  const std::string expanded = ExpandTilde(path);
  fs::path candidate{expanded};
  if (!candidate.is_absolute()) {
    const std::string base =
        base_dir.empty() ? CurrentProcessCwd() : ResolvePath(base_dir);
    candidate = fs::path{base} / candidate;
  }
  return NormalizeLexical(candidate);
}

std::string CanonicalizePath(std::string_view path) {
  const std::string resolved = ResolvePath(path);
  std::error_code ec;
  const fs::path canonical = fs::weakly_canonical(fs::path{resolved}, ec);
  if (!ec && !canonical.empty()) {
    return NormalizeLexical(canonical);
  }
  return resolved;
}

bool IsPathWithin(std::string_view root, std::string_view candidate) {
  const std::string norm_root = ResolvePath(root);
  const std::string norm_candidate = ResolvePath(candidate);
  if (norm_root == norm_candidate) {
    return true;
  }
  if (norm_root == "/") {
    return !norm_candidate.empty() && norm_candidate.front() == '/';
  }
  return norm_candidate.size() > norm_root.size() &&
         norm_candidate.starts_with(norm_root) &&
         norm_candidate[norm_root.size()] == '/';
}

pike::Result<std::string> ResolveAgentDir(std::string_view override_dir) {
  if (!override_dir.empty()) {
    return ResolvePath(override_dir);
  }
  if (const char* env = std::getenv("PIKE_AGENT_DIR");
      env != nullptr && env[0] != '\0') {
    return ResolvePath(env);
  }
  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    return ResolvePath(std::string{home} + "/.pike/agent");
  }
  return pike::Fail(
      pike::ErrorCode::kNotFound,
      "cannot resolve Agent Directory: set PIKE_AGENT_DIR or HOME");
}

pike::Result<std::string> DefaultAgentDir() { return ResolveAgentDir({}); }

std::string ProjectConfigDir(std::string_view cwd) {
  return ResolvePath(kProjectConfigDirName, cwd);
}

std::string UserSettingsPath(std::string_view agent_dir) {
  return ResolvePath("settings.json", agent_dir);
}

std::string ProjectSettingsPath(std::string_view cwd) {
  return ResolvePath("settings.json", ProjectConfigDir(cwd));
}

std::string TrustStorePath(std::string_view agent_dir) {
  return ResolvePath("trust.json", agent_dir);
}

std::string UserMcpConfigPath(std::string_view agent_dir) {
  return ResolvePath("mcp.json", agent_dir);
}

std::string ProjectMcpConfigPath(std::string_view cwd) {
  return ResolvePath("mcp.json", ProjectConfigDir(cwd));
}

std::string McpCredentialsPath(std::string_view agent_dir) {
  return ResolvePath("mcp-credentials.json", agent_dir);
}

std::string KeybindingsPath(std::string_view agent_dir) {
  return ResolvePath("keybindings.json", agent_dir);
}

std::string UserSkillsDir(std::string_view agent_dir) {
  return ResolvePath("skills", agent_dir);
}

std::string ProjectSkillsDir(std::string_view cwd) {
  return ResolvePath("skills", ProjectConfigDir(cwd));
}

std::string UserAgentsSkillsDir() {
  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    return ResolvePath(std::string{home} + "/.agents/skills");
  }
  return {};
}

std::string UserPromptsDir(std::string_view agent_dir) {
  return ResolvePath("prompts", agent_dir);
}

std::string ProjectPromptsDir(std::string_view cwd) {
  return ResolvePath("prompts", ProjectConfigDir(cwd));
}

std::string UserThemesDir(std::string_view agent_dir) {
  return ResolvePath("themes", agent_dir);
}

std::string ProjectThemesDir(std::string_view cwd) {
  return ResolvePath("themes", ProjectConfigDir(cwd));
}

}  // namespace pike::config
