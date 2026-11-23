#pragma once

#include "pike/ai/MagpieGateway.hpp"

#include <optional>
#include <span>
#include <string>
#include <vector>

namespace pike::ai::detail {

[[nodiscard]] std::string StripTrailingSlashes(std::string value);

[[nodiscard]] Result<std::optional<CacheRetention>>
ResolveCacheRetentionFromEnv();

[[nodiscard]] const ModelInfo* FirstChatOrAnyModel(
    std::span<const ModelInfo> models) noexcept;

[[nodiscard]] Result<std::vector<ModelInfo>> ValidateGatewayModelList(
    const std::vector<ModelInfo>& models);

}  // namespace pike::ai::detail
