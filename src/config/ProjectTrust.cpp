#include "pike/config/ProjectTrust.hpp"

#include "ConfigUtil.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Frontmatter.hpp"

#include <glaze/glaze.hpp>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::config {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kTrustRequiringProjectConfigResources[] = {
    "settings.json", "mcp.json",  "skills",           "prompts",
    "themes",        "SYSTEM.md", "APPEND_SYSTEM.md",
};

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

// Non-blocking advisory flock guard on `<trust_path>.lock`: never blocks the
// single-threaded reactor thread; returns an error if the lock cannot be
// opened or is contended.
class TrustFileLock {
 public:
  TrustFileLock() = default;
  ~TrustFileLock() { Release(); }
  TrustFileLock(const TrustFileLock&) = delete;
  TrustFileLock& operator=(const TrustFileLock&) = delete;
  TrustFileLock(TrustFileLock&& other) noexcept : fd_(other.fd_) {
    other.fd_ = -1;
  }
  TrustFileLock& operator=(TrustFileLock&& other) noexcept {
    if (this != &other) {
      Release();
      fd_ = other.fd_;
      other.fd_ = -1;
    }
    return *this;
  }

  static pike::Result<TrustFileLock> Acquire(const std::string& trust_path,
                                             bool exclusive) {
    std::error_code ec;
    const fs::path dir = fs::path{trust_path}.parent_path();
    if (!dir.empty()) {
      fs::create_directories(dir, ec);
      if (ec) {
        return pike::Fail(
            pike::ErrorCode::kIoError,
            "failed to create trust store directory: " + ec.message());
      }
    }
    const std::string lock_path = trust_path + ".lock";
    const int fd =
        ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to open trust lock " + lock_path + ": " +
                            std::strerror(errno));
    }
    const int op = (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB;
    if (::flock(fd, op) != 0) {
      const int err = errno;
      (void)::close(fd);
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to acquire trust lock " + lock_path + ": " +
                            std::strerror(err));
    }
    TrustFileLock lock;
    lock.fd_ = fd;
    return lock;
  }

 private:
  void Release() noexcept {
    if (fd_ >= 0) {
      (void)::flock(fd_, LOCK_UN);
      (void)::close(fd_);
      fd_ = -1;
    }
  }

  int fd_{-1};
};

pike::Result<std::map<std::string, std::optional<bool>>> ReadTrustMap(
    const std::string& trust_path) {
  std::error_code ec;
  std::map<std::string, std::optional<bool>> data;
  if (!fs::exists(fs::path{trust_path}, ec)) {
    return data;
  }
  std::string read_err;
  const auto content =
      detail::ReadTextFile(trust_path, read_err, /*strip_bom=*/true);
  if (!content.has_value()) {
    return pike::Fail(
        pike::ErrorCode::kIoError,
        "failed to read trust store " + trust_path + ": " + read_err);
  }

  const std::string& stripped = *content;
  glz::generic parsed{};
  if (const auto parse_ec = glz::read_json(parsed, stripped); parse_ec) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      "failed to parse trust store " + trust_path + ": " +
                          glz::format_error(parse_ec, stripped));
  }
  if (!parsed.is_object()) {
    return pike::Fail(
        pike::ErrorCode::kParseError,
        "invalid trust store " + trust_path + ": expected a JSON object");
  }
  for (const auto& [key, value] : parsed.get_object()) {
    if (value.is_boolean()) {
      data[key] = value.get_boolean();
    } else if (value.is_null()) {
      data[key] = std::nullopt;
    } else {
      return pike::Fail(pike::ErrorCode::kParseError,
                        "invalid trust store " + trust_path + ": value for '" +
                            key + "' must be true, false, or null");
    }
  }
  return data;
}

pike::Status WriteTrustMap(
    const std::string& trust_path,
    const std::map<std::string, std::optional<bool>>& data) {
  std::error_code ec;
  const fs::path parent = fs::path{trust_path}.parent_path();
  if (!parent.empty()) {
    fs::create_directories(parent, ec);
    if (ec) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "failed to create directory for trust store " +
                            trust_path + ": " + ec.message());
    }
  }

  // Deterministic sorted pretty JSON with trailing newline (matches pi).
  std::string json = "{\n";
  bool first = true;
  for (const auto& [key, val] : data) {
    if (!first) {
      json += ",\n";
    }
    first = false;
    std::string encoded_key;
    (void)glz::write_json(key, encoded_key);
    json += "  ";
    json += encoded_key;
    json += ": ";
    if (!val.has_value()) {
      json += "null";
    } else {
      json += *val ? "true" : "false";
    }
  }
  if (!first) {
    json += "\n";
  } else {
    json = "{";
  }
  json += "}\n";

  const std::string tmp_path =
      trust_path + ".tmp." + std::to_string(::getpid());
  std::FILE* file = std::fopen(tmp_path.c_str(), "wb");
  if (file == nullptr) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to write trust store " + trust_path + ": " +
                          std::strerror(errno));
  }
  const std::size_t written = std::fwrite(json.data(), 1, json.size(), file);
  const int close_rc = std::fclose(file);
  if (written != json.size() || close_rc != 0) {
    (void)::unlink(tmp_path.c_str());
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to flush trust store " + trust_path);
  }
  if (::rename(tmp_path.c_str(), trust_path.c_str()) != 0) {
    const int err = errno;
    (void)::unlink(tmp_path.c_str());
    return pike::Fail(pike::ErrorCode::kIoError,
                      "failed to replace trust store " + trust_path + ": " +
                          std::strerror(err));
  }
  return pike::Ok();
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

ProjectTrustStore::ProjectTrustStore(std::string_view agent_dir)
    : trust_path_(agent_dir.empty() ? std::string{}
                                    : TrustStorePath(agent_dir)) {}

pike::Result<std::optional<ProjectTrustEntry>> ProjectTrustStore::GetEntry(
    std::string_view cwd) const {
  if (trust_path_.empty()) {
    return std::optional<ProjectTrustEntry>{std::nullopt};
  }
  std::error_code ec;
  if (!fs::exists(fs::path{trust_path_}, ec)) {
    return std::optional<ProjectTrustEntry>{std::nullopt};
  }
  PIKE_ASSIGN_OR_RETURN(const auto lock, TrustFileLock::Acquire(
                                             trust_path_, /*exclusive=*/false));
  (void)lock;
  PIKE_ASSIGN_OR_RETURN(const auto data, ReadTrustMap(trust_path_));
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
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot write trust.json: set PIKE_AGENT_DIR or HOME");
  }
  PIKE_ASSIGN_OR_RETURN(
      const auto lock, TrustFileLock::Acquire(trust_path_, /*exclusive=*/true));
  (void)lock;
  PIKE_ASSIGN_OR_RETURN(auto data, ReadTrustMap(trust_path_));
  for (const ProjectTrustUpdate& update : updates) {
    const std::string key = NormalizeCwd(update.path);
    if (update.decision == TrustDecision::kUndecided) {
      data.erase(key);
    } else {
      data[key] = (update.decision == TrustDecision::kTrusted);
    }
  }
  return WriteTrustMap(trust_path_, data);
}

ResolvedProjectTrust ResolveProjectTrust(
    const ResolveProjectTrustOptions& options) {
  ResolvedProjectTrust result;
  result.has_trust_requiring_resources =
      HasTrustRequiringProjectResources(options.cwd);

  const ProjectTrustStore store{options.agent_dir};
  auto entry_res = store.GetEntry(options.cwd);
  if (!entry_res.has_value()) {
    result.diagnostics.push_back(ResourceDiagnostic{
        .severity = DiagnosticSeverity::kError,
        .scope = "trust",
        .path = store.path(),
        .message = entry_res.error().message,
    });
  } else if (entry_res->has_value()) {
    result.saved_decision = (*entry_res)->decision ? TrustDecision::kTrusted
                                                   : TrustDecision::kUntrusted;
    result.matched_trust_path = (*entry_res)->path;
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
