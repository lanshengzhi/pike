#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace pike::frontend {

// Compact single-line NDJSON codec for `ReadModelEvent` (`pike exec --json`)
// and native `DaemonServer` <-> `UnixSocketSessionChannel` protocol frames.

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

struct DaemonClientDetach {};

using DaemonClientFrame =
    std::variant<DaemonClientAttach, DaemonClientCommand, DaemonClientDetach>;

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
};

struct DaemonServerAck {
  std::uint64_t req_id{0};
  bool ok{true};
  std::string error_code{};
  std::string error_message{};
};

struct DaemonServerEvent {
  pike::session::ReadModelEvent event{};
};

using DaemonServerFrame =
    std::variant<DaemonServerAttached, DaemonServerAck, DaemonServerEvent>;

[[nodiscard]] std::string SerializeDaemonServerFrame(
    const DaemonServerFrame& frame);
[[nodiscard]] pike::Result<DaemonServerFrame> ParseDaemonServerFrame(
    std::string_view json);

// Returns true when a trimmed JSON line begins a native Pike SessionChannel
// frame (`{"pike_channel":...}`) rather than a JSON-RPC 2.0 ACP message.
[[nodiscard]] bool IsNativeChannelFirstLine(std::string_view json);

}  // namespace pike::frontend
