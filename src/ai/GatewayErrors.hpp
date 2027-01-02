#pragma once

#include "pike/support/HttpClient.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <span>
#include <string_view>

namespace pike::ai::proto_detail {

std::uint64_t ParseRetryAfterMs(std::span<const HttpHeader> headers) noexcept;

enum class GatewayStage { kDiscovery, kInference, kAnthropicInference };

Error GatewayHttpError(GatewayStage stage, long status, json::View payload);
void AddGatewayResponseFacts(Error& error, long status,
                             std::uint64_t retry_after_ms);
Error GatewayStreamError(json::View error, ErrorCode fallback);

}  // namespace pike::ai::proto_detail
