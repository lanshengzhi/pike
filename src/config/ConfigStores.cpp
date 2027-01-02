#include "pike/config/AgentPaths.hpp"
#include "Frontmatter.hpp"
#include "Workspace.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/support/AsyncOpAwaiter.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/FileLock.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::config::stores_detail {

struct LockedJsonStoreOptions {
  std::string_view label{"json store"};
  std::string_view lock_label{"json store lock"};
  std::string_view dir_label{"store directory"};
  bool secure_mode_0600{false};
  bool fsync{false};
  bool allow_empty_file{false};
  bool map_busy_to_io_error{false};
  bool tolerate_readonly_read_lock{false};
};

class LockedJsonFileStore {
 public:
  LockedJsonFileStore(std::string path, LockedJsonStoreOptions opts)
      : path_(std::move(path)), opts_(opts) {}

  template <typename T, typename DecodeFn>
  [[nodiscard]] pike::Result<T> Read(T default_value,
                                     const DecodeFn& decode) const {
    PIKE_ASSIGN_OR_RETURN(const bool exists, ProbeTarget());
    if (!exists) return default_value;

    auto lock = AcquireLock(/*exclusive=*/false);
    if (!lock.has_value()) {
      const bool tolerate =
          opts_.tolerate_readonly_read_lock &&
          lock.error().code != pike::ErrorCode::kBusy &&
          lock.error().code != pike::ErrorCode::kPermissionDenied;
      if (!tolerate) return std::unexpected(std::move(lock).error());
    }

    return ReadSnapshot(std::move(default_value), decode);
  }

  template <typename T, typename DecodeFn>
  [[nodiscard]] pike::Result<T> ReadSnapshot(T default_value,
                                             const DecodeFn& decode) const {
    PIKE_ASSIGN_OR_RETURN(const auto doc, ReadDocUnlocked());
    return doc.has_value() ? decode(doc->Root())
                           : pike::Result<T>{std::move(default_value)};
  }

  template <typename T, typename DecodeFn, typename EncodeFn, typename MutateFn>
  [[nodiscard]] pike::Result<bool> Update(T default_value, bool skip_if_missing,
                                          const DecodeFn& decode,
                                          const EncodeFn& encode,
                                          const MutateFn& mutate) const {
    if (opts_.secure_mode_0600 || skip_if_missing) {
      PIKE_ASSIGN_OR_RETURN(const bool exists, ProbeTarget());
      if (skip_if_missing && !exists) return false;
    }

    PIKE_ASSIGN_OR_RETURN(const auto lock, AcquireLock(/*exclusive=*/true));
    (void)lock;

    PIKE_ASSIGN_OR_RETURN(const auto doc, ReadDocUnlocked());
    T state = std::move(default_value);
    if (doc.has_value()) {
      PIKE_ASSIGN_OR_RETURN(state, decode(doc->Root()));
    }
    PIKE_ASSIGN_OR_RETURN(const bool dirty, mutate(state));
    if (!dirty) return false;

    std::string json = encode(state);
    if (json.empty()) {
      return pike::Fail(
          pike::ErrorCode::kInternal,
          "failed to serialize " + std::string{opts_.label} + " " + path_);
    }
    json.push_back('\n');
    PIKE_TRY(pike::WriteFileAtomically(
        path_, json,
        {.mode = opts_.secure_mode_0600 ? mode_t{0600} : mode_t{0644},
         .enforce_mode = opts_.secure_mode_0600,
         .create_parent_dirs = !opts_.secure_mode_0600,
         .fsync = opts_.fsync,
         .label = opts_.label}));
    return true;
  }

 private:
  [[nodiscard]] pike::Result<bool> ProbeTarget() const {
    if (path_.empty()) return false;
    if (opts_.secure_mode_0600) {
      const pike::Status check =
          pike::VerifySecureRegularFile(path_, opts_.label);
      if (!check.has_value()) {
        if (check.error().code == pike::ErrorCode::kNotFound) return false;
        return std::unexpected(check.error());
      }
      return true;
    }
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::path{path_}, ec);
  }

  [[nodiscard]] pike::Result<pike::AdvisoryFileLock> AcquireLock(
      bool exclusive) const {
    if (exclusive || !opts_.secure_mode_0600) {
      if (const std::string parent = pike::DirectoryOfPath(path_);
          !parent.empty() && parent != ".") {
        PIKE_TRY(pike::MakeDirectories(
            parent, opts_.secure_mode_0600 ? mode_t{0700} : mode_t{0755},
            /*enforce_mode=*/opts_.secure_mode_0600, opts_.dir_label));
      }
    }
    auto lock = pike::AdvisoryFileLock::Acquire(
        path_ + ".lock", {.exclusive = exclusive,
                          .no_follow = opts_.secure_mode_0600,
                          .enforce_mode_0600 = opts_.secure_mode_0600,
                          .label = opts_.lock_label});
    if (!lock.has_value() && opts_.map_busy_to_io_error &&
        lock.error().code == pike::ErrorCode::kBusy) {
      return pike::Fail(pike::ErrorCode::kIoError, lock.error().message);
    }
    return lock;
  }

  [[nodiscard]] pike::Result<std::optional<pike::json::Doc>> ReadDocUnlocked()
      const {
    std::string content;
    if (opts_.secure_mode_0600) {
      auto raw = pike::ReadSecureRegularFile(path_, opts_.label);
      if (!raw.has_value()) {
        if (raw.error().code == pike::ErrorCode::kNotFound) {
          return std::optional<pike::json::Doc>{std::nullopt};
        }
        return std::unexpected(std::move(raw).error());
      }
      content = StripUtf8Bom(*raw);
    } else {
      if (path_.empty()) return std::optional<pike::json::Doc>{std::nullopt};
      auto raw = pike::ReadFileWithin(pike::DirectoryOfPath(path_), path_,
                                      std::size_t{4} * 1024U * 1024U, false);
      if (!raw && raw.error().code == pike::ErrorCode::kNotFound) {
        return std::optional<pike::json::Doc>{std::nullopt};
      }
      if (!raw.has_value()) {
        return pike::Fail(raw.error().code,
                          "failed to read " + std::string{opts_.label} + " " +
                              path_ + ": " + raw.error().message);
      }
      content = StripUtf8Bom(*raw);
    }
    if (opts_.allow_empty_file && pike::TrimAscii(content).empty()) {
      return std::optional<pike::json::Doc>{std::nullopt};
    }
    auto parsed = pike::json::ParseDoc(content);
    if (!parsed.has_value()) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        "failed to parse " + std::string{opts_.label} + " '" +
                            path_ + "': " + parsed.error().message);
    }
    return std::optional<pike::json::Doc>{std::move(*parsed)};
  }

  std::string path_{};
  LockedJsonStoreOptions opts_{};
};

struct CredentialStoreDocument {
  std::uint32_t version{1};
  std::map<std::string, ProviderCredential> providers{};
};

}  // namespace pike::config::stores_detail

namespace pike::json {

template <>
struct JsonStruct<pike::config::ProviderCredential> {
  static constexpr auto Fields() noexcept {
    using T = pike::config::ProviderCredential;
    return std::tuple{
        Field("auth_type", &T::auth_type, {.omit_empty = true}),
        Field("api_key", &T::api_key, {.omit_empty = true}),
        Field("access_token", &T::access_token, {.omit_empty = true}),
        Field("refresh_token", &T::refresh_token, {.omit_empty = true}),
        Field("expires_at_unix_sec", &T::expires_at_unix_sec),
        Field("token_endpoint", &T::token_endpoint, {.omit_empty = true}),
        Field("client_id", &T::client_id, {.omit_empty = true}),
        Field("scope", &T::scope, {.omit_empty = true}),
        Field("account_id", &T::account_id, {.omit_empty = true}),
        Field("is_subscription", &T::is_subscription),
        Field("updated_at_unix_sec", &T::updated_at_unix_sec),
    };
  }
};

template <>
struct JsonStruct<pike::config::stores_detail::CredentialStoreDocument> {
  static constexpr auto Fields() noexcept {
    using T = pike::config::stores_detail::CredentialStoreDocument;
    return std::tuple{
        Field("version", &T::version),
        Field("providers", &T::providers),
    };
  }
};

}  // namespace pike::json

namespace pike::config {
namespace stores_detail {

namespace fs = std::filesystem;

constexpr auto kTrustResources = std::to_array<std::string_view>(
    {"config.json", "mcp.json", "hooks.json", "skills", "prompts", "themes",
     "SYSTEM.md", "APPEND_SYSTEM.md"});

constexpr LockedJsonStoreOptions kTrustStoreOpts{
    .label = "trust store",
    .lock_label = "trust lock",
    .dir_label = "trust store directory",
    .fsync = true,
    .map_busy_to_io_error = true,
};

constexpr LockedJsonStoreOptions kCredStoreOpts{
    .label = "provider credential store",
    .lock_label = "provider credential store lock",
    .dir_label = "credential directory",
    .secure_mode_0600 = true,
    .fsync = true,
    .allow_empty_file = true,
    .tolerate_readonly_read_lock = true,
};

using TrustMap = std::map<std::string, std::optional<bool>>;
using CredentialMap = std::map<std::string, ProviderCredential>;

std::string NormalizeCwd(std::string_view cwd) {
  return CanonicalizePath(ResolvePath(cwd));
}

std::string ParentDir(const std::string& path) {
  const fs::path p{path};
  const fs::path parent = p.parent_path();
  return (parent.empty() || parent == p) ? path : parent.string();
}

std::optional<ProjectTrustEntry> NearestDecision(const TrustMap& data,
                                                 std::string current) {
  while (true) {
    const auto it = data.find(current);
    if (it != data.end()) {
      const auto& decision = it->second;
      if (decision.has_value()) {
        return ProjectTrustEntry{.path = it->first, .decision = *decision};
      }
    }
    const std::string parent = ParentDir(current);
    if (parent == current) return std::nullopt;
    current = parent;
  }
}

pike::Result<TrustMap> DecodeTrustMap(const std::string& path,
                                      pike::json::View root) {
  if (!root.IsObject()) {
    return pike::Fail(
        pike::ErrorCode::kParseError,
        "invalid trust store " + path + ": expected a JSON object");
  }
  TrustMap data;
  for (auto it = root.ObjectIter(); it.Next();) {
    const std::string key{it.Key()};
    const fs::path directory{key};
    std::error_code ec;
    bool canonical_key = directory.lexically_normal().string() == key &&
                         (key.size() <= 1 || !key.ends_with('/'));
    // Non-existent (stale) keys cannot match an existing ancestor and are
    // ignored by lookups; existing keys must already be canonical paths.
    if (canonical_key && fs::exists(directory, ec) && !ec) {
      const auto resolved = fs::canonical(directory, ec);
      canonical_key = !ec && resolved == directory;
    }
    if (data.size() >= 16384 || key.size() > 4096 ||
        key.find('\0') != std::string::npos || !directory.is_absolute() ||
        data.contains(key) || !canonical_key) {
      return pike::Fail(
          pike::ErrorCode::kParseError,
          "invalid or duplicate trust directory '" + key + "' in " + path);
    }
    if (const auto b = it.Value().AsBool()) {
      data[key] = b;
    } else if (it.Value().IsNull()) {
      data[key] = std::nullopt;
    } else {
      return pike::Fail(pike::ErrorCode::kParseError,
                        "invalid trust store " + path + ": value for '" + key +
                            "' must be true, false, or null");
    }
  }
  return data;
}

std::string EncodeTrustMap(const TrustMap& data) {
  pike::json::Writer w;
  w.BeginObject();
  for (const auto& [k, v] : data) w.NullableField(k, v);
  w.EndObject();
  return w.FinishPretty();
}

pike::Result<CredentialMap> DecodeCredentials(const std::string& path,
                                              pike::json::View root) {
  CredentialStoreDocument doc{};
  if (const auto st = pike::json::FromJson(
          root, doc, {.unknown_keys = pike::json::UnknownKeyPolicy::kIgnore});
      !st.has_value()) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      "malformed provider credential store '" + path +
                          "': " + st.error().message);
  }
  return std::move(doc.providers);
}

std::string EncodeCredentials(const CredentialMap& providers) {
  return pike::json::ToPrettyJsonString(
      CredentialStoreDocument{.version = 1, .providers = providers});
}

}  // namespace stores_detail

// ---- Project Trust ----

namespace stores_detail {

std::vector<std::string> DetectResources(
    const std::vector<DirectoryIdentity>& dirs) {
  std::vector<std::string> detected;
  const std::string user_agents = CanonicalizePath(UserAgentsSkillsDir());
  std::error_code ec;
  const std::string config_dir = ProjectConfigDir(dirs.front().path);
  for (std::string_view entry : kTrustResources) {
    if (fs::exists(fs::path{config_dir} / entry, ec)) {
      detected.push_back(".pike/" + std::string{entry});
    }
  }
  for (const auto& current : dirs) {
    const fs::path dir{current.path};
    for (const auto candidate : workspace::kContextCandidates) {
      if (fs::exists(dir / candidate, ec)) {
        detected.push_back((dir / candidate).string());
        break;
      }
    }
    const auto skills = dir / ".agents/skills";
    if (fs::exists(skills, ec) &&
        CanonicalizePath(skills.string()) != user_agents) {
      detected.push_back(current.path == dirs.front().path ? ".agents/skills"
                                                           : skills.string());
    }
  }
  return detected;
}

}  // namespace stores_detail

std::optional<std::string> GetProjectTrustParentPath(std::string_view cwd) {
  const std::string trust_path = stores_detail::NormalizeCwd(cwd);
  const std::string parent = stores_detail::ParentDir(trust_path);
  return parent == trust_path ? std::nullopt
                              : std::optional<std::string>{parent};
}

std::vector<ProjectTrustOption> GetProjectTrustOptions(
    std::string_view cwd, bool include_session_only) {
  const std::string path = stores_detail::NormalizeCwd(cwd);
  std::vector<ProjectTrustOption> opts{
      {.label = "Trust",
       .trusted = true,
       .updates = {{.path = path, .decision = TrustDecision::kTrusted}},
       .saved_path = path},
  };
  if (const auto parent = GetProjectTrustParentPath(cwd)) {
    opts.push_back(
        {.label = "Trust parent folder (" + *parent + ")",
         .trusted = true,
         .updates = {{.path = *parent, .decision = TrustDecision::kTrusted},
                     {.path = path, .decision = TrustDecision::kUndecided}},
         .saved_path = parent});
  }
  if (include_session_only) {
    opts.push_back({.label = "Trust (this session only)", .trusted = true});
  }
  opts.push_back(
      {.label = "Do not trust",
       .trusted = false,
       .updates = {{.path = path, .decision = TrustDecision::kUntrusted}},
       .saved_path = path});
  if (include_session_only) {
    opts.push_back(
        {.label = "Do not trust (this session only)", .trusted = false});
  }
  return opts;
}

ProjectTrustStore::ProjectTrustStore(std::string_view config_dir)
    : trust_path_(config_dir.empty() ? std::string{}
                                     : TrustStorePath(config_dir)) {}

pike::Result<std::optional<ProjectTrustEntry>> ProjectTrustStore::GetEntry(
    std::string_view cwd) const {
  PIKE_ASSIGN_OR_RETURN(
      const auto data, stores_detail::LockedJsonFileStore(
                           trust_path_, stores_detail::kTrustStoreOpts)
                           .ReadSnapshot(stores_detail::TrustMap{},
                                         [this](pike::json::View root) {
                                           return stores_detail::DecodeTrustMap(
                                               trust_path_, root);
                                         }));
  return stores_detail::NearestDecision(data, stores_detail::NormalizeCwd(cwd));
}

pike::Result<TrustDecision> ProjectTrustStore::Get(std::string_view cwd) const {
  PIKE_ASSIGN_OR_RETURN(const auto entry, GetEntry(cwd));
  if (!entry.has_value()) return TrustDecision::kUndecided;
  return entry->decision ? TrustDecision::kTrusted : TrustDecision::kUntrusted;
}

pike::Status ProjectTrustStore::Set(std::string_view cwd,
                                    TrustDecision decision) const {
  return SetMany({{.path = std::string{cwd}, .decision = decision}});
}

pike::Status ProjectTrustStore::SetMany(
    const std::vector<ProjectTrustUpdate>& updates) const {
  if (trust_path_.empty()) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot write trust.json: set PIKE_CONFIG_DIR, "
                      "XDG_CONFIG_HOME, or HOME");
  }
  PIKE_ASSIGN_OR_RETURN(
      const bool updated,
      stores_detail::LockedJsonFileStore(trust_path_,
                                         stores_detail::kTrustStoreOpts)
          .Update(
              stores_detail::TrustMap{}, /*skip_if_missing=*/false,
              [this](pike::json::View root) {
                return stores_detail::DecodeTrustMap(trust_path_, root);
              },
              stores_detail::EncodeTrustMap,
              [&](stores_detail::TrustMap& data) -> pike::Result<bool> {
                for (const auto& u : updates) {
                  const std::string key = stores_detail::NormalizeCwd(u.path);
                  if (u.decision == TrustDecision::kUndecided) {
                    data.erase(key);
                  } else {
                    data[key] = (u.decision == TrustDecision::kTrusted);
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
  const ProjectTrustStore store{options.config_dir};
  const auto deny = [&](const std::string& path, const pike::Error& error) {
    result.state = "untrusted";
    result.diagnostics.push_back({.severity = DiagnosticSeverity::kError,
                                  .scope = "trust",
                                  .path = path,
                                  .message = error.message});
    return result;
  };
  const auto dirs = workspace::Directories(ResolvePath(options.cwd));
  if (!dirs) return deny(options.cwd, dirs.error());
  const auto& cwd = dirs->front().path;
  const auto data =
      stores_detail::LockedJsonFileStore(store.path(),
                                         stores_detail::kTrustStoreOpts)
          .ReadSnapshot(stores_detail::TrustMap{}, [&](pike::json::View root) {
            return stores_detail::DecodeTrustMap(store.path(), root);
          });
  if (!data) return deny(store.path(), data.error());
  const auto saved = stores_detail::NearestDecision(*data, cwd);
  if (saved) {
    result.saved_decision =
        saved->decision ? TrustDecision::kTrusted : TrustDecision::kUntrusted;
    result.matched_trust_path = saved->path;
  }

  auto append_continuous = [&](bool grant_cwd) {
    for (std::size_t i = 0; i < dirs->size(); ++i) {
      if (i > 0 || !grant_cwd) {
        const auto decision =
            stores_detail::NearestDecision(*data, (*dirs)[i].path);
        if (!decision || !decision->decision) break;
      }
      result.project_dirs.push_back((*dirs)[i]);
    }
  };
  if (options.trust_override.has_value()) {
    if (*options.trust_override) append_continuous(true);
  } else if (saved) {
    append_continuous(false);
  }
  result.trusted = !result.project_dirs.empty();
  if (options.trust_override || saved ||
      options.default_project_trust == DefaultProjectTrust::kNever) {
    result.state = result.trusted ? "trusted" : "untrusted";
  }
  // Only an undecided workspace needs a resource inventory for the prompt.
  if (result.trusted || (!options.trust_override && !saved)) {
    result.detected_local_resources = stores_detail::DetectResources(
        result.trusted ? result.project_dirs : *dirs);
    result.has_trust_requiring_resources =
        !result.detected_local_resources.empty();
  }
  if (result.state != "undecided" || !result.has_trust_requiring_resources ||
      !options.has_ui || !options.prompt)
    return result;

  const auto prompt = options.prompt;
  const auto config_dir = options.config_dir;
  const auto selected = prompt(cwd, GetProjectTrustOptions(cwd, true));
  if (!selected) return result;
  if (!selected->updates.empty()) {
    if (const auto status = store.SetMany(selected->updates); !status) {
      return deny(store.path(), status.error());
    }
    const auto resolved =
        ResolveProjectTrust({.cwd = cwd, .config_dir = config_dir});
    return resolved;
  }
  append_continuous(true);
  result.trusted = !result.project_dirs.empty();
  result.state = result.trusted ? "trusted" : "untrusted";
  return result;
}

// ---- Provider Credential Store ----

namespace stores_detail {

std::int64_t CurrentUnixSeconds() noexcept {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

pike::Result<CredentialMap> LoadCredentialsUnlocked(
    const std::string& credentials_path) {
  if (credentials_path.empty()) return CredentialMap{};
  auto raw =
      pike::ReadSecureRegularFile(credentials_path, kCredStoreOpts.label);
  if (!raw.has_value()) {
    if (raw.error().code == pike::ErrorCode::kNotFound) return CredentialMap{};
    return std::unexpected(std::move(raw).error());
  }
  const std::string content = StripUtf8Bom(*raw);
  if (pike::TrimAscii(content).empty()) return CredentialMap{};
  auto parsed = pike::json::ParseDoc(content);
  if (!parsed.has_value()) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      "failed to parse " + std::string{kCredStoreOpts.label} +
                          " '" + credentials_path +
                          "': " + parsed.error().message);
  }
  return DecodeCredentials(credentials_path, parsed->Root());
}

pike::Status WriteCredentialsUnlocked(const std::string& credentials_path,
                                      const CredentialMap& providers) {
  std::string json = EncodeCredentials(providers);
  if (json.empty()) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "failed to serialize " +
                          std::string{kCredStoreOpts.label} + " " +
                          credentials_path);
  }
  json.push_back('\n');
  return pike::WriteFileAtomically(credentials_path, json,
                                   {.mode = mode_t{0600},
                                    .enforce_mode = true,
                                    .create_parent_dirs = false,
                                    .fsync = true,
                                    .label = kCredStoreOpts.label});
}

pike::Status ValidateCredentialForWrite(std::string_view provider_name,
                                        const ProviderCredential& cred) {
  if (provider_name.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot write provider credential: provider_name is empty");
  }
  if (cred.IsOAuth()) {
    if (cred.access_token.empty()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "cannot write OAuth provider credential: access_token is empty");
    }
    return pike::Ok();
  }
  if (cred.api_key.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot write provider credential: api_key is empty");
  }
  return pike::Ok();
}

ProviderCredential NormalizeCredentialForWrite(ProviderCredential cred) {
  if (cred.IsOAuth()) {
    cred.auth_type = "oauth";
    cred.api_key.clear();
  } else {
    cred.auth_type = "api_key";
    cred.access_token.clear();
    cred.refresh_token.clear();
    cred.expires_at_unix_sec = 0;
    cred.token_endpoint.clear();
    cred.client_id.clear();
    cred.scope.clear();
    cred.account_id.clear();
    cred.is_subscription = false;
  }
  if (cred.updated_at_unix_sec <= 0) {
    cred.updated_at_unix_sec = CurrentUnixSeconds();
  }
  return cred;
}

// ---- Config Value Resolution (`$VAR` / `${VAR}` / `!command`) ----

std::unordered_map<std::string, std::optional<std::string>>&
CommandValueCache() {
  static std::unordered_map<std::string, std::optional<std::string>> cache;
  return cache;
}

bool IsEnvStartChar(char c) noexcept {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

bool IsEnvContChar(char c) noexcept {
  return IsEnvStartChar(c) || (c >= '0' && c <= '9');
}

bool IsValidEnvName(std::string_view name) noexcept {
  if (name.empty() || !IsEnvStartChar(name.front())) return false;
  for (std::size_t i = 1; i < name.size(); ++i) {
    if (!IsEnvContChar(name[i])) return false;
  }
  return true;
}

std::optional<std::string> ReadEnvNonEmpty(std::string_view name) {
  const std::string key{name};
  const char* val = std::getenv(key.c_str());
  if (val == nullptr || val[0] == '\0') return std::nullopt;
  return std::string{val};
}

pike::Task<std::optional<std::string>> ExecuteSecretCommandAsync(
    pike::EventLoop& loop, std::string command, pike::CancelToken token) {
  if (pike::TrimAscii(command).empty() || token.IsCancelled()) {
    co_return std::nullopt;
  }
  struct ExecState {
    pike::ProcDriver procs;
    pike::OpId op{0};
    bool done{false};
    explicit ExecState(pike::EventLoop& lp) : procs(lp) {}
  };
  auto st = std::make_shared<ExecState>(loop);
  auto outcome =
      co_await pike::AwaitAsyncOp<std::optional<pike::ProcDriver::Outcome>>(
          [st, command = std::move(command)](
              auto on_complete) mutable -> pike::AsyncOp {
            const std::vector<std::string> argv = {"/bin/sh", "-c", command};
            constexpr auto kCommandTimeout = std::chrono::seconds{10};
            auto spawned = st->procs.Spawn(
                argv,
                {.max_output_bytes = std::size_t{64} * 1024U,
                 .retain_output = true,
                 .deadline = pike::EventLoop::Now() + kCommandTimeout,
                 .termination_grace = pike::ProcDriver::kShortHelperGrace},
                {},
                [st, on_complete](
                    pike::OpId, const pike::ProcDriver::Outcome& out) mutable {
                  if (st->done) return;
                  st->done = true;
                  st->op = 0;
                  on_complete(std::optional<pike::ProcDriver::Outcome>{out});
                });
            if (!spawned.has_value()) {
              st->done = true;
              on_complete(std::optional<pike::ProcDriver::Outcome>{});
              return {};
            }
            st->op = *spawned;
            return {.op = *spawned, .cancel = [st, on_complete]() mutable {
                      if (st->done) return;
                      st->done = true;
                      if (const pike::OpId active = std::exchange(st->op, 0);
                          active != 0) {
                        (void)st->procs.Cancel(active);
                      }
                      on_complete(std::optional<pike::ProcDriver::Outcome>{});
                    }};
          },
          []() -> std::optional<pike::ProcDriver::Outcome> {
            return std::nullopt;
          },
          std::move(token));
  if (!outcome.has_value() ||
      outcome->reason != pike::ProcDriver::ExitReason::kExited ||
      outcome->exit_code != 0) {
    co_return std::nullopt;
  }
  const std::string_view trimmed = pike::TrimAscii(outcome->stdout_data);
  if (trimmed.empty()) co_return std::nullopt;
  co_return std::string{trimmed};
}

std::optional<std::string> ResolveTemplateValue(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (std::size_t i = 0; i < raw.size();) {
    const std::size_t dollar = raw.find('$', i);
    if (dollar == std::string_view::npos) {
      out.append(raw.substr(i));
      break;
    }
    out.append(raw.substr(i, dollar - i));
    if (dollar + 1 >= raw.size()) {
      out.push_back('$');
      break;
    }
    const char next = raw[dollar + 1];
    if (next == '$' || next == '!') {
      out.push_back(next);
      i = dollar + 2;
      continue;
    }
    if (next == '{') {
      const std::size_t close = raw.find('}', dollar + 2);
      if (close == std::string_view::npos) {
        out.push_back('$');
        i = dollar + 1;
        continue;
      }
      const std::string_view name =
          raw.substr(dollar + 2, close - (dollar + 2));
      if (IsValidEnvName(name)) {
        auto val = ReadEnvNonEmpty(name);
        if (!val.has_value()) return std::nullopt;
        out.append(*val);
      } else {
        out.append(raw.substr(dollar, close - dollar + 1));
      }
      i = close + 1;
      continue;
    }
    if (IsEnvStartChar(next)) {
      std::size_t end = dollar + 2;
      while (end < raw.size() && IsEnvContChar(raw[end])) ++end;
      const std::string_view name = raw.substr(dollar + 1, end - (dollar + 1));
      auto val = ReadEnvNonEmpty(name);
      if (!val.has_value()) return std::nullopt;
      out.append(*val);
      i = end;
      continue;
    }
    out.push_back('$');
    i = dollar + 1;
  }
  return out;
}

}  // namespace stores_detail

pike::Result<std::map<std::string, ProviderCredential>>
LockedCredentialStore::LoadAll() const {
  if (!lock_.Held() || credentials_path_.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "locked provider credential store is not active");
  }
  return stores_detail::LoadCredentialsUnlocked(credentials_path_);
}

pike::Result<std::optional<ProviderCredential>> LockedCredentialStore::Get(
    std::string_view provider_name) const {
  PIKE_ASSIGN_OR_RETURN(const auto all, LoadAll());
  if (provider_name.empty()) return std::optional<ProviderCredential>{};
  const auto it = all.find(std::string{provider_name});
  return it == all.end() ? std::optional<ProviderCredential>{}
                         : std::optional<ProviderCredential>{it->second};
}

pike::Status LockedCredentialStore::SetCredential(
    std::string_view provider_name, ProviderCredential credential) const {
  if (!lock_.Held() || credentials_path_.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "locked provider credential store is not active");
  }
  PIKE_TRY(
      stores_detail::ValidateCredentialForWrite(provider_name, credential));
  PIKE_ASSIGN_OR_RETURN(auto providers, stores_detail::LoadCredentialsUnlocked(
                                            credentials_path_));
  providers[std::string{provider_name}] =
      stores_detail::NormalizeCredentialForWrite(std::move(credential));
  return stores_detail::WriteCredentialsUnlocked(credentials_path_, providers);
}

ProviderCredentialStore::ProviderCredentialStore(std::string_view data_dir)
    : credentials_path_(data_dir.empty() ? std::string{}
                                         : ProviderCredentialsPath(data_dir)) {}

pike::Result<std::map<std::string, ProviderCredential>>
ProviderCredentialStore::LoadAll() const {
  return stores_detail::LockedJsonFileStore(credentials_path_,
                                            stores_detail::kCredStoreOpts)
      .Read(stores_detail::CredentialMap{}, [this](pike::json::View root) {
        return stores_detail::DecodeCredentials(credentials_path_, root);
      });
}

pike::Result<std::optional<ProviderCredential>> ProviderCredentialStore::Get(
    std::string_view provider_name) const {
  PIKE_ASSIGN_OR_RETURN(const auto all, LoadAll());
  if (provider_name.empty()) return std::optional<ProviderCredential>{};
  const auto it = all.find(std::string{provider_name});
  return it == all.end() ? std::optional<ProviderCredential>{}
                         : std::optional<ProviderCredential>{it->second};
}

pike::Result<bool> ProviderCredentialStore::Has(
    std::string_view provider_name) const {
  PIKE_ASSIGN_OR_RETURN(const auto cred, Get(provider_name));
  return cred.has_value() && cred->HasToken();
}

pike::Result<LockedCredentialStore>
ProviderCredentialStore::AcquireExclusiveLock() const {
  if (credentials_path_.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot lock provider credentials: data_dir is empty");
  }
  const pike::Status check = pike::VerifySecureRegularFile(
      credentials_path_, stores_detail::kCredStoreOpts.label);
  if (!check.has_value() && check.error().code != pike::ErrorCode::kNotFound) {
    return std::unexpected(check.error());
  }
  if (const std::string parent = pike::DirectoryOfPath(credentials_path_);
      !parent.empty() && parent != ".") {
    PIKE_TRY(pike::MakeDirectories(parent, mode_t{0700},
                                   /*enforce_mode=*/true,
                                   stores_detail::kCredStoreOpts.dir_label));
  }
  PIKE_ASSIGN_OR_RETURN(
      auto lock, pike::AdvisoryFileLock::Acquire(
                     credentials_path_ + ".lock",
                     {.exclusive = true,
                      .no_follow = true,
                      .enforce_mode_0600 = true,
                      .label = stores_detail::kCredStoreOpts.lock_label}));
  return LockedCredentialStore{credentials_path_, std::move(lock)};
}

pike::Result<std::optional<ProviderCredential>>
ProviderCredentialStore::UpdateCredential(
    std::string_view provider_name, const MutateCredentialFn& mutate) const {
  if (credentials_path_.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot update provider credentials: data_dir is empty");
  }
  if (provider_name.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot update provider credential: provider_name is empty");
  }
  if (!mutate) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot update provider credential: mutate callback is "
                      "empty");
  }
  PIKE_ASSIGN_OR_RETURN(auto locked, AcquireExclusiveLock());
  PIKE_ASSIGN_OR_RETURN(auto providers, locked.LoadAll());
  const std::string key{provider_name};
  const auto it = providers.find(key);
  const std::optional<ProviderCredential> current =
      it == providers.end() ? std::optional<ProviderCredential>{}
                            : std::optional<ProviderCredential>{it->second};
  PIKE_ASSIGN_OR_RETURN(auto updated, mutate(current));
  if (!updated.has_value()) return current;
  PIKE_TRY(stores_detail::ValidateCredentialForWrite(provider_name, *updated));
  ProviderCredential normalized =
      stores_detail::NormalizeCredentialForWrite(std::move(*updated));
  providers[key] = normalized;
  PIKE_TRY(
      stores_detail::WriteCredentialsUnlocked(credentials_path_, providers));
  return std::optional<ProviderCredential>{std::move(normalized)};
}

pike::Result<ProviderCredential> ProviderCredentialStore::RefreshWithLock(
    std::string_view provider_name, std::int64_t now_unix_sec,
    std::int64_t min_validity_sec, const RefreshOAuthFn& refresh_fn) const {
  if (!refresh_fn) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot refresh provider credential: refresh callback is empty");
  }
  const std::int64_t now =
      now_unix_sec > 0 ? now_unix_sec : stores_detail::CurrentUnixSeconds();
  PIKE_ASSIGN_OR_RETURN(
      auto updated,
      UpdateCredential(
          provider_name,
          [&](const std::optional<ProviderCredential>& current)
              -> pike::Result<std::optional<ProviderCredential>> {
            if (!current.has_value()) {
              return pike::Fail(pike::ErrorCode::kNotFound,
                                "no stored credential found for provider '" +
                                    std::string{provider_name} + "'");
            }
            if (!current->IsOAuth()) {
              return pike::Fail(pike::ErrorCode::kInvalidArgument,
                                "provider '" + std::string{provider_name} +
                                    "' is not configured with OAuth");
            }
            if (!current->NeedsRefresh(now, min_validity_sec)) {
              return std::optional<ProviderCredential>{};
            }
            PIKE_ASSIGN_OR_RETURN(auto refreshed, refresh_fn(*current));
            refreshed.auth_type = "oauth";
            if (refreshed.refresh_token.empty()) {
              refreshed.refresh_token = current->refresh_token;
            }
            if (refreshed.token_endpoint.empty()) {
              refreshed.token_endpoint = current->token_endpoint;
            }
            if (refreshed.client_id.empty()) {
              refreshed.client_id = current->client_id;
            }
            if (refreshed.scope.empty()) {
              refreshed.scope = current->scope;
            }
            if (refreshed.account_id.empty()) {
              refreshed.account_id = current->account_id;
            }
            if (!refreshed.is_subscription) {
              refreshed.is_subscription = current->is_subscription;
            }
            refreshed.updated_at_unix_sec = now;
            return std::optional<ProviderCredential>{std::move(refreshed)};
          }));
  if (!updated.has_value()) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "no stored OAuth credential found for provider '" +
                          std::string{provider_name} + "'");
  }
  return std::move(*updated);
}

pike::Status ProviderCredentialStore::Set(std::string_view provider_name,
                                          std::string_view api_key) const {
  if (credentials_path_.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot write provider credentials: data_dir is empty");
  }
  if (provider_name.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot write provider credential: provider_name is empty");
  }
  if (api_key.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot write provider credential: api_key is empty");
  }
  PIKE_ASSIGN_OR_RETURN(
      const auto saved,
      UpdateCredential(
          provider_name,
          [api_key](const std::optional<ProviderCredential>&)
              -> pike::Result<std::optional<ProviderCredential>> {
            return std::optional<ProviderCredential>{ProviderCredential{
                .auth_type = "api_key",
                .api_key = std::string{api_key},
                .updated_at_unix_sec = stores_detail::CurrentUnixSeconds(),
            }};
          }));
  (void)saved;
  return pike::Ok();
}

pike::Status ProviderCredentialStore::SetOAuth(
    std::string_view provider_name, ProviderCredential credential) const {
  if (credentials_path_.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot write provider credentials: data_dir is empty");
  }
  if (provider_name.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot write provider credential: provider_name is empty");
  }
  if (credential.access_token.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot write OAuth provider credential: access_token is empty");
  }
  credential.auth_type = "oauth";
  credential.api_key.clear();
  if (credential.updated_at_unix_sec <= 0) {
    credential.updated_at_unix_sec = stores_detail::CurrentUnixSeconds();
  }
  PIKE_ASSIGN_OR_RETURN(
      const auto saved,
      UpdateCredential(provider_name,
                       [cred = std::move(credential)](
                           const std::optional<ProviderCredential>&)
                           -> pike::Result<std::optional<ProviderCredential>> {
                         return std::optional<ProviderCredential>{cred};
                       }));
  (void)saved;
  return pike::Ok();
}

pike::Result<bool> ProviderCredentialStore::Remove(
    std::string_view provider_name) const {
  if (credentials_path_.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot remove provider credential: data_dir is empty");
  }
  if (provider_name.empty()) return false;
  return stores_detail::LockedJsonFileStore(credentials_path_,
                                            stores_detail::kCredStoreOpts)
      .Update(
          stores_detail::CredentialMap{}, /*skip_if_missing=*/true,
          [this](pike::json::View root) {
            return stores_detail::DecodeCredentials(credentials_path_, root);
          },
          stores_detail::EncodeCredentials,
          [&](stores_detail::CredentialMap& providers) -> pike::Result<bool> {
            return providers.erase(std::string{provider_name}) > 0;
          });
}

bool LookupCachedConfigCommand(std::string_view raw_value,
                               std::optional<std::string>& cached_out) {
  if (raw_value.empty() || raw_value.front() != '!') return false;
  const auto& cache = stores_detail::CommandValueCache();
  if (const auto it = cache.find(std::string{raw_value}); it != cache.end()) {
    cached_out = it->second;
    return true;
  }
  return false;
}

std::optional<std::string> ResolveConfigValue(std::string_view raw_value) {
  if (raw_value.empty()) return std::string{};
  if (raw_value.front() == '!') {
    std::optional<std::string> cached;
    if (LookupCachedConfigCommand(raw_value, cached)) return cached;
    return std::nullopt;
  }
  return stores_detail::ResolveTemplateValue(raw_value);
}

pike::Task<std::optional<std::string>> ResolveConfigValueAsync(
    pike::EventLoop& loop, std::string raw_value, pike::CancelToken token) {
  if (raw_value.empty()) co_return std::string{};
  if (raw_value.front() != '!') {
    co_return stores_detail::ResolveTemplateValue(raw_value);
  }
  std::optional<std::string> cached;
  if (LookupCachedConfigCommand(raw_value, cached)) co_return cached;
  auto resolved = co_await stores_detail::ExecuteSecretCommandAsync(
      loop, raw_value.substr(1), token);
  if (!token.IsCancelled()) {
    stores_detail::CommandValueCache().emplace(raw_value, resolved);
  }
  co_return resolved;
}

std::map<std::string, std::string> ResolveConfigHeaders(
    const std::map<std::string, std::string>& headers) {
  std::map<std::string, std::string> out;
  for (const auto& [k, v] : headers) {
    if (auto resolved = ResolveConfigValue(v);
        resolved.has_value() && !resolved->empty()) {
      out.emplace(k, std::move(*resolved));
    }
  }
  return out;
}

void ClearConfigValueCache() noexcept {
  stores_detail::CommandValueCache().clear();
}

}  // namespace pike::config
