#include "pike/ai/OpenAiCompatAdapter.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "pike/ai/OpenAiStreamDecoder.hpp"
#include "pike/ai/SseParser.hpp"

namespace pike::ai {

// Session Affinity correlation header understood by Magpie (yetone/magpie):
// the router scopes upstream caches and routing-group picks to it and returns
// it unchanged on responses. See
// https://github.com/yetone/magpie/blob/main/docs/subsystems/gateway-sessions.md
constexpr std::string_view kSessionAffinityHeader = "X-Magpie-Session";

std::string_view OpenAiReasoningEffort(ThinkingLevel level) noexcept {
  switch (level) {
    case ThinkingLevel::kOff:
      return {};
    case ThinkingLevel::kMinimal:
      return "minimal";
    case ThinkingLevel::kLow:
      return "low";
    case ThinkingLevel::kMedium:
      return "medium";
    case ThinkingLevel::kHigh:
    case ThinkingLevel::kXHigh:
    case ThinkingLevel::kMax:
      return "high";
  }
  return {};
}

std::string_view RoleName(MessageRole role) {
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

namespace openai_wire {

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
  std::optional<std::string> content{};
  std::optional<std::string> reasoning_content{};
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

// OpenAI Chat Completions request body (stream mode).
struct WireRequestBody {
  std::string model{};
  std::vector<WireMessage> messages{};
  bool stream{true};
  WireStreamOptions stream_options{};
  std::optional<double> temperature{};
  std::optional<std::int32_t> max_tokens{};
  std::optional<std::string> reasoning_effort{};
  std::optional<std::vector<WireTool>> tools{};
};

}  // namespace openai_wire

using namespace openai_wire;

namespace {

Result<std::string> BuildRequestBody(const InferenceRequest& request) {
  WireRequestBody body{.model = request.model};
  if (!request.system.empty()) {
    body.messages.push_back(
        WireMessage{.role = "system", .content = request.system});
  }
  body.messages.reserve(body.messages.size() + request.messages.size());
  for (const ModelMessage& message : request.messages) {
    std::optional<std::string> content = message.content;
    // Assistant tool-call turns have no text to send when the model only
    // requested tools; OpenAI-compatible gateways reject an empty string
    // content, so omit the field entirely in that case.
    if (message.role == MessageRole::kAssistant &&
        !message.tool_calls.empty() && message.content.empty()) {
      content.reset();
    }
    WireMessage wire{.role = std::string{RoleName(message.role)},
                     .content = std::move(content)};
    if (message.role == MessageRole::kAssistant) {
      for (const auto& block : message.blocks) {
        if (const auto* thinking = std::get_if<ThinkingBlock>(&block)) {
          if (!wire.reasoning_content) wire.reasoning_content.emplace();
          *wire.reasoning_content += thinking->thinking;
        }
      }
    }
    if (!message.tool_calls.empty()) {
      std::vector<WireToolCall> calls;
      calls.reserve(message.tool_calls.size());
      for (const ToolCallRef& call : message.tool_calls) {
        calls.push_back(WireToolCall{
            .id = call.id,
            .function = WireToolCallFunction{.name = call.name,
                                             .arguments = call.arguments},
        });
      }
      wire.tool_calls = std::move(calls);
    }
    if (!message.tool_call_id.empty()) {
      wire.tool_call_id = message.tool_call_id;
    } else if (!message.tool_use_id.empty()) {
      wire.tool_call_id = message.tool_use_id;
    }
    body.messages.push_back(std::move(wire));
  }
  body.temperature = request.sampling.temperature;
  body.max_tokens = request.sampling.max_tokens;
  const std::string_view effort = OpenAiReasoningEffort(request.thinking);
  if (!effort.empty()) {
    body.reasoning_effort = std::string{effort};
  }

  if (!request.tools.empty()) {
    body.tools.emplace();
    body.tools->reserve(request.tools.size());
    for (const ToolSchema& schema : request.tools) {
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
  }

  const auto text = glz::write_json(body);
  if (!text.has_value()) {
    return Fail(ErrorCode::kInternal,
                "Failed to encode OpenAI chat completions request: " +
                    glz::format_error(text.error(), ""));
  }
  return *text;
}

std::string_view Trim(std::string_view value) {
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.front())) != 0) {
    value.remove_prefix(1);
  }
  while (!value.empty() &&
         std::isspace(static_cast<unsigned char>(value.back())) != 0) {
    value.remove_suffix(1);
  }
  return value;
}

// Header lookup is case-insensitive (HTTP field names).
std::optional<std::string_view> FindHeader(
    std::span<const pike::HttpHeader> headers, std::string_view name) {
  for (const auto& header : headers) {
    if (header.name.size() != name.size()) {
      continue;
    }
    bool equal = true;
    for (std::size_t i = 0; i < name.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(header.name[i])) !=
          std::tolower(static_cast<unsigned char>(name[i]))) {
        equal = false;
        break;
      }
    }
    if (equal) {
      return header.value;
    }
  }
  return std::nullopt;
}

// Retry-After is delta-seconds (RFC 9110) or an HTTP-date; some compatible
// endpoints also send retry-after-ms. Unparseable values mean "no hint".
std::uint64_t ParseRetryAfterMs(std::string_view value) {
  value = Trim(value);
  if (!value.empty() && std::all_of(value.begin(), value.end(), [](char c) {
        return std::isdigit(static_cast<unsigned char>(c)) != 0;
      })) {
    constexpr std::uint64_t kMaxSeconds =
        std::numeric_limits<std::uint64_t>::max() / 1000;
    const std::uint64_t seconds = std::min<std::uint64_t>(
        std::strtoull(std::string{value}.c_str(), nullptr, 10), kMaxSeconds);
    return seconds * 1000;
  }
  std::tm tm{};
  const std::string copy{value};
  if (::strptime(copy.c_str(), "%a, %d %b %Y %H:%M:%S", &tm) != nullptr) {
    const std::time_t at = ::timegm(&tm);
    const std::time_t now = std::time(nullptr);
    if (at > now) {
      return static_cast<std::uint64_t>(at - now) * 1000;
    }
  }
  return 0;
}

std::uint64_t RetryAfterFromHeaders(std::span<const pike::HttpHeader> headers) {
  if (const auto ms = FindHeader(headers, "retry-after-ms"); ms.has_value()) {
    const std::string trimmed{Trim(*ms)};
    if (!trimmed.empty()) {
      return std::strtoull(trimmed.c_str(), nullptr, 10);
    }
  }
  if (const auto seconds = FindHeader(headers, "retry-after");
      seconds.has_value()) {
    return ParseRetryAfterMs(*seconds);
  }
  return 0;
}

Error ClassifyHttpFailure(long http_status,
                          std::span<const pike::HttpHeader> headers) {
  ErrorCode code = ErrorCode::kUpstreamBadRequest;
  if (http_status == 401 || http_status == 403) {
    code = ErrorCode::kAuthError;
  } else if (http_status == 429) {
    code = ErrorCode::kRateLimited;
  } else if (http_status >= 500) {
    code = ErrorCode::kUpstreamServerError;
  }
  Error err = MakeError(code, "OpenAI-compatible endpoint returned HTTP " +
                                  std::to_string(http_status));
  err.sys_or_http_code = http_status;
  err.retry_after_ms = RetryAfterFromHeaders(headers);
  return err;
}

// Per-transfer state shared by the transport callbacks (all invoked on the
// reactor thread) and the terminal assembly in Stream().
struct StreamState {
  explicit StreamState(ProviderAdapter::EventCallback callback)
      : on_event(std::move(callback)) {}

  void OnSseEvent(const SseParser::Event& event) {
    if (decode_error.has_value()) {
      return;
    }
    if (const auto st = decoder.FeedSseEvent(event); !st.has_value()) {
      decode_error = st.error();
    }
  }

  void OnStreamEvent(const StreamEvent& event) {
    ++emitted;
    on_event(event);
  }

  ProviderAdapter::EventCallback on_event;
  long http_status{0};
  std::vector<pike::HttpHeader> headers{};
  bool event_stream{false};
  std::string raw_body{};
  std::size_t emitted{0};
  std::optional<Error> decode_error{};
  // Sentinel: overwritten by on_complete exactly once.
  pike::HttpTransferResult transfer{
      .error = pike::MakeError(pike::ErrorCode::kInternal,
                               "transfer did not complete")};
  SseParser parser{
      [this](const SseParser::Event& event) { OnSseEvent(event); }};
  OpenAiStreamDecoder decoder{
      [this](const StreamEvent& event) { OnStreamEvent(event); }};
};

}  // namespace

struct OpenAiCompatAdapter::Impl {
  Impl(pike::EventLoop& loop_ref, Config cfg, HttpTransport transport_ref)
      : loop(loop_ref),
        config(std::move(cfg)),
        owned_transport(std::move(transport_ref)),
        transport(&*owned_transport) {}

  Impl(pike::EventLoop& loop_ref, Config cfg, HttpTransport* transport_ref)
      : loop(loop_ref), config(std::move(cfg)), transport(transport_ref) {}

  pike::EventLoop& loop;
  Config config;
  std::optional<HttpTransport> owned_transport{};
  HttpTransport* transport{nullptr};
  std::optional<pike::OpId> active_op{};
};

Result<OpenAiCompatAdapter> OpenAiCompatAdapter::Create(pike::EventLoop& loop,
                                                        Config config) {
  if (config.base_url.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "OpenAiCompatAdapter requires a non-empty base_url");
  }
  PIKE_ASSIGN_OR_RETURN(HttpTransport transport, HttpTransport::Create(loop));
  OpenAiCompatAdapter adapter;
  adapter.impl_ =
      std::make_unique<Impl>(loop, std::move(config), std::move(transport));
  return adapter;
}

Result<OpenAiCompatAdapter> OpenAiCompatAdapter::Create(
    pike::EventLoop& loop, HttpTransport& transport, Config config) {
  if (config.base_url.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "OpenAiCompatAdapter requires a non-empty base_url");
  }
  OpenAiCompatAdapter adapter;
  adapter.impl_ = std::make_unique<Impl>(loop, std::move(config), &transport);
  return adapter;
}

OpenAiCompatAdapter::~OpenAiCompatAdapter() = default;
OpenAiCompatAdapter::OpenAiCompatAdapter(OpenAiCompatAdapter&& other) noexcept =
    default;
OpenAiCompatAdapter& OpenAiCompatAdapter::operator=(
    OpenAiCompatAdapter&& other) noexcept = default;

bool OpenAiCompatAdapter::Tracing() const noexcept {
  return impl_->transport->Tracing();
}

bool OpenAiCompatAdapter::CancelActive() {
  const std::optional<OpId>& active_op = impl_->active_op;
  if (!active_op.has_value()) {
    return false;
  }
  return impl_->transport->Cancel(*active_op);
}

void OpenAiCompatAdapter::SetSessionAffinity(std::string_view session_id) {
  impl_->config.session_affinity.assign(session_id.data(), session_id.size());
}

Result<void> OpenAiCompatAdapter::Stream(const InferenceRequest& request,
                                         EventCallback on_event) {
  Impl& impl = *impl_;

  PIKE_ASSIGN_OR_RETURN(std::string body_text, BuildRequestBody(request));

  std::string url = impl.config.base_url;
  while (!url.empty() && url.back() == '/') {
    url.pop_back();
  }
  url += "/chat/completions";

  pike::HttpRequest http{
      .method = "POST",
      .url = std::move(url),
      .body = std::move(body_text),
      .total_timeout = impl.config.total_timeout,
      .idle_timeout = impl.config.idle_timeout,
  };
  http.headers.push_back(
      pike::HttpHeader{.name = "User-Agent", .value = "pike/0.1"});
  http.headers.push_back(
      pike::HttpHeader{.name = "Content-Type", .value = "application/json"});
  http.headers.push_back(
      pike::HttpHeader{.name = "Accept", .value = "text/event-stream"});
  if (!impl.config.api_key.empty()) {
    http.headers.push_back(pike::HttpHeader{
        .name = "Authorization",
        .value = "Bearer " + impl.config.api_key,
    });
  }
  if (!impl.config.session_affinity.empty()) {
    http.headers.push_back(pike::HttpHeader{
        .name = std::string{kSessionAffinityHeader},
        .value = impl.config.session_affinity,
    });
  }

  auto state = std::make_shared<StreamState>(std::move(on_event));
  HttpTransport::Handlers handlers;
  handlers.on_headers = [state](long status,
                                std::span<const pike::HttpHeader> headers) {
    state->http_status = status;
    state->headers.assign(headers.begin(), headers.end());
    if (const auto content_type = FindHeader(headers, "content-type");
        content_type.has_value() &&
        content_type->find("text/event-stream") != std::string_view::npos) {
      state->event_stream = true;
    }
  };
  handlers.on_body = [state](std::string_view chunk) {
    // Error responses are plain JSON, not SSE data: lines; accumulate them
    // for a single synthesized decoder event instead of the SSE parser.
    if (state->event_stream) {
      state->parser.Feed(chunk);
    } else {
      state->raw_body += chunk;
    }
  };
  handlers.on_complete = [state](pike::OpId,
                                 const pike::HttpTransferResult& result) {
    state->transfer = result;
  };

  PIKE_ASSIGN_OR_RETURN(
      pike::OpId op,
      impl.transport->Start(std::move(http), std::move(handlers)));

  impl.active_op = op;
  // The transport enforces total_timeout itself; the pump deadline is a
  // backstop in case a driver regression strands the op.
  const auto deadline = pike::EventLoop::Now() + impl.config.total_timeout +
                        std::chrono::seconds{5};
  const Status pump = impl.loop.RunUntil(op, deadline);
  impl.active_op.reset();
  if (!pump.has_value()) {
    (void)impl.transport->Cancel(op);
    Error err = pump.error();
    err.PushFrame(std::source_location::current());
    return std::unexpected(std::move(err));
  }

  // Flush a trailing SSE event that lacked a final blank line; non-SSE
  // bodies (plain JSON error envelopes) decode as one synthesized event.
  if (state->event_stream) {
    state->parser.Complete();
  } else if (!state->raw_body.empty()) {
    state->OnSseEvent(
        SseParser::Event{.name = "message", .data = state->raw_body});
  }

  if (state->transfer.error.code != pike::ErrorCode::kUnknown) {
    Error err = state->transfer.error;
    if (state->emitted > 0) {
      err.partial_output_emitted = true;
    }
    return std::unexpected(std::move(err));
  }

  if (const std::optional<Error>& decode_error = state->decode_error;
      decode_error.has_value()) {
    Error err = *decode_error;
    if (err.sys_or_http_code == 0) {
      err.sys_or_http_code = state->http_status;
    }
    if (err.retry_after_ms == 0) {
      err.retry_after_ms = RetryAfterFromHeaders(state->headers);
    }
    if (state->emitted > 0) {
      err.partial_output_emitted = true;
    }
    return std::unexpected(std::move(err));
  }

  if (state->http_status >= 400) {
    Error err = ClassifyHttpFailure(state->http_status, state->headers);
    if (state->emitted > 0) {
      err.partial_output_emitted = true;
    }
    return std::unexpected(std::move(err));
  }

  return Ok();
}

}  // namespace pike::ai
