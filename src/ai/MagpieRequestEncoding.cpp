#include "MagpieRequestEncoding.hpp"

#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::ai {

// Wire shapes for OpenAI-compatible Chat Completions request serialization
// (ADR-0011). Named (not anonymous): glaze reflection requires external linkage
// under Clang.
namespace magpie_request_wire {

struct WireImageUrl {
  std::string url{};
};

struct WireContentPart {
  std::string type{};
  std::optional<std::string> text{};
  std::optional<WireImageUrl> image_url{};
};

struct WireToolCallFunction {
  std::string name{};
  std::string arguments{};
};

struct WireToolCall {
  std::string id{};
  std::string type{"function"};
  WireToolCallFunction function{};
};

struct WireMessage {
  std::string role{};
  // JSON string (text-only) or JSON array of WireContentPart (multimodal).
  std::optional<glz::raw_json> content{};
  std::optional<std::string> text_signature{};
  std::optional<std::string> reasoning_content{};
  std::optional<std::string> reasoning_signature{};
  std::optional<glz::raw_json> reasoning_details{};
  std::optional<std::vector<WireToolCall>> tool_calls{};
  std::optional<std::string> tool_call_id{};
};

struct WireToolFunction {
  std::string name{};
  std::string description{};
  glz::raw_json parameters{};
};

struct WireTool {
  std::string type{"function"};
  WireToolFunction function{};
};

struct WireStreamOptions {
  bool include_usage{true};
};

struct WireRequestBody {
  std::string model{};
  std::vector<WireMessage> messages{};
  bool stream{true};
  WireStreamOptions stream_options{};
  std::optional<double> temperature{};
  std::optional<std::int32_t> max_tokens{};
  std::optional<std::string> reasoning_effort{};
  std::optional<std::string> prompt_cache_key{};
  std::optional<std::string> prompt_cache_retention{};
  std::optional<std::vector<WireTool>> tools{};
};

}  // namespace magpie_request_wire

namespace {

using namespace magpie_request_wire;

std::string_view ReasoningEffortName(ThinkingLevel level) noexcept {
  if (level == ThinkingLevel::kOff) {
    return {};
  }
  return ThinkingLevelName(level);
}

std::string_view RoleName(MessageRole role) noexcept {
  switch (role) {
    case MessageRole::kSystem:
      return "system";
    case MessageRole::kUser:
      return "user";
    case MessageRole::kAssistant:
      return "assistant";
    case MessageRole::kTool:
      return "tool";
  }
  return "user";
}

Result<glz::raw_json> EncodeJsonString(const std::string& value) {
  const auto encoded = glz::write_json(value);
  if (!encoded.has_value()) {
    return Fail(ErrorCode::kInternal,
                "Failed to encode message content string: " +
                    glz::format_error(encoded.error(), ""));
  }
  return glz::raw_json{*encoded};
}

Result<glz::raw_json> EncodeContentParts(
    const std::vector<WireContentPart>& parts) {
  const auto encoded = glz::write_json(parts);
  if (!encoded.has_value()) {
    return Fail(ErrorCode::kInternal,
                "Failed to encode multimodal content array: " +
                    glz::format_error(encoded.error(), ""));
  }
  return glz::raw_json{*encoded};
}

bool IsJsonArray(std::string_view text) {
  std::size_t pos = 0;
  while (pos < text.size() &&
         std::isspace(static_cast<unsigned char>(text[pos])) != 0) {
    ++pos;
  }
  if (pos >= text.size() || text[pos] != '[') {
    return false;
  }
  glz::generic parsed{};
  return !static_cast<bool>(glz::read_json(parsed, text)) && parsed.is_array();
}

// Clamps prompt_cache_key to at most 64 UTF-8 code points (OpenAI limit,
// matching pi's clampOpenAIPromptCacheKey).
std::string ClampPromptCacheKey(std::string_view key) {
  constexpr std::size_t kMaxCodePoints = 64;
  std::size_t code_points = 0;
  std::size_t byte_index = 0;
  while (byte_index < key.size() && code_points < kMaxCodePoints) {
    const unsigned char lead = static_cast<unsigned char>(key[byte_index]);
    std::size_t width = 1;
    if ((lead & 0x80U) == 0) {
      width = 1;
    } else if ((lead & 0xE0U) == 0xC0U) {
      width = 2;
    } else if ((lead & 0xF0U) == 0xE0U) {
      width = 3;
    } else if ((lead & 0xF8U) == 0xF0U) {
      width = 4;
    }
    if (byte_index + width > key.size()) {
      break;
    }
    byte_index += width;
    ++code_points;
  }
  return std::string{key.substr(0, byte_index)};
}

Result<std::optional<glz::raw_json>> EncodeUserOrToolContent(
    const ModelMessage& message) {
  if (message.content_blocks.empty()) {
    PIKE_ASSIGN_OR_RETURN(glz::raw_json encoded,
                          EncodeJsonString(message.content));
    return std::optional<glz::raw_json>{std::move(encoded)};
  }

  bool has_image = false;
  bool has_text_block = false;
  for (const ContentBlock& block : message.content_blocks) {
    if (std::holds_alternative<ImageBlock>(block)) {
      has_image = true;
    } else if (std::holds_alternative<TextBlock>(block)) {
      has_text_block = true;
    }
  }

  if (!has_image) {
    std::string combined;
    if (!message.content.empty() && !has_text_block) {
      combined = message.content;
    }
    for (const ContentBlock& block : message.content_blocks) {
      if (const auto* text = std::get_if<TextBlock>(&block)) {
        combined += text->text;
      }
    }
    PIKE_ASSIGN_OR_RETURN(glz::raw_json encoded, EncodeJsonString(combined));
    return std::optional<glz::raw_json>{std::move(encoded)};
  }

  std::vector<WireContentPart> parts;
  parts.reserve(message.content_blocks.size() +
                (!message.content.empty() && !has_text_block ? 1 : 0));
  if (!message.content.empty() && !has_text_block) {
    parts.push_back(WireContentPart{.type = "text", .text = message.content});
  }
  for (const ContentBlock& block : message.content_blocks) {
    std::optional<Error> block_error{};
    std::visit(
        [&parts, &block_error](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, TextBlock>) {
            if (!item.text.empty()) {
              parts.push_back(
                  WireContentPart{.type = "text", .text = item.text});
            }
          } else if constexpr (std::is_same_v<T, ImageBlock>) {
            if (item.mime_type.empty() || item.data.empty()) {
              block_error = MakeError(
                  ErrorCode::kInvalidArgument,
                  "ImageBlock requires non-empty mime_type and base64 data");
              return;
            }
            parts.push_back(WireContentPart{
                .type = "image_url",
                .image_url =
                    WireImageUrl{
                        .url =
                            "data:" + item.mime_type + ";base64," + item.data,
                    },
            });
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled content block");
          }
        },
        block);
    if (block_error.has_value()) {
      return std::unexpected(std::move(*block_error));
    }
  }
  PIKE_ASSIGN_OR_RETURN(glz::raw_json encoded, EncodeContentParts(parts));
  return std::optional<glz::raw_json>{std::move(encoded)};
}

void AppendOptionalString(std::optional<std::string>& target,
                          std::string_view chunk) {
  if (chunk.empty()) {
    return;
  }
  if (!target.has_value()) {
    target.emplace();
  }
  *target += chunk;
}

void ApplyAssistantBlockToWire(const AssistantBlock& block, WireMessage& wire,
                               std::string& block_text,
                               std::vector<WireToolCall>& calls) {
  std::visit(
      [&wire, &block_text, &calls](const auto& item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, ThinkingBlock>) {
          AppendOptionalString(wire.reasoning_content, item.thinking);
          if (!item.signature.empty()) {
            if (IsJsonArray(item.signature)) {
              wire.reasoning_details = glz::raw_json{item.signature};
            } else {
              AppendOptionalString(wire.reasoning_signature, item.signature);
            }
          }
        } else if constexpr (std::is_same_v<T, TextBlock>) {
          block_text += item.text;
          AppendOptionalString(wire.text_signature, item.signature);
        } else if constexpr (std::is_same_v<T, ToolUseBlock>) {
          calls.push_back(WireToolCall{
              .id = item.id,
              .function = WireToolCallFunction{.name = item.name,
                                               .arguments = item.input_json},
          });
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled assistant block");
        }
      },
      block);
}

Result<WireMessage> EncodeWireMessage(const ModelMessage& message) {
  WireMessage wire{.role = std::string{RoleName(message.role)}};
  if (message.role == MessageRole::kAssistant) {
    std::string assistant_text = message.content;
    std::string block_text;
    std::vector<WireToolCall> calls;
    for (const AssistantBlock& block : message.blocks) {
      ApplyAssistantBlockToWire(block, wire, block_text, calls);
    }
    if (assistant_text.empty() && !block_text.empty()) {
      assistant_text = std::move(block_text);
    }
    if (!assistant_text.empty() || calls.empty()) {
      PIKE_ASSIGN_OR_RETURN(glz::raw_json encoded,
                            EncodeJsonString(assistant_text));
      wire.content = std::move(encoded);
    }
    if (!calls.empty()) {
      wire.tool_calls = std::move(calls);
    }
  } else if (message.role == MessageRole::kUser ||
             message.role == MessageRole::kTool) {
    PIKE_ASSIGN_OR_RETURN(wire.content, EncodeUserOrToolContent(message));
  } else {
    PIKE_ASSIGN_OR_RETURN(glz::raw_json encoded,
                          EncodeJsonString(message.content));
    wire.content = std::move(encoded);
  }

  if (!message.tool_call_id.empty()) {
    wire.tool_call_id = message.tool_call_id;
  }
  return wire;
}

Result<void> EncodeWireTools(const std::vector<ToolSchema>& tools,
                             WireRequestBody& body) {
  if (tools.empty()) {
    return Ok();
  }
  body.tools.emplace();
  body.tools->reserve(tools.size());
  for (const ToolSchema& schema : tools) {
    glz::generic parameters;
    if (const auto ec = glz::read_json(parameters, schema.parameters_json);
        ec) {
      return Fail(ErrorCode::kInternal,
                  "Tool '" + schema.name +
                      "' parameters_json is not valid JSON: " +
                      glz::format_error(ec, schema.parameters_json));
    }
    body.tools->push_back(WireTool{
        .function =
            WireToolFunction{
                .name = schema.name,
                .description = schema.description,
                .parameters = glz::raw_json{schema.parameters_json},
            },
    });
  }
  return Ok();
}

}  // namespace

namespace detail {

Result<std::string> BuildChatCompletionsRequestBody(
    const InferenceRequest& request, std::string_view session_affinity,
    std::optional<CacheRetention> cache_retention) {
  WireRequestBody body{.model = request.model};
  if (!request.system.empty()) {
    PIKE_ASSIGN_OR_RETURN(glz::raw_json sys_content,
                          EncodeJsonString(request.system));
    body.messages.push_back(
        WireMessage{.role = "system", .content = std::move(sys_content)});
  }
  body.messages.reserve(body.messages.size() + request.messages.size());
  for (const ModelMessage& message : request.messages) {
    PIKE_ASSIGN_OR_RETURN(WireMessage wire, EncodeWireMessage(message));
    body.messages.push_back(std::move(wire));
  }
  body.temperature = request.sampling.temperature;
  body.max_tokens = request.sampling.max_tokens;
  if (const std::string_view effort = ReasoningEffortName(request.thinking);
      !effort.empty()) {
    body.reasoning_effort = std::string{effort};
  }
  if (cache_retention.has_value() &&
      *cache_retention != CacheRetention::kNone) {
    if (*cache_retention == CacheRetention::kLong) {
      body.prompt_cache_retention = "24h";
    }
    if (!session_affinity.empty()) {
      body.prompt_cache_key = ClampPromptCacheKey(session_affinity);
    }
  }
  PIKE_TRY(EncodeWireTools(request.tools, body));

  const auto text = glz::write_json(body);
  if (!text.has_value()) {
    return Fail(ErrorCode::kInternal,
                "Failed to encode OpenAI chat completions request: " +
                    glz::format_error(text.error(), ""));
  }
  return *text;
}

void AppendGatewayRequestHeaders(std::vector<pike::HttpHeader>& headers,
                                 const MagpieGateway::Config& config,
                                 std::string_view accept_header) {
  headers.push_back(
      pike::HttpHeader{.name = "User-Agent", .value = "pike/0.1"});
  headers.push_back(
      pike::HttpHeader{.name = "Content-Type", .value = "application/json"});
  if (!accept_header.empty()) {
    headers.push_back(pike::HttpHeader{.name = "Accept",
                                       .value = std::string{accept_header}});
  }
  if (!config.api_key.empty()) {
    headers.push_back(pike::HttpHeader{
        .name = "Authorization",
        .value = "Bearer " + config.api_key,
    });
  }
  if (!config.session_affinity.empty()) {
    const std::string_view header_name =
        config.session_affinity_header.empty()
            ? kDefaultSessionAffinityHeader
            : std::string_view{config.session_affinity_header};
    headers.push_back(pike::HttpHeader{
        .name = std::string{header_name},
        .value = config.session_affinity,
    });
  }
}

std::string InjectModelField(std::string_view model,
                             std::string_view request_json) {
  if (model.empty()) {
    return std::string{request_json};
  }
  glz::generic doc{};
  if (request_json.empty()) {
    doc = glz::generic::object_t{};
  } else if (glz::read<glz::opts{.error_on_unknown_keys = false}>(
                 doc, request_json) ||
             !doc.is_object()) {
    return std::string{request_json};
  }
  doc.get_object()["model"] = std::string{model};
  auto dumped = doc.dump();
  return dumped.has_value() ? std::move(*dumped) : std::string{request_json};
}

}  // namespace detail

}  // namespace pike::ai
