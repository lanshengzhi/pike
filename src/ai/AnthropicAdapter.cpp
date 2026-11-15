#include "pike/ai/AnthropicAdapter.hpp"

#include "pike/ai/AnthropicStreamDecoder.hpp"
#include "pike/ai/SseParser.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pike::ai {

std::int32_t AnthropicThinkingBudget(ThinkingLevel level) noexcept {
  switch (level) {
    case ThinkingLevel::kOff:
      return 0;
    case ThinkingLevel::kMinimal:
      return kMinThinkingBudgetTokens;
    case ThinkingLevel::kLow:
      return 2048;
    case ThinkingLevel::kMedium:
      return 4096;
    case ThinkingLevel::kHigh:
      return 8192;
    case ThinkingLevel::kXHigh:
      return 16384;
    case ThinkingLevel::kMax:
      return 32768;
  }
  return 0;
}

// ---- Anthropic Messages API request wire shapes (write-only) ----

namespace anthropic_wire {

struct WireTextBlock {
  std::string type{"text"};
  std::string text{};
};

struct WireThinkingBlock {
  std::string type{"thinking"};
  std::string thinking{};
  std::string signature{};
};

struct WireToolUseBlock {
  std::string type{"tool_use"};
  std::string id{};
  std::string name{};
  glz::raw_json input{};  // Validated JSON object text, embedded verbatim.
};

struct WireToolResultBlock {
  std::string type{"tool_result"};
  std::string tool_use_id{};
  std::string content{};
};

using WireBlock =
    std::variant<WireTextBlock, WireThinkingBlock, WireToolUseBlock,
                 WireToolResultBlock>;
using WireContent = std::variant<std::string, std::vector<WireBlock>>;

struct WireMessage {
  std::string role{};
  WireContent content{};
};

struct WireTool {
  std::string name{};
  std::string description{};
  glz::raw_json input_schema{};
};

struct WireThinking {
  std::string type{"enabled"};
  std::int64_t budget_tokens{0};
};

struct WireRequest {
  std::string model{};
  std::int64_t max_tokens{0};
  std::optional<std::string> system{};
  std::optional<double> temperature{};
  std::optional<WireThinking> thinking{};
  std::vector<WireMessage> messages{};
  std::optional<std::vector<WireTool>> tools{};
  bool stream{true};
};

// Error envelope for non-2xx HTTP responses: {"type":"error","error":
// {"type":...,"message":...}} (the top-level type is ignored). Named with
// the other wire shapes: glaze's reflection requires linkage.
struct WireErrorEnvelope {
  std::optional<std::string> type{};
  std::optional<std::string> message{};
};

struct WireErrorBody {
  std::optional<WireErrorEnvelope> error{};
};

}

using namespace anthropic_wire;

namespace {

Result<WireBlock> SerializeAssistantBlock(const AssistantBlock& block) {
  if (const auto* text = std::get_if<TextBlock>(&block)) {
    return WireTextBlock{.text = text->text};
  }
  if (const auto* thinking = std::get_if<ThinkingBlock>(&block)) {
    return WireThinkingBlock{.thinking = thinking->thinking,
                             .signature = thinking->signature};
  }
  const auto& tool_use = std::get<ToolUseBlock>(block);
  glz::generic input;
  constexpr auto kOpts = glz::opts{.error_on_unknown_keys = false};
  if (const auto ec = glz::read<kOpts>(input, tool_use.input_json); ec) {
    return Fail(ErrorCode::kInvalidArgument,
                "ToolUseBlock input_json is not valid JSON: " +
                    glz::format_error(ec, tool_use.input_json));
  }
  if (!input.is_object()) {
    return Fail(ErrorCode::kInvalidArgument,
                "ToolUseBlock input_json must be a JSON object: " +
                    tool_use.input_json);
  }
  return WireToolUseBlock{.id = tool_use.id,
                          .name = tool_use.name,
                          .input = glz::raw_json{tool_use.input_json}};
}

Result<WireMessage> SerializeMessage(const ModelMessage& message) {
  switch (message.role) {
    case MessageRole::kSystem:
      // Folded into the top-level system string by the caller.
      return Fail(ErrorCode::kInternal, "kSystem handled by the caller");
    case MessageRole::kUser: {
      if (!message.blocks.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "kUser messages carry plain content, not blocks");
      }
      return WireMessage{.role = "user", .content = message.content};
    }
    case MessageRole::kAssistant: {
      if (message.blocks.empty() && message.tool_calls.empty()) {
        return WireMessage{.role = "assistant", .content = message.content};
      }
      if (message.blocks.empty()) {
        std::vector<WireBlock> blocks;
        if (!message.content.empty()) blocks.emplace_back(WireTextBlock{.text = message.content});
        for (const auto& call : message.tool_calls) {
          PIKE_ASSIGN_OR_RETURN(WireBlock block, SerializeAssistantBlock(ToolUseBlock{.id = call.id, .name = call.name, .input_json = call.arguments}));
          blocks.push_back(std::move(block));
        }
        return WireMessage{.role = "assistant", .content = std::move(blocks)};
      }
      std::vector<WireBlock> blocks;
      blocks.reserve(message.blocks.size());
      for (const AssistantBlock& block : message.blocks) {
        // Anthropic accepts thinking only with the provider-issued signature.
        // Proxied streams can deliver reasoning without one; replaying it
        // verbatim makes the next request fail with HTTP 400, so drop it.
        if (const auto* thinking = std::get_if<ThinkingBlock>(&block);
            thinking != nullptr && thinking->signature.empty()) {
          continue;
        }
        PIKE_ASSIGN_OR_RETURN(WireBlock wire, SerializeAssistantBlock(block));
        blocks.push_back(std::move(wire));
      }
      if (blocks.empty()) {
        if (!message.content.empty()) {
          return WireMessage{.role = "assistant", .content = message.content};
        }
        return Fail(ErrorCode::kInvalidArgument,
                    "assistant message has no replayable content after "
                    "dropping thinking blocks without signatures");
      }
      return WireMessage{.role = "assistant", .content = std::move(blocks)};
    }
    case MessageRole::kTool: {
      if (!message.blocks.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "kTool messages carry plain content, not blocks");
      }
      const std::string& result_id = message.tool_use_id.empty() ? message.tool_call_id : message.tool_use_id;
      if (result_id.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "kTool messages require tool_use_id");
      }
      // Anthropic carries tool results as user-role tool_result blocks.
      return WireMessage{
          .role = "user",
          .content = std::vector<WireBlock>{WireToolResultBlock{
              .tool_use_id = result_id, .content = message.content}}};
    }
  }
  return Fail(ErrorCode::kInternal, "Unreachable message role");
}

}  // namespace

Result<std::string> SerializeAnthropicRequest(const InferenceRequest& request) {
  if (request.model.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Anthropic request requires a non-empty model");
  }

  WireRequest wire;
  wire.model = request.model;
  std::int64_t max_tokens = request.sampling.max_tokens.value_or(kDefaultMaxTokens);
  const std::int32_t requested_budget =
      AnthropicThinkingBudget(request.thinking);
  if (requested_budget > 0) {
    std::int64_t budget = requested_budget;
    if (request.sampling.max_tokens.has_value()) {
      // Preserve an explicit max_tokens exactly; shrink the budget so the
      // provider's budget < max_tokens rule holds. If no valid budget
      // remains, thinking is explicitly downgraded to off.
      budget = std::min<std::int64_t>(
          budget, static_cast<std::int64_t>(max_tokens) - 1);
      if (budget >= kMinThinkingBudgetTokens) {
        wire.thinking = WireThinking{.budget_tokens = budget};
      }
    } else {
      // No caller limit: keep the existing default when it already leaves
      // room, otherwise raise it just enough for the mapped budget.
      if (max_tokens <= budget) {
        max_tokens = budget + kMinThinkingBudgetTokens;
      }
      wire.thinking = WireThinking{.budget_tokens = budget};
    }
  }
  wire.max_tokens = max_tokens;
  // Anthropic requires temperature=1 when thinking is enabled. Omitting the
  // field keeps the historical temperature behavior for non-thinking runs
  // while never sending an invalid combination.
  if (!wire.thinking.has_value() && request.sampling.temperature.has_value()) {
    wire.temperature = request.sampling.temperature;
  }

  std::string system = request.system;
  std::vector<WireMessage> messages;
  messages.reserve(request.messages.size());
  for (const ModelMessage& message : request.messages) {
    if (message.role == MessageRole::kSystem) {
      if (!system.empty()) {
        system += "\n\n";
      }
      system += message.content;
      continue;
    }
    PIKE_ASSIGN_OR_RETURN(WireMessage wire_message, SerializeMessage(message));
    messages.push_back(std::move(wire_message));
  }
  if (!system.empty()) {
    wire.system = std::move(system);
  }
  wire.messages = std::move(messages);
  if (!request.tools.empty()) {
    wire.tools.emplace();
    for (const auto& tool : request.tools) {
      glz::generic schema;
      if (glz::read_json(schema, tool.parameters_json) || !schema.is_object())
        return Fail(ErrorCode::kInvalidArgument, "Tool schema must be a JSON object");
      wire.tools->push_back(WireTool{.name = tool.name, .description = tool.description,
                                     .input_schema = glz::raw_json{tool.parameters_json}});
    }
  }

  const auto payload = glz::write_json(wire);
  if (!payload.has_value()) {
    return Fail(ErrorCode::kInternal,
                "Failed to encode Anthropic request payload");
  }
  return *payload;
}

namespace {

// (Error envelope shapes live in anthropic_wire above; see there.)

std::uint64_t ParseRetryAfterMs(
    const std::span<const pike::HttpHeader>& headers) {
  for (const pike::HttpHeader& header : headers) {
    std::string name{header.name};
    std::string_view value{header.value};
    // HTTP header names are case-insensitive (AsciI lowercase per RFC 9110).
    for (char& c : name) {
      if (c >= 'A' && c <= 'Z') {
        c = static_cast<char>(c - 'A' + 'a');
      }
    }
    // Retry-After carries delta-seconds; retry-after-ms carries milliseconds.
    std::uint64_t multiplier = 0;
    if (name == "retry-after") {
      multiplier = 1000;
    } else if (name == "retry-after-ms") {
      multiplier = 1;
    } else {
      continue;
    }
    const auto digits_begin =
        value.find_first_not_of(' ');
    if (digits_begin == std::string_view::npos) {
      continue;
    }
    std::uint64_t amount = 0;
    for (const char c : value.substr(digits_begin)) {
      if (c < '0' || c > '9') {
        return 0;  // HTTP-date form and junk are ignored.
      }
      amount = amount * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return amount * multiplier;
  }
  return 0;
}

}  // namespace

AnthropicAdapter::AnthropicAdapter(pike::EventLoop& loop,
                                   HttpTransport& transport, Config config)
    : loop_(loop), transport_(transport), config_(std::move(config)) {
  while (!config_.base_url.empty() && config_.base_url.back() == '/') {
    config_.base_url.pop_back();
  }
}

bool AnthropicAdapter::CancelActive() {
  if (!active_op_.has_value()) {
    return false;
  }
  return transport_.Cancel(*active_op_);
}

Result<void> AnthropicAdapter::Stream(const InferenceRequest& request,
                                      EventCallback on_event) {
  if (config_.api_key.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Anthropic adapter requires an API key (x-api-key)");
  }
  PIKE_ASSIGN_OR_RETURN(std::string body, SerializeAnthropicRequest(request));

  pike::HttpRequest http;
  http.method = "POST";
  http.url = config_.base_url + "/v1/messages";
  http.headers = {
      {"content-type", "application/json"},
      {"accept", "text/event-stream"},
      {"x-api-key", config_.api_key},
      {"anthropic-version", config_.anthropic_version},
  };
  http.body = std::move(body);
  http.total_timeout = config_.total_timeout;
  http.idle_timeout = config_.idle_timeout;

  std::size_t emitted = 0;
  std::optional<Error> decode_error;
  AnthropicStreamDecoder decoder{
      [&on_event, &emitted](const StreamEvent& ev) {
        ++emitted;
        on_event(ev);
      }};
  SseParser parser{[&decoder, &decode_error](const SseParser::Event& ev) {
    if (decode_error.has_value()) {
      return;
    }
    if (const auto st = decoder.FeedSseEvent(ev); !st.has_value()) {
      decode_error = st.error();
    }
  }};

  long http_status = 0;
  std::uint64_t retry_after_ms = 0;
  std::string error_body;
  pike::HttpTransferResult final_result{};

  PIKE_ASSIGN_OR_RETURN(
      pike::OpId op,
      transport_.Start(
          std::move(http),
          pike::CurlDriver::Handlers{
              .on_headers =
                  [&http_status, &retry_after_ms](
                      long status, std::span<const pike::HttpHeader> headers) {
                    http_status = status;
                    retry_after_ms = ParseRetryAfterMs(headers);
                  },
              .on_body =
                  [&parser, &http_status, &error_body](std::string_view chunk) {
                    if (http_status >= 200 && http_status < 300) {
                      parser.Feed(chunk);
                    } else {
                      error_body.append(chunk);
                    }
                  },
              .on_complete =
                  [&final_result](pike::OpId, const pike::HttpTransferResult& r) {
                    final_result = r;
                  },
          }));

  active_op_ = op;
  // The transfer's own total_timeout bounds the wait; the pump deadline is
  // slack on top so a driver timeout surfaces as the transfer's kTimeout
  // rather than the pump's.
  auto pump = loop_.RunUntil(op, pike::EventLoop::Now() + config_.total_timeout +
                                    std::chrono::milliseconds{5000});
  active_op_.reset();
  if (!pump) {
    // Callbacks capture this stack frame. Cancel before returning on a pump
    // error so no in-flight transfer can invoke them after it is gone.
    (void)transport_.Cancel(op);
    return std::unexpected(std::move(pump.error()));
  }

  if (decode_error.has_value()) {
    return std::unexpected(*decode_error);
  }
  if (!final_result.ok()) {
    Error err = final_result.error;
    if (emitted > 0) {
      err.partial_output_emitted = true;
    }
    return std::unexpected(std::move(err));
  }
  parser.Complete();  // Flush a trailing event lacking the final blank line.
  if (decode_error.has_value()) {
    return std::unexpected(*decode_error);
  }

  if (http_status < 200 || http_status >= 300) {
    anthropic_wire::WireErrorBody wire_error;
    constexpr auto kOpts = glz::opts{.error_on_unknown_keys = false};
    if (const auto ec = glz::read<kOpts>(wire_error, error_body); ec) {
      const ErrorCode code = http_status >= 500
                                 ? ErrorCode::kUpstreamServerError
                                 : ErrorCode::kProtocolError;
      Error err =
          Fail(code, "Anthropic error response (HTTP " +
                         std::to_string(http_status) +
                         ") is not a JSON envelope");
      err.WithSysOrHttpCode(http_status).WithRetryAfterMs(retry_after_ms);
      return std::unexpected(std::move(err));
    }
    Error err = ClassifyAnthropicError(
        wire_error.error.has_value() ? wire_error.error->type.value_or("")
                                     : "",
        wire_error.error.has_value() ? wire_error.error->message.value_or("")
                                     : "",
        /*partial_output_emitted=*/false);
    err.WithSysOrHttpCode(http_status).WithRetryAfterMs(retry_after_ms);
    return std::unexpected(std::move(err));
  }

  return Ok();
}

}  // namespace pike::ai
