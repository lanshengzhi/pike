#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/MagpieGateway.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Result.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai::detail {

// Serializes an OpenAI-compatible Chat Completions streaming request body,
// including multimodal content blocks, thinking/signature fields, tool
// schemas, and prompt-cache retention hints.
[[nodiscard]] Result<std::string> BuildChatCompletionsRequestBody(
    const InferenceRequest& request, std::string_view session_affinity,
    std::optional<CacheRetention> cache_retention);

// Appends User-Agent, Content-Type, optional Accept, optional Bearer
// Authorization, and optional Session Affinity headers.
void AppendGatewayRequestHeaders(std::vector<pike::HttpHeader>& headers,
                                 const MagpieGateway::Config& config,
                                 std::string_view accept_header = {});

// Ensures a JSON object payload carries `"model": <model>` for non-LLM
// gateway endpoints (/classify, /images/generations).
[[nodiscard]] std::string InjectModelField(std::string_view model,
                                           std::string_view request_json);

}  // namespace pike::ai::detail
