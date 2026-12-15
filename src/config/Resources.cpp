#include "pike/config/AgentPaths.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/Frontmatter.hpp"
#include "pike/config/PromptTemplates.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/config/Skills.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::config {
namespace res_detail {

namespace fs = std::filesystem;

bool IsRegularFile(const fs::path& p) noexcept {
  std::error_code ec;
  return fs::is_regular_file(p, ec) && !ec;
}

bool IsDirectory(const fs::path& p) noexcept {
  std::error_code ec;
  return fs::is_directory(p, ec) && !ec;
}

bool PathExists(const fs::path& p) noexcept {
  std::error_code ec;
  return fs::exists(p, ec) && !ec;
}

std::optional<std::string> ReadTextFile(const std::string& path,
                                        std::string* error_out = nullptr,
                                        bool strip_bom = false) {
  auto content = pike::ReadFileToString(path);
  if (!content.has_value()) {
    if (error_out != nullptr) *error_out = content.error().message;
    return std::nullopt;
  }
  return strip_bom ? StripUtf8Bom(*content) : std::move(*content);
}

std::vector<fs::directory_entry> ReadSortedDirEntries(const std::string& dir) {
  std::vector<fs::directory_entry> entries;
  if (!IsDirectory(fs::path{dir})) return entries;
  std::error_code ec;
  fs::directory_iterator it{fs::path{dir},
                            fs::directory_options::skip_permission_denied, ec};
  if (ec) return entries;
  for (const fs::directory_iterator end{}; it != end; it.increment(ec)) {
    if (ec) break;
    entries.push_back(*it);
  }
  std::ranges::sort(entries, {}, [](const fs::directory_entry& e) {
    return e.path().filename().string();
  });
  return entries;
}

std::optional<std::string> ParentPath(const std::string& path) {
  const fs::path parent = fs::path{path}.parent_path();
  if (parent.empty() || parent.string() == path) return std::nullopt;
  return parent.string();
}

std::string PromptResourcePath(const std::string& path,
                               const std::string& cwd) {
  if (cwd.empty()) return path;
  bool workspace_resource = IsPathWithin(cwd, path);
  for (std::string cur = cwd; !workspace_resource;) {
    if (PathExists(fs::path{cur} / ".git")) {
      workspace_resource = IsPathWithin(cur, path);
      break;
    }
    auto parent = ParentPath(cur);
    if (!parent) break;
    cur = std::move(*parent);
  }
  if (!workspace_resource) return path;
  const fs::path relative = fs::path{path}.lexically_relative(cwd);
  return relative.empty() ? path : relative.string();
}

bool IsAsciiSpace(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' ||
         c == '\f';
}

bool IsAsciiDigit(char c) noexcept { return c >= '0' && c <= '9'; }

std::optional<std::size_t> ParseDecimal(std::string_view s) noexcept {
  if (s.empty() || !std::ranges::all_of(s, IsAsciiDigit)) return std::nullopt;
  std::size_t val = 0;
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
  return (ec == std::errc{} && ptr == s.data() + s.size())
             ? std::optional<std::size_t>{val}
             : std::nullopt;
}

std::string UnquoteYamlScalar(std::string_view raw) {
  const std::string_view t = pike::TrimAscii(raw);
  if (t.size() >= 2 && t.front() == '"' && t.back() == '"') {
    std::string out;
    out.reserve(t.size() - 2);
    for (std::size_t i = 1; i + 1 < t.size(); ++i) {
      if (t[i] == '\\' && i + 2 < t.size()) {
        const char next = t[++i];
        out.push_back(next == 'n'   ? '\n'
                      : next == 'r' ? '\r'
                      : next == 't' ? '\t'
                                    : next);
      } else {
        out.push_back(t[i]);
      }
    }
    return out;
  }
  if (t.size() >= 2 && t.front() == '\'' && t.back() == '\'') {
    std::string out;
    out.reserve(t.size() - 2);
    for (std::size_t i = 1; i + 1 < t.size(); ++i) {
      if (t[i] == '\'' && i + 2 < t.size() && t[i + 1] == '\'') ++i;
      out.push_back(t[i]);
    }
    return out;
  }
  return std::string{t};
}

std::vector<std::string_view> SplitLines(std::string_view text) {
  std::vector<std::string_view> lines;
  for (std::size_t pos = 0; pos <= text.size();) {
    const std::size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) {
      lines.push_back(text.substr(pos));
      break;
    }
    lines.push_back(text.substr(pos, nl - pos));
    pos = nl + 1;
  }
  return lines;
}

std::size_t LeadingSpaces(std::string_view line) noexcept {
  const std::size_t n = line.find_first_not_of(' ');
  return n == std::string_view::npos ? line.size() : n;
}

struct DiscoverySourceDir {
  std::string path{};
  ResourceScope scope{ResourceScope::kUser};
};

struct DiscoveryRequest {
  std::string_view cwd{};
  bool include_defaults{true};
  std::vector<DiscoverySourceDir> default_dirs{};
  std::span<const std::string> settings_paths{};
  std::span<const std::string> explicit_paths{};
};

template <typename T>
struct NamedResourceSpec {
  std::string_view scope{};
  std::string_view file_extension{};
  std::string_view missing_message{};
  std::string_view invalid_file_message{};
  std::string_view collision_name_prefix{};
  bool dedup_real_paths{false};
  void (*load_file)(const std::string&, ResourceScope, std::vector<T>&,
                    std::vector<ResourceDiagnostic>&){nullptr};
  void (*scan_dir)(const std::string&, const std::string&, ResourceScope,
                   std::vector<T>&, std::vector<ResourceDiagnostic>&){nullptr};
};

template <typename T>
void DiscoverNamedResources(const DiscoveryRequest& req,
                            const NamedResourceSpec<T>& spec,
                            std::vector<T>& items_out,
                            std::vector<ResourceDiagnostic>& diags_out) {
  const std::string resolved_cwd = ResolvePath(req.cwd);
  std::unordered_map<std::string, std::size_t> by_name;
  std::set<std::string> seen_real_paths;
  std::vector<ResourceDiagnostic> collisions;

  auto collect = [&](const auto& loader) {
    std::vector<T> loaded;
    loader(loaded, diags_out);
    for (T& item : loaded) {
      std::string real_path;
      if (spec.dedup_real_paths) {
        real_path = CanonicalizePath(item.file_path);
        if (seen_real_paths.contains(real_path)) continue;
      }
      if (const auto it = by_name.find(item.name); it != by_name.end()) {
        collisions.push_back(
            {.severity = DiagnosticSeverity::kCollision,
             .scope = std::string{spec.scope},
             .path = item.file_path,
             .message = "name \"" + std::string{spec.collision_name_prefix} +
                        item.name + "\" collision",
             .collision = ResourceCollision{
                 .resource_type = std::string{spec.scope},
                 .name = item.name,
                 .winner_path = items_out[it->second].file_path,
                 .loser_path = item.file_path,
             }});
      } else {
        if (spec.dedup_real_paths) seen_real_paths.insert(std::move(real_path));
        by_name[item.name] = items_out.size();
        items_out.push_back(std::move(item));
      }
    }
  };

  auto scan_dir = [&](const std::string& dir, ResourceScope scope) {
    collect([&](std::vector<T>& out, std::vector<ResourceDiagnostic>& diags) {
      if (spec.scan_dir != nullptr) {
        spec.scan_dir(dir, resolved_cwd, scope, out, diags);
        return;
      }
      GitIgnoreStack ig;
      if (!resolved_cwd.empty() && IsPathWithin(resolved_cwd, dir)) {
        ig.LoadAncestors(dir, resolved_cwd);
      }
      const std::size_t pushed = ig.PushDirectory(dir, "");
      for (const auto& entry : ReadSortedDirEntries(dir)) {
        const std::string fname = entry.path().filename().string();
        if (!fname.empty() && fname.front() != '.' &&
            fname.ends_with(spec.file_extension) &&
            IsRegularFile(entry.path()) &&
            !ig.IsIgnored(fname, fname, /*is_dir=*/false)) {
          spec.load_file(entry.path().string(), scope, out, diags);
        }
      }
      ig.Pop(pushed);
    });
  };

  auto load_entry = [&](std::string_view raw, ResourceScope scope,
                        DiagnosticSeverity missing_sev) {
    const std::string resolved =
        ResolvePath(pike::TrimAscii(raw), resolved_cwd);
    const fs::path p{resolved};
    if (!PathExists(p)) {
      diags_out.push_back({.severity = missing_sev,
                           .scope = std::string{spec.scope},
                           .path = resolved,
                           .message = std::string{spec.missing_message}});
    } else if (IsDirectory(p)) {
      scan_dir(resolved, scope);
    } else if (IsRegularFile(p) && resolved.ends_with(spec.file_extension)) {
      collect([&](std::vector<T>& out, std::vector<ResourceDiagnostic>& diags) {
        spec.load_file(resolved, scope, out, diags);
      });
    } else {
      diags_out.push_back({.severity = DiagnosticSeverity::kWarning,
                           .scope = std::string{spec.scope},
                           .path = resolved,
                           .message = std::string{spec.invalid_file_message}});
    }
  };

  if (req.include_defaults) {
    for (const auto& src : req.default_dirs) {
      if (!src.path.empty()) scan_dir(src.path, src.scope);
    }
    for (const auto& raw : req.settings_paths) {
      load_entry(raw, ResourceScope::kExplicit, DiagnosticSeverity::kWarning);
    }
  }
  for (const auto& raw : req.explicit_paths) {
    load_entry(raw, ResourceScope::kExplicit, DiagnosticSeverity::kError);
  }
  for (auto& d : collisions) diags_out.push_back(std::move(d));
}

// ---- Context file & git worktree helpers ----

constexpr auto kContextCandidates = std::to_array<std::string_view>({
    "AGENTS.override.md",
    "AGENTS.md",
    "AGENTS.MD",
    "CLAUDE.md",
    "CLAUDE.MD",
});

std::optional<ContextFile> LoadContextFileFromDir(const std::string& dir) {
  for (std::string_view candidate : kContextCandidates) {
    const fs::path p = fs::path{dir} / candidate;
    if (IsRegularFile(p)) {
      if (auto content =
              ReadTextFile(p.string(), nullptr, /*strip_bom=*/true)) {
        return ContextFile{.path = p.string(), .content = std::move(*content)};
      }
    }
  }
  return std::nullopt;
}

std::optional<std::string> DiscoverProjectOrUserFile(
    std::string_view cwd, std::string_view agent_dir, bool project_trusted,
    std::string_view filename) {
  if (project_trusted) {
    const std::string p = ResolvePath(filename, ProjectConfigDir(cwd));
    if (IsRegularFile(fs::path{p})) return p;
  }
  if (!agent_dir.empty()) {
    const std::string g = ResolvePath(filename, agent_dir);
    if (IsRegularFile(fs::path{g})) return g;
  }
  return std::nullopt;
}

std::optional<std::string> FindShadowedContextFile(std::string_view cwd) {
  std::string current = ResolvePath(cwd);
  std::string repo_dir, common_git_dir;
  while (true) {
    const fs::path dot_git = fs::path{current} / ".git";
    if (IsDirectory(dot_git)) {
      repo_dir = current;
      common_git_dir = dot_git.string();
      break;
    }
    if (IsRegularFile(dot_git)) {
      if (const auto text = ReadTextFile(dot_git.string(), nullptr, true)) {
        const std::string_view t = pike::TrimAscii(*text);
        if (t.starts_with("gitdir:")) {
          const std::string git_dir =
              ResolvePath(pike::TrimAscii(t.substr(7)), current);
          common_git_dir = git_dir;
          if (const fs::path cf = fs::path{git_dir} / "commondir";
              IsRegularFile(cf)) {
            if (const auto cd = ReadTextFile(cf.string(), nullptr, true)) {
              if (const auto cdt = pike::TrimAscii(*cd); !cdt.empty()) {
                common_git_dir = ResolvePath(cdt, git_dir);
              }
            }
          }
          repo_dir = current;
          break;
        }
      }
    }
    auto parent = ParentPath(current);
    if (!parent) return std::nullopt;
    current = std::move(*parent);
  }

  const std::string canon_common = CanonicalizePath(common_git_dir);
  const std::string wt_root = CanonicalizePath(repo_dir);
  const std::string main_root = fs::path{canon_common}.parent_path().string();
  if (!IsPathWithin(main_root, wt_root) || wt_root == main_root ||
      CanonicalizePath((fs::path{main_root} / ".git").string()) !=
          canon_common) {
    return std::nullopt;
  }
  const auto wt_ctx = LoadContextFileFromDir(wt_root);
  if (!wt_ctx) return std::nullopt;
  return (fs::path{main_root} / fs::path{wt_ctx->path}.filename()).string();
}

// ---- Skills helpers ----

constexpr std::size_t kMaxSkillNameLen = 64;
constexpr std::size_t kMaxSkillDescLen = 1024;

void LoadSkillFromFile(const std::string& file_path, ResourceScope scope,
                       std::vector<Skill>& skills_out,
                       std::vector<ResourceDiagnostic>& diags_out) {
  auto warn = [&](std::string msg) {
    diags_out.push_back({.severity = DiagnosticSeverity::kWarning,
                         .scope = "skill",
                         .path = file_path,
                         .message = std::move(msg)});
  };
  const fs::path p{file_path};
  std::string read_err;
  const auto raw = ReadTextFile(file_path, &read_err);
  if (!raw) {
    warn("failed to read skill file: " + read_err);
    return;
  }
  const ParsedFrontmatter fm = ParseFrontmatter(*raw);
  const auto desc = fm.GetString("description");
  const bool has_desc = desc && !pike::TrimAscii(*desc).empty();
  if (p.filename() != "SKILL.md" && !has_desc) return;

  if (!has_desc) {
    warn("description is required");
  } else if (desc->size() > kMaxSkillDescLen) {
    warn("description exceeds " + std::to_string(kMaxSkillDescLen) +
         " characters (" + std::to_string(desc->size()) + ")");
  }

  const auto fm_name = fm.GetString("name");
  const std::string name = (fm_name && !fm_name->empty())
                               ? *fm_name
                               : p.parent_path().filename().string();
  if (name.size() > kMaxSkillNameLen) {
    warn("name exceeds " + std::to_string(kMaxSkillNameLen) + " characters (" +
         std::to_string(name.size()) + ")");
  }
  const bool valid_chars =
      !name.empty() && std::ranges::all_of(name, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
      });
  if (!valid_chars) {
    warn(
        "name contains invalid characters (must be lowercase a-z, 0-9, "
        "hyphens only)");
  }
  if (!name.empty() && (name.front() == '-' || name.back() == '-')) {
    warn("name must not start or end with a hyphen");
  }
  if (name.find("--") != std::string::npos) {
    warn("name must not contain consecutive hyphens");
  }
  if (!has_desc) return;

  skills_out.push_back(
      {.name = name,
       .description = *desc,
       .display_name = fm.GetString("display-name").value_or(std::string{}),
       .short_description =
           fm.GetString("short-description").value_or(std::string{}),
       .file_path = file_path,
       .base_dir = p.parent_path().string(),
       .scope = scope,
       .disable_model_invocation =
           fm.GetBool("disable-model-invocation").value_or(false),
       .user_invocable = fm.GetBool("user-invocable").value_or(true)});
}

void ScanSkillsDir(const std::string& dir, const std::string& rel_dir,
                   ResourceScope scope, bool include_root_files, int depth,
                   GitIgnoreStack& ig, std::vector<Skill>& skills_out,
                   std::vector<ResourceDiagnostic>& diags_out) {
  if (depth > 16) return;
  const std::size_t pushed = ig.PushDirectory(dir, rel_dir);
  const auto entries = ReadSortedDirEntries(dir);
  for (const auto& entry : entries) {
    if (entry.path().filename() == "SKILL.md" && IsRegularFile(entry.path())) {
      const std::string rel_file =
          rel_dir.empty() ? std::string{"SKILL.md"} : (rel_dir + "/SKILL.md");
      if (!ig.IsIgnored(rel_file, "SKILL.md", /*is_dir=*/false)) {
        LoadSkillFromFile(entry.path().string(), scope, skills_out, diags_out);
        ig.Pop(pushed);
        return;
      }
    }
  }
  for (const auto& entry : entries) {
    const std::string fname = entry.path().filename().string();
    if (fname.empty() || fname.front() == '.' || fname == "node_modules") {
      continue;
    }
    const bool is_dir = IsDirectory(entry.path());
    const std::string rel_entry =
        rel_dir.empty() ? fname : (rel_dir + "/" + fname);
    if (ig.IsIgnored(rel_entry, fname, is_dir)) {
      continue;
    }
    if (is_dir) {
      ScanSkillsDir(entry.path().string(), rel_entry, scope, false, depth + 1,
                    ig, skills_out, diags_out);
    } else if (include_root_files && fname.ends_with(".md") &&
               IsRegularFile(entry.path())) {
      LoadSkillFromFile(entry.path().string(), scope, skills_out, diags_out);
    }
  }
  ig.Pop(pushed);
}

void ScanSkillsDirRoot(const std::string& dir, const std::string& cwd,
                       ResourceScope scope, std::vector<Skill>& skills_out,
                       std::vector<ResourceDiagnostic>& diags_out) {
  GitIgnoreStack ig;
  if (!cwd.empty() && IsPathWithin(cwd, dir)) {
    ig.LoadAncestors(dir, cwd);
  }
  ScanSkillsDir(dir, "", scope, true, 0, ig, skills_out, diags_out);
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

// ---- Prompt template & theme helpers ----

std::string JoinArgs(const std::vector<std::string>& args, std::size_t start,
                     std::optional<std::size_t> len = std::nullopt) {
  if (start >= args.size()) return {};
  const std::size_t end =
      len ? std::min(args.size(), start + *len) : args.size();
  std::string out;
  for (std::size_t i = start; i < end; ++i) {
    if (i > start) out.push_back(' ');
    out += args[i];
  }
  return out;
}

void LoadTemplateFromFile(const std::string& file_path, ResourceScope scope,
                          std::vector<PromptTemplate>& out,
                          std::vector<ResourceDiagnostic>& diags) {
  std::string read_err;
  const auto raw = ReadTextFile(file_path, &read_err);
  if (!raw) {
    diags.push_back(
        {.severity = DiagnosticSeverity::kWarning,
         .scope = "prompt",
         .path = file_path,
         .message = "failed to read prompt template file: " + read_err});
    return;
  }
  const ParsedFrontmatter fm = ParseFrontmatter(*raw);
  std::string name = fs::path{file_path}.filename().string();
  if (name.ends_with(".md")) name.resize(name.size() - 3);

  std::string desc = fm.GetString("description").value_or(std::string{});
  if (desc.empty()) {
    for (std::string_view line : SplitLines(fm.body)) {
      if (!pike::TrimAscii(line).empty()) {
        desc = std::string{line.substr(0, 60)};
        if (line.size() > 60) desc += "...";
        break;
      }
    }
  }
  auto hint = fm.GetString("argument-hint");
  if (hint && hint->empty()) hint.reset();
  out.push_back({.name = std::move(name),
                 .description = std::move(desc),
                 .argument_hint = std::move(hint),
                 .content = fm.body,
                 .file_path = file_path,
                 .scope = scope});
}

void LoadThemeFile(const std::string& file_path, ResourceScope scope,
                   std::vector<ThemeResource>& themes_out,
                   std::vector<ResourceDiagnostic>& diags) {
  std::string read_err;
  const auto content = ReadTextFile(file_path, &read_err, /*strip_bom=*/true);
  if (!content) {
    diags.push_back({.severity = DiagnosticSeverity::kWarning,
                     .scope = "theme",
                     .path = file_path,
                     .message = "failed to read theme file: " + read_err});
    return;
  }
  const auto parsed = pike::json::ParseDoc(*content);
  if (!parsed || !parsed->Root().IsObject()) {
    diags.push_back({.severity = DiagnosticSeverity::kWarning,
                     .scope = "theme",
                     .path = file_path,
                     .message = "invalid theme JSON"});
    return;
  }
  std::string name;
  if (const auto n = parsed->Root().GetString("name"); n && !n->empty()) {
    name = std::string{*n};
  } else {
    name = fs::path{file_path}.filename().string();
    if (name.ends_with(".json")) name.resize(name.size() - 5);
  }
  themes_out.push_back(
      {.name = std::move(name), .file_path = file_path, .scope = scope});
}

std::vector<std::string> MergeSettingsResourcePaths(
    const std::vector<std::string>& project_paths,
    const std::vector<std::string>& user_paths, const std::string& cwd,
    const std::string& agent_dir, bool project_trusted) {
  std::vector<std::string> resolved;
  auto add = [&](const std::vector<std::string>& src, std::string_view base) {
    for (const std::string& p : src) {
      if (const auto t = pike::TrimAscii(p); !t.empty()) {
        resolved.push_back(ResolvePath(t, base));
      }
    }
  };
  if (project_trusted) add(project_paths, ProjectConfigDir(cwd));
  if (!agent_dir.empty()) add(user_paths, agent_dir);
  return resolved;
}

}  // namespace res_detail

namespace res_detail {

constexpr std::size_t kMaxIgnoreFileBytes = std::size_t{256} * 1024U;
constexpr std::array<std::string_view, 3> kIgnoreFileNames = {
    ".gitignore", ".ignore", ".fdignore"};

bool MatchCharClass(std::string_view pat, std::size_t& idx, char ch) noexcept {
  if (ch == '/') return false;
  std::size_t i = idx + 1U;
  if (i >= pat.size()) return false;
  bool negate = false;
  if (pat[i] == '!' || pat[i] == '^') {
    negate = true;
    ++i;
  }
  bool matched = false;
  bool first = true;
  while (i < pat.size() && (first || pat[i] != ']')) {
    first = false;
    const char start_ch = pat[i++];
    if (i + 1U < pat.size() && pat[i] == '-' && pat[i + 1U] != ']') {
      const char end_ch = pat[i + 1U];
      i += 2U;
      if (static_cast<unsigned char>(ch) >=
              static_cast<unsigned char>(start_ch) &&
          static_cast<unsigned char>(ch) <=
              static_cast<unsigned char>(end_ch)) {
        matched = true;
      }
    } else if (ch == start_ch) {
      matched = true;
    }
  }
  if (i >= pat.size() || pat[i] != ']') return false;
  idx = i;
  return negate ? !matched : matched;
}

void StepGlobDoubleStar(bool slash_after, std::string_view text,
                        const std::vector<std::uint8_t>& prev,
                        std::vector<std::uint8_t>& curr) noexcept {
  const std::size_t tlen = text.size();
  bool seen = false;
  for (std::size_t j = 0; j <= tlen; ++j) {
    if (prev[j] != 0U) {
      seen = true;
      curr[j] = 1U;
    }
    if (!seen) continue;
    if (!slash_after || (j > 0U && text[j - 1U] == '/')) curr[j] = 1U;
  }
}

void StepGlobSingleStar(std::string_view text,
                        const std::vector<std::uint8_t>& prev,
                        std::vector<std::uint8_t>& curr) noexcept {
  const std::size_t tlen = text.size();
  for (std::size_t j = 0; j <= tlen; ++j) {
    if (prev[j] != 0U) curr[j] = 1U;
    if (j > 0U && curr[j - 1U] != 0U && text[j - 1U] != '/') curr[j] = 1U;
  }
}

void StepGlobBracket(std::string_view pat, std::size_t& idx,
                     std::string_view text,
                     const std::vector<std::uint8_t>& prev,
                     std::vector<std::uint8_t>& curr) noexcept {
  const std::size_t plen = pat.size();
  const std::size_t tlen = text.size();
  std::size_t close_idx = std::string_view::npos;
  for (std::size_t k = idx + 2U; k < plen; ++k) {
    if (pat[k] == ']') {
      close_idx = k;
      break;
    }
  }
  if (close_idx == std::string_view::npos) {
    for (std::size_t j = 0; j < tlen; ++j) {
      if (prev[j] != 0U && text[j] == '[') curr[j + 1U] = 1U;
    }
    return;
  }
  for (std::size_t j = 0; j < tlen; ++j) {
    if (prev[j] == 0U) continue;
    std::size_t probe = idx;
    if (MatchCharClass(pat, probe, text[j])) curr[j + 1U] = 1U;
  }
  idx = close_idx;
}

void StepGlobLiteral(char lit, bool is_question, std::string_view text,
                     const std::vector<std::uint8_t>& prev,
                     std::vector<std::uint8_t>& curr) noexcept {
  const std::size_t tlen = text.size();
  for (std::size_t j = 0; j < tlen; ++j) {
    if (prev[j] == 0U) continue;
    const bool ok = is_question ? (text[j] != '/') : (text[j] == lit);
    if (ok) curr[j + 1U] = 1U;
  }
}

bool MatchIgnoreGlob(std::string_view pat, std::string_view text) {
  const std::size_t plen = pat.size();
  const std::size_t tlen = text.size();
  std::vector<std::uint8_t> prev(tlen + 1U, 0U);
  std::vector<std::uint8_t> curr(tlen + 1U, 0U);
  prev[0] = 1U;

  for (std::size_t i = 0; i < plen; ++i) {
    std::fill(curr.begin(), curr.end(), std::uint8_t{0U});
    if (pat[i] == '*' && i + 1U < plen && pat[i + 1U] == '*') {
      const bool slash_after = (i + 2U < plen && pat[i + 2U] == '/');
      StepGlobDoubleStar(slash_after, text, prev, curr);
      i += slash_after ? 2U : 1U;
    } else if (pat[i] == '*') {
      StepGlobSingleStar(text, prev, curr);
    } else if (pat[i] == '[') {
      StepGlobBracket(pat, i, text, prev, curr);
    } else {
      bool is_q = (pat[i] == '?');
      char lit = pat[i];
      if (lit == '\\' && i + 1U < plen) {
        lit = pat[++i];
        is_q = false;
      }
      StepGlobLiteral(lit, is_q, text, prev, curr);
    }
    std::swap(prev, curr);
  }
  return prev[tlen] != 0U;
}

template <typename RuleT>
void ParseIgnoreFileContent(std::string_view content, std::vector<RuleT>& out) {
  std::size_t pos = 0;
  while (pos < content.size()) {
    const std::size_t nl = content.find('\n', pos);
    std::string_view line = nl == std::string_view::npos
                                ? content.substr(pos)
                                : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1U;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);
    while (!line.empty() && line.back() == ' ') {
      if (line.size() >= 2U && line[line.size() - 2U] == '\\') break;
      line.remove_suffix(1U);
    }
    if (line.empty() || line.front() == '#') continue;

    RuleT rule;
    if (line.front() == '!') {
      rule.negated = true;
      line.remove_prefix(1U);
    }
    if (line.starts_with("\\#") || line.starts_with("\\!")) {
      line.remove_prefix(1U);
    }
    if (line.empty()) continue;

    if (line.back() == '/') {
      rule.dir_only = true;
      while (!line.empty() && line.back() == '/') line.remove_suffix(1U);
    }
    if (line.empty()) continue;

    const bool leading_slash = (line.front() == '/');
    if (leading_slash) line.remove_prefix(1U);
    if (line.empty()) continue;

    rule.anchored = leading_slash || (line.find('/') != std::string_view::npos);
    rule.pattern.assign(line);
    out.push_back(std::move(rule));
  }
}

template <typename RuleT>
void AppendIgnoreRulesFromFile(const fs::path& file_path,
                               std::vector<RuleT>& out) {
  if (!IsRegularFile(file_path)) return;
  std::error_code ec;
  const auto sz = fs::file_size(file_path, ec);
  if (ec || sz == 0 || sz > kMaxIgnoreFileBytes) return;
  if (const auto text = ReadTextFile(file_path.string())) {
    ParseIgnoreFileContent(*text, out);
  }
}

template <typename RuleT>
void AppendIgnoreRulesFromDir(const fs::path& dir, std::vector<RuleT>& out) {
  for (const std::string_view fname : kIgnoreFileNames) {
    AppendIgnoreRulesFromFile(dir / fname, out);
  }
}

}  // namespace res_detail

void GitIgnoreStack::LoadAncestors(std::string_view scan_root,
                                   std::string_view stop_dir) {
  namespace fs = std::filesystem;
  const std::string resolved_scan = ResolvePath(scan_root);
  if (resolved_scan.empty()) return;
  const std::string resolved_stop =
      stop_dir.empty() ? std::string{} : ResolvePath(stop_dir);
  const bool stop_is_ancestor =
      !resolved_stop.empty() && IsPathWithin(resolved_stop, resolved_scan);

  std::vector<std::string> parents;
  std::string cur = resolved_scan;
  std::string git_root;
  for (;;) {
    if (res_detail::PathExists(fs::path{cur} / ".git")) {
      git_root = cur;
      break;
    }
    if (stop_is_ancestor && cur == resolved_stop) break;
    auto parent = res_detail::ParentPath(cur);
    if (!parent) break;
    parents.push_back(*parent);
    cur = std::move(*parent);
  }
  if (!git_root.empty() && git_root != resolved_scan) {
    parents.push_back(git_root);
  }
  if (!parents.empty()) {
    std::reverse(parents.begin(), parents.end());
    parents.erase(std::unique(parents.begin(), parents.end()), parents.end());
    for (const std::string& anc : parents) {
      if (anc == resolved_scan) continue;
      std::vector<Rule> rules;
      if (!git_root.empty() && anc == git_root) {
        res_detail::AppendIgnoreRulesFromFile(
            fs::path{git_root} / ".git" / "info" / "exclude", rules);
      }
      res_detail::AppendIgnoreRulesFromDir(fs::path{anc}, rules);
      if (!rules.empty()) {
        std::string rel =
            fs::path{resolved_scan}.lexically_relative(anc).generic_string();
        while (rel.starts_with("./")) rel.erase(0, 2);
        if (!rel.empty() && rel.back() != '/') rel.push_back('/');
        layers_.push_back(Layer{.sub_prefix = {},
                                .ancestor_rel = std::move(rel),
                                .rules = std::move(rules)});
      }
    }
  } else if (git_root == resolved_scan) {
    std::vector<Rule> rules;
    res_detail::AppendIgnoreRulesFromFile(
        fs::path{git_root} / ".git" / "info" / "exclude", rules);
    if (!rules.empty()) {
      layers_.push_back(Layer{
          .sub_prefix = {}, .ancestor_rel = {}, .rules = std::move(rules)});
    }
  }
}

std::size_t GitIgnoreStack::PushDirectory(std::string_view dir,
                                          std::string_view rel_dir) {
  std::vector<Rule> rules;
  res_detail::AppendIgnoreRulesFromDir(std::filesystem::path{dir}, rules);
  if (rules.empty()) return 0U;
  std::string prefix{rel_dir};
  if (!prefix.empty() && prefix.back() != '/') prefix.push_back('/');
  layers_.push_back(Layer{.sub_prefix = std::move(prefix),
                          .ancestor_rel = {},
                          .rules = std::move(rules)});
  return 1U;
}

void GitIgnoreStack::Pop(std::size_t count) noexcept {
  while (count > 0U && !layers_.empty()) {
    layers_.pop_back();
    --count;
  }
}

bool GitIgnoreStack::IsIgnored(std::string_view rel_path,
                               std::string_view basename, bool is_dir) const {
  bool ignored = false;
  std::string ancestor_joined;
  for (const Layer& layer : layers_) {
    std::string_view rel_to_layer;
    if (!layer.ancestor_rel.empty()) {
      ancestor_joined.assign(layer.ancestor_rel);
      ancestor_joined.append(rel_path);
      rel_to_layer = ancestor_joined;
    } else if (!layer.sub_prefix.empty()) {
      if (!rel_path.starts_with(layer.sub_prefix)) continue;
      rel_to_layer = rel_path.substr(layer.sub_prefix.size());
    } else {
      rel_to_layer = rel_path;
    }
    for (const Rule& rule : layer.rules) {
      if (rule.dir_only && !is_dir) continue;
      const std::string_view target = rule.anchored ? rel_to_layer : basename;
      if (res_detail::MatchIgnoreGlob(rule.pattern, target)) {
        ignored = !rule.negated;
      }
    }
  }
  return ignored;
}

// ---- Frontmatter ----

std::string StripUtf8Bom(std::string_view input) {
  return std::string{pike::StripUtf8BomView(input)};
}

std::string NormalizeNewlines(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (std::size_t i = 0; i < input.size(); ++i) {
    if (input[i] == '\r') {
      out.push_back('\n');
      if (i + 1 < input.size() && input[i + 1] == '\n') ++i;
    } else {
      out.push_back(input[i]);
    }
  }
  return out;
}

std::optional<std::string> ParsedFrontmatter::GetString(
    std::string_view key) const {
  const auto it = fields.find(std::string{key});
  return it == fields.end() ? std::nullopt
                            : std::optional<std::string>{it->second};
}

std::optional<bool> ParsedFrontmatter::GetBool(std::string_view key) const {
  const auto it = fields.find(std::string{key});
  if (it == fields.end()) return std::nullopt;
  const std::string lower = pike::ToLowerAscii(pike::TrimAscii(it->second));
  if (lower == "true") return true;
  if (lower == "false") return false;
  return std::nullopt;
}

ParsedFrontmatter ParseFrontmatter(std::string_view content) {
  const std::string norm = NormalizeNewlines(StripUtf8Bom(content));
  ParsedFrontmatter result{.body = norm};
  const std::size_t first_nl = norm.find('\n');
  if (!norm.starts_with("---") || first_nl == std::string::npos ||
      !pike::TrimAscii(std::string_view{norm}.substr(3, first_nl - 3))
           .empty()) {
    return result;
  }

  std::size_t end_index = std::string::npos;
  std::size_t after_delim = std::string::npos;
  for (std::size_t pos = first_nl; pos < norm.size();) {
    const std::size_t found = norm.find("\n---", pos);
    if (found == std::string::npos) return result;
    const std::size_t delim_end = found + 4;
    const std::size_t line_end = norm.find('\n', delim_end);
    const std::string_view trailing =
        line_end == std::string::npos
            ? std::string_view{norm}.substr(delim_end)
            : std::string_view{norm}.substr(delim_end, line_end - delim_end);
    if (pike::TrimAscii(trailing).empty()) {
      end_index = found;
      after_delim = line_end == std::string::npos ? norm.size() : line_end + 1;
      break;
    }
    pos = delim_end;
  }

  const std::string_view yaml_block =
      std::string_view{norm}.substr(first_nl + 1, end_index - (first_nl + 1));
  result.body =
      std::string{pike::TrimAscii(std::string_view{norm}.substr(after_delim))};

  const auto lines = res_detail::SplitLines(yaml_block);
  for (std::size_t i = 0; i < lines.size(); ++i) {
    const std::string_view line = lines[i];
    const std::string_view trimmed = pike::TrimAscii(line);
    if (trimmed.empty() || trimmed.front() == '#' ||
        res_detail::LeadingSpaces(line) > 0) {
      continue;
    }
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos) continue;
    const std::string key{pike::TrimAscii(line.substr(0, colon))};
    if (key.empty()) continue;
    const std::string_view raw_val = pike::TrimAscii(line.substr(colon + 1));
    if (raw_val == "|" || raw_val == "|-" || raw_val == ">" ||
        raw_val == ">-") {
      const bool folded = raw_val.front() == '>';
      std::string block;
      std::optional<std::size_t> block_indent;
      while (i + 1 < lines.size()) {
        const std::string_view next = lines[i + 1];
        if (pike::TrimAscii(next).empty()) {
          block.push_back('\n');
          ++i;
          continue;
        }
        const std::size_t indent = res_detail::LeadingSpaces(next);
        if (indent == 0) break;
        if (!block_indent) block_indent = indent;
        const std::string_view part =
            next.substr(std::min(indent, *block_indent));
        if (!block.empty() && block.back() != '\n') {
          block.push_back(folded ? ' ' : '\n');
        }
        block.append(part);
        ++i;
      }
      result.fields[key] = std::string{pike::TrimAscii(block)};
    } else {
      result.fields[key] = res_detail::UnquoteYamlScalar(raw_val);
    }
  }
  return result;
}

std::string StripFrontmatter(std::string_view content) {
  return ParseFrontmatter(content).body;
}

// ---- Context Files & System Prompt ----

std::vector<ContextFile> DiscoverContextFiles(std::string_view cwd,
                                              std::string_view agent_dir) {
  namespace fs = std::filesystem;
  const std::string resolved_cwd = ResolvePath(cwd);
  std::vector<ContextFile> out;
  std::set<std::string> seen;

  if (!agent_dir.empty()) {
    if (auto ctx = res_detail::LoadContextFileFromDir(ResolvePath(agent_dir))) {
      seen.insert(CanonicalizePath(ctx->path));
      out.push_back(std::move(*ctx));
    }
  }

  std::vector<ContextFile> ancestors;
  const auto shadowed = res_detail::FindShadowedContextFile(resolved_cwd);
  for (std::string cur = resolved_cwd;;) {
    if (auto ctx = res_detail::LoadContextFileFromDir(cur)) {
      const std::string canon_dir_file =
          (fs::path{CanonicalizePath(cur)} / fs::path{ctx->path}.filename())
              .string();
      const std::string canon_real_path = CanonicalizePath(ctx->path);
      if ((!shadowed ||
           (canon_dir_file != *shadowed && canon_real_path != *shadowed)) &&
          seen.insert(canon_real_path).second) {
        ancestors.push_back(std::move(*ctx));
      }
    }
    auto parent = res_detail::ParentPath(cur);
    if (!parent) break;
    cur = std::move(*parent);
  }

  for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it) {
    out.push_back(std::move(*it));
  }
  return out;
}

std::optional<std::string> DiscoverSystemPromptFile(std::string_view cwd,
                                                    std::string_view agent_dir,
                                                    bool project_trusted) {
  return res_detail::DiscoverProjectOrUserFile(cwd, agent_dir, project_trusted,
                                               "SYSTEM.md");
}

std::optional<std::string> DiscoverAppendSystemPromptFile(
    std::string_view cwd, std::string_view agent_dir, bool project_trusted) {
  return res_detail::DiscoverProjectOrUserFile(cwd, agent_dir, project_trusted,
                                               "APPEND_SYSTEM.md");
}

ResolvedPromptInput ResolvePromptInput(std::string_view input,
                                       std::string_view cwd) {
  if (input.empty()) return {};
  const std::string candidate = ResolvePath(input, cwd);
  if (res_detail::IsRegularFile(std::filesystem::path{candidate})) {
    if (auto content = res_detail::ReadTextFile(candidate, nullptr, true)) {
      return {.text = std::move(*content), .source_path = candidate};
    }
  }
  return {.text = std::string{input}};
}

namespace res_detail {

bool HasToolName(std::span<const std::string* const> names,
                 std::string_view target) noexcept {
  return std::ranges::any_of(
      names, [&](const std::string* t) { return *t == target; });
}

std::string BuildToolsSectionBody(
    std::span<const std::string* const> declared_tools,
    const std::map<std::string, std::string>& tool_snippets) {
  std::string body;
  for (const std::string* name : declared_tools) {
    const auto it = tool_snippets.find(*name);
    if (it == tool_snippets.end() || it->second.empty()) continue;
    if (!body.empty()) body += '\n';
    body += "- " + *name + ": " + it->second;
  }
  if (body.empty()) body = "(none)";
  body += "\n\nAdditional tools may be available.";
  return body;
}

std::string BuildRulesSectionBody(
    std::span<const std::string* const> declared_tools,
    const BuildSystemPromptOptions& options) {
  std::string body;
  std::set<std::string> seen_rules;
  auto add_rule = [&](std::string_view rule) {
    const std::string norm{pike::TrimAscii(rule)};
    if (norm.empty() || !seen_rules.insert(norm).second) return;
    if (!body.empty()) body += '\n';
    body += "- " + norm;
  };
  const bool has_bash = HasToolName(declared_tools, "bash");
  const bool has_grep = HasToolName(declared_tools, "grep");
  const bool has_find = HasToolName(declared_tools, "find");
  const bool has_ls = HasToolName(declared_tools, "ls");
  const bool has_codemode = HasToolName(declared_tools, "codemode");
  if (has_bash && !has_grep && !has_find && !has_ls) {
    add_rule("Use bash for file operations like ls, rg, find");
  } else if (has_bash && (has_grep || has_find)) {
    add_rule((has_grep && has_find)
                 ? "Prefer grep and find over bash for searching file contents "
                   "and finding files"
             : has_grep ? "Prefer grep over bash for searching file contents"
                        : "Prefer find over bash for finding files");
  }
  for (const std::string* name : declared_tools) {
    const auto it = options.tool_guidelines.find(*name);
    if (it == options.tool_guidelines.end()) continue;
    for (const std::string& g : it->second) add_rule(g);
  }
  if (!has_codemode && declared_tools.size() > 1U) {
    add_rule(has_bash
                 ? "Batch independent tool calls in parallel in one turn, and "
                   "chain related build and test commands in a single bash call"
                 : "Batch independent tool calls in parallel in one turn");
  } else if (has_codemode && has_bash) {
    add_rule("Chain related build and test commands in a single bash call");
  }
  if (options.has_direct_mcp_tools) {
    add_rule(
        "MCP server tools are available under mcp__<server>__<tool> names");
  }
  for (const auto& g : options.prompt_guidelines) add_rule(g);
  add_rule("Be concise in your responses");
  add_rule("Show file paths clearly when working with files");
  return body;
}

std::string BuildContextSectionBody(const std::vector<ContextFile>& files,
                                    const std::string& cwd) {
  if (files.empty()) return {};
  const std::string resolved_cwd = ResolvePath(cwd);
  std::string ctx = "Project-specific instructions and guidelines:";
  for (const auto& f : files) {
    const std::string prompt_path = PromptResourcePath(f.path, resolved_cwd);
    ctx += "\n\n<project_instructions path=\"" + prompt_path + "\">\n" +
           f.content + "\n</project_instructions>";
  }
  return ctx;
}

std::string BuildSkillsSectionBody(
    std::span<const std::string* const> declared_tools,
    const BuildSystemPromptOptions& options) {
  if (options.skills.empty()) return {};
  // A hidden reader is still reachable through another tool (e.g. codemode),
  // so skills remain advertised without naming a direct reader tool.
  const bool has_selected_reader =
      std::ranges::contains(options.selected_tools, "read") ||
      std::ranges::contains(options.selected_tools, "bash");
  const std::optional<SkillFileReadTool> reader =
      HasToolName(declared_tools, "read")
          ? std::optional{SkillFileReadTool::kRead}
      : HasToolName(declared_tools, "bash")
          ? std::optional{SkillFileReadTool::kBash}
      : has_selected_reader ? std::optional{SkillFileReadTool::kIndirect}
                            : std::nullopt;
  if (!reader.has_value()) return {};

  const std::string resolved_cwd = ResolvePath(options.cwd);
  std::vector<Skill> prompt_skills = options.skills;
  for (Skill& skill : prompt_skills) {
    skill.file_path = PromptResourcePath(skill.file_path, resolved_cwd);
    skill.base_dir = PromptResourcePath(skill.base_dir, resolved_cwd);
  }
  return FormatSkillsForPrompt(prompt_skills, *reader);
}

std::string BuildModelSectionBody(const BuildSystemPromptOptions& options) {
  const std::string_view model_name = pike::TrimAscii(options.model_name);
  const std::string_view model_id = pike::TrimAscii(options.model_id);
  const std::string_view model_provider =
      pike::TrimAscii(options.model_provider);
  if (model_name.empty() && model_id.empty()) return {};
  const std::string_view display_name =
      !model_name.empty() ? model_name : model_id;
  std::string details;
  if (!model_id.empty() && model_id != display_name) {
    details += "id: ";
    details += model_id;
  }
  if (!model_provider.empty()) {
    if (!details.empty()) details += ", ";
    details += "provider: ";
    details += model_provider;
  }
  std::string body = "You are powered by the model ";
  body += display_name;
  if (!details.empty()) {
    body += " (";
    body += details;
    body += ")";
  }
  body += ".";
  return body;
}

}  // namespace res_detail

std::vector<SystemPromptSection> BuildSystemPromptSections(
    const BuildSystemPromptOptions& options) {
  std::vector<const std::string*> declared_tools;
  declared_tools.reserve(options.selected_tools.size());
  for (const std::string& name : options.selected_tools) {
    if (!std::ranges::contains(options.hidden_tools, name)) {
      declared_tools.push_back(&name);
    }
  }

  std::vector<SystemPromptSection> sections;
  auto push_tagged = [&](std::string name, std::string body) {
    if (body.empty()) return;
    std::string wrapped = "<" + name + ">\n" + body + "\n</" + name + ">";
    sections.push_back({.name = std::move(name), .text = std::move(wrapped)});
  };

  if (options.custom_prompt && !options.custom_prompt->empty()) {
    sections.push_back({.name = "preamble", .text = *options.custom_prompt});
  } else {
    sections.push_back(
        {.name = "preamble",
         .text =
             "You are a coding assistant running inside pike, a coding agent "
             "harness. Help users inspect files, run commands, and modify "
             "code."});
    push_tagged("tools", res_detail::BuildToolsSectionBody(
                             declared_tools, options.tool_snippets));
    push_tagged("rules",
                res_detail::BuildRulesSectionBody(declared_tools, options));
  }

  push_tagged("addendum", options.append_system_prompt);
  push_tagged("host_instructions",
              std::string{pike::TrimAscii(options.host_instructions)});
  push_tagged("project_context", res_detail::BuildContextSectionBody(
                                     options.context_files, options.cwd));
  push_tagged("skills",
              res_detail::BuildSkillsSectionBody(declared_tools, options));
  push_tagged("codemode", options.codemode_section);
  push_tagged("mcp_servers", options.mcp_servers_section);
  push_tagged("model", res_detail::BuildModelSectionBody(options));
  return sections;
}

std::string RenderSystemPromptSections(
    const std::vector<SystemPromptSection>& sections) {
  std::string out;
  for (const auto& s : sections) {
    if (s.text.empty()) continue;
    if (!out.empty()) out += "\n\n";
    out += s.text;
  }
  return out;
}

std::vector<SystemPromptSectionDelta> DiffSystemPromptSections(
    const std::vector<SystemPromptSection>& previous,
    const std::vector<SystemPromptSection>& current) {
  std::unordered_map<std::string_view, std::string_view> prev_map, curr_map;
  for (const auto& s : previous) prev_map[s.name] = s.text;
  for (const auto& s : current) curr_map[s.name] = s.text;

  std::vector<SystemPromptSectionDelta> deltas;
  for (const auto& s : current) {
    if (const auto it = prev_map.find(s.name);
        it == prev_map.end() || it->second != s.text) {
      deltas.push_back({.name = s.name, .value = s.text});
    }
  }
  for (const auto& s : previous) {
    if (!curr_map.contains(s.name)) {
      deltas.push_back({.name = s.name, .value = std::nullopt});
    }
  }
  return deltas;
}

// ---- Skills ----

LoadSkillsResult LoadSkills(const LoadSkillsOptions& options) {
  namespace fs = std::filesystem;
  const std::string resolved_cwd = ResolvePath(options.cwd);
  const std::string resolved_cfg = options.config_dir.empty()
                                       ? std::string{}
                                       : ResolvePath(options.config_dir);

  std::vector<res_detail::DiscoverySourceDir> dirs;
  if (options.include_defaults) {
    if (options.project_trusted) {
      dirs.push_back({ProjectSkillsDir(resolved_cwd), ResourceScope::kProject});
      std::optional<std::string> git_root;
      for (std::string cur = resolved_cwd;;) {
        if (res_detail::PathExists(fs::path{cur} / ".git")) {
          git_root = cur;
          break;
        }
        auto p = res_detail::ParentPath(cur);
        if (!p) break;
        cur = std::move(*p);
      }
      const std::string user_agents = CanonicalizePath(UserAgentsSkillsDir());
      for (std::string cur = resolved_cwd;;) {
        const std::string cand = ResolvePath(".agents/skills", cur);
        if (user_agents.empty() || CanonicalizePath(cand) != user_agents) {
          dirs.push_back({cand, ResourceScope::kProject});
        }
        if (git_root && cur == *git_root) break;
        auto p = res_detail::ParentPath(cur);
        if (!p) break;
        cur = std::move(*p);
      }
    }
    if (!resolved_cfg.empty()) {
      dirs.push_back({UserSkillsDir(resolved_cfg), ResourceScope::kUser});
    }
    if (auto ua = UserAgentsSkillsDir(); !ua.empty()) {
      dirs.push_back({std::move(ua), ResourceScope::kUser});
    }
  }

  constexpr res_detail::NamedResourceSpec<Skill> kSpec{
      .scope = "skill",
      .file_extension = ".md",
      .missing_message = "Skill path does not exist",
      .invalid_file_message = "skill path is not a markdown file",
      .dedup_real_paths = true,
      .load_file = &res_detail::LoadSkillFromFile,
      .scan_dir = &res_detail::ScanSkillsDirRoot,
  };
  LoadSkillsResult out;
  res_detail::DiscoverNamedResources(
      {.cwd = resolved_cwd,
       .include_defaults = options.include_defaults,
       .default_dirs = std::move(dirs),
       .settings_paths = options.settings_skill_paths,
       .explicit_paths = options.explicit_skill_paths},
      kSpec, out.skills, out.diagnostics);
  return out;
}

std::string FormatSkillsForPrompt(const std::vector<Skill>& skills,
                                  SkillFileReadTool file_read_tool) {
  std::vector<const Skill*> visible;
  for (const auto& s : skills) {
    if (!s.disable_model_invocation) visible.push_back(&s);
  }
  if (visible.empty()) return {};

  std::string out =
      "The following skills provide specialized instructions for specific "
      "tasks.\n";
  out += file_read_tool == SkillFileReadTool::kRead
             ? "Use the read tool to load a skill's file when the task matches "
               "its description.\n"
         : file_read_tool == SkillFileReadTool::kBash
             ? "Use bash to load a skill's file when the task matches its "
               "description.\n"
             : "Load a skill's file when the task matches its description.\n";
  out +=
      "Resolve relative paths against the skill's directory (parent of "
      "SKILL.md). Resolve relative skill locations against the current working "
      "directory, and use the resolved paths in tool calls.\n\n"
      "<available_skills>\n";
  for (const Skill* s : visible) {
    out +=
        "  <skill>\n"
        "    <name>" +
        res_detail::EscapeXml(s->name) +
        "</name>\n"
        "    <description>" +
        res_detail::EscapeXml(s->description) +
        "</description>\n"
        "    <location>" +
        res_detail::EscapeXml(s->file_path) +
        "</location>\n"
        "  </skill>\n";
  }
  out += "</available_skills>";
  return out;
}

pike::Result<std::string> ExpandSkillBlock(const Skill& skill) {
  std::string read_err;
  const auto content = res_detail::ReadTextFile(skill.file_path, &read_err);
  if (!content) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to read skill '" + skill.name + "' at '" +
                          skill.file_path + "': " + read_err);
  }
  return "<skill name=\"" + skill.name + "\" location=\"" + skill.file_path +
         "\">\nReferences are relative to " + skill.base_dir + ".\n\n" +
         std::string{pike::TrimAscii(StripFrontmatter(*content))} +
         "\n</skill>";
}

// ---- Prompt Templates ----

std::vector<std::string> ParseCommandArgs(std::string_view args_string) {
  std::vector<std::string> args;
  std::string current;
  bool has_token = false;
  char in_quote = '\0';
  std::size_t quote_start = 0;

  for (std::size_t i = 0; i < args_string.size(); ++i) {
    const char ch = args_string[i];
    if (in_quote != '\0') {
      if (ch == '\\' && i + 1 < args_string.size() &&
          args_string[i + 1] == in_quote) {
        current.push_back(in_quote);
        ++i;
      } else if (ch == in_quote) {
        in_quote = '\0';
      } else {
        current.push_back(ch);
      }
    } else if ((ch == '"' || ch == '\'') && !has_token) {
      in_quote = ch;
      quote_start = i;
      has_token = true;
    } else if (res_detail::IsAsciiSpace(ch)) {
      if (has_token) {
        args.push_back(std::move(current));
        current.clear();
        has_token = false;
      }
    } else {
      current.push_back(ch);
      has_token = true;
    }
    if (in_quote != '\0' && i + 1 == args_string.size()) {
      in_quote = '\0';
      current.assign(1, args_string[quote_start]);
      i = quote_start;
    }
  }
  if (has_token) args.push_back(std::move(current));
  return args;
}

namespace res_detail {

bool ExpandBraceTemplateExpr(std::string_view inner, std::string_view all_args,
                             const std::vector<std::string>& args,
                             std::string& out) {
  if (const std::size_t sep = inner.find(":-"); sep != std::string_view::npos) {
    const std::string_view target = inner.substr(0, sep);
    const std::string_view def = inner.substr(sep + 2);
    if (target == "@" || target == "ARGUMENTS") {
      out += all_args.empty() ? def : all_args;
      return true;
    }
    if (const auto idx = ParseDecimal(target)) {
      const std::string_view val = (*idx >= 1 && *idx - 1 < args.size())
                                       ? std::string_view{args[*idx - 1]}
                                       : std::string_view{};
      out += val.empty() ? def : val;
      return true;
    }
    return false;
  }
  if (!inner.starts_with("@:")) return false;
  const std::string_view rest = inner.substr(2);
  const std::size_t c2 = rest.find(':');
  if (c2 == std::string_view::npos) {
    const auto s1 = ParseDecimal(rest);
    if (!s1) return false;
    out += JoinArgs(args, *s1 == 0 ? 0 : *s1 - 1);
    return true;
  }
  const auto s1 = ParseDecimal(rest.substr(0, c2));
  const auto len = ParseDecimal(rest.substr(c2 + 1));
  if (!s1 || !len) return false;
  out += JoinArgs(args, *s1 == 0 ? 0 : *s1 - 1, len);
  return true;
}

}  // namespace res_detail

std::string SubstituteTemplateArgs(std::string_view content,
                                   const std::vector<std::string>& args) {
  const std::string all_args = res_detail::JoinArgs(args, 0);
  std::string out;
  out.reserve(content.size());

  for (std::size_t i = 0; i < content.size();) {
    if (content[i] != '$') {
      out.push_back(content[i++]);
      continue;
    }
    if (i + 1 < content.size() && content[i + 1] == '{') {
      if (const std::size_t close = content.find('}', i + 2);
          close != std::string_view::npos &&
          res_detail::ExpandBraceTemplateExpr(
              content.substr(i + 2, close - (i + 2)), all_args, args, out)) {
        i = close + 1;
        continue;
      }
    }
    if (content.substr(i + 1).starts_with("ARGUMENTS")) {
      out += all_args;
      i += 10;
    } else if (i + 1 < content.size() && content[i + 1] == '@') {
      out += all_args;
      i += 2;
    } else if (i + 1 < content.size() &&
               res_detail::IsAsciiDigit(content[i + 1])) {
      std::size_t end = i + 1;
      while (end < content.size() && res_detail::IsAsciiDigit(content[end])) {
        ++end;
      }
      if (const auto idx =
              res_detail::ParseDecimal(content.substr(i + 1, end - (i + 1)));
          idx && *idx >= 1 && *idx - 1 < args.size()) {
        out += args[*idx - 1];
      }
      i = end;
    } else {
      out.push_back(content[i++]);
    }
  }
  return out;
}

LoadPromptTemplatesResult LoadPromptTemplates(
    const LoadPromptTemplatesOptions& options) {
  const std::string resolved_cwd = ResolvePath(options.cwd);
  const std::string resolved_cfg = options.config_dir.empty()
                                       ? std::string{}
                                       : ResolvePath(options.config_dir);
  std::vector<res_detail::DiscoverySourceDir> dirs;
  if (options.include_defaults) {
    if (options.project_trusted) {
      dirs.push_back(
          {ProjectPromptsDir(resolved_cwd), ResourceScope::kProject});
    }
    if (!resolved_cfg.empty()) {
      dirs.push_back({UserPromptsDir(resolved_cfg), ResourceScope::kUser});
    }
  }
  constexpr res_detail::NamedResourceSpec<PromptTemplate> kSpec{
      .scope = "prompt",
      .file_extension = ".md",
      .missing_message = "Prompt template path does not exist",
      .invalid_file_message = "prompt template path is not a markdown file",
      .collision_name_prefix = "/",
      .load_file = &res_detail::LoadTemplateFromFile,
  };
  LoadPromptTemplatesResult out;
  res_detail::DiscoverNamedResources(
      {.cwd = resolved_cwd,
       .include_defaults = options.include_defaults,
       .default_dirs = std::move(dirs),
       .settings_paths = options.settings_prompt_paths,
       .explicit_paths = options.explicit_prompt_paths},
      kSpec, out.templates, out.diagnostics);
  return out;
}

std::string ExpandPromptTemplate(std::string_view text,
                                 const std::vector<PromptTemplate>& templates) {
  if (!text.starts_with('/')) return std::string{text};
  const std::size_t space = text.find_first_of(" \t\r\n");
  const std::string_view name = space == std::string_view::npos
                                    ? text.substr(1)
                                    : text.substr(1, space - 1);
  if (name.empty()) return std::string{text};
  const auto it = std::ranges::find(templates, name, &PromptTemplate::name);
  if (it == templates.end()) return std::string{text};
  std::string_view args_str;
  if (space != std::string_view::npos) {
    std::size_t s = space;
    while (s < text.size() && res_detail::IsAsciiSpace(text[s])) ++s;
    args_str = text.substr(s);
  }
  return SubstituteTemplateArgs(it->content, ParseCommandArgs(args_str));
}

// ---- Headless Slash Command Registry ----

bool IsBuiltinHeadlessSlashCommand(std::string_view name) noexcept {
  return name == "compact" || name == "trust" || name == "reload";
}

BuiltSlashCommandRegistry BuildSlashCommandRegistry(
    const std::vector<PromptTemplate>& prompt_templates,
    const std::vector<Skill>& skills) {
  auto scope_name = [](ResourceScope s) -> std::string {
    switch (s) {
      case ResourceScope::kUser:
        return "user";
      case ResourceScope::kProject:
        return "project";
      case ResourceScope::kExplicit:
        return "explicit";
    }
    return "user";
  };

  BuiltSlashCommandRegistry out;
  out.commands.reserve(3U + prompt_templates.size());
  out.commands.push_back(SlashCommandDescriptor{
      .name = "compact",
      .description = "Compact conversation history",
      .input_hint = "[instructions]",
      .source = "builtin",
      .scope = "builtin",
  });
  out.commands.push_back(SlashCommandDescriptor{
      .name = "trust",
      .description = "Manage project trust for this workspace",
      .input_hint = std::nullopt,
      .source = "builtin",
      .scope = "builtin",
  });
  out.commands.push_back(SlashCommandDescriptor{
      .name = "reload",
      .description = "Reload settings, context files, skills, prompts, and MCP",
      .input_hint = std::nullopt,
      .source = "builtin",
      .scope = "builtin",
  });

  std::unordered_set<std::string_view> user_invocable_skills;
  user_invocable_skills.reserve(skills.size());
  for (const Skill& s : skills) {
    if (s.user_invocable) {
      user_invocable_skills.insert(s.name);
    }
  }

  for (const PromptTemplate& pt : prompt_templates) {
    if (IsBuiltinHeadlessSlashCommand(pt.name)) {
      out.diagnostics.push_back(ResourceDiagnostic{
          .severity = DiagnosticSeverity::kWarning,
          .scope = "command",
          .path = pt.file_path,
          .message = "Prompt template '/" + pt.name +
                     "' is shadowed by built-in command '/" + pt.name + "'",
      });
      continue;
    }
    if (user_invocable_skills.contains(pt.name)) {
      out.diagnostics.push_back(ResourceDiagnostic{
          .severity = DiagnosticSeverity::kWarning,
          .scope = "command",
          .path = pt.file_path,
          .message = "Prompt template '/" + pt.name +
                     "' collides with user-invocable skill '" + pt.name + "'",
      });
    }
    out.commands.push_back(SlashCommandDescriptor{
        .name = pt.name,
        .description = pt.description,
        .input_hint = pt.argument_hint,
        .source = "template",
        .scope = scope_name(pt.scope),
        .file_path = pt.file_path,
    });
  }
  return out;
}

// ---- ResourceLoader ----

ResourceLoader::ResourceLoader(ResourceLoaderOptions options)
    : options_(std::move(options)) {}

void ResourceLoader::SetSessionTrustOverride(std::optional<bool> trusted) {
  session_trust_override_ = trusted;
}

void ResourceLoader::ClearCliTrustOverride() {
  options_.project_trust_override.reset();
}

void ResourceLoader::SetDisabledSkills(
    std::vector<std::string> disabled_skills) {
  options_.disabled_skills = std::move(disabled_skills);
}

pike::Result<ResourceSnapshot> ResourceLoader::Reload() {
  ResourceSnapshot next;
  next.cwd = ResolvePath(options_.cwd);
  if (auto cfg = ResolveConfigDir(options_.config_dir); cfg.has_value()) {
    next.config_dir = std::move(*cfg);
  }

  const LoadedSettings user_only =
      LoadSettings(next.cwd, next.config_dir, /*project_trusted=*/false);
  next.trust = ResolveProjectTrust(
      {.cwd = next.cwd,
       .config_dir = next.config_dir,
       .trust_override = session_trust_override_.has_value()
                             ? session_trust_override_
                             : options_.project_trust_override,
       .default_project_trust = user_only.user.default_project_trust,
       .has_ui = options_.has_ui,
       .prompt = options_.trust_prompt});

  next.settings = LoadSettings(next.cwd, next.config_dir, next.trust.trusted);
  if (!options_.no_context_files) {
    next.context_files = DiscoverContextFiles(next.cwd, next.config_dir);
  }

  const auto sys_input =
      (options_.system_prompt && !options_.system_prompt->empty())
          ? options_.system_prompt
          : DiscoverSystemPromptFile(next.cwd, next.config_dir,
                                     next.trust.trusted);
  if (sys_input) {
    auto r = ResolvePromptInput(*sys_input, next.cwd);
    next.system_prompt = std::move(r.text);
    next.system_prompt_source_path = std::move(r.source_path);
  }

  auto push_append = [&](std::string_view item) {
    auto r = ResolvePromptInput(item, next.cwd);
    if (!r.text.empty()) next.append_system_prompt.push_back(std::move(r.text));
    if (r.source_path) {
      next.append_system_prompt_source_paths.push_back(
          std::move(*r.source_path));
    }
  };
  if (!options_.append_system_prompt.empty()) {
    for (const auto& item : options_.append_system_prompt) push_append(item);
  } else if (const auto f = DiscoverAppendSystemPromptFile(
                 next.cwd, next.config_dir, next.trust.trusted)) {
    push_append(*f);
  }

  auto skills_res = LoadSkills(
      {.cwd = next.cwd,
       .config_dir = next.config_dir,
       .project_trusted = next.trust.trusted,
       .include_defaults = !options_.no_skills,
       .settings_skill_paths = res_detail::MergeSettingsResourcePaths(
           next.settings.project.skill_dirs, next.settings.user.skill_dirs,
           next.cwd, next.config_dir, next.trust.trusted),
       .explicit_skill_paths = options_.additional_skill_paths});
  next.skills = std::move(skills_res.skills);
  if (!options_.disabled_skills.empty()) {
    std::unordered_set<std::string_view> disabled;
    disabled.reserve(options_.disabled_skills.size());
    for (const std::string& raw : options_.disabled_skills) {
      if (const std::string_view name = pike::TrimAscii(raw); !name.empty()) {
        disabled.insert(name);
      }
    }
    if (!disabled.empty()) {
      std::erase_if(next.skills,
                    [&](const Skill& s) { return disabled.contains(s.name); });
    }
  }

  auto prompts_res = LoadPromptTemplates(
      {.cwd = next.cwd,
       .config_dir = next.config_dir,
       .project_trusted = next.trust.trusted,
       .include_defaults = !options_.no_prompt_templates,
       .settings_prompt_paths = res_detail::MergeSettingsResourcePaths(
           next.settings.project.prompt_dirs, next.settings.user.prompt_dirs,
           next.cwd, next.config_dir, next.trust.trusted),
       .explicit_prompt_paths = options_.additional_prompt_template_paths});
  next.prompt_templates = std::move(prompts_res.templates);

  auto slash_reg =
      BuildSlashCommandRegistry(next.prompt_templates, next.skills);
  next.slash_commands = std::move(slash_reg.commands);

  std::vector<res_detail::DiscoverySourceDir> theme_dirs;
  if (!options_.no_themes) {
    if (next.trust.trusted) {
      theme_dirs.push_back(
          {ProjectThemesDir(next.cwd), ResourceScope::kProject});
    }
    if (!next.config_dir.empty()) {
      theme_dirs.push_back(
          {UserThemesDir(next.config_dir), ResourceScope::kUser});
    }
  }
  const auto settings_theme_paths = res_detail::MergeSettingsResourcePaths(
      next.settings.project.theme_dirs, next.settings.user.theme_dirs, next.cwd,
      next.config_dir, next.trust.trusted);
  constexpr res_detail::NamedResourceSpec<ThemeResource> kThemeSpec{
      .scope = "theme",
      .file_extension = ".json",
      .missing_message = "Theme path does not exist",
      .invalid_file_message = "theme path is not a json file",
      .load_file = &res_detail::LoadThemeFile,
  };
  std::vector<ResourceDiagnostic> theme_diags;
  res_detail::DiscoverNamedResources(
      {.cwd = next.cwd,
       .include_defaults = !options_.no_themes,
       .default_dirs = std::move(theme_dirs),
       .settings_paths = settings_theme_paths,
       .explicit_paths = options_.additional_theme_paths},
      kThemeSpec, next.themes, theme_diags);

  std::vector<ResourceDiagnostic> kb_diags;
  if (!next.config_dir.empty()) {
    next.keybindings.file_path = KeybindingsPath(next.config_dir);
    if (res_detail::PathExists(
            std::filesystem::path{next.keybindings.file_path})) {
      next.keybindings.exists = true;
      std::string read_err;
      if (const auto content = res_detail::ReadTextFile(
              next.keybindings.file_path, &read_err, true);
          !content) {
        kb_diags.push_back(
            {.severity = DiagnosticSeverity::kError,
             .scope = "keybindings",
             .path = next.keybindings.file_path,
             .message = "failed to read keybindings.json: " + read_err});
      } else if (const auto parsed = pike::json::ParseDoc(*content);
                 !parsed || !parsed->Root().IsObject()) {
        kb_diags.push_back(
            {.severity = DiagnosticSeverity::kError,
             .scope = "keybindings",
             .path = next.keybindings.file_path,
             .message = "invalid keybindings.json: expected a JSON object"});
      } else {
        next.keybindings.raw_json = *content;
      }
    }
  }

  for (const auto* src : {&next.trust.diagnostics, &next.settings.diagnostics,
                          &skills_res.diagnostics, &prompts_res.diagnostics,
                          &slash_reg.diagnostics, &theme_diags, &kb_diags}) {
    next.diagnostics.insert(next.diagnostics.end(), src->begin(), src->end());
  }

  snapshot_ = next;
  return next;
}

}  // namespace pike::config
