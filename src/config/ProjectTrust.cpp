#include "pike/config/ProjectTrust.hpp"

#include "LockedJsonStore.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/Json.hpp"

#include <array>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pike::config {
namespace {

namespace fs = std::filesystem;

constexpr auto kTrustRequiringProjectConfigResources =
    std::to_array<std::string_view>({
        "config.json",
        "mcp.json",
        "skills",
        "prompts",
        "themes",
        "SYSTEM.md",
        "APPEND_SYSTEM.md",
    });

std::string NormalizeCwd(std::string_view cwd) {
  return CanonicalizePath(ResolvePath(cwd));
}

std::string ParentDir(const std::string& path) {
  const fs::path p{path};
  const fs::path parent = p.parent_path();
  if (parent.empty() || parent == p) {
    return path;
  }
  return parent.string();
}

using TrustMap = std::map<std::string, std::optional<bool>>;

constexpr detail::LockedJsonStoreOptions kTrustStoreOptions{
    .label = "trust store",
    .lock_label = "trust lock",
    .dir_label = "trust store directory",
    .secure_mode_0600 = false,
    .fsync = false,
    .allow_empty_file = false,
    .map_busy_to_io_error = true,
};

detail::LockedJsonFileStore OpenTrustStore(const std::string& trust_path) {
  return detail::LockedJsonFileStore{trust_path, kTrustStoreOptions};
}

pike::Result<TrustMap> DecodeTrustMap(const std::string& trust_path,
                                      pike::json::View root) {
  if (!root.IsObject()) {
    return pike::Fail(
        pike::ErrorCode::kParseError,
        "invalid trust store " + trust_path + ": expected a JSON object");
  }
  TrustMap data;
  for (auto it = root.ObjectIter(); it.Next();) {
    const std::string key{it.Key()};
    const pike::json::View value = it.Value();
    if (const auto b = value.AsBool()) {
      data[key] = b;
    } else if (value.IsNull()) {
      data[key] = std::nullopt;
    } else {
      return pike::Fail(pike::ErrorCode::kParseError,
                        "invalid trust store " + trust_path + ": value for '" +
                            key + "' must be true, false, or null");
    }
  }
  return data;
}

std::string EncodeTrustMap(const TrustMap& data) {
  pike::json::Writer writer;
  writer.BeginObject();
  for (const auto& [key, val] : data) {
    writer.NullableField(key, val);
  }
  writer.EndObject();
  return writer.FinishPretty();
}

std::optional<ProjectTrustEntry> FindNearestEntry(
    const std::map<std::string, std::optional<bool>>& data,
    std::string_view cwd) {
  std::string current = NormalizeCwd(cwd);
  while (true) {
    if (const auto it = data.find(current); it != data.end()) {
      if (const std::optional<bool> dec = it->second; dec.has_value()) {
        return ProjectTrustEntry{
            .path = it->first,
            .decision = *dec,
        };
      }
    }
    const std::string parent = ParentDir(current);
    if (parent == current) {
      return std::nullopt;
    }
    current = parent;
  }
}

}  // namespace

bool HasTrustRequiringProjectResources(std::string_view cwd) {
  const std::string user_agents_skills =
      CanonicalizePath(UserAgentsSkillsDir());
  std::string current = NormalizeCwd(cwd);

  std::error_code ec;
  const std::string config_dir = ProjectConfigDir(current);
  for (std::string_view entry : kTrustRequiringProjectConfigResources) {
    const fs::path candidate = fs::path{config_dir} / entry;
    if (fs::exists(candidate, ec) && !ec) {
      return true;
    }
    ec.clear();
  }

  while (true) {
    const std::string agents_skills =
        CanonicalizePath(ResolvePath(".agents/skills", current));
    if ((user_agents_skills.empty() || agents_skills != user_agents_skills) &&
        fs::exists(fs::path{agents_skills}, ec) && !ec) {
      return true;
    }
    ec.clear();

    const std::string parent = ParentDir(current);
    if (parent == current) {
      return false;
    }
    current = parent;
  }
}

std::optional<std::string> GetProjectTrustParentPath(std::string_view cwd) {
  const std::string trust_path = NormalizeCwd(cwd);
  const std::string parent = ParentDir(trust_path);
  if (parent == trust_path) {
    return std::nullopt;
  }
  return parent;
}

std::vector<ProjectTrustOption> GetProjectTrustOptions(
    std::string_view cwd, bool include_session_only) {
  const std::string trust_path = NormalizeCwd(cwd);
  std::vector<ProjectTrustOption> options;
  options.push_back(ProjectTrustOption{
      .label = "Trust",
      .trusted = true,
      .updates = {ProjectTrustUpdate{.path = trust_path,
                                     .decision = TrustDecision::kTrusted}},
      .saved_path = trust_path,
  });
  if (const auto parent = GetProjectTrustParentPath(cwd)) {
    options.push_back(ProjectTrustOption{
        .label = "Trust parent folder (" + *parent + ")",
        .trusted = true,
        .updates =
            {
                ProjectTrustUpdate{.path = *parent,
                                   .decision = TrustDecision::kTrusted},
                ProjectTrustUpdate{.path = trust_path,
                                   .decision = TrustDecision::kUndecided},
            },
        .saved_path = parent,
    });
  }
  if (include_session_only) {
    options.push_back(ProjectTrustOption{
        .label = "Trust (this session only)",
        .trusted = true,
        .updates = {},
    });
  }
  options.push_back(ProjectTrustOption{
      .label = "Do not trust",
      .trusted = false,
      .updates = {ProjectTrustUpdate{.path = trust_path,
                                     .decision = TrustDecision::kUntrusted}},
      .saved_path = trust_path,
  });
  if (include_session_only) {
    options.push_back(ProjectTrustOption{
        .label = "Do not trust (this session only)",
        .trusted = false,
        .updates = {},
    });
  }
  return options;
}

ProjectTrustStore::ProjectTrustStore(std::string_view config_dir)
    : trust_path_(config_dir.empty() ? std::string{}
                                     : TrustStorePath(config_dir)) {}

pike::Result<std::optional<ProjectTrustEntry>> ProjectTrustStore::GetEntry(
    std::string_view cwd) const {
  PIKE_ASSIGN_OR_RETURN(const auto data,
                        OpenTrustStore(trust_path_)
                            .Read(TrustMap{}, [this](pike::json::View root) {
                              return DecodeTrustMap(trust_path_, root);
                            }));
  return FindNearestEntry(data, cwd);
}

pike::Result<TrustDecision> ProjectTrustStore::Get(std::string_view cwd) const {
  PIKE_ASSIGN_OR_RETURN(const auto entry, GetEntry(cwd));
  if (!entry.has_value()) {
    return TrustDecision::kUndecided;
  }
  return entry->decision ? TrustDecision::kTrusted : TrustDecision::kUntrusted;
}

pike::Status ProjectTrustStore::Set(std::string_view cwd,
                                    TrustDecision decision) const {
  return SetMany({ProjectTrustUpdate{
      .path = std::string{cwd},
      .decision = decision,
  }});
}

pike::Status ProjectTrustStore::SetMany(
    const std::vector<ProjectTrustUpdate>& updates) const {
  if (trust_path_.empty()) {
    return pike::Fail(
        pike::ErrorCode::kNotFound,
        "cannot write trust.json: set PIKE_CONFIG_DIR, XDG_CONFIG_HOME, or "
        "HOME");
  }
  PIKE_ASSIGN_OR_RETURN(
      const bool updated,
      OpenTrustStore(trust_path_)
          .Update(
              TrustMap{}, /*skip_if_missing=*/false,
              [this](pike::json::View root) {
                return DecodeTrustMap(trust_path_, root);
              },
              EncodeTrustMap,
              [&](TrustMap& data) -> pike::Result<bool> {
                for (const ProjectTrustUpdate& update : updates) {
                  const std::string key = NormalizeCwd(update.path);
                  if (update.decision == TrustDecision::kUndecided) {
                    data.erase(key);
                  } else {
                    data[key] = (update.decision == TrustDecision::kTrusted);
                  }
                }
                return true;
              }));
  (void)updated;
  return pike::Ok();
}

ResolvedProjectTrust ResolveProjectTrust(
    const ResolveProjectTrustOptions& options) {
  ResolvedProjectTrust result;
  result.has_trust_requiring_resources =
      HasTrustRequiringProjectResources(options.cwd);

  const ProjectTrustStore store{options.config_dir};
  auto entry_res = store.GetEntry(options.cwd);
  if (!entry_res.has_value()) {
    result.diagnostics.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kError,
        .scope = "trust",
        .path = store.path(),
        .message = entry_res.error().message,
    });
  } else if (const auto& saved = *entry_res; saved.has_value()) {
    result.saved_decision =
        saved->decision ? TrustDecision::kTrusted : TrustDecision::kUntrusted;
    result.matched_trust_path = saved->path;
  }

  if (options.trust_override.has_value()) {
    result.trusted = *options.trust_override;
    return result;
  }

  if (!result.has_trust_requiring_resources) {
    result.trusted = (result.saved_decision != TrustDecision::kUntrusted);
    return result;
  }

  if (result.saved_decision != TrustDecision::kUndecided) {
    result.trusted = (result.saved_decision == TrustDecision::kTrusted);
    return result;
  }

  switch (options.default_project_trust) {
    case DefaultProjectTrust::kAlways:
      result.trusted = true;
      return result;
    case DefaultProjectTrust::kNever:
      result.trusted = false;
      return result;
    case DefaultProjectTrust::kAsk:
      break;
  }

  if (!options.has_ui || !options.prompt) {
    result.trusted = false;
    return result;
  }

  const std::vector<ProjectTrustOption> choices =
      GetProjectTrustOptions(options.cwd, /*include_session_only=*/true);
  const std::optional<ProjectTrustOption> selected =
      options.prompt(options.cwd, choices);
  if (!selected.has_value()) {
    result.trusted = false;
    return result;
  }
  if (!selected->updates.empty()) {
    const pike::Status saved = store.SetMany(selected->updates);
    if (!saved.has_value()) {
      result.diagnostics.push_back(ResourceDiagnostic{
          .severity = DiagnosticSeverity::kError,
          .scope = "trust",
          .path = store.path(),
          .message = saved.error().message,
      });
    } else {
      result.saved_decision = selected->trusted ? TrustDecision::kTrusted
                                                : TrustDecision::kUntrusted;
      result.matched_trust_path = selected->saved_path.value_or(
          CanonicalizePath(ResolvePath(options.cwd)));
    }
  }
  result.trusted = selected->trusted;
  return result;
}

}  // namespace pike::config
