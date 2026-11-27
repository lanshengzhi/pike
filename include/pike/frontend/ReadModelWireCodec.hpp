#pragma once

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace pike::frontend {

// Maximum inbound single-line NDJSON frame size (32 MiB) enforced across
// `DaemonServer`, `SessionChannel::ConnectUnixSocket`, and `RunAcpStdio`.
inline constexpr std::size_t kMaxDaemonFrameBytes =
    std::size_t{32} * 1024U * 1024U;

// Compact single-line NDJSON codec for `ReadModelEvent` (`pike exec --json`)
// and native `DaemonServer` <-> remote `SessionChannel` protocol frames.

[[nodiscard]] std::string SerializeReadModelEventJson(
    const pike::session::ReadModelEvent& event);
[[nodiscard]] pike::Result<pike::session::ReadModelEvent>
ParseReadModelEventJson(std::string_view json);

[[nodiscard]] std::string SerializeSessionCommandJson(
    const pike::session::SessionCommand& command);
[[nodiscard]] pike::Result<pike::session::SessionCommand>
ParseSessionCommandJson(std::string_view json);

struct DaemonClientAttach {
  pike::session::SessionOpenSpec spec{};
};

struct DaemonClientCommand {
  std::uint64_t req_id{0};
  pike::session::SessionCommand command{};
};

struct DaemonClientRefreshModels {
  std::uint64_t req_id{0};
};

struct DaemonClientReloadProviders {
  std::uint64_t req_id{0};
  bool refresh_catalog{false};
};

struct DaemonClientDetach {};

using DaemonClientFrame =
    std::variant<DaemonClientAttach, DaemonClientCommand,
                 DaemonClientRefreshModels, DaemonClientReloadProviders,
                 DaemonClientDetach>;

[[nodiscard]] std::string SerializeDaemonClientFrame(
    const DaemonClientFrame& frame);
[[nodiscard]] pike::Result<DaemonClientFrame> ParseDaemonClientFrame(
    std::string_view json);

struct DaemonServerAttached {
  bool ok{true};
  std::string error_code{};
  std::string error_message{};
  pike::session::ReadModelBase snapshot{};
  std::vector<pike::ai::ModelInfo> available_models{};
  std::vector<std::string> active_tools{};
  std::vector<pike::ai::ProviderStatus> provider_statuses{};
};

struct DaemonServerAck {
  std::uint64_t req_id{0};
  bool ok{true};
  std::string error_code{};
  std::string error_message{};
  std::optional<std::vector<std::string>> active_tools{};
};

struct DaemonServerEvent {
  pike::session::ReadModelEvent event{};
  std::optional<std::vector<std::string>> active_tools{};
};

struct DaemonServerModelsRefreshed {
  std::uint64_t req_id{0};
  bool ok{true};
  std::string error_code{};
  std::string error_message{};
  std::vector<pike::ai::ModelInfo> available_models{};
};

struct DaemonServerProvidersReloaded {
  std::uint64_t req_id{0};
  bool ok{true};
  std::string error_code{};
  std::string error_message{};
  std::vector<pike::ai::ModelInfo> available_models{};
  std::vector<pike::ai::ProviderStatus> provider_statuses{};
};

using DaemonServerFrame =
    std::variant<DaemonServerAttached, DaemonServerAck, DaemonServerEvent,
                 DaemonServerModelsRefreshed, DaemonServerProvidersReloaded>;

[[nodiscard]] std::string SerializeDaemonServerFrame(
    const DaemonServerFrame& frame);
[[nodiscard]] pike::Result<DaemonServerFrame> ParseDaemonServerFrame(
    std::string_view json);

// Returns true when a trimmed JSON line begins a native Pike SessionChannel
// frame (`{"pike_channel":...}`) rather than a JSON-RPC 2.0 ACP message.
[[nodiscard]] bool IsNativeChannelFirstLine(std::string_view json);

}  // namespace pike::frontend
