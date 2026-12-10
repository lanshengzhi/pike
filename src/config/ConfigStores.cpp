#include "pike/config/AgentPaths.hpp"
#include "pike/config/Frontmatter.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/support/FileLock.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <system_error>
#include <tuple>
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
      std::error_code ec;
      if (!std::filesystem::exists(std::filesystem::path{path_}, ec)) {
        return std::optional<pike::json::Doc>{std::nullopt};
      }
      auto raw = pike::ReadFileToString(path_);
      if (!raw.has_value()) {
        return pike::Fail(pike::ErrorCode::kIoError,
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
        Field("api_key", &T::api_key),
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
    {"config.json", "mcp.json", "skills", "prompts", "themes", "SYSTEM.md",
     "APPEND_SYSTEM.md"});

constexpr LockedJsonStoreOptions kTrustStoreOpts{
    .label = "trust store",
    .lock_label = "trust lock",
    .dir_label = "trust store directory",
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

std::vector<std::string> DetectTrustRequiringProjectResources(
    std::string_view cwd) {
  namespace fs = std::filesystem;
  std::vector<std::string> detected;
  const std::string user_agents = CanonicalizePath(UserAgentsSkillsDir());
  std::string current = stores_detail::NormalizeCwd(cwd);
  const std::string root_cwd = current;
  std::error_code ec;
  const std::string config_dir = ProjectConfigDir(current);
  for (std::string_view entry : stores_detail::kTrustResources) {
    ec.clear();
    if (fs::exists(fs::path{config_dir} / entry, ec) && !ec) {
      detected.push_back(".pike/" + std::string{entry});
    }
  }
  while (true) {
    const std::string agents_skills =
        CanonicalizePath(ResolvePath(".agents/skills", current));
    ec.clear();
    if ((user_agents.empty() || agents_skills != user_agents) &&
        fs::exists(fs::path{agents_skills}, ec) && !ec) {
      detected.push_back(current == root_cwd ? std::string{".agents/skills"}
                                             : agents_skills);
    }
    const std::string parent = stores_detail::ParentDir(current);
    if (parent == current) break;
    current = parent;
  }
  return detected;
}

bool HasTrustRequiringProjectResources(std::string_view cwd) {
  return !DetectTrustRequiringProjectResources(cwd).empty();
}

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
      const auto data,
      stores_detail::LockedJsonFileStore(trust_path_,
                                         stores_detail::kTrustStoreOpts)
          .Read(stores_detail::TrustMap{}, [this](pike::json::View root) {
            return stores_detail::DecodeTrustMap(trust_path_, root);
          }));
  std::string current = stores_detail::NormalizeCwd(cwd);
  while (true) {
    if (const auto it = data.find(current); it != data.end()) {
      if (const std::optional<bool>& dec = it->second; dec.has_value()) {
        return ProjectTrustEntry{.path = it->first, .decision = *dec};
      }
    }
    const std::string parent = stores_detail::ParentDir(current);
    if (parent == current) return std::nullopt;
    current = parent;
  }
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
  result.detected_local_resources =
      DetectTrustRequiringProjectResources(options.cwd);
  result.has_trust_requiring_resources =
      !result.detected_local_resources.empty();

  const ProjectTrustStore store{options.config_dir};
  if (auto entry = store.GetEntry(options.cwd); !entry.has_value()) {
    result.diagnostics.push_back({.severity = DiagnosticSeverity::kError,
                                  .scope = "trust",
                                  .path = store.path(),
                                  .message = entry.error().message});
  } else {
    // Bind locals so the guard and the dereference name the same object:
    // clang-tidy-19's bugprone-unchecked-optional-access cannot track nested
    // optional<optional<T>> indirection through (*entry)->.
    const auto& saved_opt = *entry;
    if (saved_opt.has_value()) {
      const auto& saved = *saved_opt;
      result.saved_decision =
          saved.decision ? TrustDecision::kTrusted : TrustDecision::kUntrusted;
      result.matched_trust_path = saved.path;
    }
  }

  auto state_for = [](bool trusted_flag) -> std::string {
    return trusted_flag ? "trusted" : "untrusted";
  };

  if (options.trust_override.has_value()) {
    result.trusted = *options.trust_override;
    result.state = state_for(result.trusted);
    return result;
  }
  if (!result.has_trust_requiring_resources) {
    result.trusted = (result.saved_decision != TrustDecision::kUntrusted);
    const bool explicit_trusted =
        result.saved_decision == TrustDecision::kTrusted ||
        (result.saved_decision == TrustDecision::kUndecided &&
         options.default_project_trust == DefaultProjectTrust::kAlways);
    const bool explicit_untrusted =
        result.saved_decision == TrustDecision::kUntrusted ||
        (result.saved_decision == TrustDecision::kUndecided &&
         options.default_project_trust == DefaultProjectTrust::kNever);
    if (explicit_trusted) {
      result.state = "trusted";
    } else if (explicit_untrusted) {
      result.state = "untrusted";
    } else {
      result.state = "undecided";
    }
    return result;
  }
  if (result.saved_decision != TrustDecision::kUndecided) {
    result.trusted = (result.saved_decision == TrustDecision::kTrusted);
    result.state = state_for(result.trusted);
    return result;
  }
  if (options.default_project_trust != DefaultProjectTrust::kAsk) {
    result.trusted =
        (options.default_project_trust == DefaultProjectTrust::kAlways);
    result.state = state_for(result.trusted);
    return result;
  }
  if (!options.has_ui || !options.prompt) {
    result.trusted = false;
    result.state = "undecided";
    return result;
  }

  const auto selected =
      options.prompt(options.cwd, GetProjectTrustOptions(options.cwd, true));
  if (!selected.has_value()) {
    result.trusted = false;
    result.state = "undecided";
    return result;
  }
  if (!selected->updates.empty()) {
    if (const auto saved = store.SetMany(selected->updates);
        !saved.has_value()) {
      result.diagnostics.push_back({.severity = DiagnosticSeverity::kError,
                                    .scope = "trust",
                                    .path = store.path(),
                                    .message = saved.error().message});
    } else {
      result.saved_decision = selected->trusted ? TrustDecision::kTrusted
                                                : TrustDecision::kUntrusted;
      result.matched_trust_path = selected->saved_path.value_or(
          stores_detail::NormalizeCwd(options.cwd));
    }
  }
  result.trusted = selected->trusted;
  result.state = state_for(result.trusted);
  return result;
}

// ---- Provider Credential Store ----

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
  return cred.has_value() && !cred->api_key.empty();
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
      const bool updated,
      stores_detail::LockedJsonFileStore(credentials_path_,
                                         stores_detail::kCredStoreOpts)
          .Update(
              stores_detail::CredentialMap{}, /*skip_if_missing=*/false,
              [this](pike::json::View root) {
                return stores_detail::DecodeCredentials(credentials_path_,
                                                        root);
              },
              stores_detail::EncodeCredentials,
              [&](stores_detail::CredentialMap& providers)
                  -> pike::Result<bool> {
                providers[std::string{provider_name}] = {
                    .api_key = std::string{api_key},
                    .updated_at_unix_sec =
                        std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count(),
                };
                return true;
              }));
  (void)updated;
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

}  // namespace pike::config
