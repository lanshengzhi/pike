#pragma once

#include "CodemodeProtocol.hpp"
#include "pike/support/Json.hpp"

#include <cstddef>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pike::tools::codemode {

inline constexpr std::size_t kMaxStoreKeys = 1024U;
inline constexpr std::size_t kMaxTouchedStoreKeys = 2048U;

[[nodiscard]] bool ValidStoreKey(std::string_view key);
[[nodiscard]] bool ValidStoreValue(std::string_view value);
[[nodiscard]] bool ValidStoreWrites(
    const std::map<std::string, std::string>& initial,
    const std::map<std::string, std::optional<std::string>>& writes);
[[nodiscard]] bool UniqueFields(pike::json::View object);
[[nodiscard]] bool ValidOutput(const WorkerOutputWire& output);
[[nodiscard]] bool ValidToolRequest(
    const WorkerToolCallWire& request,
    std::span<const CallableToolEntryWire> tools,
    std::span<const std::string> pending_namespaces);
[[nodiscard]] bool ValidDiscovery(const WorkerDiscoverWire& request);
[[nodiscard]] bool ValidCompletion(
    const WorkerCompleteWire& completion,
    const std::map<std::string, std::string>& initial);
[[nodiscard]] bool ValidWorkerStop(ScriptStop stop) noexcept;

}  // namespace pike::tools::codemode
