#pragma once

#include "CodemodeProtocol.hpp"
#include "pike/support/Json.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pike::tools::codemode {

inline constexpr std::size_t kMaxStoreKeys = 1024U;
inline constexpr std::size_t kMaxTouchedStoreKeys = 2048U;
inline constexpr std::string_view kOverflowStoreKey = "_overflow";

[[nodiscard]] bool ValidStoreKey(std::string_view key);
[[nodiscard]] bool ValidStoreValue(std::string_view value);
[[nodiscard]] bool ValidStoreJson(pike::json::View value, std::string_view raw);
[[nodiscard]] bool ValidStoreWrites(
    const std::map<std::string, std::string>& initial,
    const std::map<std::string, std::optional<std::string>>& writes);
[[nodiscard]] bool UniqueFields(pike::json::View object);
[[nodiscard]] std::string_view PendingToolNamespace(
    std::string_view name, std::span<const std::string> pending);
// Text, console and return values share one budget. Images have separate caps.
struct WorkerOutputBudget {
  std::uint64_t bytes{kDefaultWorkerMaxOutputChars};
  std::uint64_t items{kDefaultWorkerMaxOutputItems};
  std::size_t image_bytes{std::size_t{24} * 1024U * 1024U};
  std::size_t images{20U};

  [[nodiscard]] bool TakeText(std::size_t size) noexcept;
  [[nodiscard]] bool TakeImage(std::size_t size) noexcept;
  [[nodiscard]] bool Accept(const WorkerOutputWire& output);
};

[[nodiscard]] bool AdvertisedTool(std::string_view name,
                                  std::span<const CallableToolEntryWire> tools);
[[nodiscard]] bool ValidDiscovery(const WorkerDiscoverWire& request);
[[nodiscard]] std::optional<std::string> PendingDiscoveryNamespace(
    const WorkerDiscoverWire& request, std::span<const std::string> pending);
[[nodiscard]] bool ValidCompletion(
    const WorkerCompleteWire& completion,
    const std::map<std::string, std::string>& initial);
[[nodiscard]] bool ValidWorkerStop(ScriptStop stop) noexcept;

}  // namespace pike::tools::codemode
