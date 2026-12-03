#pragma once

#include "pike/ai/ModelRuntime.hpp"
#include "pike/support/Result.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai::detail {

struct ResolvedDiskDirs {
  std::string cwd{};
  std::string config_dir{};
  std::string data_dir{};
  std::string state_dir{};
};

struct LoadedDiskState {
  RuntimeConfig runtime_config{};
  std::vector<std::string> settings_diagnostics{};
  std::string api_key_override_target{};
  bool use_env_mock{false};
};

[[nodiscard]] bool IsOfflineEnv() noexcept;

[[nodiscard]] pike::Result<ResolvedDiskDirs> ResolveDiskDirs(
    const OpenOptions& options);

[[nodiscard]] pike::Result<LoadedDiskState> LoadDiskRuntimeState(
    const ResolvedDiskDirs& dirs, const OpenOptions& options,
    std::string_view sticky_api_key_target = {});

[[nodiscard]] pike::Result<AddProviderResult> PersistAddProvider(
    const ResolvedDiskDirs& dirs, const AddProviderRequest& request);

[[nodiscard]] pike::Result<std::string> PersistLoginProvider(
    const ResolvedDiskDirs& dirs, std::optional<bool> project_trusted,
    std::string_view name, std::string_view api_key);

[[nodiscard]] pike::Result<bool> PersistLogoutProvider(
    const ResolvedDiskDirs& dirs, std::string_view name);

[[nodiscard]] pike::Result<RemoveProviderResult> PersistRemoveProvider(
    const ResolvedDiskDirs& dirs, std::string_view name);

}  // namespace pike::ai::detail
