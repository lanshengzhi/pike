#include "pike/config/AgentPaths.hpp"

#include <array>
#include <cstdlib>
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
  std::array<char, PATH_MAX> buf{};
  if (::getcwd(buf.data(), buf.size()) != nullptr) {
    return std::string{buf.data()};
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

std::string NormalizeUnicodeSpaces(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (std::size_t i = 0; i < input.size();) {
    const auto b0 = static_cast<unsigned char>(input[i]);
    // U+00A0 (C2 A0) NBSP
    if (b0 == 0xC2 && i + 1 < input.size() &&
        static_cast<unsigned char>(input[i + 1]) == 0xA0) {
      out.push_back(' ');
      i += 2;
      continue;
    }
    // U+2000..U+200A, U+202F, U+205F (E2 80 80..8A, E2 80 AF, E2 81 9F)
    if (b0 == 0xE2 && i + 2 < input.size()) {
      const auto b1 = static_cast<unsigned char>(input[i + 1]);
      const auto b2 = static_cast<unsigned char>(input[i + 2]);
      if ((b1 == 0x80 && ((b2 >= 0x80 && b2 <= 0x8A) || b2 == 0xAF)) ||
          (b1 == 0x81 && b2 == 0x9F)) {
        out.push_back(' ');
        i += 3;
        continue;
      }
    }
    // U+3000 (E3 80 80) ideographic space
    if (b0 == 0xE3 && i + 2 < input.size() &&
        static_cast<unsigned char>(input[i + 1]) == 0x80 &&
        static_cast<unsigned char>(input[i + 2]) == 0x80) {
      out.push_back(' ');
      i += 3;
      continue;
    }
    out.push_back(input[i]);
    ++i;
  }
  return out;
}

std::string StripWorkspaceCandidateSyntax(std::string_view raw_path) {
  std::string normalized = NormalizeUnicodeSpaces(raw_path);
  std::size_t begin = 0;
  while (begin < normalized.size() &&
         (normalized[begin] == ' ' || normalized[begin] == '\t')) {
    ++begin;
  }
  std::size_t end = normalized.size();
  while (end > begin &&
         (normalized[end - 1] == ' ' || normalized[end - 1] == '\t')) {
    --end;
  }
  std::string trimmed = normalized.substr(begin, end - begin);
  if (!trimmed.empty() && trimmed.front() == '@') {
    trimmed.erase(0, 1);
  }
  return trimmed;
}

std::string CanonicalizeLexicalPath(const fs::path& abs_path) {
  fs::path current = abs_path;
  for (int hop = 0; hop < 40; ++hop) {
    std::error_code ec;
    const fs::path wc = fs::weakly_canonical(current, ec);
    if (!ec && !wc.empty()) {
      current = wc;
    }
    fs::path probe;
    bool expanded_dangling = false;
    for (auto it = current.begin(); it != current.end(); ++it) {
      probe /= *it;
      std::error_code sym_ec;
      if (fs::is_symlink(probe, sym_ec) && !sym_ec) {
        std::error_code ex_ec;
        if (!fs::exists(probe, ex_ec) || ex_ec) {
          std::error_code rd_ec;
          const fs::path target = fs::read_symlink(probe, rd_ec);
          if (!rd_ec && !target.empty()) {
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
    }
    if (!expanded_dangling) {
      break;
    }
  }
  return NormalizeLexical(current);
}

bool IsNormalizedPathWithin(std::string_view norm_root,
                            std::string_view norm_candidate) noexcept {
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

pike::Result<std::string> ResolveXdgDir(std::string_view override_dir,
                                        const char* pike_env_var,
                                        const char* xdg_env_var,
                                        std::string_view home_suffix,
                                        std::string_view label) {
  if (!override_dir.empty()) {
    return ResolvePath(override_dir);
  }
  if (const char* env = std::getenv(pike_env_var);
      env != nullptr && env[0] != '\0') {
    return ResolvePath(env);
  }
  if (const char* xdg = std::getenv(xdg_env_var);
      xdg != nullptr && xdg[0] != '\0') {
    return ResolvePath(std::string{xdg} + "/pike");
  }
  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    return ResolvePath(std::string{home} + "/" + std::string{home_suffix});
  }
  return pike::Fail(pike::ErrorCode::kNotFound,
                    "cannot resolve " + std::string{label} + ": set " +
                        std::string{pike_env_var} + ", " +
                        std::string{xdg_env_var} + ", or HOME");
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

std::string CanonicalizePath(std::string_view path, std::string_view base_dir) {
  const std::string resolved = ResolvePath(path, base_dir);
  return CanonicalizeLexicalPath(fs::path{resolved});
}

std::string ResolveWorkspaceCandidatePath(std::string_view raw_path,
                                          std::string_view base_dir) {
  const std::string stripped = StripWorkspaceCandidateSyntax(raw_path);
  const std::string canonical_base =
      base_dir.empty() ? std::string{} : CanonicalizePath(base_dir);
  if (stripped.empty()) {
    if (!canonical_base.empty()) {
      return canonical_base;
    }
    return CanonicalizePath({});
  }
  return CanonicalizePath(stripped, canonical_base);
}

bool IsPathWithin(std::string_view root, std::string_view candidate) {
  const std::string norm_root = ResolvePath(root);
  const std::string norm_candidate = ResolvePath(candidate);
  return IsNormalizedPathWithin(norm_root, norm_candidate);
}

bool IsPathWithinCanonical(std::string_view root, std::string_view candidate) {
  const std::string canon_root = ResolveWorkspaceCandidatePath(root);
  const std::string canon_candidate =
      ResolveWorkspaceCandidatePath(candidate, canon_root);
  return IsNormalizedPathWithin(canon_root, canon_candidate);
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

pike::Result<std::string> ResolveRuntimeDir(std::string_view override_dir) {
  if (!override_dir.empty()) {
    return ResolvePath(override_dir);
  }
  if (const char* env = std::getenv("PIKE_RUNTIME_DIR");
      env != nullptr && env[0] != '\0') {
    return ResolvePath(env);
  }
  if (const char* xdg = std::getenv("XDG_RUNTIME_DIR");
      xdg != nullptr && xdg[0] != '\0') {
    return ResolvePath(std::string{xdg} + "/pike");
  }
  return ResolvePath("/tmp/pike-" + std::to_string(::getuid()));
}

pike::Result<std::string> DefaultRuntimeDir() { return ResolveRuntimeDir({}); }

std::string ProjectConfigDir(std::string_view cwd) {
  return ResolvePath(kProjectConfigDirName, cwd);
}

std::string UserConfigPath(std::string_view config_dir) {
  return ResolvePath("config.json", config_dir);
}

std::string ProjectConfigPath(std::string_view cwd) {
  return ResolvePath("config.json", ProjectConfigDir(cwd));
}

std::string TrustStorePath(std::string_view config_dir) {
  return ResolvePath("trust.json", config_dir);
}

std::string UserMcpConfigPath(std::string_view config_dir) {
  return ResolvePath("mcp.json", config_dir);
}

std::string ProjectMcpConfigPath(std::string_view cwd) {
  return ResolvePath("mcp.json", ProjectConfigDir(cwd));
}

std::string KeybindingsPath(std::string_view config_dir) {
  return ResolvePath("keybindings.json", config_dir);
}

std::string UserSkillsDir(std::string_view config_dir) {
  return ResolvePath("skills", config_dir);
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

std::string UserPromptsDir(std::string_view config_dir) {
  return ResolvePath("prompts", config_dir);
}

std::string ProjectPromptsDir(std::string_view cwd) {
  return ResolvePath("prompts", ProjectConfigDir(cwd));
}

std::string UserThemesDir(std::string_view config_dir) {
  return ResolvePath("themes", config_dir);
}

std::string ProjectThemesDir(std::string_view cwd) {
  return ResolvePath("themes", ProjectConfigDir(cwd));
}

std::string DatabasePath(std::string_view data_dir) {
  return ResolvePath("pike.db", data_dir);
}

std::string McpCredentialsPath(std::string_view data_dir) {
  return ResolvePath("mcp-credentials.json", data_dir);
}

std::string ProviderCredentialsPath(std::string_view data_dir) {
  return ResolvePath("provider-credentials.json", data_dir);
}

std::string ArtifactsDir(std::string_view state_dir) {
  return ResolvePath("artifacts", state_dir);
}

std::string SnapshotsDir(std::string_view state_dir) {
  return ResolvePath("snapshots", state_dir);
}

std::string ModelCatalogCachePath(std::string_view state_dir) {
  return ResolvePath("model-catalog-cache.json", state_dir);
}

std::string DaemonSocketPath(std::string_view runtime_dir) {
  return ResolvePath("daemon.sock", runtime_dir);
}

}  // namespace pike::config
